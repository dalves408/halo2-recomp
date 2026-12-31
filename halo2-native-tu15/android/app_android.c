/*
 * The Android app's entry (SDL2's SDLActivity calls SDL_main): opens the full-screen window, hands it to
 * the Vulkan presenter (gpu/vk/vk_output.c), and runs the game (linux-server/server_main.c built with
 * H2_APP: the normal game, not the server) on its own thread. This thread stays SDL's: it pumps events,
 * which also delivers controllers and audio, and follows the window when the app goes to the background
 * and comes back (Android destroys and recreates it).
 *
 * The install folder is the app's internal files folder when game_files/ is there (copied in with run-as:
 *   tar -C <dir> -cf - game_files | adb shell run-as <package> tar -C files -xf -), else its external one:
 *   /sdcard/Android/data/<package>/files/   game_files/ (default.xbe, maps/...), data/ (saves, logs)
 * or, when game_files/ is only on a removable card, the app's folder there: /storage/<card>/Android/data/<package>/files/
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <fcntl.h>
#include <unistd.h>
#include <SDL.h>
#include <SDL_syswm.h>
#include <jni.h>
#include <strings.h>
#include <stdint.h>

/* Hooks the generated code (H2_RECOMP_DIR, the main work tree's gen/) may call before this tree's sources define
 * them: 0 is "as the original code". Weak, so a real definition wins. */
__attribute__((weak)) int h2_coop_fx_linger(uint32_t handle) { (void)handle; return 0; }
__attribute__((weak)) int h2_widget_guard(uint32_t object, uint32_t next, uint32_t walked)
{
    (void)object; (void)next; (void)walked;
    return 0;
}

int h2_game_main(int argc, char **argv);
extern float g_h2_wide_fov;                     /* the 3D camera's widening (gen patch 7; settings.c on the PC) */
void halo2_gpu_set_ui_squeeze(float squeeze);   /* the 2D layer back into the middle 4:3 (the geometry shader) */
void gpu_scale_set_widescreen(float picture_aspect);

void vkr_output_set_vzoom(float z);
int nat_live_match_recent(unsigned ms);         /* toolkit kernel/nvnet_nat.c: an Xbox Live match's traffic */
int nvlink_kai_playing(unsigned ms);            /* toolkit kernel/nvnet_link.c: an XLink Kai game */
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
static float s_wide_full = 1.0f, s_squeeze_full = 1.0f, s_cut_amount;

/* Cutscenes fill the screen, as on the PC (settings.c halo2_cutscene_view, called by h2_interp.c with the letterbox
 * amount): Halo 2 letterboxes its cutscenes inside the 4:3 picture, 12.5% bars leaving 16:9. While they show, the
 * camera keeps the game's 4:3 view (widening the camera showed what the shots were never framed for), the 2D layer
 * is not squeezed, and the presenter zooms the picture vertically by the same widening, so its shape is kept and
 * the bars fall outside the screen. The view follows the bars as they slide. Off: the settings menu (app_menu.c),
 * or RECOMP_HALO2_CUTSCENE_FILL=0. */
extern int g_app_widescreen;         /* app_menu.c: the menu's "Widescreen" */
extern int g_app_cutscene_fill;      /* app_menu.c: the menu's "Full-screen cutscenes" */
/* The controller used last, for the button prompts' "Match device" (src/h2_buttons.c, issue #53; the PC's is in
 * overrides/xinput_device.c): -1 none yet, 0 Xbox, 1 PlayStation 4, 2 Switch Pro, 4 PlayStation 5, 5 Joy-Con.
 * Set from SDL2's controller type on each button press here. A handheld's built-in pad (Retroid, Odin) reports
 * as an Xbox-style pad, so its prompts are Xbox unless the setting names a style. */
volatile int32_t g_h2_input_kind = -1;
/* Retroid handhelds (USB id 2022): their Controller Style setting, Retro or Xbox, chooses which button sends A. It is
 * the system property persist.sys.gamepad.type (0 Retro, 1 Xbox), read at each press: a style changed from the quick
 * settings during play shows with the next button. */
