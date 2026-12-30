/* linux_mouse.c - the Linux game's mouse and keys, as the PC game's (src/h2_mouse.c and the install's keymap.ini).
 *
 * Mouse aim (the "Mouse aim" setting, on by default): in play the pointer is held by the window (SDL's relative
 * mode) and its movement turns the first local player, added to the look stick's turn as on Windows
 * (server_stubs.c sub_0018A300_enter reads app_touch_take_look, the hook the Android touch look uses: degrees,
 * divided through a scope). The mouse buttons and the wheel then count as the key map's keys (fire is the left
 * button); outside play the left button is START and the right button B, to get through the intros and menus, and
 * the pointer is free. The settings menu (linux_menu.c) and Xbox Live or XLink Kai games (their rules: controller
 * only) turn it off, as on Windows.
 *
 * Keys: the PC game's layout (keymap.ini below, written to the install folder at the start) through the toolkit's
 * key map (RECOMP_KEYMAP); the player's own copy, from the settings menu's key binding rows, is data/keymap.ini.
 *
 * Threads: SDL events and the window's pointer on the main thread (linux_mouse_event, linux_mouse_tick); the game
 * thread reads the turn (app_touch_take_look) and the pad (h2_mouse_pad_begin / _end). */
#include <SDL3/SDL.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>

extern void xbox_InputSetMouseKeys(int on);             /* toolkit input/keyboard.c */
extern void xbox_InputKeySet(int vk, int down);
extern int xbox_FramebufferKeyDown(int vk);
extern void xbox_InputKeymapReload(void);
extern int nat_live_match_recent(unsigned ms);          /* toolkit kernel/nvnet_nat.c */
extern int nvlink_kai_playing(unsigned ms);             /* toolkit kernel/nvnet_link.c */
extern int halo2_overlay_active(void);                  /* android/app_menu.c */
extern int halo2_in_play(void);                         /* linux-server/server_stubs.c */
extern volatile int32_t g_h2_input_kind;                /* overrides/xinput_device.c: 3 keyboard and mouse */
int linux_menu_open(void);                              /* linux_menu.c */
void h2_keys_pad(unsigned short *buttons, unsigned char *analog, int mouse_keys);   /* src/h2_keys.c */
void h2_keys_reload(void);

#define VK_LBUTTON 0x01
#define VK_RBUTTON 0x02
#define VK_MWHEELUP 0x0E
#define VK_MWHEELDOWN 0x0F
#define DEG_PER_COUNT 0.066f        /* h2_mouse.c RAD_PER_COUNT, in degrees */

static volatile int s_on = 1, s_sens = 100, s_invert;
static volatile int s_live_menu;    /* the main menu's XBOX LIVE (h2_mouse_live_menu) */
static volatile int s_live_rules;   /* Xbox Live's rules apply now */
static volatile int s_active;       /* mouse aim works now: on, not Xbox Live, no menu over the game */
static volatile int s_capture;      /* the window should hold the pointer (active and in play) */
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static float s_dx, s_dy;            /* movement not yet turned (s_lock) */
static uint64_t s_last_turn;

/* ---- the settings (app_menu.c apply) ---- */
void linux_mouse_apply(int on, int sens, int invert)
{
    if (s_on != (on != 0) || s_sens != sens || s_invert != (invert != 0))
        fprintf(stderr, "[H2-MOUSE] mouse aim %s (sensitivity %d%%%s)\n", on ? "on" : "off", sens,
                invert ? ", inverted" : "");
    s_on = on != 0;
    s_sens = sens;
    s_invert = invert != 0;
}

/* ---- the game thread ---- */
int h2_mouse_live_rules(void) { return s_live_rules; }

/* the first player aims with the mouse, not with a controller picked up while mouse aim is on (h2_aim_assist.c) */
int h2_mouse_aiming(void) { return s_active && g_h2_input_kind == 3; }

/* Main menu choices (entry hooks, analysis/apply-gen-patches.py): 1 XBOX LIVE, 0 Campaign, Split Screen or System
 * Link. */
void h2_mouse_live_menu(int live) { s_live_menu = live != 0; }

