/*
 * app_linux.c - the Linux desktop game's entry (Steam Deck first): SDL3 opens the window, the Vulkan renderer
 * (src/gpu/vk, the Android port's direct renderer) presents to it, and the game runs on its own thread
 * (linux-server/server_main.c built with H2_APP: the game itself, not the server). Pads, sound and keys are SDL3
 * (overrides/xinput_device.c + sdl3_pad.inc, toolkit apu_sdl3.c and keyboard_sdl.c).
 *
 * The install folder (everything lives there: game files, saves, settings, logs; never ~/.local or ~/.config) is
 * $H2_DIR when set (the AppImage's AppRun sets it to the folder the AppImage is in), else this program's folder.
 *   <install>/game_files/   default.xbe, maps/...   (disc_setup.c imports them from a disc image)
 *   <install>/data/         saves, logs, identity
 *   <install>/settings.txt  resolution, frame rate, FOV, ... (android/app_menu.c, shared with the Android app)
 *   <install>/env.txt       test settings, one NAME=value a line
 *
 * Window: full screen by default (always under gamescope: Steam Deck game mode, or Steam Big Picture);
 * H2_WINDOWED=1 starts in a window; F11 or Alt+Enter toggles.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/mman.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

/* Hooks the generated code may call before this tree's sources define them: 0 is "as the original code". */
__attribute__((weak)) int h2_coop_fx_linger(uint32_t handle) { (void)handle; return 0; }
__attribute__((weak)) int h2_widget_guard(uint32_t object, uint32_t next, uint32_t walked)
{
    (void)object; (void)next; (void)walked;
    return 0;
}

int h2_game_main(int argc, char **argv);
void h2_disc_args(int *argc, char **argv);   /* disc_setup.c */
extern float g_h2_wide_fov;                     /* the 3D camera's widening (gen patch 7) */
void halo2_gpu_set_ui_squeeze(float squeeze);   /* the 2D layer back into the middle 4:3 */
void gpu_scale_set_widescreen(float picture_aspect);
void vkr_output_set_vzoom(float z);
void vkr_output_set_window(void *native_window);
void vkr_want_window(void);
extern int g_app_cutscene_fill;                 /* android/app_menu.c */
int h2_mouse_live_rules(void);                  /* linux_mouse.c: Xbox Live's menus or match, or an XLink Kai game */
/* Online with consoles (Xbox Live, an XLink Kai game): no more view than a widescreen Xbox (issue #48). A screen
 * wider than 16:9 shows the middle 16:9 of the picture with bars at the sides, and the field of view is the game's
 * own 70 (h2_interp.c g_h2_in_live). Checked every frame, so it switches at once either way. */
extern int g_h2_in_live;
void vkr_output_set_hcrop(float z);
static float s_aspect = 4.0f / 3.0f;
static void online_view(int live)
{
    live = live != 0;
    if (live == g_h2_in_live) return;
    g_h2_in_live = live;
    vkr_output_set_hcrop(live && s_aspect > 16.0f / 9.0f + 0.01f ? s_aspect / (16.0f / 9.0f) : 1.0f);
    fprintf(stderr, "[APP] online with consoles: %s\n", !live ? "over, the full view again" :
            s_aspect > 16.0f / 9.0f + 0.01f ? "the middle 16:9 of the picture, the game's field of view" : "the game's field of view");
}
void app_menu_frame(void);
void app_menu_boot(void);
int app_menu_saved(const char *name);
void app_menu_set_value(const char *name, int value);
#include "version.h"                            /* H2N_VERSION */
void app_menu_request(void);
void xbox_InputSdlEvent(const SDL_Event *ev);   /* toolkit input/keyboard_sdl.c */
void linux_menu_follow_files(void);             /* linux_menu.c: settings saved by the settings app */
int linux_menu_event(const SDL_Event *e);       /* linux_menu.c: 1 when the settings menu took it */
/* linux_mouse.c */
void linux_keys_boot(void);
int linux_mouse_event(const SDL_Event *e);
int linux_input_filter(const SDL_Event *e);   /* linux_mouse.c: Steam Deck desktop-layout keys */
void linux_input_flush(void);
int linux_input_wait_ms(int normal);
void linux_mouse_tick(SDL_Window *w);

