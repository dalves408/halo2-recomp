/*
 * bugcapture.c -- the Delete-key bug capture of a player test build (CMake -DH2_BUGCAPTURE=ON,
 * build_capture.cmd; made for GitHub issue #13, where a glitch showed only on the player's PC).
 *
 * One press of Delete in the game window saves, in data\captures\cap-<date>-<time>.zip (the game keeps running;
 * it can be pressed again once the two beeps say the last one is saved):
 *   before\        what was on screen in the 6 seconds BEFORE Delete (every 4th present, 400 across), with
 *                  before.csv: when, relative to the press -- the glitch the player just saw;
 *   timeline.csv   the last 30 seconds before Delete, a line per frame: its time, how long it took, and the
 *                  controller and the main keys and mouse buttons held (for stutters and "it happened when");
 *   save\          the game's saves (data\UDATA) and both checkpoint slots, copied the moment Delete is
 *                  pressed; info.txt says which slot is the checkpoint nearest before the press. Never the
 *                  console identity or the Xbox Live account (data\Identity, DiskConfig.bin);
 *   presented\     what went on screen for the next 150 presents (2.5 s at 60 Hz), scaled to 480 across,
 *                  with presented.csv: when, and how each was made (a new GPU frame, a repeat of the last
 *                  one, or the 640x480 CPU copy) -- for a glitch that lasts one frame;
 *   pack_on\       every render pass of the next frame (the render log's picture dump), as JPEGs;
 *   pack_off\      the same a second later with the hi-res texture pack switched off for that moment
 *                  (switched back on after it; the player's setting is not changed);
 *   info.txt       the build, every setting, the level (from the log), player 1's camera (position, direction,
 *                  field of view), in play or not, Xbox Live rules or not, the GPU, its driver, video memory
 *                  budget and use, the texture cache and the pack, before and after;
 *   game.log       the game's log, with the render log of those frames: every draw, and for each texture
 *                  stage whether it sampled a hi-res replacement or the game's own texture.
 * A beep when Delete is taken, two when the zip is ready (about 10-20 s later). Nothing leaves the PC: the
 * player attaches the zip to the report. No user name or folder path is written into it by this code; the
 * game log already blanks the Windows user name.
 */
#define COBJMACROS
#include <windows.h>
#include <wincodec.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bugcapture.h"
#include "h2_layout.h"
#include "settings.h"
#include "version.h"
#include "video/gpu_present.h"

extern int xbox_FramebufferKeyDown(int vk);
int texpack_enabled(void);
extern int hitz_PadPeek(DWORD port, WORD *buttons, BYTE *lt, BYTE *rt, SHORT *lx, SHORT *ly, SHORT *rx, SHORT *ry);
extern int halo2_in_play(void);           /* h2_mouse.c */
extern int h2_mouse_live_rules(void);     /* h2_mouse.c */
extern ptrdiff_t g_xbox_mem_offset;

/* ---- the moments before Delete: frame times and input (h2cap_frame), the screen (gpu_present history) ---- */
#define HIST_FRAMES 90                    /* 6 s at 60 presents a second, every 4th */
#define HIST_EVERY 4
#define HIST_W 400u
#define TL_N 1800                         /* 30 s at 60 frames a second */
typedef struct { double ms; WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; uint16_t keys; } TlEntry;
static TlEntry s_tl[TL_N], s_tl_saved[TL_N];
static int s_tl_pos, s_tl_count, s_tl_saved_n;
static double s_press_ms;
static int s_hist_started;
/* the keys in timeline.csv's keys column, bit 0 first */
static const int TL_VK[16] = { 'W', 'A', 'S', 'D', VK_SPACE, VK_LCONTROL, VK_LSHIFT, 'E', 'R', 'Q', 'F', 'G', VK_TAB,
                               VK_LBUTTON, VK_RBUTTON, VK_MBUTTON };
static const char *const TL_KEY_NAME = "W A S D Space LCtrl LShift E R Q F G Tab Mouse1 Mouse2 Mouse3";

static double now_ms(void)
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static void timeline_tick(void)
{
    TlEntry *e = &s_tl[s_tl_pos];
    int i;
    memset(e, 0, sizeof *e);
    e->ms = now_ms();
    if (!hitz_PadPeek(0, &e->buttons, &e->lt, &e->rt, &e->lx, &e->ly, &e->rx, &e->ry))
        e->buttons = 0xFFFF;              /* no controller */
    for (i = 0; i < 16; i++)
        if (xbox_FramebufferKeyDown(TL_VK[i])) e->keys |= (uint16_t)(1u << i);
    s_tl_pos = (s_tl_pos + 1) % TL_N;
    if (s_tl_count < TL_N) s_tl_count++;
}