/* every pad poll, before the pads are read (overrides/xinput_device.c) */
void h2_mouse_pad_begin(void)
{
    int kai = nvlink_kai_playing(10000), live = s_live_menu || nat_live_match_recent(10000) || kai;
    int active = s_on && !live && !halo2_overlay_active();
    static int was_live = -1;
    if (live != was_live) {
        if (was_live >= 0 && s_on)
            fprintf(stderr, live ? "[H2-MOUSE] mouse aim off in Xbox Live or an XLink Kai game (controller only there)\n"
                                 : "[H2-MOUSE] mouse aim back on (left Xbox Live / the XLink Kai game)\n");
        was_live = live;
    }
    s_live_rules = live;
    s_active = active;
    s_capture = active && halo2_in_play();
    xbox_InputSetMouseKeys(s_capture);
}

/* after the pads: the grenade and left weapon keys (src/h2_keys.c); outside play left click is START, right click B
 * (h2_mouse.c) */
void h2_mouse_pad_end(unsigned short *buttons, unsigned char *analog)
{
    if (!halo2_overlay_active() && !linux_menu_open())
        h2_keys_pad(buttons, analog, s_active && halo2_in_play());
    if (!s_active || halo2_in_play())
        return;
    if (xbox_FramebufferKeyDown(VK_LBUTTON)) *buttons |= 0x0010;      /* XBOX_GAMEPAD_START */
    if (xbox_FramebufferKeyDown(VK_RBUTTON)) analog[1] = 255;         /* XBOX_BUTTON_B */
}

/* server_stubs.c sub_0018A300_enter, the first local player's turn: degrees left/right and up/down */
int app_touch_take_look(float *dx, float *dy)
{
    float x, y, k;
    uint64_t now = SDL_GetTicks();
    pthread_mutex_lock(&s_lock);
    x = s_dx; y = s_dy;
    s_dx = s_dy = 0;
    pthread_mutex_unlock(&s_lock);
    *dx = *dy = 0;
    if (!s_active || (x == 0 && y == 0)) {
        s_last_turn = now;
        return 0;
    }
    /* movement made while not playing (menus, a cutscene, a pause) is not a turn: drop what built up before the
     * first control update after it */
    if (now - s_last_turn > 250) {
        s_last_turn = now;
        return 0;
    }
    s_last_turn = now;
    g_h2_input_kind = 3;            /* button prompts: keyboard and mouse (h2_buttons.c) */
    k = DEG_PER_COUNT * (float)s_sens / 100.0f;
    *dx = x * k;
    *dy = y * k * (s_invert ? 1.0f : -1.0f);    /* the mouse's y grows downwards; Halo's pitch upwards */
    return 1;
}

/* ---- the main thread ---- */
/* an SDL event for the mouse; 1 when it was the mouse's */
int linux_mouse_event(const SDL_Event *e)
{
    switch (e->type) {
    case SDL_EVENT_MOUSE_MOTION:
        if (s_capture) {
            pthread_mutex_lock(&s_lock);
            s_dx += e->motion.xrel;
            s_dy += e->motion.yrel;
            pthread_mutex_unlock(&s_lock);
        }
        return 1;
    case SDL_EVENT_MOUSE_WHEEL:
        if (s_capture && e->wheel.y != 0) {
            int vk = e->wheel.y > 0 ? VK_MWHEELUP : VK_MWHEELDOWN;
            if (e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED) vk = vk == VK_MWHEELUP ? VK_MWHEELDOWN : VK_MWHEELUP;
            xbox_InputKeySet(vk, 1);    /* a tap: held for the key table's tap time */
            xbox_InputKeySet(vk, 0);
        }
        return 1;
    }
    return 0;
}

/* each turn of the main loop: the window holds the pointer in play, frees it for the menus */
void linux_mouse_tick(SDL_Window *w)
{
    static int held = -1;
    int want = s_capture && !linux_menu_open() && (SDL_GetWindowFlags(w) & SDL_WINDOW_INPUT_FOCUS);
    if (want != held) {
        held = want;
        SDL_SetWindowRelativeMouseMode(w, want);
        pthread_mutex_lock(&s_lock);
        s_dx = s_dy = 0;
        pthread_mutex_unlock(&s_lock);
    }
    {   /* the pointer shows over the settings menu (to click it); in a full screen game otherwise not */
        int show = linux_menu_open() || !(SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN);
        if (!want && show != (SDL_CursorVisible() ? 1 : 0)) {    /* F11 shows and hides it too (app_linux.c) */
            if (show) SDL_ShowCursor(); else SDL_HideCursor();
        }
    }
}