static SDL_Window *s_window;
/* the game's window has the keyboard: the frame rate Auto judges only play the player is watching (app_menu.c) */
static volatile int s_in_front;
int app_linux_in_front(void) { return s_in_front; }
static float s_wide_full = 1.0f, s_squeeze_full = 1.0f, s_cut_amount;

/* ---- the Vulkan presenter's window hooks (src/gpu/vk/vk_core.c, vk_output.c) ---- */
const char *const *vkr_desktop_instance_exts(uint32_t *n)
{
    Uint32 c = 0;
    const char *const *x = SDL_Vulkan_GetInstanceExtensions(&c);
    *n = x ? (uint32_t)c : 0;
    return x;
}

int vkr_desktop_create_surface(void *instance, void *win, void *surface_out)
{
    if (!win) return 0;
    if (!SDL_Vulkan_CreateSurface((SDL_Window *)win, (VkInstance)instance, NULL, (VkSurfaceKHR *)surface_out)) {
        fprintf(stderr, "[APP] SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
        return 0;
    }
    return 1;
}

void vkr_desktop_window_size(void *win, int *w, int *h)
{
    *w = *h = 0;
    if (win) SDL_GetWindowSizeInPixels((SDL_Window *)win, w, h);
}

/* Cutscenes fill the screen (as android/app_android.c and the PC's settings.c halo2_cutscene_view). */
void halo2_cutscene_view(float amount)
{
    float g;
    app_menu_frame();                   /* every frame on the render thread: a resolution chosen in settings */
    online_view(h2_mouse_live_rules());
    if (!g_app_cutscene_fill || !(amount > 0.01f))
        amount = 0.0f;
    if (amount > 1.0f)
        amount = 1.0f;
    if (amount == s_cut_amount)
        return;
    s_cut_amount = amount;
    if (s_wide_full <= 1.0f)
        return;
    g = 1.0f + (s_wide_full - 1.0f) * (1.0f - amount);
    g_h2_wide_fov = g;
    halo2_gpu_set_ui_squeeze(amount > 0.0f ? 1.0f : s_squeeze_full);
    vkr_output_set_vzoom(s_wide_full / g);
}

/* The picture's shape: the display's (16:10 on the Steam Deck), 4:3 to 21:9. RECOMP_MAX_ASPECT caps it,
 * RECOMP_VIDEO_WIDESCREEN=0 keeps 4:3. */
static void widescreen_boot(int w, int h)
{
    float aspect = w > 0 && h > 0 ? (float)(w > h ? w : h) / (float)(w > h ? h : w) : 4.0f / 3.0f;
    if (aspect < 4.0f / 3.0f) aspect = 4.0f / 3.0f;
    {
        const char *m = getenv("RECOMP_MAX_ASPECT");
        float cap = m && atof(m) > 1.3 ? (float)atof(m) : 64.0f / 27.0f;
        if (aspect > cap) aspect = cap;
    }
    {   /* the Widescreen setting: 0 off (4:3), 1 the monitor's shape, 2 16:9, 3 16:10, 4 21:9 (settings_table.json) */
        static const float ASPECT[] = { 4.0f / 3.0f, 0, 16.0f / 9.0f, 16.0f / 10.0f, 64.0f / 27.0f };
        int wide = app_menu_saved("widescreen");
        if (wide >= 0 && wide <= 4 && ASPECT[wide] > 0) aspect = ASPECT[wide];
    }
    if (getenv("RECOMP_VIDEO_WIDESCREEN") && getenv("RECOMP_VIDEO_WIDESCREEN")[0] == '0') aspect = 4.0f / 3.0f;
    if (aspect > 1.34f) {
        g_h2_wide_fov = aspect * 0.75f;
        halo2_gpu_set_ui_squeeze(4.0f / 3.0f / aspect);
    }
    gpu_scale_set_widescreen(aspect);
    s_wide_full = g_h2_wide_fov;
    s_squeeze_full = aspect > 1.34f ? 4.0f / 3.0f / aspect : 1.0f;
    s_aspect = aspect;
    setenv("RECOMP_GPU_PHYSICAL_TEXTURE_READS", "1", 0);   /* the texture shortcuts (main.c sets it on Windows) */
    fprintf(stderr, "[APP] display %dx%d: picture %.3f, rendered at %sx\n", w, h, aspect,
            getenv("RECOMP_GPU_SCALE") ? getenv("RECOMP_GPU_SCALE") : "1");
}

void vkr_output_shot(void (*done)(uint8_t *px, uint32_t w, uint32_t h, int bgra));     /* gpu/vk/vk_output.c */
/* F12: the picture on the screen as a PNG in <install folder>/Screenshots (issue #99). vk_output.c hands the pixels
 * over on the render thread; the file is written on a thread of its own, so the game does not wait for it. */
static char s_shots[4200];
typedef struct { uint8_t *px; int w, h, bgra; } Shot;

static void *shot_thread(void *p)
{
    Shot *s = (Shot *)p;
    char path[4300];
    struct tm tm;
    time_t now = time(NULL);
    int i;
    SDL_Surface *sf = SDL_CreateSurfaceFrom(s->w, s->h, s->bgra ? SDL_PIXELFORMAT_XRGB8888 : SDL_PIXELFORMAT_XBGR8888,
                                            s->px, s->w * 4);
    localtime_r(&now, &tm);
    mkdir(s_shots, 0755);
    for (i = 0; i < 100; i++) {
        int n = snprintf(path, sizeof path, "%s/Halo2-%04d%02d%02d-%02d%02d%02d", s_shots, tm.tm_year + 1900,
                         tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
        if (i) snprintf(path + n, sizeof path - (size_t)n, "-%d.png", i + 1);
        else snprintf(path + n, sizeof path - (size_t)n, ".png");
        if (access(path, F_OK)) break;
    }
    if (sf && SDL_SavePNG(sf, path)) fprintf(stderr, "[SHOT] saved %s (%dx%d)\n", path, s->w, s->h);
    else fprintf(stderr, "[SHOT] could not save %s: %s\n", path, SDL_GetError());
    if (sf) SDL_DestroySurface(sf);
    free(s->px);
    free(s);
    return NULL;
}

static void shot_ready(uint8_t *px, uint32_t w, uint32_t h, int bgra)
{
    Shot *s = malloc(sizeof *s);
    pthread_t t;
    if (!s) { free(px); return; }
    s->px = px; s->w = (int)w; s->h = (int)h; s->bgra = bgra;
    if (pthread_create(&t, NULL, shot_thread, s)) { free(px); free(s); return; }
    pthread_detach(t);
}

static void give_window(void)
{
    vkr_output_set_window(s_window);
}

static int under_gamescope(void)
{
    const char *d = getenv("XDG_CURRENT_DESKTOP");
    return getenv("GAMESCOPE_WAYLAND_DISPLAY") != NULL || (d && strstr(d, "gamescope") != NULL) ||
           (getenv("SteamDeck") && getenv("SteamDeck")[0] == '1');
}

static void toggle_fullscreen(void)
{
    int fs = (SDL_GetWindowFlags(s_window) & SDL_WINDOW_FULLSCREEN) != 0;
    if (under_gamescope()) return;      /* gamescope owns the screen */
    SDL_SetWindowFullscreen(s_window, !fs);
    if (fs) SDL_ShowCursor(); else SDL_HideCursor();
    app_menu_set_value("fullscreen", !fs);      /* the next start opens the same way */
    fprintf(stderr, "[APP] %s\n", fs ? "windowed" : "full screen");
}

/* the settings menu's "Full screen" row (linux_menu.c): -1 asks; returns the state, -1 under gamescope (no row) */
int app_linux_fullscreen(int set)
{
    int fs;
    if (under_gamescope() || !s_window) return -1;
    fs = (SDL_GetWindowFlags(s_window) & SDL_WINDOW_FULLSCREEN) != 0;
    if (set >= 0 && set != fs) { toggle_fullscreen(); fs = set; }
    return fs;
}

/* The language restart (linux_menu.c, RESTART GAME): the game again in this process, so Steam (Game Mode) keeps
 * seeing it run. The log's pipe is undone and every other file and socket closed first, so the new start can open
 * System Link's port again. From an AppImage ($APPIMAGE) the AppImage file itself is started again: closing the
 * files also closes the runtime's keep-alive pipe, which unmounts the image this program runs from (e6440,
 * 2026-12-16: the game closed and never came back). Unpacked (RecompLauncher, --appimage-extract): this program. */
static char **s_argv;
/* The content downloader (Main menu > Content Download): the disc's Downloader.xbe is a program of its own,
 * halo2_downloader beside halo2 (H2_DOWNLOADER, linux-game/CMakeLists.txt), started in this process as the language
 * restart is; it comes back to the game the same way. From the AppImage, AppRun reads H2_PROGRAM. */
#ifdef H2_DOWNLOADER
#define H2_OTHER_XBE  "default.xbe"
#define H2_OTHER_PROG "halo2"
#else
#define H2_OTHER_XBE  "downloader.xbe"
#define H2_OTHER_PROG "halo2_downloader"
#endif
static void restart_exec(const char *prog)      /* prog: another program beside this one; NULL: this one */
{
    extern int h2_diag_orig_fd(void);
    int fd = h2_diag_orig_fd(), keep[1024], n = 0, i, argc = 0;
    const char *img = getenv("APPIMAGE");
    char self[4096], **av;
    ssize_t sl;
    DIR *d;
    struct dirent *de;
    sl = readlink("/proc/self/exe", self, sizeof self - 1);     /* before the mount can go */
    self[sl > 0 ? sl : 0] = 0;
    if (prog && strrchr(self, '/')) {
        char *b = strrchr(self, '/') + 1;
        snprintf(b, sizeof self - (size_t)(b - self), "%s", prog);
        setenv("H2_PROGRAM", prog, 1);
        /* what the downloader sets for itself (server_main.c), and the game its own way: each start chooses anew */
        unsetenv("RECOMP_USB_PLUG");
        unsetenv("RECOMP_USB_PADS");
        unsetenv("RECOMP_USB_XBLC");
        unsetenv("H2_NO_SHADER_BUILD");
    }
    while (s_argv && s_argv[argc]) argc++;
    av = calloc((size_t)argc + 2, sizeof *av);
    if (!av) return;
    for (i = 1; i < argc; i++) av[i] = s_argv[i];
    /* the console language this run was given (app_menu.c apply, set only when unset): left set, the new start
     * kept the old language (e6440, 2026-12-16). env.txt is read again at the start, so a test's own value returns. */
    unsetenv("RECOMP_XC_LANGUAGE");
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); }
    d = opendir("/proc/self/fd");
    if (d) {
        while ((de = readdir(d)) != NULL && n < 1024) {
            int f = atoi(de->d_name);
            if (f > 2 && de->d_name[0] >= '0' && de->d_name[0] <= '9') keep[n++] = f;
        }
        closedir(d);
        for (i = 0; i < n; i++) close(keep[i]);
    }
    if (img && *img && access(img, X_OK) == 0) {
        av[0] = (char *)img;
        execv(img, av);
        fprintf(stderr, "[APP] restart: %s: %s\n", img, strerror(errno));
    }
    if (self[0]) {
        av[0] = !prog && s_argv && s_argv[0] ? s_argv[0] : self;
        execv(self, av);
        fprintf(stderr, "[APP] restart: %s: %s\n", self, strerror(errno));
    }
}