static int32_t retroid_kind(void)
{
    char v[PROP_VALUE_MAX] = "";
    return __system_property_get("persist.sys.gamepad.type", v) > 0 && v[0] == '0' ? 6 : 0;
}
static int32_t pad_kind_of(SDL_JoystickID id)
{
    SDL_GameController *gc = SDL_GameControllerFromInstanceID(id);
    if (gc && SDL_GameControllerGetVendor(gc) == 0x2022)
        return retroid_kind();
    switch (gc ? SDL_GameControllerGetType(gc) : SDL_CONTROLLER_TYPE_UNKNOWN) {
    case SDL_CONTROLLER_TYPE_PS3:
    case SDL_CONTROLLER_TYPE_PS4: return 1;
    case SDL_CONTROLLER_TYPE_PS5: return 4;
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO: return 2;
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return 5;
    default: return 0;
    }
}
void app_menu_frame(void);
void app_menu_boot(void);
void app_menu_request(void);
void halo2_cutscene_view(float amount)
{
    float g;
    app_menu_frame();                   /* every frame on the render thread: a resolution chosen in the menu */
    online_view(nat_live_match_recent(10000) || nvlink_kai_playing(10000));
    if (!g_app_cutscene_fill || !(amount > 0.01f))
        amount = 0.0f;
    if (amount > 1.0f)
        amount = 1.0f;
    if (amount == s_cut_amount)
        return;
    if ((amount > 0.0f) != (s_cut_amount > 0.0f) && s_wide_full > 1.0f)
        fprintf(stderr, "[APP] cutscene %s\n", amount > 0.0f ? "letterbox: 4:3 view zoomed to the width" : "over: widescreen view");
    s_cut_amount = amount;
    if (s_wide_full <= 1.0f)
        return;                                 /* a 4:3 screen: nothing to change */
    g = 1.0f + (s_wide_full - 1.0f) * (1.0f - amount);
    g_h2_wide_fov = g;
    halo2_gpu_set_ui_squeeze(amount > 0.0f ? 1.0f : s_squeeze_full);
    vkr_output_set_vzoom(s_wide_full / g);
}

/* The PC's widescreen (settings.c widescreen_boot) at the screen's own shape: 4:3 up to 21:9 (a phone is about 20:9;
 * the user, 2026-12-10: "make the game display true widescreen on the motorola phone"; the PC stops at 16:9),
 * rendered at 1x (the Xbox resolution, made wider; render_scale.c). RECOMP_MAX_ASPECT=<w/h> caps it (test). */
