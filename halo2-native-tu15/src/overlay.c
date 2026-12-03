#include "overlay.h"
#include "settings.h"
#include "settings_ui.h"
#include "keybinds.h"
#include "halo_ui.h"
#include "h2_lang.h"
#include "h2_mouse.h"
#include "h2_layout.h"
#include "update_check.h"
#include "version.h"
#include "texture_job.h"      /* installer/texture_job.c: the hi-res texture pack's download */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <xinput.h>

#ifndef H2_DOWNLOADER
#include "../native/config/extras.h"   /* the EXTRAS page, shared with config.exe */
#endif

/* The F1 menu: a layered window over the game, drawn like Config.exe
 * (halo_ui.c) with six tabs: DISPLAY, GRAPHICS, GAMEPLAY and NETWORK (the
 * settings, from the table both menus share: settings_ui.h), CONTROLS and
 * EXTRAS (the Map Pack's maps and bonus videos, native/config/extras.c; a video plays in this
 * window, and the downloader has no EXTRAS page). In single player the game
 * is paused while it is open; in any multiplayer game it keeps running
 * (game_may_pause). Keyboard: arrows, Enter, Page Up / Down for the tabs, Esc or
 * F1 to close. Pad: D-pad or stick, A, LB / RB for the tabs, B or Start. Mouse: the pointer is freed while a menu is open
 * (mouse aim gives it up); pointing selects, left click changes or presses,
 * right click steps a setting back or clears a key, the wheel moves the
 * selection. The overlay window lets the mouse through, so the clicks arrive
 * at the game's window (subclass_proc) in the same coordinates. */

extern HWND xbox_FramebufferWindowHandle(void);
extern int  xbox_FramebufferKeyDown(int vk);
extern void xbox_FramebufferHideCursor(int hide);
extern void xbox_time_pause_begin(void);
extern void xbox_time_pause_end(void);
extern volatile int g_audio_muted;

/* Existing helper in the 1.5 SDL3 pad override: pad 1 only, no keyboard merge. */
extern int hitz_PadPeek(DWORD port, WORD *buttons, BYTE *lt, BYTE *rt,
                        SHORT *lx, SHORT *ly, SHORT *rx, SHORT *ry);

/* xboxrecomp-toolkit nvnet_link.c: the XLink Kai client's state (0 off, 1 waiting for the engine, 2 connected). */
int nvlink_kai_status(char *arena, int n);

/* xboxrecomp-toolkit console_id.c: an EEPROM and hard-drive key verified against the console's BIOS. */
int xbox_ConsoleIdentityVerified(void);
/* System Link with Xbox consoles and xemu needs a verified console identity: only that player has the
 * console key (2026-11-26). Without one the row is greyed (settings_ui.c su_unavailable). */
static int syslink_shown(void)
{
    static int v = -1;
    if (v < 0)
        v = xbox_ConsoleIdentityVerified() ? 1 : 0;
    return v;
}
enum { MODE_NONE, MODE_QUIT, MODE_SET, MODE_BUILD };

/* gpu/d3d11_backend.c: the first-start shader build (rc_prebuild_scan). */
int halo2_shader_build_status(int *done, int *total);
void halo2_shader_build_background(void);
/* The first four pages are the table's tabs (SU_TAB_*). */
#ifndef H2_DOWNLOADER
enum { PAGE_DISPLAY, PAGE_GRAPHICS, PAGE_GAMEPLAY, PAGE_NETWORK, PAGE_CONTROLS, PAGE_EXTRAS, PAGE_COUNT };
#else
enum { PAGE_DISPLAY, PAGE_GRAPHICS, PAGE_GAMEPLAY, PAGE_NETWORK, PAGE_CONTROLS, PAGE_COUNT, PAGE_EXTRAS = -100 };
#endif
enum { M_AIM, M_SENS, M_INV };
static void extras_page_shown(void);

static const char *const TABS[6] = { "DISPLAY", "GRAPHICS", "GAMEPLAY", "NETWORK", "CONTROLS", "EXTRAS" };
static const int TAB_ICON[6] = { UI_ICON_DISPLAY, UI_ICON_GRAPHICS, UI_ICON_GAMEPLAY, UI_ICON_NETWORK,
                                 UI_ICON_CONTROLS, UI_ICON_EXTRAS };
/* The settings tabs' art panel titles, and the help box's text while no setting is selected. */
static const char *const PAGE_TITLE[4] = { "Display", "Graphics", "Gameplay", "Network" };
static const char *const PAGE_ABOUT[4] = {
    "How the game fills your screen.", "Picture quality and smoothness.",
    "The view, the HUD and the language.", "Playing with others over System Link.",
};

static HWND s_game, s_hwnd;
static WNDPROC s_oldproc;
static HANDLE s_thread;
static volatile LONG s_mode;
static volatile LONG s_running;
static int s_page;
static int s_sel;               /* -1: the tab row; else a row of the page (settings tabs: the settings,
                                 * then CLOSE MENU, QUIT GAME and UPDATE: row_close() ...) */
static int s_ids[SU_COUNT], s_nids;   /* a settings tab's rows (settings_ui.h ids) */
static int s_col;               /* controls page: key slot 0..KB_SLOTS-1 */
static volatile LONG s_listen;  /* waiting for a key for the selected slot */
static int s_set_armed;         /* "Quit game" asks once more */
static int s_quit_yes;          /* quit prompt: Yes selected (No is the default) */
static char s_status[256];
static Halo2Settings s_edit;
static KbMap s_map;
static int s_unblock;
static WORD s_pad_prev;
static DWORD s_repeat_at;
static int s_repeat_dir;
static unsigned char s_mouse_prev[16];
static RECT s_upd_r;            /* the UPDATE button, in window coordinates */

/* Where the last paint put things, for the mouse (window coordinates). */
static RECT s_tab_r[6];
static RECT s_row_r[SU_COUNT], s_prev_r[SU_COUNT], s_next_r[SU_COUNT];   /* a settings tab */
static RECT s_btn_r[2];                                                /* CLOSE MENU, QUIT GAME (every tab) */
static UiHit s_hits[160];                                              /* CONTROLS page */
static int s_nhits;
static RECT s_quit_r[2];                                               /* NO, YES */

#ifdef RECOMP_DEBUG_TOOLS
/* Debug only (RECOMP_DEBUG_TOOLS builds, RECOMP_DEBUG_FPS=1, set by the dev
 * launchers): the game's frame rate in the top-left corner of the picture,
 * updated twice a second -- green at 55+, yellow at 28+, red below. A small
 * layered window of its own, under the F1 menu, letting the mouse through. */
extern uint32_t halo2_gpu_flip_count(void);
static HWND s_fps_hwnd;