static const char *volatile s_launch;           /* the program to go on as (xbox_LaunchImage), done on SDL's thread */

/* The game starts another Xbox image (toolkit kernel_bridge.c launch_handoff, the launch data already saved): 0 when
 * there is no program for it. The window's thread does it: closing the display's connection under its event loop
 * would end the process. */
int xbox_LaunchImage(const char *file)
{
    char p[4096], *b;
    ssize_t n;
#ifdef H2_DOWNLOADER
    if (!*file) {       /* the dashboard (its answer to "no Xbox Live account"): there is none, back to the game */
        const char *dir = getenv("RECOMP_LAUNCH_DIR");
        snprintf(p, sizeof p, "%s/LaunchData.bin", dir && *dir ? dir : "data");
        remove(p);
        file = H2_OTHER_XBE;
    }
#endif
    if (strcasecmp(file, H2_OTHER_XBE)) return 0;
    n = readlink("/proc/self/exe", p, sizeof p - 1);
    p[n > 0 ? n : 0] = 0;
    if ((b = strrchr(p, '/')) == NULL) return 0;
    snprintf(b + 1, sizeof p - (size_t)(b + 1 - p), "%s", H2_OTHER_PROG);
    if (access(p, X_OK) != 0) {
        fprintf(stderr, "[APP] %s is missing\n", p);
        return 0;
    }
    s_launch = H2_OTHER_PROG;
    for (;;) SDL_Delay(1000);
}