static void widescreen_boot(int w, int h)
{
    float aspect = w > 0 && h > 0 ? (float)(w > h ? w : h) / (float)(w > h ? h : w) : 4.0f / 3.0f;
    if (aspect < 4.0f / 3.0f) aspect = 4.0f / 3.0f;
    {
        const char *m = getenv("RECOMP_MAX_ASPECT");
        float cap = m && atof(m) > 1.3 ? (float)atof(m) : 64.0f / 27.0f;
        if (aspect > cap) aspect = cap;
    }
    {   /* the Widescreen setting (issue #94): 0 off (4:3), 1 the screen's shape, 2 16:9, 3 16:10, 4 21:9, as on the PC */
        static const float ASPECT[] = { 4.0f / 3.0f, 0, 16.0f / 9.0f, 16.0f / 10.0f, 64.0f / 27.0f };
        if (g_app_widescreen >= 0 && g_app_widescreen <= 4 && ASPECT[g_app_widescreen] > 0) aspect = ASPECT[g_app_widescreen];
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
    /* The PC's texture shortcuts (main.c sets this for RECOMP_GPU=d3d11, which the app does not go through):
     * without it every texture was copied and compared in full at every use, ~40% of the render thread. */
    setenv("RECOMP_GPU_PHYSICAL_TEXTURE_READS", "1", 0);
    setenv("RECOMP_GPU_SCALE", "1", 0);           /* 1x: the Xbox resolution, widened to the shape (user, 2026-12-10) */
    fprintf(stderr, "[APP] screen %dx%d: picture %.3f, rendered at 1x\n", w, h, aspect);
}
void vkr_output_set_window(void *native_window);
void vkr_want_window(void);

static SDL_Window *s_window;

static void give_window(void)
{
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (s_window && SDL_GetWindowWMInfo(s_window, &info) && info.subsystem == SDL_SYSWM_ANDROID)
        vkr_output_set_window(info.info.android.window);
}

static void *game_thread(void *arg)
{
    static char *argv[] = { "halo2", "-cli", NULL };
    int rc;
    (void)arg;
    rc = h2_game_main(2, argv);
    fprintf(stderr, "[APP] the game ended (%d)\n", rc);
    exit(rc);
    return NULL;
}

/* a file of the APK's assets copied to ext/<to> when missing or changed */
static void asset_out(const char *from, const char *ext, const char *to)
{
    char path[1024];
    SDL_RWops *in = SDL_RWFromFile(from, "rb");
    Sint64 n;
    struct stat sb;
    if (!in) return;
    snprintf(path, sizeof path, "%s/%s", ext, to);
    n = SDL_RWsize(in);
    if (n > 0 && n < (256 << 20) && !(stat(path, &sb) == 0 && sb.st_size == n)) {
        char *buf = (char *)malloc((size_t)n);
        if (buf && SDL_RWread(in, buf, 1, (size_t)n) == (size_t)n) {
            char tmpp[1100];
            FILE *f;
            snprintf(tmpp, sizeof tmpp, "%s.tmp", path);
            if ((f = fopen(tmpp, "wb")) != NULL) {
                int ok = fwrite(buf, 1, (size_t)n, f) == (size_t)n;
                ok = !fclose(f) && ok;
                if (ok && !rename(tmpp, path))
                    fprintf(stderr, "[APP] %s: %lld bytes from the APK\n", to, (long long)n);
                else
                    remove(tmpp);
            }
        }
        free(buf);
    }
    SDL_RWclose(in);
}

static int s_have_eeprom;

/* The game starts another Xbox image (toolkit kernel_bridge.c launch_handoff, the launch data already saved): Content
 * Download, or back from it. Each is an Activity in a process of its own with its own library (DownloadActivity.java,
 * libdownloader.so); RestartActivity waits for this one to end, then opens the other. Done on SDL's thread. */
static volatile int s_launch;
#ifdef H2_DOWNLOADER
#define H2_OTHER_XBE "default.xbe"
#else
#define H2_OTHER_XBE "downloader.xbe"
#endif
int xbox_LaunchImage(const char *file)
{
#ifdef H2_DOWNLOADER
    if (!*file) {       /* the dashboard (its answer to "no Xbox Live account"): there is none, back to the game */
        remove("data/LaunchData.bin");
        file = H2_OTHER_XBE;
    }
#else
    if (access("game_files/downloader.xbe", R_OK) != 0) return 0;
#endif
    if (strcasecmp(file, H2_OTHER_XBE)) return 0;
    s_launch = 1;
    for (;;) SDL_Delay(1000);
}

static void launch_other(void)
{
    JNIEnv *env = (JNIEnv *)SDL_AndroidGetJNIEnv();
    jobject act = (jobject)SDL_AndroidGetActivity();
    jclass c = act ? (*env)->GetObjectClass(env, act) : NULL;
    jmethodID m = c ? (*env)->GetMethodID(env, c, "launchOther", "()V") : NULL;
    if (m) (*env)->CallVoidMethod(env, act, m);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    fprintf(stderr, "[APP] going on as %s\n", H2_OTHER_XBE);
}

int SDL_main(int argc, char **argv)
{
    const char *ext, *internal;
    char tmp[1024];
    pthread_t t;
    pthread_attr_t attr;
    SDL_Event e;
    (void)argc; (void)argv;

    ext = SDL_AndroidGetExternalStoragePath();
    internal = SDL_AndroidGetInternalStoragePath();
    if (internal) {     /* game files copied in with run-as (adb's files on shared storage are not the app's) */
        struct stat sb;
        snprintf(tmp, sizeof tmp, "%s/game_files/default.xbe", internal);
        if (stat(tmp, &sb) == 0) ext = internal;
    }
    if (ext && ext != internal && getenv("H2_CARD_DIR")) {
        /* game files on a removable card: the app's folder there, copied in on a PC (MainActivity finds it with
         * getExternalFilesDirs: an app may not list /storage itself). Everything goes there then, the map cache
         * too, for a device with little internal space. */
        static char card[1024];
        struct stat sb;
        snprintf(card, sizeof card, "%s", getenv("H2_CARD_DIR"));
        snprintf(tmp, sizeof tmp, "%s/game_files/default.xbe", ext);
        if (stat(tmp, &sb) != 0) {
            snprintf(tmp, sizeof tmp, "%s/game_files/default.xbe", card);
            if (stat(tmp, &sb) == 0) { ext = card; internal = NULL; }
        }
    }
    if (!ext) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Halo 2", "No storage folder for the game files.", NULL);
        return 1;
    }
    setenv("H2_DIR", ext, 1);
    setenv("RECOMP_EXT_VMA", "1", 0);           /* guest memory above the RAM mirrors (the tablet tests' setting) */                   /* GetModuleFileNameA follows it (win_shim.c) */
    snprintf(tmp, sizeof tmp, "%s/tmp", internal ? internal : ext);
    mkdir(tmp, 0700);
    setenv("TMPDIR", tmp, 1);                   /* cache maps; Android's /tmp is a small RAM disk */
    {   /* the log goes to the install's data/logs (h2_diag.c); early lines to a file beside it */
        char early[1024];
        snprintf(early, sizeof early, "%s/app_start.log", ext);
        /* dup2 swaps the file in one step. freopen closes the old one first, and a file that another thread opens just
         * then gets its number: Android then stops the app (seen on a tablet, "failed to exchange ownership of fd 2") */
        int fd = open(early, O_WRONLY | O_CREAT | O_TRUNC, 0660);
        if (fd >= 0) { dup2(fd, 2); close(fd); }
        setvbuf(stderr, NULL, _IONBF, 0);
    }
    fprintf(stderr, "[APP] install folder %s\n", ext);
    {   /* test settings: <install>/env.txt, one NAME=value a line (the app has no command line) */
        char path[1024], line[512];
        FILE *f;
        snprintf(path, sizeof path, "%s/env.txt", ext);
        if ((f = fopen(path, "r")) != NULL) {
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
    }
    /* voice chat: a Communicator in player 1's controller; the microphone is off, and its permission not asked for,
     * until the player turns it on (settings.txt mic_mode). RECOMP_USB_XBLC=0 in env.txt: none, tests. */
    setenv("RECOMP_USB_XBLC", "hub", 0);
    {   /* a console identity (IdentityActivity): its EEPROM has the console's own address */
        struct stat sb;
        snprintf(tmp, sizeof tmp, "%s/data/Identity/eeprom.bin", ext);
        s_have_eeprom = stat(tmp, &sb) == 0 && sb.st_size == 256;
    }
    if (!getenv("RECOMP_XBOX_MAC") && !s_have_eeprom) {
        /* each install its own System Link MAC. Without a console EEPROM the toolkit makes it from the host name
         * (nvnet.c xbox_ConsoleMac), and every Android device is "localhost": two phones looked like one machine,
         * so a server took the second one's frames for the first one's on another path and dropped them (Moto G
         * and ECOPAD on Tower, 2026-12-14). Three random bytes once, kept in data/net_mac.txt. */
        char path[1024], mac[64] = "";
        unsigned v[6];
        FILE *f;
        snprintf(path, sizeof path, "%s/data", ext);
        mkdir(path, 0700);
        snprintf(path, sizeof path, "%s/data/net_mac.txt", ext);
        if ((f = fopen(path, "r")) != NULL) {
            if (!fgets(mac, sizeof mac, f)) mac[0] = 0;
            fclose(f);
            mac[strcspn(mac, "\r\n")] = 0;
        }
        if (sscanf(mac, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
            unsigned char r[3] = { 0, 0, 0 };
            int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
            if (fd >= 0) { if (read(fd, r, sizeof r) != (ssize_t)sizeof r) r[0] ^= (unsigned char)getpid(); close(fd); }
            snprintf(mac, sizeof mac, "00:50:F2:%02X:%02X:%02X", r[0], r[1], r[2]);
            if ((f = fopen(path, "w")) != NULL) { fprintf(f, "%s\n", mac); fclose(f); }
            fprintf(stderr, "[APP] System Link MAC made for this install (data/net_mac.txt)\n");
        }
        setenv("RECOMP_XBOX_MAC", mac, 1);
    }
    /* the APK's starter list of combiner shaders (assets/shader_keys.bin) and pack of compiled vertex shaders
     * (assets/shader_vs_pack.bin): beside the game files, where the renderer reads them at launch
     * (rc_prebuild_start), copied when missing or changed. The APK names differ ("apk_" first): SDL_RWFromFile
     * opens a file of that name in the app's own folder before the APK's asset, so with one name the first copy
     * would be found again and a newer list in the APK never copied. */
    {
        static const char *const names[3] = { "shader_keys.bin", "shader_vs_pack.bin", "vk_pipes_pack.bin" };
        for (int asset = 0; asset < 3; asset++) {
            char from[64];
            snprintf(from, sizeof from, "apk_%s", names[asset]);
            asset_out(from, ext, names[asset]);
        }
    }
    {   /* the bots' starter memory (h2_bot.c starter_file), one file per map */
        char list[4096], dir[1024], from[128], to[128], *n, *save = NULL;
        SDL_RWops *in = SDL_RWFromFile("apk_bot_starter/list.txt", "rb");
        if (in) {
            size_t got = SDL_RWread(in, list, 1, sizeof list - 1);
            SDL_RWclose(in);
            list[got] = 0;
            snprintf(dir, sizeof dir, "%s/bot_starter", ext);
            mkdir(dir, 0777);
            for (n = strtok_r(list, "\r\n", &save); n; n = strtok_r(NULL, "\r\n", &save)) {
                snprintf(from, sizeof from, "apk_bot_starter/%s", n);
                snprintf(to, sizeof to, "bot_starter/%s", n);
                asset_out(from, ext, to);
            }
        }
    }

    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    {
        extern void vkr_android_driver(void);     /* src/gpu/vk/vk_core.c */
        vkr_android_driver();
    }
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_AUDIO | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "[APP] SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    s_window = SDL_CreateWindow("Halo 2", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, 0, 0,
                                SDL_WINDOW_FULLSCREEN | SDL_WINDOW_SHOWN | SDL_WINDOW_VULKAN);  /* no EGL surface on it: Vulkan presents */
    if (!s_window) {
        fprintf(stderr, "[APP] SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }
    vkr_want_window();
    {
        /* The display's own size, not the window's: right after creation the window can still be the size
         * left by the system bars (the onn, 1920x1200, sometimes came out 16:9 and the next start 16:10), and
         * the picture shape is fixed for the whole run. The window size only if the display gives none. */
        int w = 0, h = 0, ww = 0, wh = 0;
        SDL_DisplayMode dm;
        SDL_GetWindowSizeInPixels(s_window, &ww, &wh);
        if (SDL_GetDesktopDisplayMode(SDL_GetWindowDisplayIndex(s_window) < 0 ? 0 : SDL_GetWindowDisplayIndex(s_window), &dm) == 0 &&
            dm.w > 0 && dm.h > 0) {
            w = dm.w;
            h = dm.h;
        } else {
            w = ww;
            h = wh;
        }
        fprintf(stderr, "[APP] display %dx%d, window %dx%d\n", w, h, ww, wh);
        app_menu_boot();                /* the saved settings (settings.txt): the resolution before widescreen_boot's 1x */
        widescreen_boot(w, h);
    }
    give_window();
    {
        extern void app_touch_init(void);
        app_touch_init();               /* the on-screen touch controls as player 1's pad (app_touch.c) */
    }

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 20);    /* the game's thread: as a desktop main thread, and more */
    if (pthread_create(&t, &attr, game_thread, NULL) != 0) {
        fprintf(stderr, "[APP] cannot start the game thread\n");
        return 1;
    }
    for (;;) {
        /* SDL_WaitEvent looks every millisecond under Android, a thousand wake-ups a second that kept a processor core
         * from resting (2026-12-26). A controller's buttons and sticks do not come through here. */
        if (s_launch == 1) {
            s_launch = 2;
            launch_other();
            memset(&e, 0, sizeof e);
            e.type = SDL_QUIT;
        } else if (!SDL_PollEvent(&e)) { SDL_Delay(5); continue; }
        switch (e.type) {
        case SDL_QUIT:
            /* _exit, not exit: exit()'s teardown (library destructors, atexit) ran while the game, renderer
             * and driver threads were still going, and one of them then ran into unloaded code (a crash at
             * every quit, onn 2026-12-12). What the teardown did that matters is done here. */
            fprintf(stderr, "[APP] quit\n");
            {
                extern void vkr_pcache_save_now(void);
                extern void nvlink_close(void);
                extern void xbox_PathQuitCleanup(void);
                vkr_pcache_save_now();
                nvlink_close();
                xbox_PathQuitCleanup();
            }
            fprintf(stderr, "[APP] quit done\n");
            fflush(NULL);
            _exit(0);
        case SDL_APP_WILLENTERBACKGROUND:
        case SDL_APP_TERMINATING:
            vkr_output_set_window(NULL);
            break;
        case SDL_APP_DIDENTERFOREGROUND:
            give_window();
            break;
        case SDL_WINDOWEVENT:
            if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || e.window.event == SDL_WINDOWEVENT_RESTORED ||
                e.window.event == SDL_WINDOWEVENT_SHOWN)
                give_window();
            break;
        default:
            /* keys (a keyboard, or adb's input keyevent in tests) as player 1's pad when RECOMP_KEYBOARD=1
             * (keyboard.c; the toolkit's default bindings) */
            /* the settings menu (app_menu.c): the system Back button, or a controller's Back held with Start */
            if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_AC_BACK) {
                if (!e.key.repeat) app_menu_request();
                break;
            }
            if (e.type == SDL_KEYUP && e.key.keysym.scancode == SDL_SCANCODE_AC_BACK)
                break;
            if (e.type == SDL_CONTROLLERDEVICEADDED && g_h2_input_kind < 0) {   /* a handheld's own buttons: before a press */
                SDL_GameController *gc = SDL_GameControllerOpen(e.cdevice.which);
                if (gc) {
                    if (SDL_GameControllerGetVendor(gc) == 0x2022) g_h2_input_kind = retroid_kind();
                    SDL_GameControllerClose(gc);
                }
            }
            if (e.type == SDL_CONTROLLERBUTTONDOWN)
                g_h2_input_kind = pad_kind_of(e.cbutton.which);     /* button prompts: Match device */
            if (e.type == SDL_CONTROLLERBUTTONDOWN && e.cbutton.button == SDL_CONTROLLER_BUTTON_START) {
                SDL_GameController *gc = SDL_GameControllerFromInstanceID(e.cbutton.which);
                if (gc && SDL_GameControllerGetButton(gc, SDL_CONTROLLER_BUTTON_BACK)) {
                    extern volatile int xbox_input_hold;
                    xbox_input_hold = 1;    /* the game does not get the Start press */
                    app_menu_request();
                    break;
                }
            }
            if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) {
                extern void xbox_InputSdlEvent(const SDL_Event *ev);
                xbox_InputSdlEvent(&e);
            }
            break;
        }
    }
}