/* at Delete: the timeline so far, oldest first, kept for the writer */
static void timeline_save(void)
{
    int i, start = (s_tl_pos - s_tl_count + TL_N) % TL_N;
    for (i = 0; i < s_tl_count; i++)
        s_tl_saved[i] = s_tl[(start + i) % TL_N];
    s_tl_saved_n = s_tl_count;
}

#define CAP_PRESENTS 150
#define CAP_PRESENT_W 480u

enum { PH_IDLE, PH_PACK_ON, PH_PACK_OFF_WAIT, PH_PACK_OFF, PH_PRESENTS, PH_WRITING };
static int s_phase = PH_IDLE, s_wait, s_del_was, s_pack_toggled;
static volatile LONG s_writing;
static char s_dir[MAX_PATH], s_captures[MAX_PATH], s_name[64];
static SYSTEMTIME s_started;

/* ---- pictures ---- */

int h2cap_write_jpg(const char *path, const uint8_t *bgra, uint32_t w, uint32_t h, uint32_t pitch, uint32_t max_w)
{
    IWICImagingFactory *factory = NULL;
    IWICStream *stream = NULL;
    IWICBitmapEncoder *encoder = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    IPropertyBag2 *props = NULL;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    wchar_t wpath[MAX_PATH];
    uint8_t *bgr;
    uint32_t f = 1, dw, dh, x, y, sx, sy;
    int ok = 0;
    HRESULT hr;

    if (!path || !bgra || !w || !h)
        return 0;
    if (max_w && w > max_w)
        f = (w + max_w - 1) / max_w;
    dw = w / f; dh = h / f;
    bgr = (uint8_t *)malloc((size_t)dw * dh * 3);
    if (!bgr)
        return 0;
    for (y = 0; y < dh; y++)
        for (x = 0; x < dw; x++) {
            uint32_t acc[3] = { 0, 0, 0 };
            for (sy = 0; sy < f; sy++) {
                const uint8_t *p = bgra + (size_t)(y * f + sy) * pitch + (size_t)x * f * 4;
                for (sx = 0; sx < f; sx++, p += 4) { acc[0] += p[0]; acc[1] += p[1]; acc[2] += p[2]; }
            }
            bgr[((size_t)y * dw + x) * 3 + 0] = (uint8_t)(acc[0] / (f * f));
            bgr[((size_t)y * dw + x) * 3 + 1] = (uint8_t)(acc[1] / (f * f));
            bgr[((size_t)y * dw + x) * 3 + 2] = (uint8_t)(acc[2] / (f * f));
        }
    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    (void)hr;                                       /* already initialised (either way) is fine */
    if (!MultiByteToWideChar(CP_ACP, 0, path, -1, wpath, MAX_PATH))
        goto done;
    if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
                                (void **)&factory)) || !factory)
        goto done;
    if (FAILED(IWICImagingFactory_CreateStream(factory, &stream)) || !stream ||
        FAILED(IWICStream_InitializeFromFilename(stream, wpath, GENERIC_WRITE)))
        goto done;
    if (FAILED(IWICImagingFactory_CreateEncoder(factory, &GUID_ContainerFormatJpeg, NULL, &encoder)) || !encoder ||
        FAILED(IWICBitmapEncoder_Initialize(encoder, (IStream *)stream, WICBitmapEncoderNoCache)))
        goto done;
    if (FAILED(IWICBitmapEncoder_CreateNewFrame(encoder, &frame, &props)) || !frame)
        goto done;
    if (props) {                                    /* quality 0.9: detail for texture comparisons */
        PROPBAG2 opt;
        VARIANT v;
        memset(&opt, 0, sizeof opt);
        opt.pstrName = L"ImageQuality";
        VariantInit(&v);
        v.vt = VT_R4;
        v.fltVal = 0.9f;
        IPropertyBag2_Write(props, 1, &opt, &v);
    }
    if (FAILED(IWICBitmapFrameEncode_Initialize(frame, props)) ||
        FAILED(IWICBitmapFrameEncode_SetSize(frame, dw, dh)) ||
        FAILED(IWICBitmapFrameEncode_SetPixelFormat(frame, &fmt)) ||
        !IsEqualGUID(&fmt, &GUID_WICPixelFormat24bppBGR) ||
        FAILED(IWICBitmapFrameEncode_WritePixels(frame, dh, dw * 3, dw * 3 * dh, bgr)) ||
        FAILED(IWICBitmapFrameEncode_Commit(frame)) || FAILED(IWICBitmapEncoder_Commit(encoder)))
        goto done;
    ok = 1;