static void quit_now(void)
{
    /* _exit, not exit: exit()'s teardown ran while the game, renderer and driver threads were still going (a crash
     * at every quit on Android, 2026-12-12). What the teardown did that matters is done here. */
    extern void vkr_pcache_save_now(void);
    extern void nvlink_close(void);
    extern void xbox_PathQuitCleanup(void);
    fprintf(stderr, "[APP] quit\n");
    vkr_pcache_save_now();
    nvlink_close();
    xbox_PathQuitCleanup();
    fflush(NULL);
    if (s_launch) {
        fprintf(stderr, "[APP] going on as %s\n", s_launch);
        fflush(NULL);
        restart_exec(s_launch);
        _exit(1);
    }
    {
        extern int linux_menu_restart_wanted(void);
        if (linux_menu_restart_wanted()) {
            fprintf(stderr, "[APP] restarting (new language)\n");
            fflush(NULL);
            restart_exec(NULL);
        }
    }
    _exit(0);
}

static void *game_thread(void *arg)
{
    static char *argv[] = { "halo2", "-cli", NULL };
    int rc;
    (void)arg;
    rc = h2_game_main(2, argv);
    fprintf(stderr, "[APP] the game ended (%d)\n", rc);
    fflush(NULL);
    _exit(rc);
    return NULL;
}