static void fps_paint(int fps)
{
    RECT cr;
    POINT o = { 0, 0 }, src = { 0, 0 }, dst;
    SIZE size;
    BITMAPINFO bi;
    BLENDFUNCTION blend;
    unsigned int *px = NULL;
    HDC sdc, mem;
    HBITMAP bm, old;
    HFONT font, oldf;
    RECT tr;
    char t[24];
    int fh, w, h, i;
    COLORREF tc = fps >= 55 ? RGB(90, 230, 110) : fps >= 28 ? RGB(250, 210, 60) : RGB(250, 80, 70);

    if (!s_game || !GetClientRect(s_game, &cr) || cr.bottom <= 0 || !ClientToScreen(s_game, &o))
        return;
    fh = cr.bottom / 36 < 14 ? 14 : cr.bottom / 36;
    w = fh * 5;
    h = fh + fh / 2;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    sdc = GetDC(NULL);
    mem = CreateCompatibleDC(sdc);
    bm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
    if (!bm || !px) {
        if (bm) DeleteObject(bm);
        DeleteDC(mem);
        ReleaseDC(NULL, sdc);
        return;
    }
    old = SelectObject(mem, bm);
    memset(px, 0, (size_t)w * h * 4);
    font = CreateFontA(-fh, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, FIXED_PITCH, "Consolas");
    oldf = SelectObject(mem, font);
    SetBkMode(mem, TRANSPARENT);
    SetTextColor(mem, RGB(255, 255, 255));
    snprintf(t, sizeof t, "%d FPS", fps);
    SetRect(&tr, 0, 0, w, h);
    DrawTextA(mem, t, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    GdiFlush();
    /* white text on black -> the text colour over a 60 % black box, premultiplied */
    for (i = 0; i < w * h; i++) {
        unsigned v = px[i] & 0xFF;                              /* text coverage */
        unsigned a = 150 + (105 * v) / 255;
        unsigned r = (GetRValue(tc) * v / 255) * a / 255;
        unsigned g = (GetGValue(tc) * v / 255) * a / 255;
        unsigned b = (GetBValue(tc) * v / 255) * a / 255;
        px[i] = (a << 24) | (r << 16) | (g << 8) | b;
    }
    size.cx = w;
    size.cy = h;
    dst.x = o.x + 8;
    dst.y = o.y + 8;
    memset(&blend, 0, sizeof blend);
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(s_fps_hwnd, sdc, &dst, &size, mem, &src, 0, &blend, ULW_ALPHA);
    if (!IsWindowVisible(s_fps_hwnd))
        ShowWindow(s_fps_hwnd, SW_SHOWNOACTIVATE);
    SelectObject(mem, oldf);
    DeleteObject(font);
    SelectObject(mem, old);
    DeleteObject(bm);
    DeleteDC(mem);
    ReleaseDC(NULL, sdc);
}

/* Called from the overlay's 16 ms timer: count frames over half a second. */
static void fps_tick(void)
{
    static DWORD t0;
    static uint32_t f0;
    DWORD now = GetTickCount();
    uint32_t f = halo2_gpu_flip_count();
    HWND top;
    if (!s_fps_hwnd)
        return;
    top = s_game ? GetAncestor(s_game, GA_ROOT) : NULL;
    if (!s_game || !IsWindowVisible(s_game) || (top && IsIconic(top))) {
        if (IsWindowVisible(s_fps_hwnd)) ShowWindow(s_fps_hwnd, SW_HIDE);
        return;
    }
    if (!t0) { t0 = now; f0 = f; return; }
    if (now - t0 < 500)
        return;
    fps_paint((int)((f - f0) * 1000u / (now - t0)));
    t0 = now;
    f0 = f;
}

static void fps_create(HINSTANCE inst)
{
    const char *e = getenv("RECOMP_DEBUG_FPS");
    WNDCLASSA wc;
    if (!(e && e[0] == '1'))
        return;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = inst;
    wc.lpszClassName = "Halo2NativeFps";
    RegisterClassA(&wc);
    s_fps_hwnd = CreateWindowExA(WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW,
                                 "Halo2NativeFps", "FPS", WS_POPUP, 0, 0, 16, 16, s_game, NULL, inst, NULL);
    fprintf(stderr, "[OVERLAY] debug FPS counter %s\n", s_fps_hwnd ? "on" : "could not be created");
}
#endif

/* A menu opened: mouse aim lets go of the pointer, which is unpinned and
 * shown at once (the pad poll that would do it may be paused with the game). */
static void pointer_to_menu(void)
{
    h2_mouse_overlay_changed();
    ClipCursor(NULL);
    xbox_FramebufferHideCursor(0);
}

static int update_available(void)
{
    UpdInfo u;
    upd_get(&u);
    return u.state == UPD_AVAILABLE;
}

/* UPDATE: the updater waits for the game to close, installs the release and
 * starts the same launcher again (H2_LAUNCHER, set by the launchers). */
static void start_update(void)
{
    char root[MAX_PATH], self[MAX_PATH];
    const char *l = getenv("H2_LAUNCHER");
    halo2_install_root(root, sizeof root);
    GetModuleFileNameA(NULL, self, sizeof self);
    if (upd_launch(root, l && *l ? l : self)) {
        fprintf(stderr, "[OVERLAY] update started\n");
        fflush(stderr);
        TerminateProcess(GetCurrentProcess(), 0);
    }
}

#ifndef H2_DOWNLOADER
/* Whether the game may be paused under a menu: only in single player. In a
 * split-screen, co-op, System Link or Xbox Live game the clock keeps running
 * while the menu is open (player 1 gets no input meanwhile), because a
 * paused console stops answering the others and drops out of the game.
 *
 * Read from the game (TU 1.5 addresses, matched by code bytes to the 1.0
 * functions the Halo 2 decompilation documents):
 * - the game options, *(0x4F3218) (1.0 g_4e6948): +0x08 state, 1 = campaign
 *   (2 multiplayer; the menus are neither); +0x0C mode, 2 to 5 = the game runs
 *   on the network's ticks (1.0 0x138840, 1.5 0x13B320);
 * - the controllers, 0x55D770 + 0xC74 * n (1.0 0x54E8E0 + 0xC70 * n), bit 4
 *   set when a profile is signed in there (1.0 0x190565, 1.5 0x19337D).
 * So only a campaign with one local player and no network pauses. Menus
 * (including a System Link or Xbox Live lobby) never do. */
extern ptrdiff_t g_xbox_mem_offset;

static int game_may_pause(void)
{
    const volatile uint8_t *m = (const volatile uint8_t *)g_xbox_mem_offset;
    int may = 0;
    if (!m)
        return 0;
    __try {
        uint32_t opt = *(const volatile uint32_t *)(m + 0x4F3218u);
        int i, local = 0;
        for (i = 0; i < 4; i++)
            local += (*(const volatile uint32_t *)(m + 0x55D770u + 0xC74u * i) >> 4) & 1;
        if (opt && local <= 1) {
            int32_t state = *(const volatile int32_t *)(m + opt + 0x08);
            int8_t mode = *(const volatile int8_t *)(m + opt + 0x0C);
            may = state == 1 && !(mode >= 2 && mode <= 5);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        may = 0;
    }
    return may;
}
#else
static int game_may_pause(void) { return 0; }
#endif

static int s_paused;        /* this menu paused the game (pause_on) */

/* force: the first-start shader build, which pauses wherever it happens. */
static void pause_on_if(int force)
{
    if (!force && !game_may_pause()) {
        fprintf(stderr, "[OVERLAY] not single player: the game keeps running under the menu\n");
        return;
    }
    s_paused = 1;
    xbox_time_pause_begin();
    g_audio_muted = 1;
}

static void pause_on(void)
{
    pause_on_if(0);
}

static void pause_off(void)
{
    if (!s_paused)
        return;
    s_paused = 0;
    g_audio_muted = 0;
    xbox_time_pause_end();
}

int halo2_overlay_active(void)
{
    return InterlockedCompareExchange(&s_mode, 0, 0) != MODE_NONE;
}

static void layout_overlay(HWND owner)
{
    RECT r;
    if (!s_hwnd || !owner || !GetClientRect(owner, &r))
        return;
    MapWindowPoints(owner, NULL, (POINT *)&r, 2);
    SetWindowPos(s_hwnd, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

static void close_overlay(void)
{
    if (s_mode == MODE_NONE)
        return;
#ifndef H2_DOWNLOADER
    extras_stop();                       /* a video playing stops with the menu */
#endif
    InterlockedExchange(&s_listen, 0);
    InterlockedExchange(&s_mode, MODE_NONE);
    s_set_armed = 0;
    s_unblock = 1;
    if (s_hwnd)
        ShowWindow(s_hwnd, SW_HIDE);
    pause_off();
    h2_mouse_overlay_changed();         /* mouse aim takes the pointer back */
    fprintf(stderr, "[OVERLAY] close\n");
}

static int s_build_seen, s_build_last = -1;
static DWORD s_build_painted;

static void open_build(void)
{
    pause_on_if(1);
    InterlockedExchange(&s_listen, 0);
    InterlockedExchange(&s_mode, MODE_BUILD);
    pointer_to_menu();
    layout_overlay(s_game);
    fprintf(stderr, "[OVERLAY] preparing shaders\n");
}

static void skip_build(void)
{
    halo2_shader_build_background();
    fprintf(stderr, "[OVERLAY] shaders: the player went on, the rest builds in the background\n");
    close_overlay();
}

static void paint(void);

/* The overlay timer: show the panel while the first-start build runs, repaint
 * it when the count moves (at most 5 times a second: the build wants the
 * CPU), and close it when the build is done. */
static void build_tick(void)
{
    int done = 0, total = 0;
    int running = halo2_shader_build_status(&done, &total);
    if (s_mode == MODE_NONE && running && !s_build_seen && s_game) {
        s_build_seen = 1;
        open_build();
    }
    if (s_mode != MODE_BUILD)
        return;
    if (!running) {
        close_overlay();
        return;
    }
    if (done != s_build_last && GetTickCount() - s_build_painted >= 200) {
        s_build_last = done;
        s_build_painted = GetTickCount();
        paint();
    }
}

/* Issue #19: quitting from this menu in the middle of a campaign lost the progress since the level began, because
 * only the pause menu's Save & Quit writes the saved game. Quitting here now does what Save & Quit does first: it
 * raises the main loop's quit request (1.0 main_globals.quit_game, 0x547F71; 1.5 0x556E01, read before the call to
 * sub_0012E6E0 = 1.0 0x12BBD0). With a campaign running (game options state 1, not a network game, +0x134 clear,
 * the same test that function makes) that writes the saved game and heads for the main menu. The process ends
 * once the save has landed in <save dir>\UDATA (a write, then a quiet second), 6 s pass with no write and the
 * campaign over, or 15 s pass. */
#ifndef H2_DOWNLOADER
static int campaign_can_save(void)
{
    const volatile uint8_t *m = (const volatile uint8_t *)g_xbox_mem_offset;
    int can = 0;
    if (!m)
        return 0;
    __try {
        uint32_t opt = *(const volatile uint32_t *)(m + 0x4F3218u);
        if (opt) {
            int32_t state = *(const volatile int32_t *)(m + opt + 0x08);
            int8_t mode = *(const volatile int8_t *)(m + opt + 0x0C);
            uint8_t nosave = *(const volatile uint8_t *)(m + opt + 0x134);
            can = state == 1 && !(mode >= 2 && mode <= 5) && !nosave;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        can = 0;
    }
    return can;
}

/* the newest write time of any file under data\UDATA (the saved games) */
static ULONGLONG udata_newest(const char *dir)
{
    char pat[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE f;
    ULONGLONG newest = 0;
    snprintf(pat, sizeof pat, "%s\\*", dir);
    f = FindFirstFileA(pat, &fd);
    if (f == INVALID_HANDLE_VALUE)
        return 0;
    do {
        ULONGLONG t;
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, ".."))
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            char sub[MAX_PATH];
            snprintf(sub, sizeof sub, "%s\\%s", dir, fd.cFileName);
            t = udata_newest(sub);
        } else {
            t = ((ULONGLONG)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
        }
        if (t > newest)
            newest = t;
    } while (FindNextFileA(f, &fd));
    FindClose(f);
    return newest;
}

static char s_udata[MAX_PATH];   /* the saves the game writes: <save dir>\UDATA (the kernel's U: drive) */

static void udata_dir_set(void)
{
    const char *ov = getenv("RECOMP_SAVE_DIR");      /* set for the unlocked-levels test copy */
    snprintf(s_udata, sizeof s_udata, "%s\\UDATA", ov && *ov ? ov : h2_data_name());
}

static DWORD WINAPI save_quit_thread(LPVOID start_time)
{
    ULONGLONG before = *(ULONGLONG *)start_time, last = before;
    DWORD t0 = GetTickCount(), changed_at = 0;
    const char *why = "timed out";
    for (;;) {
        ULONGLONG now = udata_newest(s_udata);
        if (now != last) {
            last = now;
            changed_at = GetTickCount();
        }
        if (changed_at && GetTickCount() - changed_at >= 1000) { why = "saved"; break; }
        if (!changed_at && GetTickCount() - t0 >= 6000 && !campaign_can_save()) { why = "campaign ended without a write"; break; }
        if (GetTickCount() - t0 >= 15000) break;
        Sleep(100);
    }
    fprintf(stderr, "[OVERLAY] save before quit: %s after %lu ms (%s)\n", why, (unsigned long)(GetTickCount() - t0), s_udata);
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
#endif

static void close_overlay(void);

/* every QUIT confirmation of the ESC prompt and the F1 menu ends here */
static void quit_game_now(void)
{
#ifndef H2_DOWNLOADER
    static ULONGLONG start;
    static LONG once;
    if (campaign_can_save()) {
        HANDLE t;
        if (InterlockedExchange(&once, 1))
            return;                                     /* already saving */
        udata_dir_set();
        start = udata_newest(s_udata);
        close_overlay();                                /* the game's clock runs again for the save screen */
        *(volatile uint8_t *)((uint8_t *)g_xbox_mem_offset + 0x556E01u) = 1;
        fprintf(stderr, "[OVERLAY] quit: campaign running, saving first (Save & Quit)\n");
        fflush(stderr);
        t = CreateThread(NULL, 0, save_quit_thread, &start, 0, NULL);
        if (t) {
            CloseHandle(t);
            return;
        }
    }
#endif
    fprintf(stderr, "[OVERLAY] quit confirmed\n");
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 0);
}

static void open_quit(void)
{
    if (s_mode == MODE_NONE)
        pause_on();
    s_quit_yes = 0;
    InterlockedExchange(&s_listen, 0);
    InterlockedExchange(&s_mode, MODE_QUIT);
    pointer_to_menu();
    layout_overlay(s_game);
    fprintf(stderr, "[OVERLAY] quit prompt\n");
}

static int opt_page(void) { return s_page >= 0 && s_page < PAGE_CONTROLS; }
static void page_ids(void) { s_nids = opt_page() ? su_tab_rows(s_page, s_ids, SU_COUNT) : 0; }
static int row_close(void) { return s_nids; }
static int row_quit(void) { return s_nids + 1; }
static int row_update(void) { return s_nids + 2; }

static void open_settings(void)
{
    char root[MAX_PATH];
    if (s_mode == MODE_NONE)
        pause_on();
    halo2_settings_copy(&s_edit);
    halo2_install_root(root, sizeof root);
    kb_load(root, &s_map);
    s_sel = 0;
    s_col = 0;
    s_set_armed = 0;
    s_status[0] = 0;
    page_ids();
    if (s_page == PAGE_EXTRAS)
        extras_page_shown();
    InterlockedExchange(&s_listen, 0);
    InterlockedExchange(&s_mode, MODE_SET);
    pointer_to_menu();
    layout_overlay(s_game);
    fprintf(stderr, "[OVERLAY] settings\n");
}

static int clamp_to(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static int page_rows(void)
{
    if (s_page == PAGE_EXTRAS) return 5;          /* the videos (extras.c); only installed ones are selected */
    if (s_page == PAGE_CONTROLS) return ui_controls_rows();
    return s_nids + 2 + update_available();      /* the settings, CLOSE MENU, QUIT GAME, UPDATE */
}

#ifndef H2_DOWNLOADER
/* The EXTRAS page: read what is installed when it is shown; the selection is a video's index. */
static void extras_page_shown(void)
{
    static int inited;
    char root[MAX_PATH];
    halo2_install_root(root, sizeof root);
    if (!inited) { extras_init_game(s_game, root); inited = 1; }
    else extras_refresh();
    if (s_sel >= 0) s_sel = extras_next_video(-1, 1);
}

/* While a video plays the game's sound is off; afterwards it is as the menu left it. */
static int s_video_mute;
static void video_sound_tick(void)
{
    int playing = extras_playing();
    if (playing && !s_video_mute) { s_video_mute = 1; g_audio_muted = 1; }
    else if (!playing && s_video_mute) { s_video_mute = 0; g_audio_muted = s_paused ? 1 : 0; }
}
static int video_playing(void) { return extras_playing(); }
#else
static void extras_page_shown(void) {}
static int video_playing(void) { return 0; }
#endif

static void set_page(int page)
{
    s_page = (page + PAGE_COUNT) % PAGE_COUNT;
    s_col = 0;
    s_status[0] = 0;
    s_set_armed = 0;
    page_ids();
    if (s_page == PAGE_EXTRAS) extras_page_shown();
    else if (s_sel >= page_rows()) s_sel = page_rows() - 1;
}

/* The hi-res texture pack (the texture addon) is in <game folder>\textures, where src/gpu/tex_pack.c loads it. */
static int hires_installed(void)
{
    DWORD a = GetFileAttributesA("textures");
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

/* Why a setting can't be changed now (NULL: it can). */
static const char *row_off(int id)
{
    SuState st;
    st.widescreen_ix = su_get(&s_edit, SU_WIDESCREEN);
    st.live_rules = h2_mouse_live_rules();
    st.identity = syslink_shown();
    st.hires_installed = 1;             /* no pack: the row downloads it (tex_row_pressed) instead of greying */
    return su_unavailable(id, &st);
}

static void value_text(int id, char *out, size_t n)
{
    switch (id) {
    case SU_FRAME_RATE: {
        int low = 0, now = halo2_fps_current(&low);
        if (s_edit.frame_rate == 1 || s_edit.frame_rate == 2)
            snprintf(out, n, "%s fps%s", s_edit.frame_rate == 1 ? "60" : "30",
                     s_edit.frame_rate == 1 && now == 30 ? T(" (30 in Xbox Live)") : "");
        else
            snprintf(out, n, T("Auto (%d fps)"), now);
        return;
    }
    case SU_FOV:                       /* in Xbox Live's rules: the game's own, whatever the setting */
        snprintf(out, n, "%s", su_text(id, h2_mouse_live_rules() ? su_index_of(id, 70) : su_get(&s_edit, id)));
        return;
    case SU_HIRES:
        if (!hires_installed()) {           /* the download's state, short enough for the row */
            int st = tj_state();
            if (st == TJ_RUNNING) tj_short(out, n);
            else snprintf(out, n, "%s", st == TJ_FAILED ? "Retry download" : st == TJ_STOPPED ? "Resume download"
                                                        : "Download");
            return;
        }
        break;
    case SU_XLINKKAI:
        snprintf(out, n, "%s", !s_edit.xlinkkai ? "Off"
                             : nvlink_kai_status(NULL, 0) == 2 ? "On: connected" : "On: not running");
        return;
    }
    snprintf(out, n, "%s", su_text(id, su_get(&s_edit, id)));
}

static void mouse_text(int m, char *out, size_t n)
{
    snprintf(out, n, "%s", su_text(SU_MOUSE_AIM + m, su_get(&s_edit, SU_MOUSE_AIM + m)));
}

static void save_binds(void)
{
    char root[MAX_PATH];
    halo2_install_root(root, sizeof root);
    if (kb_save(root, &s_map))
        h2_mouse_binds_changed();          /* the game reloads SaveData\keymap.ini */
    else
        snprintf(s_status, sizeof s_status, "Could not save keymap.ini.");
}

/* Step a setting: a settings tab's row, or the CONTROLS page's mouse rows. Applied and saved at once
 * (settings.c says which ones the running game takes at its next start). */
static void nudge(int item, int dir)
{
    int id;
    if (dir == 0 || item < 0)
        return;
    if (s_page == PAGE_CONTROLS) {
        if (item < kb_action_count || item >= kb_action_count + UI_MOUSE_ROWS)
            return;
        id = SU_MOUSE_AIM + (item - kb_action_count);
    } else if (opt_page() && item < s_nids) {
        id = s_ids[item];
    } else
        return;
    if (row_off(id) || (id == SU_HIRES && !hires_installed()))
        return;                                  /* greyed, or no pack yet: nothing to step (the help box says why) */
    su_set(&s_edit, id, su_step(id, su_get(&s_edit, id), dir));
    if (id == SU_LANGUAGE)
        h2_tr_set(s_edit.language);              /* this menu at once; the game's text at the next start */
    halo2_settings_apply(&s_edit, 1);
}

static void bind_key(const char *name)
{
    char show[32];
    int from;
    if (!InterlockedExchange(&s_listen, 0))
        return;
    if (!name) {
        snprintf(s_status, sizeof s_status, "That key is kept for the game (Esc, F1, F9, Delete).");
        return;
    }
    from = kb_bind(&s_map, s_sel, s_col, name);
    kb_display(name, show, sizeof show);
    if (from >= 0 && from != s_sel)
        snprintf(s_status, sizeof s_status, T("%s moved here from %s."), show, T(kb_actions[from].label));
    else
        snprintf(s_status, sizeof s_status, T("%s is now %s."), show, T(kb_actions[s_sel].label));
    save_binds();
}

/* QUIT GAME asks once more. */
static void quit_press(void)
{
    if (!s_set_armed) {
        s_set_armed = 1;
        return;
    }
    quit_game_now();
}

static void activate(int item)
{
    if (s_page == PAGE_CONTROLS) {
        if (item >= 0 && item < kb_action_count) {
            s_status[0] = 0;
            memset(s_mouse_prev, 1, sizeof s_mouse_prev);   /* only a new press counts */
            InterlockedExchange(&s_listen, 1);
        } else
            nudge(item, 1);
        return;
    }
#ifndef H2_DOWNLOADER
    if (s_page == PAGE_EXTRAS) {
        extras_play(item);
        return;
    }
#endif
    if (opt_page() && item >= 0 && item < s_nids && s_ids[item] == SU_HIRES && !hires_installed()) {
        char root[MAX_PATH];                     /* no pack: Enter, A or a click starts or stops its download */
        if (tj_state() == TJ_RUNNING) tj_stop();
        else { halo2_install_root(root, sizeof root); tj_start(root); }
        fprintf(stderr, "[TEXTURES] download %s from the F1 menu\n", tj_state() == TJ_RUNNING ? "started" : "stopping");
    } else if (item == row_update())
        start_update();
    else if (item == row_close())
        close_overlay();
    else if (item == row_quit())
        quit_press();
    else
        nudge(item, 1);
}

/* ---- drawing -------------------------------------------------------------- */

static void draw_settings(HDC hdc, int w, int h)
{
    UiFonts f;
    RECT all, band, strip, box, foot;
    float sc = (float)w / 960.0f;
    int bw, bh, x, y, i;
    const char *hint;

    if ((float)h / 868.0f < sc)
        sc = (float)h / 868.0f;
    ui_fonts_make(&f, sc);
    bw = ui_px(&f, 960);
    bh = ui_px(&f, 868);
    x = (w - bw) / 2;
    y = (h - bh) / 2;
    page_ids();
    SetRect(&all, 0, 0, w, h);
    ui_background(hdc, &all);
    SetRect(&band, x + ui_px(&f, 16), y + ui_px(&f, 16), x + bw - ui_px(&f, 16), y + ui_px(&f, 84));
    ui_header(hdc, &f, &band, "SETTINGS", NULL, 0, 0, 0, s_page == PAGE_CONTROLS, NULL);
    SetRect(&strip, x + ui_px(&f, 32), y + ui_px(&f, 96), x + bw - ui_px(&f, 32), y + ui_px(&f, 138));
    ui_tabs(hdc, &f, &strip, TABS, TAB_ICON, PAGE_COUNT, s_page, s_sel < 0, -1, s_tab_r);

#ifndef H2_DOWNLOADER
    if (s_page == PAGE_EXTRAS) {
        SetRect(&box, x + ui_px(&f, 48), y + ui_px(&f, 156), x + bw - ui_px(&f, 48), y + bh - ui_px(&f, 80));
        extras_select(s_sel);
        extras_draw(hdc, &f, &box);
        hint = extras_next_video(-1, 1) >= 0
             ? "Select a video and press Enter or A to play it here. Add a Map Pack disc in Config.exe (EXTRAS)."
             : "Your Map Pack disc's maps and bonus videos: add the disc in Config.exe (EXTRAS). F1 or Esc closes.";
    } else
#endif
    if (s_page == PAGE_CONTROLS) {
        UiControls c;
        char vals[UI_MOUSE_ROWS][24];
        memset(&c, 0, sizeof c);
        c.map = &s_map;
        c.sel_row = s_sel;
        c.sel_col = s_col;
        c.listening = s_listen;
        c.hover_row = c.hover_col = -1;
        for (i = 0; i < UI_MOUSE_ROWS; i++) {
            mouse_text(i, vals[i], sizeof vals[i]);
            c.opt_label[i] = su_rows[SU_MOUSE_AIM + i].label;
            c.opt_val[i] = vals[i];
            c.opt_flags[i] = row_off(SU_MOUSE_AIM + i) ? UI_ROW_OFF : 0;
        }
        SetRect(&box, x + ui_px(&f, 32), y + ui_px(&f, 156), x + bw - ui_px(&f, 32), y + bh - ui_px(&f, 80));
        s_nhits = ui_controls(hdc, &f, &box, &c, s_hits, (int)(sizeof s_hits / sizeof s_hits[0]));
        hint = s_listen ? "Press a key, mouse button or the wheel. Esc cancels, Delete clears."
             : s_status[0] ? s_status
             : (s_sel >= kb_action_count && row_off(SU_MOUSE_AIM)) ? row_off(SU_MOUSE_AIM)
             : "Click a key (or Enter) to change it, right-click or Delete clears it; changes apply at once. F1 or Esc closes.";
    } else {
        RECT art, help;
        int rx0 = x + ui_px(&f, 48), rx1 = x + ui_px(&f, 584), ry = y + ui_px(&f, 160), sel_id = -1;
        const char *why = NULL;
        for (i = 0; i < s_nids; i++) {
            RECT row;
            char val[64];
            int id = s_ids[i], top = ry + i * ui_px(&f, 50), flags = 0;
            const char *off = row_off(id);
            SetRect(&row, rx0, top, rx1, top + ui_px(&f, 42));
            s_row_r[i] = row;
            value_text(id, val, sizeof val);
            if (off) flags |= UI_ROW_OFF;
            if (su_rows[id].next_start) flags |= UI_ROW_NEXT_START;
            ui_setting_row(hdc, &f, &row, su_rows[id].label, val, i == s_sel, 0, flags, &s_prev_r[i], &s_next_r[i]);
            if (i == s_sel) { sel_id = id; why = off; }
        }
        SetRect(&help, rx0, y + bh - ui_px(&f, 84) - ui_px(&f, 190), rx1, y + bh - ui_px(&f, 84));
        if (s_page == PAGE_GRAPHICS && !hires_installed() && tj_state() != TJ_IDLE) {
            RECT bar;                            /* how far the texture pack's download is */
            char line[200];
            int st = tj_state();
            tj_text(line, sizeof line);
            SetRect(&bar, rx0, ry + 5 * ui_px(&f, 50) + ui_px(&f, 16), rx1, ry + 5 * ui_px(&f, 50) + ui_px(&f, 52));
            ui_progress(hdc, &f, &bar, tj_permille(), line, st == TJ_FAILED ? RGB(247, 148, 29) : 0);
        }   /* level with the art panel's foot */
        if (sel_id >= 0)
            ui_help_box(hdc, &f, &help, su_rows[sel_id].label,
                        sel_id == SU_HIRES && !hires_installed()
                        ? (tj_state() == TJ_RUNNING
                           ? "The hi-res texture pack is downloading and installing while you play. Enter, A or a click "
                             "stops it; the download so far is kept for next time."
                           : "The hi-res texture pack is not installed. Enter, A or a click downloads it (3.8 GB) and "
                             "installs it (6.8 GB) while you play; the game uses it from the next level.")
                        : su_rows[sel_id].help, why, su_rows[sel_id].next_start);
        else
            ui_help_box(hdc, &f, &help, PAGE_TITLE[s_page], PAGE_ABOUT[s_page], NULL, 0);
        SetRect(&art, x + ui_px(&f, 612), y + ui_px(&f, 156), x + bw - ui_px(&f, 48), y + bh - ui_px(&f, 84));
        ui_art_panel(hdc, &f, &art, TAB_ICON[s_page], PAGE_TITLE[s_page]);
        hint = "Arrows or a click change a setting. Page Up / Down or LB / RB: the other tabs. F1 or Esc closes.";
    }
    /* the footer: the hint (or the update banner), CLOSE MENU and QUIT GAME on every tab */
    SetRect(&s_btn_r[1], x + bw - ui_px(&f, 36) - ui_px(&f, 170), y + bh - ui_px(&f, 64),
            x + bw - ui_px(&f, 36), y + bh - ui_px(&f, 22));
    SetRect(&s_btn_r[0], s_btn_r[1].left - ui_px(&f, 10) - ui_px(&f, 170), s_btn_r[1].top,
            s_btn_r[1].left - ui_px(&f, 10), s_btn_r[1].bottom);
    ui_button(hdc, &f, &s_btn_r[0], "CLOSE MENU", opt_page() && s_sel == row_close(), 0);
    ui_button(hdc, &f, &s_btn_r[1], s_set_armed ? "PRESS AGAIN" : "QUIT GAME", opt_page() && s_sel == row_quit(), 0);
    SetRect(&foot, x + ui_px(&f, 36), s_btn_r[0].top, s_btn_r[0].left - ui_px(&f, 14), s_btn_r[0].bottom);
    SetRect(&s_upd_r, 0, 0, 0, 0);
    if (!s_listen && update_available()) {
        UpdInfo u;
        char t[320];
        upd_get(&u);
        snprintf(t, sizeof t, T("Version %s is available (you have %s)."), u.latest, H2N_VERSION);
        ui_update_banner(hdc, &f, &foot, t, opt_page() && s_sel == row_update(), 0, &s_upd_r);
    } else
        ui_text(hdc, f.fine, s_listen ? RGB(247, 148, 29) : RGB(150, 178, 210), &foot, hint,
                DT_LEFT | DT_VCENTER | DT_WORDBREAK);
    ui_fonts_free(&f);
}

/* The quit prompt: a small panel in the middle; the rest of the window is
 * left to dim the game (paint()). */
static void draw_quit(HDC hdc, int w, int h, RECT *box)
{
    UiFonts f;
    RECT band, msg, b;
    float sc = (float)w / 960.0f;
    int bw, bh, i;
    static const char *const BTN[2] = { "NO", "YES" };

    if ((float)h / 640.0f < sc) sc = (float)h / 640.0f;
    ui_fonts_make(&f, sc);
    bw = ui_px(&f, 440);
    bh = ui_px(&f, 210);
    SetRect(box, (w - bw) / 2, (h - bh) / 2, (w - bw) / 2 + bw, (h - bh) / 2 + bh);
    ui_chamfer(hdc, box, ui_px(&f, 22), RGB(6, 24, 54), RGB(70, 140, 214));
    SetRect(&band, box->left + ui_px(&f, 10), box->top + ui_px(&f, 10),
            box->right - ui_px(&f, 10), box->top + ui_px(&f, 62));
    ui_header(hdc, &f, &band, "QUIT GAME", NULL, 0, 0, 0, 0, NULL);
    SetRect(&msg, box->left, band.bottom + ui_px(&f, 10), box->right, band.bottom + ui_px(&f, 54));
    ui_text(hdc, f.body, RGB(242, 246, 251), &msg, "Do you want to quit Halo 2?",
            DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    for (i = 0; i < 2; i++) {
        int cx = (box->left + box->right) / 2 + (i ? ui_px(&f, 12) : -ui_px(&f, 12) - ui_px(&f, 130));
        SetRect(&b, cx, box->bottom - ui_px(&f, 66), cx + ui_px(&f, 130), box->bottom - ui_px(&f, 26));
        s_quit_r[i] = b;
        ui_button(hdc, &f, &b, BTN[i], i == s_quit_yes, 0);
    }
    ui_fonts_free(&f);
}

/* "PREPARING SHADERS": the game waits while the shaders it will need are
 * built (a first start, or the first after a release added to the starter
 * list). It closes by itself when they are done; Esc, B, Start, Enter or a
 * click plays at once and leaves the rest to build in the background. */
static void draw_build(HDC hdc, int w, int h, RECT *box)
{
    UiFonts f;
    RECT band, msg, bar, fill;
    float sc = (float)w / 960.0f;
    int bw, bh, done = 0, total = 0;
    char line[96];
    HBRUSH b;

    if ((float)h / 640.0f < sc) sc = (float)h / 640.0f;
    halo2_shader_build_status(&done, &total);
    ui_fonts_make(&f, sc);
    bw = ui_px(&f, 560);
    bh = ui_px(&f, 250);
    SetRect(box, (w - bw) / 2, (h - bh) / 2, (w - bw) / 2 + bw, (h - bh) / 2 + bh);
    ui_chamfer(hdc, box, ui_px(&f, 22), RGB(6, 24, 54), RGB(70, 140, 214));
    SetRect(&band, box->left + ui_px(&f, 10), box->top + ui_px(&f, 10),
            box->right - ui_px(&f, 10), box->top + ui_px(&f, 62));
    ui_header(hdc, &f, &band, "PREPARING SHADERS", NULL, 0, 0, 0, 0, NULL);
    SetRect(&msg, box->left + ui_px(&f, 24), band.bottom + ui_px(&f, 8),
            box->right - ui_px(&f, 24), band.bottom + ui_px(&f, 44));
    ui_text(hdc, f.body, RGB(242, 246, 251), &msg, "Building shaders so the game plays smoothly.",
            DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SetRect(&bar, box->left + ui_px(&f, 40), msg.bottom + ui_px(&f, 10),
            box->right - ui_px(&f, 40), msg.bottom + ui_px(&f, 34));
    b = CreateSolidBrush(RGB(16, 44, 86));
    FillRect(hdc, &bar, b);
    DeleteObject(b);
    fill = bar;
    if (total > 0)
        fill.right = bar.left + (int)((double)(bar.right - bar.left) * done / total);
    if (fill.right > fill.left) {
        b = CreateSolidBrush(RGB(130, 206, 255));
        FillRect(hdc, &fill, b);
        DeleteObject(b);
    }
    snprintf(line, sizeof line, T("%d of %d"), done, total);
    SetRect(&msg, box->left, bar.bottom + ui_px(&f, 6), box->right, bar.bottom + ui_px(&f, 34));
    ui_text(hdc, f.body, RGB(242, 246, 251), &msg, line, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SetRect(&msg, box->left + ui_px(&f, 20), box->bottom - ui_px(&f, 50),
            box->right - ui_px(&f, 20), box->bottom - ui_px(&f, 16));
    ui_text(hdc, f.fine, RGB(150, 178, 210), &msg,
            "First start only. Esc, B or a click: play now and build the rest in the background.",
            DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    ui_fonts_free(&f);
}

static void paint(void)
{
    RECT cr;
    HDC hdc, mem;
    HBITMAP bm, old;
    BLENDFUNCTION blend;
    SIZE size;
    POINT src, dst;
    int w, h;

    if (!s_hwnd || s_mode == MODE_NONE)
        return;
    GetClientRect(s_hwnd, &cr);
    w = cr.right;
    h = cr.bottom;
    if (w <= 0 || h <= 0)
        return;
    hdc = GetDC(s_hwnd);
    mem = CreateCompatibleDC(hdc);
    if (s_mode == MODE_QUIT || s_mode == MODE_BUILD) {
        /* Per-pixel alpha: the panel solid, the game around it dimmed. */
        BITMAPINFO bi;
        unsigned int *px = NULL;
        RECT box;
        int x, y;
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bm = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
        if (!bm || !px) {
            if (bm) DeleteObject(bm);
            DeleteDC(mem);
            ReleaseDC(s_hwnd, hdc);
            return;
        }
        old = SelectObject(mem, bm);
        memset(px, 0, (size_t)w * h * 4);
        if (s_mode == MODE_BUILD)
            draw_build(mem, w, h, &box);
        else
            draw_quit(mem, w, h, &box);
        GdiFlush();
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                unsigned int *p = &px[(size_t)y * w + x];
                /* inside the panel (the cut corners stay untouched, 0) */
                if (*p && x >= box.left && x < box.right && y >= box.top && y < box.bottom)
                    *p |= 0xFF000000u;          /* GDI leaves alpha at 0 */
                else
                    *p = 0xA0000000u;           /* black at 63% */
            }
        size.cx = w;
        size.cy = h;
        src.x = src.y = 0;
        { RECT wr; GetWindowRect(s_hwnd, &wr); dst.x = wr.left; dst.y = wr.top; }
        memset(&blend, 0, sizeof blend);
        blend.BlendOp = AC_SRC_OVER;
        blend.SourceConstantAlpha = 255;
        blend.AlphaFormat = AC_SRC_ALPHA;
        UpdateLayeredWindow(s_hwnd, hdc, &dst, &size, mem, &src, 0, &blend, ULW_ALPHA);
        SelectObject(mem, old);
        DeleteObject(bm);
        DeleteDC(mem);
        ReleaseDC(s_hwnd, hdc);
        return;
    }
    bm = CreateCompatibleBitmap(hdc, w, h);
    old = SelectObject(mem, bm);
#ifndef H2_DOWNLOADER
    if (video_playing())
        extras_draw_player(mem, &cr);          /* a bonus video over the whole picture */
    else
#endif
    draw_settings(mem, w, h);
    size.cx = w;
    size.cy = h;
    src.x = src.y = 0;
    { RECT wr; GetWindowRect(s_hwnd, &wr); dst.x = wr.left; dst.y = wr.top; }
    memset(&blend, 0, sizeof blend);
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = video_playing() ? 255 : 242;
    UpdateLayeredWindow(s_hwnd, hdc, &dst, &size, mem, &src, 0, &blend, ULW_ALPHA);
    SelectObject(mem, old);
    DeleteObject(bm);
    DeleteDC(mem);
    ReleaseDC(s_hwnd, hdc);
}

/* ---- input ---------------------------------------------------------------- */

/* Rows of the controls page in screen order: the left column, then the right. */
static void move_row(int dir)
{
    int n = page_rows();
#ifndef H2_DOWNLOADER
    if (s_page == PAGE_EXTRAS) {               /* the installed videos; up from the first: the tabs */
        int next = extras_next_video(s_sel, dir);
        if (s_sel < 0) s_sel = dir > 0 ? next : -1;
        else if (dir < 0 && (next == s_sel || next > s_sel)) s_sel = -1;
        else s_sel = next;
        return;
    }
#endif
    if (s_sel < 0) {
        if (dir > 0) s_sel = 0;
        return;
    }
    s_sel += dir;
    if (s_sel < 0) s_sel = -1;                 /* up from the first row: the tabs */
    if (s_sel >= n) s_sel = n - 1;
}

static void on_key(WPARAM w)
{
    int mode = (int)s_mode;
#ifdef RECOMP_DEBUG_TOOLS
    if (w == VK_F8 && mode != MODE_BUILD) {
        /* Debug builds only. F8: hi-res textures off/on while playing, to compare the
         * pack against the original textures in place (not saved: the menu setting stays) */
        Halo2Settings t;
        if (!hires_installed())
            return;
        halo2_settings_copy(&t);
        t.hires_textures = !t.hires_textures;
        halo2_settings_apply(&t, 0);
        if (mode == MODE_SET)
            s_edit.hires_textures = t.hires_textures;
        fprintf(stderr, "[OVERLAY] F8: hi-res textures %s\n", t.hires_textures ? "on" : "off");
        return;
    }
#endif
    if (mode == MODE_BUILD) {
        if (w == VK_ESCAPE || w == VK_RETURN || w == VK_SPACE)
            skip_build();
        return;
    }
#ifndef H2_DOWNLOADER
    if (mode == MODE_SET && video_playing()) { /* a bonus video: Esc back to the menu, F1 closes both */
        if (w == VK_F1)
            close_overlay();
        else
            extras_key((int)w);
        return;
    }
#endif
    if (w == VK_ESCAPE) {
        if (mode == MODE_NONE)
            open_quit();
        else
            close_overlay();
        return;
    }
    if (w == VK_F1) {
        if (mode == MODE_SET)
            close_overlay();
        else
            open_settings();
        return;
    }
    if (mode == MODE_QUIT) {
        if (w == VK_LEFT || w == VK_RIGHT || w == VK_TAB)
            s_quit_yes = !s_quit_yes;
        else if (w == 'Y')
            quit_game_now();
        else if (w == 'N')
            close_overlay();
        else if (w == VK_RETURN || w == VK_SPACE) {
            if (s_quit_yes) {
                quit_game_now();
                return;
            }
            close_overlay();
        }
        return;
    }
    if (mode != MODE_SET)
        return;
    if (w == VK_UP) move_row(-1);
    else if (w == VK_DOWN) move_row(1);
    else if (w == VK_PRIOR || w == VK_NEXT || ((w == VK_LEFT || w == VK_RIGHT) && s_sel < 0)) {
        set_page(s_page + (w == VK_NEXT || w == VK_RIGHT ? 1 : -1));
    } else if (s_page == PAGE_EXTRAS && (w == VK_LEFT || w == VK_RIGHT)) {
        /* nothing to step on the EXTRAS page */
    } else if (w == VK_LEFT || w == VK_RIGHT) {
        int dir = w == VK_RIGHT ? 1 : -1;
        if (s_page == PAGE_CONTROLS && s_sel < kb_action_count)
            s_col = clamp_to(s_col + dir, 0, KB_SLOTS - 1);
        else
            nudge(s_sel, dir);
    } else if (w == VK_RETURN || w == VK_SPACE) {
        if (s_sel < 0) s_sel = s_page == PAGE_EXTRAS ? -1 : 0;
        else activate(s_sel);
    } else if (w == 'U' && update_available()) {
        start_update();
    } else if (w == VK_DELETE || w == VK_BACK) {
        if (s_page == PAGE_CONTROLS && s_sel >= 0 && s_sel < kb_action_count) {
            kb_clear(&s_map, s_sel, s_col);
            save_binds();
        }
    }
    if (!opt_page() || s_sel != row_quit())
        s_set_armed = 0;
}

static int side_vk(WPARAM vk, LPARAM l)
{
    int ext = (int)((l >> 24) & 1);
    if (vk == VK_SHIFT)
        return MapVirtualKeyA((UINT)((l >> 16) & 0xFF), MAPVK_VSC_TO_VK_EX) == VK_RSHIFT ? VK_RSHIFT : VK_LSHIFT;
    if (vk == VK_CONTROL) return ext ? VK_RCONTROL : VK_LCONTROL;
    if (vk == VK_MENU) return ext ? VK_RMENU : VK_LMENU;
    return (int)vk;
}

/* While a slot waits for a key, a mouse button or a wheel notch counts too:
 * read from the game's key table, which has them with or without mouse aim. */
static void poll_listen_mouse(void)
{
    static const int vks[7] = { 0x01, 0x02, 0x04, 0x05, 0x06, 0x0E, 0x0F };
    int i;
    for (i = 0; i < 7; i++) {
        int down = xbox_FramebufferKeyDown(vks[i]) != 0;
        if (down && !s_mouse_prev[i] && s_listen) {
            bind_key(kb_name_from_vk(vks[i]));
            memset(s_mouse_prev, 1, sizeof s_mouse_prev);
            return;
        }
        s_mouse_prev[i] = (unsigned char)down;
    }
}

static void poll_pad(void)
{
    WORD b = 0;
    BYTE lt, rt;
    SHORT lx, ly, rx, ry;
    WORD press;
    DWORD now = GetTickCount();
    int mode = (int)s_mode;

    if (!hitz_PadPeek(0, &b, &lt, &rt, &lx, &ly, &rx, &ry))
        b = 0;
    if (ly > 20000) b |= 0x0001;
    if (ly < -20000) b |= 0x0002;
    if (lx < -20000) b |= 0x0004;
    if (lx > 20000) b |= 0x0008;

    if (s_unblock) {
        if (b == 0)
            s_unblock = 0;
        s_pad_prev = b;
        return;
    }
    press = (WORD)(b & ~s_pad_prev);
    s_pad_prev = b;
    /* A controller has no F1: hold BACK and press START for the settings
     * menu, and again to close it. The pad is then ignored until every
     * button is up, so the START still held does not act in the menu; the
     * game never sees that START (overrides/xinput_device.c hides START
     * while BACK is held). */
    if ((b & 0x0020) && (press & 0x0010) && !s_listen && mode != MODE_QUIT && mode != MODE_BUILD) {
        if (mode == MODE_SET)
            close_overlay();
        else
            open_settings();
        s_unblock = 1;
        s_repeat_dir = 0;
        if (s_hwnd)
            paint();
        return;
    }
    if (mode == MODE_NONE || s_listen)
        return;
    if (mode == MODE_SET && video_playing()) {   /* A or START pause, X subtitles, B or BACK back to the menu */
        if (press & (0x1000 | 0x0010)) on_key(VK_SPACE);
        if (press & 0x4000) on_key('S');
        if (press & (0x2000 | 0x0020)) {
            on_key(VK_ESCAPE);
            s_unblock = 1;                        /* the B still held does not close the menu */
        }
        s_repeat_dir = 0;
        return;
    }

    if (mode == MODE_SET && (press & 0x0100)) on_key(VK_PRIOR);   /* LB (the Xbox pad's black): the tab before */
    if (mode == MODE_SET && (press & 0x0200)) on_key(VK_NEXT);    /* RB (white): the next tab */
    if (press & 0x0001) on_key(VK_UP);
    if (press & 0x0002) on_key(VK_DOWN);
    if (press & 0x0004) on_key(VK_LEFT);
    if (press & 0x0008) on_key(VK_RIGHT);
    if (press & 0x1000) on_key(VK_RETURN);
    if (press & (0x2000 | 0x0010)) on_key(VK_ESCAPE);

    /* Repeat left/right while held, after a short delay (settings only). */
    if (mode == MODE_SET && (b & 0x000C) && s_page != PAGE_EXTRAS && !(s_page == PAGE_CONTROLS && s_sel < kb_action_count)) {
        int dir = (b & 0x0008) ? 1 : -1;
        if (s_repeat_dir != dir) {
            s_repeat_dir = dir;
            s_repeat_at = now + 350;
        } else if (now >= s_repeat_at) {
            nudge(s_sel, dir);
            s_repeat_at = now + 120;
        }
    } else
        s_repeat_dir = 0;
}

/* The CONTROLS page's hit under p: a key slot (col 0..), or a setting's
 * "<" / ">" (UI_HIT_PREV / UI_HIT_NEXT). */
static int controls_hit(POINT p, int *row, int *col)
{
    int i;
    for (i = 0; i < s_nhits; i++)
        if (PtInRect(&s_hits[i].r, p)) { *row = s_hits[i].row; *col = s_hits[i].col; return 1; }
    return 0;
}

/* A mouse message while a menu is open (not while a key slot waits for a
 * key: then the buttons and wheel reach the game's key table, which
 * poll_listen_mouse reads). Returns 1 when the menu took it. */
static int on_mouse(UINT m, WPARAM w, LPARAM l)
{
    int mode = (int)s_mode;
    int left = m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK;
    int right = m == WM_RBUTTONDOWN || m == WM_RBUTTONDBLCLK;
    int i, row, col;
    POINT p;

    if (mode == MODE_NONE || s_listen)
        return 0;
    if (mode == MODE_BUILD) {
        if (left)
            skip_build();
        return m != WM_SETCURSOR;
    }
    if (m == WM_SETCURSOR) {
        if (LOWORD(l) != HTCLIENT)
            return 0;
        SetCursor(LoadCursorA(NULL, IDC_ARROW));
        return 1;
    }
#ifndef H2_DOWNLOADER
    if (mode == MODE_SET && video_playing() && (m == WM_MOUSEWHEEL || (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST))) {
        if (m == WM_MOUSEMOVE) extras_player_mouse(0);   /* the video has the window: a move shows its keys */
        return 1;
    }
#endif
    if (m == WM_MOUSEWHEEL) {
        if (mode == MODE_SET)
            move_row(GET_WHEEL_DELTA_WPARAM(w) > 0 ? -1 : 1);
        return 1;
    }
    if (m != WM_MOUSEMOVE && !left && !right && m != WM_MBUTTONDOWN && m != WM_XBUTTONDOWN
        && m != WM_LBUTTONUP && m != WM_RBUTTONUP && m != WM_MBUTTONUP && m != WM_XBUTTONUP)
        return 0;
    p.x = (short)LOWORD(l);
    p.y = (short)HIWORD(l);

    if (mode == MODE_QUIT) {
        for (i = 0; i < 2; i++)
            if (PtInRect(&s_quit_r[i], p)) {
                s_quit_yes = i;
                if (left) {
                    if (i) {
                        quit_game_now();
                        return 1;
                    }
                    close_overlay();
                }
            }
        return 1;
    }

    /* the settings */
    if (left && PtInRect(&s_upd_r, p)) {
        start_update();
        return 1;
    }
    if (left)
        for (i = 0; i < PAGE_COUNT; i++)
            if (PtInRect(&s_tab_r[i], p)) {
                if (s_page != i) {
                    s_sel = 0;
                    set_page(i);
                }
                s_set_armed = 0;
                return 1;
            }
    for (i = 0; i < 2; i++)                          /* CLOSE MENU, QUIT GAME */
        if (PtInRect(&s_btn_r[i], p)) {
            if (opt_page()) {
                if (s_sel != (i ? row_quit() : row_close())) s_set_armed = 0;
                s_sel = i ? row_quit() : row_close();   /* pointing selects */
            }
            if (left) {
                if (i) quit_press();
                else close_overlay();
            }
            return 1;
        }
#ifndef H2_DOWNLOADER
    if (s_page == PAGE_EXTRAS) {
        extras_hover(p.x, p.y);
        if (left) {
            extras_click(NULL, p.x, p.y);       /* PLAY: the video starts here */
            if (extras_selected() >= 0) s_sel = extras_selected();
        }
        return 1;
    }
#endif
    if (opt_page()) {
        if (update_available() && PtInRect(&s_upd_r, p))
            s_sel = row_update();                    /* pointing at UPDATE selects it */
        for (i = 0; i < s_nids; i++) {
            if (!PtInRect(&s_row_r[i], p))
                continue;
            if (s_sel != i)
                s_set_armed = 0;
            s_sel = i;
            if (left) {
                if (PtInRect(&s_prev_r[i], p)) nudge(i, -1);
                else if (PtInRect(&s_next_r[i], p)) nudge(i, 1);
                else activate(i);                    /* a click on the row steps it on */
            } else if (right)
                nudge(i, -1);
            break;
        }
    } else if (controls_hit(p, &row, &col)) {
        s_sel = row;
        if (col >= 0) {
            s_col = col;
            if (left)
                activate(row);                       /* the slot waits for a key */
            else if (right) {
                kb_clear(&s_map, row, col);
                s_status[0] = 0;
                save_binds();
            }
        } else if (left)
            nudge(row, col == UI_HIT_NEXT ? 1 : -1);
    }
    return 1;
}

static LRESULT CALLBACK subclass_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    int down = (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) && !(l & (1L << 30));
    if (s_listen && (m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_SYSCHAR)) {
        if (down) {
            if (w == VK_ESCAPE) { InterlockedExchange(&s_listen, 0); s_status[0] = 0; }
            else if (w == VK_DELETE) {
                InterlockedExchange(&s_listen, 0);
                kb_clear(&s_map, s_sel, s_col);
                save_binds();
            } else if (w != VK_LWIN && w != VK_RWIN && w != VK_APPS)
                bind_key(kb_name_from_vk(side_vk(w, l)));
            if (s_hwnd) paint();
        }
        return 0;
    }
    if (s_listen && m == WM_MOUSEWHEEL) {
        bind_key(kb_name_from_vk(GET_WHEEL_DELTA_WPARAM(w) > 0 ? 0x0E : 0x0F));
        if (s_hwnd) paint();
        return 0;
    }
#ifdef RECOMP_DEBUG_TOOLS
    if (down && w == VK_F8) {                   /* debug builds: hi-res textures off/on (on_key) */
        on_key(w);
        return 0;
    }
#endif
    if (down && (w == VK_F1 || w == VK_ESCAPE)) {
        on_key(w);
        if (s_hwnd) paint();
        return 0;
    }
    if (on_mouse(m, w, l)) {
        /* a click shows at once; pointing waits for the 60 Hz timer's paint */
        if (s_hwnd && s_mode != MODE_NONE && m != WM_SETCURSOR && m != WM_MOUSEMOVE) paint();
        return m == WM_SETCURSOR || m == WM_XBUTTONDOWN || m == WM_XBUTTONUP ? TRUE : 0;
    }
    /* With the menu open the keys are its own; Alt+F4 still closes the game. */
    if (s_mode != MODE_NONE && (m == WM_KEYDOWN || (m == WM_SYSKEYDOWN && w != VK_F4))) {
        if (down) {
            on_key(w);
            if (s_hwnd) paint();
        }
        return 0;
    }
    return CallWindowProcA(s_oldproc, h, m, w, l);
}

/* The texture pack's download: log its changes, and have the renderer read the pack once it is in. */
static void tex_job_watch(void)
{
    static int last = TJ_IDLE;
    int st = tj_state();
    if (st != last) {
        char line[220];
        extern void texpack_rescan(void);
        tj_text(line, sizeof line);
        fprintf(stderr, "[TEXTURES] %s\n", line);
        if (st == TJ_DONE) texpack_rescan();
        last = st;
    }
}

static LRESULT CALLBACK overlay_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_TIMER) {
        HWND game = xbox_FramebufferWindowHandle();
        if (game && game != s_game) {
            if (s_game && s_oldproc) {
                SetWindowLongPtrA(s_game, GWLP_WNDPROC, (LONG_PTR)s_oldproc);
                s_oldproc = NULL;
            }
            s_game = game;
            s_oldproc = (WNDPROC)SetWindowLongPtrA(s_game, GWLP_WNDPROC, (LONG_PTR)subclass_proc);
        }
        if (s_mode != MODE_NONE && s_game)
            layout_overlay(s_game);
        if (s_listen)
            poll_listen_mouse();
        build_tick();
        poll_pad();
#ifndef H2_DOWNLOADER
        video_sound_tick();
        tex_job_watch();
#endif
#ifdef RECOMP_DEBUG_TOOLS
        fps_tick();
#endif
        if (s_mode != MODE_NONE && s_mode != MODE_BUILD)
            paint();
        return 0;
    }
    if (m == WM_DESTROY)
        return 0;
    return DefWindowProcA(h, m, w, l);
}

static DWORD WINAPI overlay_thread(LPVOID unused)
{
    WNDCLASSA wc;
    HWND game;
    MSG msg;
    (void)unused;

    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = overlay_proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "Halo2NativeOverlay";
    RegisterClassA(&wc);

    while (s_running && !(game = xbox_FramebufferWindowHandle()))
        Sleep(50);
    if (!s_running)
        return 0;
    s_game = game;
    s_oldproc = (WNDPROC)SetWindowLongPtrA(s_game, GWLP_WNDPROC, (LONG_PTR)subclass_proc);

    s_hwnd = CreateWindowExA(WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_TOPMOST,
                             "Halo2NativeOverlay", "Halo 2 Settings",
                             WS_POPUP, 0, 0, 64, 64, s_game, NULL, wc.hInstance, NULL);
    if (!s_hwnd) {
        fprintf(stderr, "[OVERLAY] cannot create overlay window (%lu)\n",
                (unsigned long)GetLastError());
        return 0;
    }
    ShowWindow(s_hwnd, SW_HIDE);
#ifdef RECOMP_DEBUG_TOOLS
    fps_create(wc.hInstance);
#endif
    SetTimer(s_hwnd, 1, 16, NULL);
    {   /* the quiet update check, once at launch (at most once every 2 hours) */
        char root[MAX_PATH];
        halo2_install_root(root, sizeof root);
        upd_start(root);
    }
    fprintf(stderr, "[OVERLAY] ready (ESC quit, F1 settings)\n");
    while (s_running && GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}

void halo2_overlay_start(void)
{
    if (s_thread)
        return;
    InterlockedExchange(&s_running, 1);
    s_thread = CreateThread(NULL, 0, overlay_thread, NULL, 0, NULL);
}