done:
    if (props) IPropertyBag2_Release(props);
    if (frame) IWICBitmapFrameEncode_Release(frame);
    if (encoder) IWICBitmapEncoder_Release(encoder);
    if (stream) IWICStream_Release(stream);
    if (factory) IWICImagingFactory_Release(factory);
    free(bgr);
    if (!ok)
        DeleteFileA(path);
    return ok;
}

/* ---- the checkpoint nearest the press ----
 * The game writes a checkpoint to data\Cache\savegame0.bin and savegame1.bin by turns (the files hold the level's
 * name). Their write times are taken when Delete is pressed, and save\ is copied then too (on its own thread, so the
 * game does not wait). The game also rewrites both files, unchanged, when it starts: a time from the first
 * CP_START_S seconds after the game started is not a checkpoint of this session. info.txt lists each slot's level and
 * time and names the newest checkpoint of this session, the one closest before the press. */
#define CP_START_S 60.0
static FILETIME s_press_ft, s_cp_ft[2], s_proc_ft;
static int s_cp_have[2];
static HANDLE s_save_thread;

static void checkpoint_times(void)
{
    char root[MAX_PATH], p[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA a;
    FILETIME x1, x2, x3;
    int i;
    GetSystemTimeAsFileTime(&s_press_ft);
    if (!GetProcessTimes(GetCurrentProcess(), &s_proc_ft, &x1, &x2, &x3))
        memset(&s_proc_ft, 0, sizeof s_proc_ft);
    halo2_install_root(root, sizeof root);
    for (i = 0; i < 2; i++) {
        h2_data_path(root, i ? "Cache\\savegame1.bin" : "Cache\\savegame0.bin", p, sizeof p);
        s_cp_have[i] = GetFileAttributesExA(p, GetFileExInfoStandard, &a) != 0;
        if (s_cp_have[i]) s_cp_ft[i] = a.ftLastWriteTime;
    }
}

static double ft_seconds_before_press(const FILETIME *t)
{
    ULARGE_INTEGER a, b;
    a.LowPart = s_press_ft.dwLowDateTime; a.HighPart = s_press_ft.dwHighDateTime;
    b.LowPart = t->dwLowDateTime; b.HighPart = t->dwHighDateTime;
    return ((double)a.QuadPart - (double)b.QuadPart) / 1e7;
}

/* The level a copied slot holds: its first "scenarios\solo\<name>" (or multi), else "?". */
static void slot_level(int slot, char *out, size_t n)
{
    char path[MAX_PATH];
    static char buf[1 << 20];
    size_t got, i, k;
    FILE *f;
    snprintf(out, n, "?");
    snprintf(path, sizeof path, "%s\\save\\Cache\\savegame%d.bin", s_dir, slot);
    if (!(f = fopen(path, "rb")))
        return;
    while ((got = fread(buf, 1, sizeof buf - 64, f)) > 0) {
        for (i = 0; i + 16 < got; i++)
            if (buf[i] == 's' && (!strncmp(buf + i, "scenarios\\solo\\", 15) || !strncmp(buf + i, "scenarios\\multi\\", 16))) {
                const char *s = buf + i + (buf[i + 10] == 's' ? 15 : 16);
                for (k = 0; k + 1 < n && s + k < buf + got &&
                            ((s[k] >= 'a' && s[k] <= 'z') || (s[k] >= '0' && s[k] <= '9') || s[k] == '_'); k++)
                    out[k] = s[k];
                if (k) { out[k] = 0; fclose(f); return; }
            }
        if (got < sizeof buf - 64) break;
        fseek(f, -32, SEEK_CUR);                    /* a name across the read's end */
    }
    fclose(f);
}

/* Into info.txt, once save\ is copied (the writer thread). */
static void write_checkpoints(void)
{
    char path[MAX_PATH], level[2][64];
    double age[2], up = ft_seconds_before_press(&s_proc_ft);
    int i, nb = -1, fresh[2];
    FILE *f;
    snprintf(path, sizeof path, "%s\\info.txt", s_dir);
    if (!(f = fopen(path, "ab")))
        return;
    fprintf(f, "\r\n[checkpoints] (save\\Cache: both slots, copied at Delete; the game started %.0f s before Delete)\r\n", up);
    for (i = 0; i < 2; i++) {
        fresh[i] = 0;
        if (!s_cp_have[i]) {
            fprintf(f, "slot %d (savegame%d.bin): none\r\n", i, i);
            continue;
        }
        slot_level(i, level[i], sizeof level[i]);
        age[i] = ft_seconds_before_press(&s_cp_ft[i]);
        fresh[i] = s_proc_ft.dwHighDateTime && age[i] < up - CP_START_S;
        fprintf(f, "slot %d (savegame%d.bin): level %s, written %.0f s before Delete%s\r\n", i, i, level[i], age[i],
                fresh[i] ? "" : " (when the game started: a checkpoint from an earlier session)");
        if (fresh[i] && (nb < 0 || age[i] < age[nb])) nb = i;
    }
    if (nb >= 0)
        fprintf(f, "nearest checkpoint before Delete: slot %d (savegame%d.bin), level %s, %.0f s before\r\n", nb, nb,
                level[nb], age[nb]);
    else
        fprintf(f, "nearest checkpoint before Delete: none in this session (no checkpoint since the game started)\r\n");
    fclose(f);
}

/* ---- info.txt ---- */

static void write_info(const char *when)
{
    char path[MAX_PATH];
    const Halo2Settings *s = halo2_settings_get();
    FILE *f;
    DEVMODEA dm;
    snprintf(path, sizeof path, "%s\\info.txt", s_dir);
    f = fopen(path, "ab");
    if (!f)
        return;
    if (!strcmp(when, "start")) {
        fprintf(f, "Halo 2 Recomp %s bug capture build (Delete)\r\n", H2N_VERSION);
        fprintf(f, "taken %04u-%02u-%02u %02u:%02u:%02u (local time)\r\n", s_started.wYear, s_started.wMonth,
                s_started.wDay, s_started.wHour, s_started.wMinute, s_started.wSecond);
        fprintf(f, "settings: scale %d, fullscreen %d, vsync %d, frame_rate %d, smooth_motion %d, fov %d, aniso %d,"
                   " aa %d, widescreen %d, hires_textures %d, language %d\r\n",
                s->resolution_scale, s->fullscreen, s->vsync, s->frame_rate, s->smooth_motion, s->fov,
                s->anisotropy, s->aa, s->widescreen, s->hires_textures, s->language);
        fprintf(f, "          center_crosshair %d, hud_edges %d, motion_blur %d, mouse_aim %d (sens %d, invert %d),"
                   " xlinkkai %d, syslink_consoles %d\r\n", s->center_crosshair, s->hud_edges, s->motion_blur,
                s->mouse_aim, s->mouse_sens, s->mouse_invert, s->xlinkkai, s->syslink_consoles);
        fprintf(f, "state: %s, %s, hi-res pack %s\r\n", halo2_in_play() ? "in play" : "not in play (menu, cutscene, pause)",
                h2_mouse_live_rules() ? "Xbox Live rules (Live or an XLink Kai game)" : "no Xbox Live rules",
                texpack_enabled() ? "in use" : "not in use");
        {   /* player 1's camera (h2_interp.c: 0x48BA34 position, forward, up; +0x28 vertical field of view) */
            const volatile float *c = (const volatile float *)((const volatile uint8_t *)g_xbox_mem_offset + 0x48BA34u);
            __try {
                if (g_xbox_mem_offset)
                    fprintf(f, "camera (player 1): position %.3f %.3f %.3f, forward %.3f %.3f %.3f, up %.3f %.3f %.3f,"
                               " vertical fov %.4f rad\r\n", c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[10]);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                fprintf(f, "camera (player 1): unreadable\r\n");
            }
        }
        {   /* the level: the loaded map's cache header in memory ("head" ... "foot", 0x800 bytes) names its scenario */
            const volatile uint8_t *m = (const volatile uint8_t *)g_xbox_mem_offset;
            char found[8][96];
            int nf = 0, i;
            uint32_t va, k;
            for (va = 0x10000; m && va < 0x4000000u && nf < 8; va += 0x10000)
                __try {
                    for (k = 0; k < 0x10000 && nf < 8; k += 4) {
                        const volatile uint8_t *h = m + va + k;
                        if (*(const volatile uint32_t *)h != 0x68656164u || va + k + 0x800 > 0x4000000u
                            || *(const volatile uint32_t *)(h + 0x7FC) != 0x666F6F74u)
                            continue;
                        for (i = 0; i < 0x7F0; i++)
                            if (h[i] == 's' && !memcmp((const void *)(h + i), "scenarios\\", 10)) {
                                int n = 0;
                                while (n < 95 && h[i + n] >= 32 && h[i + n] < 127) { found[nf][n] = (char)h[i + n]; n++; }
                                found[nf][n] = 0;
                                {   /* each name once */
                                    int d, dup = 0;
                                    for (d = 0; d < nf; d++) dup |= !strcmp(found[d], found[nf]);
                                    if (!dup) nf++;
                                }
                                break;
                            }
                    }
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
            fprintf(f, "maps loaded (the level is the solo or multi one, first):");
            for (i = 0; i < nf; i++) fprintf(f, " %s", found[i]);
            fprintf(f, nf ? "\r\n" : " none found\r\n");
        }
        fprintf(f, "before\\: %d frames, timeline.csv: %d frames (%.1f s)\r\n", gpu_present_history_count(),
                s_tl_saved_n, (s_tl_saved_n ? s_tl_saved[s_tl_saved_n - 1].ms - s_tl_saved[0].ms : 0.0) / 1000.0);
        memset(&dm, 0, sizeof dm);
        dm.dmSize = sizeof dm;
        if (EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm))
            fprintf(f, "display: %lux%lu at %lu Hz\r\n", dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency);
        {
            MEMORYSTATUSEX ms;
            ms.dwLength = sizeof ms;
            if (GlobalMemoryStatusEx(&ms))
                fprintf(f, "system memory: %.1f GB, %.1f GB free\r\n", ms.ullTotalPhys / 1073741824.0,
                        ms.ullAvailPhys / 1073741824.0);
        }
    }
    fprintf(f, "\r\n[%s]\r\n", when);
    h2cap_gpu_info(f);
    fclose(f);
}

/* ---- the zip, on a worker thread ---- */

static void copy_shared(const char *from, const char *to)
{
    HANDLE in = CreateFileA(from, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                            OPEN_EXISTING, 0, NULL);
    FILE *out;
    char buf[65536];
    DWORD n;
    if (in == INVALID_HANDLE_VALUE)
        return;
    out = fopen(to, "wb");
    if (out) {
        while (ReadFile(in, buf, sizeof buf, &n, NULL) && n)
            fwrite(buf, 1, n, out);
        fclose(out);
    }
    CloseHandle(in);
}

/* The newest game log (data\logs\halo2-*.log), written by the frame process through a pipe. */
static void copy_game_log(void)
{
    char root[MAX_PATH], pat[MAX_PATH], best[MAX_PATH] = "", from[MAX_PATH], to[MAX_PATH];
    WIN32_FIND_DATAA fd;
    FILETIME newest = { 0, 0 };
    HANDLE h;
    fflush(stderr);
    Sleep(1500);                                    /* the pipe drains into the log */
    halo2_install_root(root, sizeof root);
    h2_data_path(root, "logs\\halo2-*.log", pat, sizeof pat);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if (CompareFileTime(&fd.ftLastWriteTime, &newest) > 0) {
            newest = fd.ftLastWriteTime;
            snprintf(best, sizeof best, "%s", fd.cFileName);
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    if (!best[0])
        return;
    h2_data_path(root, "logs", from, sizeof from);
    strncat(from, "\\", sizeof from - strlen(from) - 1);
    strncat(from, best, sizeof from - strlen(from) - 1);
    snprintf(to, sizeof to, "%s\\game.log", s_dir);
    copy_shared(from, to);
}

static void write_presents(void)
{
    char path[MAX_PATH], sub[MAX_PATH];
    FILE *csv;
    int i, n = gpu_present_capture_count();
    double t0 = 0;
    static const char *const route[] = { "new GPU frame", "repeat of the last GPU frame", "CPU copy (640x480)" };
    snprintf(sub, sizeof sub, "%s\\presented", s_dir);
    CreateDirectoryA(sub, NULL);
    snprintf(path, sizeof path, "%s\\presented.csv", sub);
    csv = fopen(path, "wb");
    if (csv)
        fprintf(csv, "index,ms,route,frame_id,source_w,source_h\r\n");
    for (i = 0; i < n; i++) {
        const uint8_t *bgra;
        uint32_t w, h, sw, sh;
        int r;
        uint64_t id;
        double ms;
        if (!gpu_present_capture_frame(i, &bgra, &w, &h, &r, &id, &ms, &sw, &sh))
            continue;
        if (!i) t0 = ms;
        snprintf(path, sizeof path, "%s\\p%03d.jpg", sub, i);
        h2cap_write_jpg(path, bgra, w, h, w * 4, 0);
        if (csv)
            fprintf(csv, "%d,%.1f,%s,%llu,%u,%u\r\n", i, ms - t0, r >= 0 && r <= 2 ? route[r] : "?",
                    (unsigned long long)id, sw, sh);
    }
    if (csv)
        fclose(csv);
    gpu_present_capture_free();
}

static void write_before(void)
{
    char path[MAX_PATH], sub[MAX_PATH];
    FILE *csv;
    int i, n = gpu_present_history_count();
    static const char *const route[] = { "new GPU frame", "repeat of the last GPU frame", "CPU copy (640x480)" };
    snprintf(sub, sizeof sub, "%s\\before", s_dir);
    CreateDirectoryA(sub, NULL);
    snprintf(path, sizeof path, "%s\\before.csv", sub);
    csv = fopen(path, "wb");
    if (csv)
        fprintf(csv, "index,ms_before_delete,route,frame_id\r\n");
    for (i = 0; i < n; i++) {
        const uint8_t *bgra;
        uint32_t w, h;
        int r;
        uint64_t id;
        double ms;
        if (!gpu_present_history_frame(i, &bgra, &w, &h, &r, &id, &ms))
            continue;
        snprintf(path, sizeof path, "%s\\b%03d.jpg", sub, i);
        h2cap_write_jpg(path, bgra, w, h, w * 4, 0);
        if (csv)
            fprintf(csv, "%d,%.1f,%s,%llu\r\n", i, ms - s_press_ms, r >= 0 && r <= 2 ? route[r] : "?",
                    (unsigned long long)id);
    }
    if (csv)
        fclose(csv);
    gpu_present_history_freeze(0);                  /* back to recording */
}

static void write_timeline(void)
{
    char path[MAX_PATH];
    FILE *f;
    int i;
    snprintf(path, sizeof path, "%s\\timeline.csv", s_dir);
    f = fopen(path, "wb");
    if (!f)
        return;
    fprintf(f, "# one line per frame, the last 1800 frames before Delete (about 30 s). buttons: XInput bits (FFFF: no controller; 1000 A, 2000 B,"
               " 4000 X, 8000 Y, 0100 black/LB, 0200 white/RB, 0010 Start, 0020 Back, 0001-0008 D-pad); keys bits: %s\r\n",
            TL_KEY_NAME);
    fprintf(f, "ms_before_delete,frame_ms,buttons,lt,rt,lx,ly,rx,ry,keys\r\n");
    for (i = 0; i < s_tl_saved_n; i++) {
        const TlEntry *e = &s_tl_saved[i];
        fprintf(f, "%.1f,%.2f,%04X,%u,%u,%d,%d,%d,%d,%04X\r\n", e->ms - s_press_ms,
                i ? e->ms - s_tl_saved[i - 1].ms : 0.0, e->buttons, e->lt, e->rt, e->lx, e->ly, e->rx, e->ry, e->keys);
    }
    fclose(f);
}

/* data\UDATA (the saves) into save\ -- never Identity or DiskConfig.bin */
static void copy_saves(void)
{
    char root[MAX_PATH], from[MAX_PATH + 2] = { 0 }, to[MAX_PATH + 2] = { 0 };
    SHFILEOPSTRUCTA op;
    halo2_install_root(root, sizeof root);
    h2_data_path(root, "UDATA", from, MAX_PATH);
    if (GetFileAttributesA(from) == INVALID_FILE_ATTRIBUTES)
        return;
    snprintf(to, MAX_PATH, "%s\\save", s_dir);
    CreateDirectoryA(to, NULL);
    memset(&op, 0, sizeof op);
    op.wFunc = FO_COPY;
    op.pFrom = from;                                /* double-NUL ended */
    op.pTo = to;
    op.fFlags = FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT | FOF_NOCONFIRMMKDIR;
    SHFileOperationA(&op);
    {   /* and the last checkpoint (the game's cache partition files), so the same spot loads, not only the profile */
        static const char *const cp[] = { "Cache\\savegame0.bin", "Cache\\savegame1.bin", "CacheHeader4.bin",
                                           "CacheHeader5.bin", "CacheDB.bin" };
        char src[MAX_PATH], dst[MAX_PATH];
        size_t i;
        snprintf(dst, sizeof dst, "%s\\save\\Cache", s_dir);
        CreateDirectoryA(dst, NULL);
        for (i = 0; i < sizeof cp / sizeof cp[0]; i++) {
            h2_data_path(root, cp[i], src, sizeof src);
            snprintf(dst, sizeof dst, "%s\\save\\%s", s_dir, cp[i]);
            copy_shared(src, dst);
        }
    }
}

static DWORD WINAPI save_thread(LPVOID unused)
{
    (void)unused;
    copy_saves();
    return 0;
}

/* The level: the last map the game opened (game.log's "[FILE] d:\maps\<name>.map" lines), into info.txt. */
static void write_level(void)
{
    char path[MAX_PATH], line[1024], level[128] = "", *p, *e;
    FILE *f;
    snprintf(path, sizeof path, "%s\\game.log", s_dir);
    f = fopen(path, "rb");
    if (!f)
        return;
    while (fgets(line, sizeof line, f))
        if ((p = strstr(line, "[FILE] d:\\maps\\")) != NULL && (e = strstr(p, ".map")) != NULL) {
            p += 15;
            if (e - p > 0 && e - p < (int)sizeof level && strncmp(p, "shared", 6) && strncmp(p, "single_player_shared", 20)
                && !strchr(p, '\\')) {
                memcpy(level, p, (size_t)(e - p));
                level[e - p] = 0;
            }
        }
    fclose(f);
    snprintf(path, sizeof path, "%s\\info.txt", s_dir);
    f = fopen(path, "ab");
    if (f) {
        fprintf(f, "\r\nfirst maps in the log (it records only the first files opened): last %s\r\n", level[0] ? level : "?");
        fclose(f);
    }
}

static DWORD WINAPI writer_thread(LPVOID unused)
{
    char sys[MAX_PATH], cmd[2048], zip[MAX_PATH], settings_from[MAX_PATH], settings_to[MAX_PATH], root[MAX_PATH];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD code = 1;
    (void)unused;
    write_before();
    write_timeline();
    write_presents();
    if (s_save_thread) {                            /* copied at the press (start_capture) */
        WaitForSingleObject(s_save_thread, 120000);
        CloseHandle(s_save_thread);
        s_save_thread = NULL;
    } else
        copy_saves();
    write_checkpoints();
    halo2_install_root(root, sizeof root);
    h2_data_path(root, "settings.ini", settings_from, sizeof settings_from);
    snprintf(settings_to, sizeof settings_to, "%s\\settings.ini", s_dir);
    copy_shared(settings_from, settings_to);
    copy_game_log();
    write_level();
    GetSystemDirectoryA(sys, sizeof sys);
    snprintf(zip, sizeof zip, "%s\\%s.zip", s_captures, s_name);
    snprintf(cmd, sizeof cmd, "\"%s\\tar.exe\" -a -c -f \"%s\" -C \"%s\" \"%s\"", sys, zip, s_captures, s_name);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, s_captures, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 180000);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    if (code == 0) {
        SHFILEOPSTRUCTA op;
        char from[MAX_PATH + 2] = { 0 };
        snprintf(from, MAX_PATH, "%s", s_dir);  /* double-NUL ended */
        memset(&op, 0, sizeof op);
        op.wFunc = FO_DELETE;
        op.pFrom = from;
        op.fFlags = FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
        SHFileOperationA(&op);
        fprintf(stderr, "[CAPTURE] saved data\\captures\\%s.zip\n", s_name);
        Beep(880, 120);
        Sleep(80);
        Beep(1175, 160);
    } else {
        fprintf(stderr, "[CAPTURE] saved the folder data\\captures\\%s (zip failed, code %lu)\n", s_name,
                (unsigned long)code);
        Beep(440, 400);
    }
    fflush(stderr);
    InterlockedExchange(&s_writing, 0);
    return 0;
}

/* ---- the steps ---- */

static void set_pack(int on)
{
    Halo2Settings t;
    halo2_settings_copy(&t);
    t.hires_textures = on;
    halo2_settings_apply(&t, 0);                    /* live, not saved: the player's setting stays */
}

static void start_capture(void)
{
    char root[MAX_PATH], sub[MAX_PATH];
    GetLocalTime(&s_started);
    snprintf(s_name, sizeof s_name, "cap-%04u%02u%02u-%02u%02u%02u", s_started.wYear, s_started.wMonth,
             s_started.wDay, s_started.wHour, s_started.wMinute, s_started.wSecond);
    halo2_install_root(root, sizeof root);
    h2_data_path(root, "captures", s_captures, sizeof s_captures);
    CreateDirectoryA(s_captures, NULL);
    snprintf(s_dir, sizeof s_dir, "%s\\%s", s_captures, s_name);
    if (!CreateDirectoryA(s_dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
        fprintf(stderr, "[CAPTURE] could not create the capture folder (%lu)\n", (unsigned long)GetLastError());
        return;
    }
    s_press_ms = now_ms();
    gpu_present_history_freeze(1);                  /* the 6 s before Delete, kept as they are */
    timeline_save();
    checkpoint_times();                             /* the checkpoint slots' times at the press, and save\ now */
    s_save_thread = CreateThread(NULL, 0, save_thread, NULL, 0, NULL);
    fprintf(stderr, "[CAPTURE] started %s\n", s_name);
    fflush(stderr);
    MessageBeep(MB_OK);
    write_info("start");
    /* What went on screen first, while the game runs as it did: the render log and the pack switch after it
     * slow a few frames down, and a glitch of one frame a second must be seen at full speed. */
    gpu_present_capture_start(CAP_PRESENTS, CAP_PRESENT_W);
    halo2_capstats(1);                              /* and each of those frames' draws and textures */
    (void)sub;
    s_pack_toggled = 0;
    s_phase = PH_PRESENTS;
    s_wait = 0;
}

void h2cap_frame(void)
{
    int down = xbox_FramebufferKeyDown(VK_DELETE) != 0;
    int pressed = down && !s_del_was;
    char sub[MAX_PATH];
    s_del_was = down;
    s_wait++;
    if (!s_hist_started) {                          /* the rolling history, from the first frame on */
        s_hist_started = 1;
        gpu_present_history_start(HIST_FRAMES, HIST_EVERY, HIST_W);
        fprintf(stderr, "[CAPTURE] ready: Delete saves a capture (with the 6 s before it) in data\\captures\n");
    }
    if (s_phase == PH_IDLE)
        timeline_tick();
    switch (s_phase) {
    case PH_IDLE:
        if (pressed && !InterlockedCompareExchange(&s_writing, 0, 0))
            start_capture();
        break;
    case PH_PRESENTS:                               /* the presents are stored (or 15 s passed): the render log */
        if (gpu_present_capture_count() < CAP_PRESENTS && s_wait < 900)
            break;
        halo2_capstats(0);
        snprintf(sub, sizeof sub, "%s\\pack_on", s_dir);
        CreateDirectoryA(sub, NULL);
        halo2_rtlog_arm(sub);
        s_phase = PH_PACK_ON;
        s_wait = 0;
        break;
    case PH_PACK_ON:                                /* the render log's two frames, then the pack off */
        if (s_wait < 8)
            break;
        if (halo2_settings_get()->hires_textures && texpack_enabled()) {
            set_pack(0);
            s_pack_toggled = 1;
            fprintf(stderr, "[CAPTURE] hi-res pack off for the comparison\n");
            s_phase = PH_PACK_OFF_WAIT;
        } else {
            fprintf(stderr, "[CAPTURE] hi-res pack not in use: no on/off comparison\n");
            s_phase = PH_WRITING;
        }
        s_wait = 0;
        break;
    case PH_PACK_OFF_WAIT:                          /* the game's own textures back in every stage */
        if (s_wait < 45)
            break;
        snprintf(sub, sizeof sub, "%s\\pack_off", s_dir);
        CreateDirectoryA(sub, NULL);
        halo2_rtlog_arm(sub);
        s_phase = PH_PACK_OFF;
        s_wait = 0;
        break;
    case PH_PACK_OFF:
        if (s_wait < 8)
            break;
        write_info("hi-res pack off");
        if (s_pack_toggled) {
            set_pack(1);
            fprintf(stderr, "[CAPTURE] hi-res pack back on\n");
        }
        s_phase = PH_WRITING;
        s_wait = 0;
        break;
    case PH_WRITING:                                /* half a second with the pack back, then the zip */
        if (s_wait < 30)
            break;
        halo2_rtlog_arm(NULL);                      /* nothing more: clears the dump folder */
        write_info("end");
        InterlockedExchange(&s_writing, 1);
        CloseHandle(CreateThread(NULL, 0, writer_thread, NULL, 0, NULL));
        s_phase = PH_IDLE;
        s_wait = 0;
        break;
    }
}