/* the install folder: $H2_DIR, else this program's folder */
static int install_dir(char *out, size_t n)
{
    const char *d = getenv("H2_DIR");
    char *sl;
    ssize_t r;
    if (d && *d) {
        snprintf(out, n, "%s", d);
        return 1;
    }
    r = readlink("/proc/self/exe", out, n - 1);
    if (r <= 0) return 0;
    out[r] = 0;
    if ((sl = strrchr(out, '/')) != NULL) *sl = 0;
    setenv("H2_DIR", out, 1);       /* GetModuleFileNameA (win_shim.c) and app_menu.c follow it */
    return 1;
}

static void read_env_txt(const char *dir)
{
    char path[4200], line[512];
    FILE *f;
    snprintf(path, sizeof path, "%s/env.txt", dir);
    if ((f = fopen(path, "r")) == NULL) return;
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '='), *end = line + strcspn(line, "\r\n");
        *end = 0;
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        fprintf(stderr, "[APP] env.txt: %s=%s\n", line, eq + 1);
    }
    fclose(f);
}

/* Test only (H2_VPAD=<file>): a virtual Xbox pad driven by lines read from that file (a FIFO): a, b, x, y, start,
 * back, up, down, left, right, lb, rb, l3, r3 (a press), lu ld ll lr ru rd rl rr (a stick held up, down, left or
 * right for a second), backstart (Back held, Start pressed), backrs (Back held, right
 * stick pressed). For testing the controller
 * path where there is no pad (WSL); the game and the settings menu see it as any pad. */
/* The capture build (bugcapture_linux.c, -DH2_BUGCAPTURE=ON) takes Delete from the event, so a tap shorter than a
 * frame still starts a capture; other builds have this empty one. */
__attribute__((weak)) void h2cap_key_pressed(void) {}
static SDL_Joystick *s_vpad;

static void vpad_press(const int *buttons, int n)
{
    int i;
    for (i = 0; i < n; i++) { SDL_SetJoystickVirtualButton(s_vpad, buttons[i], true); SDL_Delay(n > 1 ? 120 : 0); }
    SDL_Delay(180);
    for (i = n - 1; i >= 0; i--) SDL_SetJoystickVirtualButton(s_vpad, buttons[i], false);
    SDL_Delay(120);
}