/* ---- the keys ---- */
/* The PC game's keymap.ini (the install's defaults), as Config.exe and the F1 menu know it. */
static const char DEFAULT_KEYMAP[] =
    "; Halo 2 keyboard and mouse layout: the defaults (Halo MCC's Halo 2 on PC). Your own copy, from the settings menu's\n"
    "; key rows, is data/keymap.ini. Up to four keys per Xbox controller input, comma separated; \"none\" leaves\n"
    "; it unbound. Mouse buttons and the wheel count only while Mouse aim is on.\n"
    "; Fixed keys: Esc = quit prompt, F1 = settings, F11 or Alt+Enter = full screen. With mouse aim on, outside\n"
    "; play left click is START and right click is B.\n"
    "\n[keys]\n"
    "left_stick_up    = W\nleft_stick_down  = S\nleft_stick_left  = A\nleft_stick_right = D\n"
    "right_stick_up    = I\nright_stick_down  = K\nright_stick_left  = J\nright_stick_right = L\n"
    "a = space\nb = Q, backspace\nx = none\ny = mwheelup\n"
    "right_trigger = mouse1\nleft_trigger  = none\n"
    "left_thumb  = lctrl\nright_thumb = mouse2, Z\n"
    "white = 4\nblack = 2\n"
    "back  = tab\nstart = enter\n"
    "dpad_up    = up\ndpad_down  = down\ndpad_left  = left\ndpad_right = right\n"
    "\n[game]\n"
    "; grenade throws a grenade (not while dual wielding), left_weapon fires the left weapon (only while dual\n"
    "; wielding): Halo 2's left trigger does both, these let them be different keys. left_weapon may share a key\n"
    "; with Zoom (right_thumb) or grenade. In a vehicle both are its left trigger (boost, the Banshee's bomb).\n"
    "grenade     = F\nleft_weapon = mouse2\n"
    "; MCC's separate keys for Halo 2's tap or hold of X and Y: reload never picks anything up, action never reloads,\n"
    "; switch_weapon never dual wields, dual_wield never switches; zoom_out steps one zoom level back.\n"
    "reload        = R\naction        = E\nswitch_weapon = 1\ndual_wield    = C\nzoom_out      = X\n";

static void install_dir(char *out, size_t n)
{
    const char *d = getenv("H2_DIR");
    snprintf(out, n, "%s", d && *d ? d : ".");
}

/* the key map in use: the player's copy (data/keymap.ini) when there is one, else the install's defaults */
static void keymap_point(void)
{
    char dir[2048], p[2200];
    struct stat st;
    install_dir(dir, sizeof dir);
    snprintf(p, sizeof p, "%s/data/keymap.ini", dir);
    if (stat(p, &st) != 0)
        snprintf(p, sizeof p, "%s/keymap.ini", dir);
    if (!getenv("RECOMP_KEYMAP") || strcmp(getenv("RECOMP_KEYMAP"), p))
        setenv("RECOMP_KEYMAP", p, 1);
}

/* at the start, before the game thread: the defaults written beside the game, the key map chosen */
void linux_keys_boot(void)
{
    char dir[2048], p[2200], old[sizeof DEFAULT_KEYMAP + 16];
    FILE *f;
    size_t n = 0;
    install_dir(dir, sizeof dir);
    snprintf(p, sizeof p, "%s/keymap.ini", dir);
    if ((f = fopen(p, "rb")) != NULL) {
        n = fread(old, 1, sizeof old - 1, f);
        fclose(f);
    }
    if (n != sizeof DEFAULT_KEYMAP - 1 || memcmp(old, DEFAULT_KEYMAP, n)) {
        if ((f = fopen(p, "wb")) != NULL) {
            fwrite(DEFAULT_KEYMAP, 1, sizeof DEFAULT_KEYMAP - 1, f);
            fclose(f);
        }
    }
    if (getenv("RECOMP_KEYMAP") && *getenv("RECOMP_KEYMAP"))
        return;                         /* env.txt's own (a test) */
    keymap_point();
    fprintf(stderr, "[KEYS] key map %s\n", getenv("RECOMP_KEYMAP"));
}

