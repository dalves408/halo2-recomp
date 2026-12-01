/*
 * bugcapture.c -- the Delete-key bug capture of a player test build (CMake -DH2_BUGCAPTURE=ON,
 * build_capture.cmd; made for GitHub issue #13, where a glitch showed only on the player's PC).
 *
 * One press of Delete in the game window saves, in data\captures\cap-<date>-<time>.zip:
 *   presented\     what went on screen for the next 150 presents (2.5 s at 60 Hz), scaled to 480 across,
 *                  with presented.csv: when, and how each was made (a new GPU frame, a repeat of the last
 *                  one, or the 640x480 CPU copy) -- for a glitch that lasts one frame;
 *   pack_on\       every render pass of the next frame (the render log's picture dump), as JPEGs;
 *   pack_off\      the same a second later with the hi-res texture pack switched off for that moment
 *                  (switched back on after it; the player's setting is not changed);
 *   info.txt       the build, the settings, the GPU, its driver, video memory budget and use, the texture
 *                  cache and the pack, before and after;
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

static DWORD WINAPI writer_thread(LPVOID unused)
{
    char sys[MAX_PATH], cmd[2048], zip[MAX_PATH], settings_from[MAX_PATH], settings_to[MAX_PATH], root[MAX_PATH];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD code = 1;
    (void)unused;
    write_presents();
    halo2_install_root(root, sizeof root);
    h2_data_path(root, "settings.ini", settings_from, sizeof settings_from);
    snprintf(settings_to, sizeof settings_to, "%s\\settings.ini", s_dir);
    copy_shared(settings_from, settings_to);
    copy_game_log();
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