static void *vpad_thread(void *path)
{
    static const struct { const char *name; int b; } names[] = {
        { "a", SDL_GAMEPAD_BUTTON_SOUTH }, { "b", SDL_GAMEPAD_BUTTON_EAST }, { "x", SDL_GAMEPAD_BUTTON_WEST },
        { "y", SDL_GAMEPAD_BUTTON_NORTH }, { "start", SDL_GAMEPAD_BUTTON_START }, { "back", SDL_GAMEPAD_BUTTON_BACK },
        { "up", SDL_GAMEPAD_BUTTON_DPAD_UP }, { "down", SDL_GAMEPAD_BUTTON_DPAD_DOWN },
        { "left", SDL_GAMEPAD_BUTTON_DPAD_LEFT }, { "right", SDL_GAMEPAD_BUTTON_DPAD_RIGHT },
        { "lb", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER }, { "rb", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER },
        { "l3", SDL_GAMEPAD_BUTTON_LEFT_STICK }, { "r3", SDL_GAMEPAD_BUTTON_RIGHT_STICK },
    };
    char line[64];
    for (;;) {
        FILE *f = fopen((const char *)path, "r");
        if (!f) { SDL_Delay(500); continue; }
        while (fgets(line, sizeof line, f)) {
            size_t i, n = strcspn(line, "\r\n ");
            line[n] = 0;
            if (!strcmp(line, "backstart")) {
                int bs[2] = { SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_START };
                vpad_press(bs, 2);
            }
            if (!strcmp(line, "backrs")) {          /* the capture build's trigger (bugcapture_linux.c) */
                int br[2] = { SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_RIGHT_STICK };
                vpad_press(br, 2);
            }
            if (strlen(line) == 2 && strchr("lr", line[0]) && strchr("udlr", line[1])) {
                int ax = (line[0] == 'r' ? 2 : 0) + (line[1] == 'u' || line[1] == 'd');
                SDL_SetJoystickVirtualAxis(s_vpad, ax, line[1] == 'u' || line[1] == 'l' ? -32767 : 32767);
                SDL_Delay(1000);
                SDL_SetJoystickVirtualAxis(s_vpad, ax, 0);
            }
            for (i = 0; i < sizeof names / sizeof names[0]; i++)
                if (!strcmp(line, names[i].name)) vpad_press(&names[i].b, 1);
            fprintf(stderr, "[VPAD] %s\n", line);
        }
        fclose(f);
    }
    return NULL;
}

static void vpad_start(void)
{
    const char *path = getenv("H2_VPAD");
    SDL_VirtualJoystickDesc d;
    SDL_JoystickID id;
    pthread_t t;
    if (!path || !*path) return;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.vendor_id = 0x045E;       /* an Xbox 360 pad, as Steam Input's virtual pad */
    d.product_id = 0x028E;
    d.naxes = SDL_GAMEPAD_AXIS_COUNT;
    d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    d.name = "Halo 2 test pad";
    id = SDL_AttachVirtualJoystick(&d);
    s_vpad = id ? SDL_OpenJoystick(id) : NULL;
    if (!s_vpad) { fprintf(stderr, "[VPAD] %s\n", SDL_GetError()); return; }
    fprintf(stderr, "[VPAD] virtual pad on, commands from %s\n", path);
    pthread_create(&t, NULL, vpad_thread, (void *)path);
}

/* The program's own code, read into memory at the start, as main.c does on Windows (2026-12-29): on a hard disk the
 * game stood still for seconds while its functions came in part by part, each at its first call. */