/* the settings menu saved the player's keys (data/keymap.ini): read them from the next poll */
void linux_keys_changed(void)
{
    keymap_point();
    xbox_InputKeymapReload();
    h2_keys_reload();
}


/* ---- Steam Deck: Steam's desktop layout (2026-12-15) -------------------------------------------------------------
 * In Desktop Mode the Deck's controls also run Steam's desktop layout: A is Enter, B Escape, the D-pad the arrow keys,
 * R2 / L2 mouse clicks. The game reads the controller itself as well, so each press arrived twice and the menus
 * skipped (also when started from Steam there; Game Mode sends no keys). The Deck's logs: the keys come from the
 * desktop's own keyboard ("Virtual core keyboard", the same device as a real keyboard: no name to tell them apart),
 * 0-2 ms after the controller's press and sometimes just before it. So on a Steam Deck, while a controller is there,
 * every key and click waits PAIR_MS: one with a controller press within PAIR_MS before or after it is Steam's copy and
 * is dropped, the others go on (a real keyboard or mouse still works, PAIR_MS later). Keyboards and mice named Steam
 * or Valve are dropped at once; the touchscreen's mouse (SDL_TOUCH_MOUSEID) and mouse movement go straight on.
 * H2_DECK_KEYS=1 turns this off. The first presses are logged ([INPUT]) once the log is open. */
#define PAIR_MS 40
#define HELD_MAX 32
#define MARK_RAW 0xB1E5u            /* a held event pushed back: passes the filter */
static int s_deck = -1;             /* a Steam Deck (and not turned off): 1 */
static Uint64 s_pad_ms;             /* last controller press (button, or a trigger crossing) */
static SDL_Event s_held[HELD_MAX];  /* keys and clicks waiting PAIR_MS */
static Uint64 s_held_ms[HELD_MAX];
static int s_nheld;
static int s_traced;
static int s_opened;                /* the controllers opened here (linux_input_filter) */
static Uint8 s_steam_key[SDL_SCANCODE_COUNT];   /* keys whose press was Steam's: their repeats and release go too */

static int is_key(const SDL_Event *e) { return e->type == SDL_EVENT_KEY_DOWN || e->type == SDL_EVENT_KEY_UP; }
static void mark_steam(const SDL_Event *e)
{
    if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode < SDL_SCANCODE_COUNT) s_steam_key[e->key.scancode] = 1;
}

static int deck_filter_on(void)
{
    if (s_deck < 0) {
        char v[64] = "", n[64] = "";
        FILE *f;
        if ((f = fopen("/sys/class/dmi/id/sys_vendor", "r"))) { if (!fgets(v, sizeof v, f)) v[0] = 0; fclose(f); }
        if ((f = fopen("/sys/class/dmi/id/product_name", "r"))) { if (!fgets(n, sizeof n, f)) n[0] = 0; fclose(f); }
        const char *off = getenv("H2_DECK_KEYS");
        int deck = strstr(v, "Valve") != NULL && (strstr(n, "Jupiter") || strstr(n, "Galileo"));
        s_deck = deck && !(off && off[0] == '1');
    }
    return s_deck;
}

static int steam_name(const char *n)
{
    return n && (SDL_strcasestr(n, "steam") || SDL_strcasestr(n, "valve"));
}

/* Every controller-like device, for reports like #38 (a Steam Controller not seen on SteamOS): what SDL opened as a
 * joystick (with its IDs and whether it counts as a gamepad), what the kernel has (/proc/bus/input/devices: SDL leaves
 * out some of these on purpose, such as Steam's virtual pad when Steam didn't start the game), the HID devices and
 * whether this user may open them (SDL's own Steam Controller and Deck drivers need that), and Steam's settings. */
static int pad_like(const char *n, unsigned vid, const char *handlers)
{
    return (handlers && strstr(handlers, "js")) || vid == 0x28de || vid == 0x045e || vid == 0x054c || vid == 0x057e ||
           (n && (SDL_strcasestr(n, "controller") || SDL_strcasestr(n, "gamepad") || SDL_strcasestr(n, "pad") ||
                  SDL_strcasestr(n, "steam") || SDL_strcasestr(n, "valve") || SDL_strcasestr(n, "joystick") ||
                  SDL_strcasestr(n, "xbox") || SDL_strcasestr(n, "x-box")));
}