extern char __executable_start, etext;
static void *code_read_ahead(void *arg)
{
    const size_t page = 4096;
    char *at = (char *)((uintptr_t)&__executable_start & ~(uintptr_t)(page - 1)), *end = &etext;
    struct timespec a, b;
    unsigned sum = 0;
    const volatile char *p;
    (void)arg;
    clock_gettime(CLOCK_MONOTONIC, &a);
    madvise(at, (size_t)(end - at), MADV_WILLNEED);
    for (p = at; p < end; p += page) sum += (unsigned char)*p;
    clock_gettime(CLOCK_MONOTONIC, &b);
    fprintf(stderr, "[CODE] %u MB of program code read ahead in %ld ms%s\n", (unsigned)((size_t)(end - at) >> 20),
            (long)((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000), sum ? "" : " (empty)");
    return NULL;
}
int main(int argc, char **argv)
{
    char dir[4096];
    pthread_t t;
    pthread_attr_t attr;
    SDL_Event e;
    SDL_WindowFlags flags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    int fullscreen, dw = 0, dh = 0;
    {   /* the arguments as given, for the language restart (restart_exec) */
        int i;
        s_argv = calloc((size_t)argc + 1, sizeof *s_argv);
        for (i = 0; s_argv && i < argc; i++) s_argv[i] = strdup(argv[i]);
    }
    h2_disc_args(&argc, argv);      /* --iso / --mappack-iso (disc_setup.c), before anything changes folder */

    {   /* --verbose: the log in the terminal too (h2_diag.c); kept for a restart in the environment */
        int i, o;
        for (i = o = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--verbose") || !strcmp(argv[i], "-verbose")) setenv("H2_VERBOSE", "1", 1);
            else argv[o++] = argv[i];
        }
        argc = o;
        argv[argc] = NULL;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    if (!install_dir(dir, sizeof dir)) {
        fprintf(stderr, "halo2: cannot find the install folder\n");
        return 1;
    }
    if (!isatty(2) || (getenv("H2_VERBOSE") && getenv("H2_VERBOSE")[0] == '1'))
        fprintf(stderr, "[APP] install folder %s\n", dir);
    snprintf(s_shots, sizeof s_shots, "%s/Screenshots", dir);
    /* the AppImage's helpers, no window: -dialog (tray_linux.c's GTK dialogs) and -setup (disc_setup.c: the game
     * files from the disc images, progress as [SETUP] lines), both in server_main.c */
    if (argc >= 2 && (!strcmp(argv[1], "-dialog") || !strcmp(argv[1], "-setup") || !strcmp(argv[1], "--setup")))
        return h2_game_main(argc, argv);
    if (!pthread_create(&t, NULL, code_read_ahead, NULL)) pthread_detach(t);   /* before the shaders and maps want the disk */
    read_env_txt(dir);
    {   /* this install's own System Link MAC, kept in data/net_mac.txt when there is no console EEPROM (toolkit
         * nvnet.c xbox_ConsoleMac; RECOMP_XBOX_MAC in env.txt still wins) */
        char p[4200];
        snprintf(p, sizeof p, "%s/data", dir);
        mkdir(p, 0755);
        snprintf(p, sizeof p, "%s/data/net_mac.txt", dir);
        setenv("RECOMP_MAC_FILE", p, 0);
    }
    /* Hold the whole 4 GB guest window in one reservation (toolkit xbox_memory_layout.c ext_vma_span), as the
     * Android app does: SDL's Vulkan window loads the GPU drivers before the game maps its memory, and
     * libvulkan_radeon landed on host base + 0x80000000, the contiguous window (WSL, 2026-12-14). */
    setenv("RECOMP_EXT_VMA", "1", 0);
#ifndef H2_BUGCAPTURE
    /* no high-volume debug lines in a player's log, as h2_release.c does on Windows: 6.9 of 8.3 MB were "draw #" lines
     * (GitHub issue #67). RECOMP_LOG_VERBOSE=1 in env.txt brings them back. */
    setenv("RECOMP_LOG_VERBOSE", "0", 0);
#endif
    /* the keyboard as the pad on port 0 (Enter START, Z/X/C/V A/B/X/Y, WASD + IJKL the sticks, 1/3 the triggers):
     * the keys are the PC game's (keymap.ini, linux_mouse.c: WASD, Space jump, the mouse to aim and fire).
     * A real pad on port 0 keeps working (merged on top); RECOMP_KEYBOARD=0 in env.txt turns it off. */
    setenv("RECOMP_KEYBOARD", "1", 0);
    linux_keys_boot();

    SDL_SetAppMetadata("Halo 2 Recomp", NULL, "io.github.dalves408.halo2recomp");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");      /* Ctrl+C in a terminal ends the game */
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "0");
    /* a touchscreen (the Steam Deck's) taps the settings gear (linux_menu.c), not the mouse buttons the game reads */
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_AUDIO | SDL_INIT_EVENTS)) {
        fprintf(stderr, "[APP] SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    vpad_start();
    {
        extern void linux_menu_firewall_start(void);
        linux_menu_firewall_start();    /* a firewall dropping System Link answers: asked once (linux_menu.c) */
    }
    fprintf(stderr, "[APP] SDL %d.%d.%d, video %s%s\n", SDL_VERSIONNUM_MAJOR(SDL_GetVersion()),
            SDL_VERSIONNUM_MINOR(SDL_GetVersion()), SDL_VERSIONNUM_MICRO(SDL_GetVersion()),
            SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "?",
            under_gamescope() ? " (gamescope)" : "");
    {
        const SDL_DisplayMode *dm = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
        if (dm && dm->w > 0 && dm->h > 0) { dw = dm->w; dh = dm->h; }
    }
    fullscreen = under_gamescope() || (getenv("H2_WINDOWED") ? getenv("H2_WINDOWED")[0] != '1'
                                                             : app_menu_saved("fullscreen") != 0);
    /* the Halo 2 Settings app's NETWORK switches (settings.txt); env.txt's test values win */
    setenv("RECOMP_NET_KAI", app_menu_saved("xlinkkai") ? "1" : "0", 0);
    setenv("RECOMP_NET_KAI_APP", "Halo 2 Recomp;" H2N_VERSION, 0);
    if (app_menu_saved("syslink_consoles")) setenv("H2_CONSOLES", "1", 0);
    /* voice chat: a Communicator in player 1's controller; the microphone is off until the player turns it on
     * (settings.txt mic_mode). RECOMP_USB_XBLC=0 in env.txt: none, tests. */
    setenv("RECOMP_USB_XBLC", "hub", 0);
    if (fullscreen) flags |= SDL_WINDOW_FULLSCREEN;
    s_window = SDL_CreateWindow("Halo 2", fullscreen && dw ? dw : 1280, fullscreen && dh ? dh : 800, flags);
    if (!s_window) {
        fprintf(stderr, "[APP] SDL_CreateWindow: %s\n", SDL_GetError());
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Halo 2", SDL_GetError(), NULL);
        return 1;
    }
    if (fullscreen) SDL_HideCursor();
    vkr_want_window();
    app_menu_boot();                    /* settings.txt: the resolution, before widescreen_boot */
    widescreen_boot(dw ? dw : 1280, dh ? dh : 800);
    give_window();

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 20);    /* the game's thread: as a desktop main thread, and more */
    if (pthread_create(&t, &attr, game_thread, NULL) != 0) {
        fprintf(stderr, "[APP] cannot start the game thread\n");
        return 1;
    }
    for (;;) {
        /* a timeout: the pointer follows the game in and out of play (linux_mouse_tick) without an event */
        int got;
        linux_input_flush();            /* keys held back on a Steam Deck (linux_mouse.c) */
        got = SDL_WaitEventTimeout(&e, linux_input_wait_ms(50));
        linux_mouse_tick(s_window);
        linux_menu_follow_files();
        {
            SDL_WindowFlags wf = SDL_GetWindowFlags(s_window);
            s_in_front = (wf & SDL_WINDOW_INPUT_FOCUS) && !(wf & SDL_WINDOW_MINIMIZED);
        }
        if (s_launch) quit_now();
        if (!got) continue;
        if (linux_input_filter(&e)) continue;
        if (linux_menu_event(&e)) continue;
        if (linux_mouse_event(&e)) continue;
        switch (e.type) {
        case SDL_EVENT_QUIT:
            quit_now();
            break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_RESTORED:
        case SDL_EVENT_WINDOW_SHOWN:
            give_window();      /* a new swapchain at the window's size */
            break;
        case SDL_EVENT_KEY_DOWN:
            if (e.key.key == SDLK_F12 && !e.key.repeat) vkr_output_shot(shot_ready);
            if (e.key.key == SDLK_DELETE && !e.key.repeat) h2cap_key_pressed();   /* the capture build: a tap counts */
            if (!e.key.repeat && (e.key.key == SDLK_F11 || (e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT)))) {
                toggle_fullscreen();
                break;
            }
            xbox_InputSdlEvent(&e);
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            /* the settings (the PC's F1 menu): Back and Start together (the Deck's View + Menu), either first */
            if (e.gbutton.button == SDL_GAMEPAD_BUTTON_START || e.gbutton.button == SDL_GAMEPAD_BUTTON_BACK) {
                SDL_Gamepad *gp = SDL_GetGamepadFromID(e.gbutton.which);
                if (gp && SDL_GetGamepadButton(gp, e.gbutton.button == SDL_GAMEPAD_BUTTON_START ?
                                                   SDL_GAMEPAD_BUTTON_BACK : SDL_GAMEPAD_BUTTON_START))
                    app_menu_request();
            }
            break;
        default:
            if (e.type == SDL_EVENT_KEY_UP || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP ||
                e.type == SDL_EVENT_WINDOW_FOCUS_LOST || e.type == SDL_EVENT_WINDOW_HIDDEN ||
                e.type == SDL_EVENT_WINDOW_MINIMIZED)
                xbox_InputSdlEvent(&e);
            break;
        }
    }
}