static void log_joysticks(void)
{
    int i, n = 0;
    SDL_JoystickID *js = SDL_GetJoysticks(&n);
    const char *env[] = { "SteamGameId", "SteamAppId", "SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD",
                          "SDL_GAMECONTROLLER_IGNORE_DEVICES", "SDL_JOYSTICK_HIDAPI", "SDL_JOYSTICK_HIDAPI_STEAM" };
    FILE *f;
    DIR *d;
    struct dirent *de;

    for (i = 0; i < (int)(sizeof env / sizeof env[0]); i++) {
        const char *v = getenv(env[i]);
        fprintf(stderr, "[JOY] env %s=%.160s\n", env[i], v ? v : "(not set)");
    }
    fprintf(stderr, "[JOY] SDL joysticks: %d\n", n);
    for (i = 0; i < n; i++)
        fprintf(stderr, "[JOY] SDL %u: \"%s\" %04x:%04x %s type %d path %s\n", (unsigned)js[i],
                SDL_GetJoystickNameForID(js[i]) ? SDL_GetJoystickNameForID(js[i]) : "?",
                SDL_GetJoystickVendorForID(js[i]), SDL_GetJoystickProductForID(js[i]),
                SDL_IsGamepad(js[i]) ? "gamepad" : "NOT a gamepad (no mapping)", (int)SDL_GetJoystickTypeForID(js[i]),
                SDL_GetJoystickPathForID(js[i]) ? SDL_GetJoystickPathForID(js[i]) : "?");
    SDL_free(js);

    if ((f = fopen("/proc/bus/input/devices", "r"))) {    /* blocks: I: ids, N: name, H: handlers, blank line */
        char line[512], name[256] = "", handlers[256] = "";
        unsigned bus = 0, vid = 0, pid = 0, ver = 0;
        int more = 1;
        while (more) {
            more = fgets(line, sizeof line, f) != NULL;
            if (more && line[0] != '\n') {
                line[strcspn(line, "\n")] = 0;
                if (!strncmp(line, "I:", 2)) sscanf(line, "I: Bus=%x Vendor=%x Product=%x Version=%x", &bus, &vid, &pid, &ver);
                else if (!strncmp(line, "N: Name=", 8)) snprintf(name, sizeof name, "%s", line + 8);
                else if (!strncmp(line, "H: Handlers=", 12)) snprintf(handlers, sizeof handlers, "%s", line + 12);
                continue;
            }
            if (name[0] && pad_like(name, vid, handlers))
                fprintf(stderr, "[JOY] kernel: %s %04x:%04x bus %x ver %x handlers %s\n", name, vid, pid, bus, ver, handlers);
            name[0] = handlers[0] = 0; vid = pid = bus = ver = 0;
        }
        fclose(f);
    }

    if ((d = opendir("/sys/class/hidraw"))) {
        while ((de = readdir(d))) {
            char p[512], line[256], hname[160] = "", hid[64] = "", dev[300];
            if (strncmp(de->d_name, "hidraw", 6)) continue;
            snprintf(p, sizeof p, "/sys/class/hidraw/%s/device/uevent", de->d_name);
            if ((f = fopen(p, "r"))) {
                while (fgets(line, sizeof line, f)) {
                    line[strcspn(line, "\n")] = 0;
                    if (!strncmp(line, "HID_NAME=", 9)) snprintf(hname, sizeof hname, "%s", line + 9);
                    else if (!strncmp(line, "HID_ID=", 7)) snprintf(hid, sizeof hid, "%s", line + 7);
                }
                fclose(f);
            }
            {
                unsigned b = 0, v = 0, pr = 0;
                sscanf(hid, "%x:%x:%x", &b, &v, &pr);
                if (!pad_like(hname, v, NULL)) continue;
                snprintf(dev, sizeof dev, "/dev/%s", de->d_name);
                fprintf(stderr, "[JOY] hid: %s \"%s\" %04x:%04x %s\n", de->d_name, hname, v, pr,
                        access(dev, R_OK | W_OK) == 0 ? "can open" : "NO permission (SDL's own driver can't read it)");
            }
        }
        closedir(d);
    }
}

static void log_devices(void)
{
    int i, k = 0, m = 0, g = 0;
    SDL_KeyboardID *kb = SDL_GetKeyboards(&k);
    SDL_MouseID *ms = SDL_GetMice(&m);
    SDL_JoystickID *gp = SDL_GetGamepads(&g);
    const char *st = getenv("SteamGameId");
    fprintf(stderr, "[INPUT] %s, %s, %d controller(s): %s\n", deck_filter_on() ? "Steam Deck" : "not a Steam Deck (or H2_DECK_KEYS=1)",
            st && *st ? "started by Steam" : "started outside Steam", g,
            deck_filter_on() ? "a key or click within " "40" " ms of a controller press is Steam's copy and dropped" : "all input kept");
    for (i = 0; i < k; i++) fprintf(stderr, "[INPUT] keyboard %u: %s\n", (unsigned)kb[i], SDL_GetKeyboardNameForID(kb[i]));
    for (i = 0; i < m; i++) fprintf(stderr, "[INPUT] mouse %u: %s\n", (unsigned)ms[i], SDL_GetMouseNameForID(ms[i]));
    for (i = 0; i < g; i++) fprintf(stderr, "[INPUT] controller %u: %s\n", (unsigned)gp[i], SDL_GetGamepadNameForID(gp[i]));
    SDL_free(kb);
    SDL_free(ms);
    SDL_free(gp);
    log_joysticks();
}

static const char *what_of(const SDL_Event *e)
{
    if (e->type == SDL_EVENT_KEY_DOWN) return SDL_GetKeyName(e->key.key);
    if (e->type == SDL_EVENT_KEY_UP) return "key up";
    if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN) return e->button.button == 1 ? "left click" : e->button.button == 3 ? "right click" : "click";
    if (e->type == SDL_EVENT_MOUSE_BUTTON_UP) return "click up";
    return "wheel";
}

static void trace(const SDL_Event *e, Uint64 t, const char *verdict)
{
    if (s_traced >= 60 || e->type == SDL_EVENT_KEY_UP || e->type == SDL_EVENT_MOUSE_BUTTON_UP) return;
    s_traced++;
    fprintf(stderr, "[INPUT] %llu ms: %s: %s\n", (unsigned long long)t, what_of(e), verdict);
}

/* the held events whose time is up: dropped when a controller press came within PAIR_MS of them, else pushed back
 * to the queue (marked, so they pass) */
void linux_input_flush(void)
{
    Uint64 now = SDL_GetTicks();
    int i, j = 0;
    for (i = 0; i < s_nheld; i++) {
        Uint64 t = s_held_ms[i];
        Uint64 d = s_pad_ms > t ? s_pad_ms - t : t - s_pad_ms;
        if (s_held[i].type == SDL_EVENT_KEY_UP && s_held[i].key.scancode < SDL_SCANCODE_COUNT &&
            s_steam_key[s_held[i].key.scancode]) {
            s_steam_key[s_held[i].key.scancode] = 0;        /* the release of a key Steam pressed */
            continue;
        }
        if (s_pad_ms && d <= PAIR_MS && s_held[i].type != SDL_EVENT_KEY_UP && s_held[i].type != SDL_EVENT_MOUSE_BUTTON_UP) {
            mark_steam(&s_held[i]);
            trace(&s_held[i], t, "Steam's copy of a controller press, dropped");
            continue;
        }
        if (now - t < PAIR_MS) { s_held[j] = s_held[i]; s_held_ms[j] = t; j++; continue; }
        trace(&s_held[i], t, "kept");
        if (is_key(&s_held[i])) s_held[i].key.raw = MARK_RAW;
        else s_held[i].button.clicks = 0xEE;
        SDL_PushEvent(&s_held[i]);
    }
    s_nheld = j;
}

/* how long the main loop may wait for the next event (ms): sooner while events are held */
int linux_input_wait_ms(int normal)
{
    if (!s_nheld) return normal;
    Uint64 now = SDL_GetTicks(), due = s_held_ms[0] + PAIR_MS + 1;
    return due > now ? (int)(due - now) : 0;
}

/* 1: the event is taken (dropped, or held for PAIR_MS) */
int linux_input_filter(const SDL_Event *e)
{
    static int logged;
    Uint64 now = SDL_GetTicks();
    Uint32 id = 0;
    int key = 0;
    const char *name;

    /* the controllers' presses from the very start: the game's pad code opens them only once the game reads its
     * pads (seconds in; a menu opened before that saw Steam's keys with no press to pair them with). Opening them
     * here too (SDL counts the opens) brings their events to this loop at once. */
    if (deck_filter_on() && (!s_opened || e->type == SDL_EVENT_GAMEPAD_ADDED)) {
        int i, n = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&n);
        for (i = 0; i < n; i++) if (!SDL_GetGamepadFromID(ids[i])) SDL_OpenGamepad(ids[i]);
        SDL_free(ids);
        s_opened = 1;
    }
    switch (e->type) {
    case SDL_EVENT_KEYBOARD_ADDED:
        if (logged) fprintf(stderr, "[INPUT] keyboard added %u: %s\n", (unsigned)e->kdevice.which, SDL_GetKeyboardNameForID(e->kdevice.which));
        return 0;
    case SDL_EVENT_JOYSTICK_ADDED:
        if (logged) fprintf(stderr, "[JOY] added %u: \"%s\" %04x:%04x %s\n", (unsigned)e->jdevice.which,
                            SDL_GetJoystickNameForID(e->jdevice.which) ? SDL_GetJoystickNameForID(e->jdevice.which) : "?",
                            SDL_GetJoystickVendorForID(e->jdevice.which), SDL_GetJoystickProductForID(e->jdevice.which),
                            SDL_IsGamepad(e->jdevice.which) ? "gamepad" : "NOT a gamepad (no mapping)");
        return 0;
    case SDL_EVENT_MOUSE_ADDED:
        if (logged) fprintf(stderr, "[INPUT] mouse added %u: %s\n", (unsigned)e->mdevice.which, SDL_GetMouseNameForID(e->mdevice.which));
        return 0;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP:
        s_pad_ms = now;
        if (!logged) { logged = 1; log_devices(); }
        if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && s_traced < 60) {
            s_traced++;
            fprintf(stderr, "[INPUT] %llu ms: controller %s\n", (unsigned long long)now, SDL_GetGamepadStringForButton(e->gbutton.button));
        }
        return 0;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        if (e->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || e->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)
            s_pad_ms = now;
        return 0;
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
        if (e->key.raw == MARK_RAW) return 0;           /* pushed back by linux_input_flush */
        id = e->key.which; key = 1;
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (e->button.clicks == 0xEE) return 0;
        id = e->button.which;
        break;
    default:
        return 0;                   /* mouse movement, the wheel, everything else: straight on */
    }
    if (!logged && e->type != SDL_EVENT_KEY_UP && e->type != SDL_EVENT_MOUSE_BUTTON_UP) { logged = 1; log_devices(); }
    if (!deck_filter_on() || !SDL_HasGamepad() || (!key && id == SDL_TOUCH_MOUSEID)) return 0;
    if (key && e->key.scancode < SDL_SCANCODE_COUNT && s_steam_key[e->key.scancode]) {
        if (e->type == SDL_EVENT_KEY_DOWN) return 1;            /* the desktop's repeat of a key Steam holds */
        if (!s_nheld) { s_steam_key[e->key.scancode] = 0; return 1; }  /* its release (else in order, below) */
    }
    if (key && e->type == SDL_EVENT_KEY_DOWN && e->key.repeat && !s_nheld) return 0;  /* a real key's repeat */
    name = id ? (key ? SDL_GetKeyboardNameForID(id) : SDL_GetMouseNameForID(id)) : NULL;
    if (steam_name(name)) { mark_steam(e); trace(e, now, "from a Steam device, dropped"); return 1; }
    if (s_pad_ms && now - s_pad_ms <= PAIR_MS && e->type != SDL_EVENT_KEY_UP && e->type != SDL_EVENT_MOUSE_BUTTON_UP) {
        mark_steam(e);
        trace(e, now, "Steam's copy of a controller press, dropped");
        return 1;
    }
    if (s_nheld < HELD_MAX) {       /* wait: the controller's press may come just after */
        s_held[s_nheld] = *e;
        s_held_ms[s_nheld] = now;
        s_nheld++;
        return 1;
    }
    return 0;
}
