/* linux_menu.c - the Linux game's settings menu (the PC's F1 menu, overlay.c; the Android app's dialog), drawn by
 * the game itself so it works with only a controller (Steam Deck Game Mode has no other way in) and under gamescope.
 *
 * Opened by Back and Start together (the Deck's View + Menu), F1, or on a touchscreen a tap and then the gear that
 * shows in the top right corner for 3 seconds (the "Touch gear" row turns it off). Pad: D-pad or left stick to move
 * and change, A to press, B or Start to close, LB/RB the tabs. Keyboard: arrows, Enter (or Z) to press, Esc (or X,
 * Backspace) to close, Tab / Shift+Tab (or Q/E, Page Up/Down) the tabs, F1. Mouse: click a tab or a row (right
 * click changes back), the wheel scrolls. A tap or click outside the menu closes it. The first start shows how to
 * open it, once (settings_hint).
 *
 * As the PC's F1 menu (the user, 2026-12-15: "match the Windows version"): tabs DISPLAY, GRAPHICS, GAMEPLAY,
 * AUDIO (2026-12-17) and CONTROLS; CONTROLS has the mouse rows and the key binding rows (keybinds.c, the PC's own: three keys an action,
 * saved to data/keymap.ini). Esc with the menu closed asks "Quit Halo 2?" (the PC's ESC prompt); a campaign saves
 * before quitting (#19, overlay.c quit_game_now).
 *
 * The menu is a picture drawn here in software (RGBA8, the type from menu_font.h) and copied over each frame the
 * game presents (vk_output.c overlay_draw, through vkr_desktop_overlay); it is redrawn only when it changes. The FPS
 * counter (the "Show FPS" setting) is a second, small picture in the top left corner.
 *
 * Threads: input arrives on the main thread (app_linux.c's event loop: linux_menu_event); the pictures are drawn on
 * the presenting thread (vkr_desktop_overlay). s_lock covers the state both use. Settings are changed on the main
 * thread (android/app_menu.c app_menu_setting_set: applied, saved to settings.txt). */
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/gpu/vk/vk_overlay.h"
#include "menu_font.h"
#include "keybinds.h"
#include "../src/h2_lang.h"     /* T(): the menu's text in the Language setting's language (h2_lang.c) */
#include "../installer/texture_job.h"  /* the hi-res pack's download from the menu (texture_job_linux.c, #43) */
#include "update_linux.h"      /* the game's own update from the menu (update_linux.c) */
#include "../src/version.h"    /* H2N_VERSION */
#include <dirent.h>
#include <stddef.h>
#include "../src/h2_padmap.h"
#include <sys/stat.h>
#include "../src/h2_voices.h"
#include "../src/h2_maps.h"
#include <sys/wait.h>

/* android/app_menu.c */
int app_menu_setting_count(void);
extern int g_halo2_single_vblank;       /* 1 = 60 fps now (app_menu.c) */
const char *app_menu_setting(int i, int *value, int *lo, int *hi, int *step);
void app_menu_setting_set(int i, int value);
int app_menu_match_display_x100(void);
int app_menu_follow_file(void);
int app_menu_value(const char *name);
void app_menu_shown(int on);
void app_menu_set_value(const char *name, int value);
void app_menu_hold(int on);
/* app_linux.c */
int app_linux_fullscreen(int set);      /* -1: ask; 0/1: set; returns the state, -1 when it cannot change */
extern uint32_t halo2_gpu_flip_count(void);
int app_menu_setting_index(const char *name);
/* linux_mouse.c */
void linux_keys_changed(void);
/* toolkit input/keyboard_sdl.c: an SDL key or mouse button as a Win32 key code */
int xbox_InputSdlKeyToVk(int key);
int xbox_InputSdlKeyToSideVk(int key);
int xbox_InputSdlButtonToVk(int button);
extern ptrdiff_t g_xbox_mem_offset;
/* gpu/vk/port/part1.c: the first start's shader build (rc_prebuild_start) */
int halo2_shader_build_status(int *done, int *total);
void halo2_shader_build_background(void);

/* ---- the rows ---- */
enum { R_SETTING, R_FULLSCREEN, R_GEAR, R_KEY, R_KEYS_RESET, R_KEYS_CLEAR, R_PAD_RESET, R_CLOSE, R_QUIT, R_UPDATE };
typedef struct { int kind, setting; } Row;     /* setting: the app_menu setting, or the key action (R_KEY) */
static Row s_rows[64];
static int s_nrows;
enum { TAB_DISPLAY, TAB_GRAPHICS, TAB_GAMEPLAY, TAB_AUDIO, TAB_PAD, TAB_CONTROLS, TAB_COUNT };
static const char *const TAB_NAMES[TAB_COUNT] = { "DISPLAY", "GRAPHICS", "GAMEPLAY", "AUDIO", "CONTROLLER", "CONTROLS" };
static int s_tab;
/* the key binding rows (CONTROLS): the player's keys, the slot chosen, listening for a key */
static KbMap s_km;
static int s_col, s_listen;
static int s_clear_armed;       /* Clear All asks once more */
static char s_key_note[160];    /* after a binding: which action the key was taken from */

typedef struct { const char *name, *label, *help; } Text;
static const Text TEXTS[] = {
    { "resolution", "Resolution",
      "Match display draws at the screen's own height (Steam Deck: 1.67x). 1x, the Xbox's 480 lines, is the "
      "lightest; up to 5x is sharper than the screen, for fast GPUs." },
    { "frame_rate", "Frame rate",
      "Auto plays at 60 fps and drops to 30 if this PC can't keep up. 30 fps is the Xbox's speed and the "
      "lightest on battery." },
    { "vsync", "VSync", "Waits for the monitor's refresh, so the picture doesn't tear." },
    { "widescreen", "Widescreen",
      "Widens the 3D view; the HUD and menus keep their shape. Online with Xbox consoles it shows at most 16:9, as an Xbox does." },
    { "borders", "Borders",
      "Fills the space that would be black when the picture's shape is not the screen's. For a picture of your own, see README.txt in the game's borders folder." },
    { "aa", "Anti-aliasing", "SMAA smooths jagged edges at little cost." },
    { "show_fps", "Show FPS", "The frames per second in the top left corner." },
    { "hires_textures", "Hi-res textures",
      "The hi-res texture pack, when it is in the install folder (textures/)." },
    { "fov", "Field of view", "How wide the view is in first person. The Xbox's is 70." },
    { "center_crosshair", "Centred crosshair",
      "The crosshair in the middle of the screen instead of the Xbox's lower position." },
    { "motion_blur", "Motion blur", "The blur when turning quickly." },
    { "cutscene_fill", "Full-screen cutscenes",
      "Cutscenes fill the screen instead of showing the black bars of the Xbox's widescreen picture." },
    { "anisotropy", "Anisotropic filter",
      "Keeps textures sharp at steep angles, like floors and roads in the distance." },
    { "smooth_motion", "Smooth motion",
      "Draws in-between frames, so the game's 30 updates a second move at 60." },
    { "draw_distance", "Draw distance",
      "How far away people, vehicles and objects stay drawn and detailed. The game's own is 100%; Xbox Live games "
      "always use it." },
    { "button_prompts", "Button prompts",
      "The buttons shown in the game's text and the controller pictures. Match device follows what you used last." },
    { "mouse_aim", "Mouse aim",
      "The mouse turns the player; left click fires, right click throws a grenade. Off in Xbox Live and XLink Kai "
      "games (controller only there)." },
    { "mouse_sens", "Mouse sensitivity", "How far the view turns for each movement of the mouse." },
    { "mouse_invert", "Invert mouse", "Moving the mouse up looks down." },
    { "crouch_toggle", "Crouch",
      "Hold crouches while the crouch key is down. Toggle crouches at one press and stands up at the next." },
    { "zoom_hold", "Zoom",
      "Toggle zooms in a step at each press of the zoom key, as Halo 2 does. Hold zooms in while the key is down and "
      "back out when you let go." },
    { "vibration", "Controller vibration",
      "Lets the controllers rumble. Off keeps every controller still, also one left plugged in while you play with "
      "the mouse." },
    { "gyro_aim", "Gyro aim",
      "Tilt the controller or the handheld to aim. It needs a gyro: PlayStation 4 and 5 controllers, Switch controllers and many handhelds have one, Xbox controllers do not. Off in Xbox Live and XLink Kai games." },
    { "gyro_sens", "Gyro sensitivity",
      "How far the view turns for each movement of the controller or handheld." },
    { "gyro_invert_x", "Invert gyro left and right",
      "Turning the controller or handheld to the left looks right." },
    { "gyro_invert_y", "Invert gyro up and down",
      "Tilting the controller or handheld up looks down." },
    { "public_server", "Public server",
      "Lists USA West Slayer, the public online server, in System Link's Available Games." },
    { "bot_difficulty", "Bot difficulty",
      "How well your bots (Y) play. Auto learns as you beat them; on the other levels they stop learning to fight. "
      "Mythic reacts faster than a person, Mixed draws Easy to Mythic." },
    /* AUDIO (the PC's AUDIO tab, settings_table.json: the same words, so the same translations) */
    { "speakers", "Speakers",
      "Headphones places the sound all around you; 5.1 sends six channels to a surround system. The game pans sounds front and back from its next start." },
    { "reverb", "Room reverb",
      "The echo of the room you are in, which the game asks for and the Xbox made in its sound chip." },
    { "vol_master", "Master volume", "All of the game's sound." },
    { "vol_music", "Music", "The soundtrack, in missions and cutscenes." },
    { "vol_dialogue", "Dialogue", "Cortana, the Marines, the Covenant and the cutscenes' voices." },
    { "vol_effects", "Effects", "Weapons, explosions, vehicles, footsteps and the menus." },
    { "vol_ambient", "Ambient", "Wind, water, machinery and other background sound." },
    { "mic_mode", "Microphone",
      "Always on: others hear you when you speak. Push to talk: only while you hold its key, or White on a controller." },
    { "mic_volume", "Microphone volume", "How loud the other players hear you." },
    { "mic_auto", "Automatic microphone level", "Brings a quiet or a loud voice to the same level by itself." },
    { "mic_noise", "Noise reduction",
      "Keeps fans, hum and other background noise out while you are not speaking. High needs a louder voice." },
    /* CONTROLLER (h2_padmap.h; the PC's words) */
#define PAD_HELP "The button that does this while you play. Changing one here replaces the profile's Button Layout. On PlayStation, A is Cross, B Circle, X Square and Y Triangle."
    { "pad_jump", "Jump", PAD_HELP },
    { "pad_melee", "Melee attack", PAD_HELP },
    { "pad_action", "Reload / action", PAD_HELP },
    { "pad_switch", "Switch weapon", PAD_HELP },
    { "pad_grenade_type", "Switch grenade", PAD_HELP },
    { "pad_light", "Flashlight", PAD_HELP },
    { "pad_fire", "Fire weapon", PAD_HELP },
    { "pad_grenade", "Grenade / left weapon", PAD_HELP },
    { "pad_crouch", "Crouch", PAD_HELP },
    { "pad_zoom", "Zoom", PAD_HELP },
    { "pad_score", "Multiplayer score", PAD_HELP },
    { "pad_pause", "Pause", PAD_HELP },
    { "pad_sticks", "Thumbsticks",
      "As in the profile follows Halo 2's own Thumbsticks setting. The other two set it here instead, for every controller." },
    { "language", "Language",
      "The game's text and this menu. The menu changes at once, the game's text the next time the game starts." },
};
/* each tab's settings, in order (names: settings.txt's); "*fullscreen" and "*gear" are the window and touch rows */
static const char *const TAB_ROWS[TAB_COUNT][16] = {
    { "resolution", "*fullscreen", "vsync", "widescreen", "borders", "frame_rate",
#ifdef H2_BUGCAPTURE
      "show_fps",       /* the capture build only (1.2.7) */
#endif
      "cutscene_fill" },
    { "hires_textures", "aa", "anisotropy", "smooth_motion", "motion_blur", "draw_distance" },
    { "fov", "center_crosshair", "button_prompts", "language", "public_server", "bot_difficulty", "*gear" },
    { "speakers", "reverb", "vol_master", "vol_music", "vol_dialogue", "vol_effects", "vol_ambient",
      "mic_mode", "mic_volume", "mic_auto", "mic_noise" },
    { "pad_jump", "pad_melee", "pad_action", "pad_switch", "pad_grenade_type", "pad_light",
      "pad_fire", "pad_grenade", "pad_crouch", "pad_zoom", "pad_score", "pad_pause", "pad_sticks" },
    { "vibration", "mouse_aim", "mouse_sens", "mouse_invert", "crouch_toggle", "zoom_hold",
      "gyro_aim", "gyro_sens", "gyro_invert_x", "gyro_invert_y" },
};
static const int PROMPT_ORDER[] = { 0, 1, 2, 5, 3, 6, 4 };
static const char *const PROMPT_NAMES[] = { "Match device", "Xbox", "PlayStation 4", "Switch Pro", "Keyboard",
                                            "PlayStation 5", "Joy-Con" };
/* settings.txt's language: h2_lang.h's order */
#define LANG_NAMES h2_lang_name          /* each language's own name (h2_lang.c) */
static const int SENS_ORDER[] ={ 25, 50, 75, 100, 125, 150, 200, 250, 300, 400, 500 };
static const int ANISO_ORDER[] = { 1, 2, 4, 8, 16 };
/* the one-time firewall question (firewall_linux.c) */
int h2_fw_blocked(void);
int h2_fw_allow(void);
void h2_fw_remember(const char *what);
const char *h2_fw_command(void);
const char *h2_fw_tool(void);
static char s_fw_no_help[200];
static volatile int s_fw_done, s_fw_refull;     /* the allow thread finished; full screen comes back then */
static const Text T_FULLSCREEN = { "", "Full screen", "The game fills the screen, or runs in a window. F11 or "
                                   "Alt+Enter switch too." };
static const Text T_GEAR = { "", "Touch gear", "On a touchscreen: a tap shows a gear in the top right corner for 3 "
                              "seconds; tap it to open this menu." };
static int s_has_touch = -1;    /* a touchscreen (SDL_GetTouchDevices, or a tap seen) */
static const Text T_CLOSE = { "", "CLOSE MENU", "Back to the game." };
static const Text T_KEYS_RESET = { "", "Reset keys to defaults", "Every key back to the PC game's layout (WASD, "
                                   "Space jump, the mouse to aim and fire)." };
static const Text T_KEYS_CLEAR = { "", "Clear All", "Takes every key off every action, to set each one yourself. The menus keep "
                                   "working: arrows, Enter, Space and Backspace." };
static const Text T_KEYS_CLEAR2 = { "", "Press again to clear", "Press Clear All again to take every key off every action." };
static const Text T_PAD_RESET = { "", "Reset to Default", "Every controller button and the thumbsticks back to the game's own." };
static const char *const PAD_NAMES[] = { "A", "B", "X", "Y", "LB", "RB", "LT", "RT", "Left stick click", "Right stick click",
                                         "D-pad up", "D-pad down", "D-pad left", "D-pad right", "BACK", "START" };
static const char *const STICK_NAMES[] = { "As in the profile", "Left moves, right looks", "Right moves, left looks" };
static const Text T_QUIT = { "", "QUIT GAME", "Quit Halo 2. A campaign continues from its last checkpoint." };

static const Text *setting_text(const char *name)
{
    size_t i;
    for (i = 0; i < sizeof TEXTS / sizeof TEXTS[0]; i++)
        if (!strcmp(TEXTS[i].name, name)) return &TEXTS[i];
    return NULL;
}

static void install_root(char *out, size_t n)
{
    const char *d = getenv("H2_DIR");
    snprintf(out, n, "%s", d && *d ? d : ".");
}

/* ---- the hi-res texture pack (issue #43): with no pack, or an earlier official revision of it, the Hi-res textures
 * row downloads and installs the current one while the game runs (texture_job_linux.c runs the AppImage's Setup),
 * as the Windows F1 menu does ---- */
static int s_tex_update;        /* the running or finished install replaces an earlier revision */

static int hires_outdated(void)
{
    char root[2048];
    install_root(root, sizeof root);
    return tj_pack_outdated(root);
}

/* a pack is there and it is not an earlier official revision (that one: the row offers the update) */
static int hires_installed(void)
{
    char root[2048], p[2100];
    struct stat st;
    install_root(root, sizeof root);
    snprintf(p, sizeof p, "%s/textures", root);
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode) && !hires_outdated();
}

static int is_hires_row(int r)
{
    return r >= 0 && r < s_nrows && s_rows[r].kind == R_SETTING
        && !strcmp(app_menu_setting(s_rows[r].setting, NULL, NULL, NULL, NULL), "hires_textures");
}

/* Enter, A, a click or left/right on the row with no current pack: start the download, or stop it */
static void hires_press(void)
{
    char root[2048];
    if (tj_state() == TJ_RUNNING) {
        tj_stop();
        fprintf(stderr, "[TEXTURES] stop asked from the F1 menu\n");
        return;
    }
    install_root(root, sizeof root);
    s_tex_update = hires_outdated();
    tj_start(root);
    fprintf(stderr, "[TEXTURES] %s from the F1 menu\n", s_tex_update ? "update" : "download");
}

/* the row's help while the pack is missing, downloading, or just installed (NULL: its usual help) */
static const char *hires_help(void)
{
    static char h[600];
    char status[220];
    double dl = 0, inst = 0;
    int st = tj_state();
    if (st == TJ_DONE)
        return T(s_tex_update ? "The hi-res texture pack is installed. The game uses it the next time it starts."
                              : "The hi-res texture pack is installed. The game uses it from the next level.");
    if (hires_installed()) return NULL;
    if (st == TJ_RUNNING || st == TJ_FAILED || st == TJ_STOPPED) {
        tj_text(status, sizeof status);
        snprintf(h, sizeof h, "%s%s %s", status, status[0] && status[strlen(status) - 1] != '.' ? "." : "",
                 T(st == TJ_RUNNING
                 ? "Enter, A or a click stops it; the download so far is kept for next time."
                 : "Enter, A or a click starts it again; the download so far is kept."));
        return h;
    }
    tj_pack_sizes(&dl, &inst);
    if (hires_outdated() && tj_update_mb() > 0)
        snprintf(h, sizeof h, T("An earlier revision of the hi-res texture pack is installed. Enter, A or a click "
                 "downloads the update (%.1f MB) while you play; the game uses it from its next start."),
                 tj_update_mb() < 0.1 ? 0.1 : tj_update_mb());
    else if (hires_outdated())
        snprintf(h, sizeof h, T("An earlier revision of the hi-res texture pack is installed. Enter, A or a click "
                 "downloads the new one (%.1f GB) while you play; the game uses it from its next start."), dl);
    else
        snprintf(h, sizeof h, T("The hi-res texture pack is not installed. Enter, A or a click downloads it (%.1f GB) "
                 "and installs it (%.1f GB) while you play; the game uses it from the next level."), dl, inst);
    return h;
}

/* ---- the game's own update (update_linux.c): with a newer release out, a "Game update" row above CLOSE MENU in
 * every tab downloads it and puts it in place of the AppImage, as the Windows F1 menu's UPDATE ---- */
static int s_restart_update;    /* the restart prompt (s_quit 4) is the update's, not the language's */
static int s_quit, s_quit_yes, s_dirty;        /* defined with the menu's state below */

static int update_row_shown(void) { return ul_state() >= UL_AVAILABLE; }

static void update_press(void)
{
    char root[2048];
    int st = ul_state();
    if (st == UL_RUNNING) {
        ul_stop();
        fprintf(stderr, "[UPDATE] stop asked from the F1 menu\n");
    } else if (st == UL_DONE) {
        s_quit = 4;                     /* "Restart Halo 2 now to use version X?" */
        s_quit_yes = 1;
        s_restart_update = 1;
    } else {
        install_root(root, sizeof root);
        ul_install(root);
    }
    s_dirty = 1;
}

static const char *update_help(void)
{
    static char h[700];
    char ver[32], status[220], m[400];
    int st = ul_state();
    ul_version(ver, sizeof ver);
    if (st == UL_DONE) {
        snprintf(h, sizeof h, T("Version %s is installed and starts the next time the game starts. Enter, A or a "
                 "click restarts Halo 2 now (a campaign saves first)."), ver);
    } else if (st == UL_RUNNING || st == UL_FAILED) {
        ul_text(status, sizeof status);
        snprintf(h, sizeof h, "%s%s %s", status, status[0] && status[strlen(status) - 1] != '.' ? "." : "",
                 T(st == UL_RUNNING ? "Enter, A or a click stops it; the download so far is kept for next time."
                                    : "Enter, A or a click starts it again; the download so far is kept."));
    } else if (st == UL_STOPPED) {
        snprintf(h, sizeof h, "%s", T("Enter, A or a click starts it again; the download so far is kept."));
    } else {
        snprintf(m, sizeof m, T("Version %s is available (you have %s)."), ver, H2N_VERSION);
        snprintf(h, sizeof h, "%s ", m);
        snprintf(h + strlen(h), sizeof h - strlen(h), T("Enter, A or a click downloads it (%.0f MB) while you play "
                 "and puts it in place of this AppImage. Saves and settings stay."), ul_mb());
    }
    return h;
}

static void rows_build(void)
{
    int i;
    s_nrows = 0;
    if (s_has_touch < 1) {
        int n = 0;
        SDL_TouchID *t = SDL_GetTouchDevices(&n);
        SDL_free(t);
        if (n > 0) s_has_touch = 1;
    }
    for (i = 0; i < 16 && TAB_ROWS[s_tab][i]; i++) {
        const char *name = TAB_ROWS[s_tab][i];
        if (!strncmp(name, "mic_", 4) && !kb_voice_on()) continue;
        if (!strcmp(name, "*fullscreen")) {
            if (app_linux_fullscreen(-1) >= 0) s_rows[s_nrows++].kind = R_FULLSCREEN;
        } else if (!strcmp(name, "*gear")) {
            if (s_has_touch == 1) s_rows[s_nrows++].kind = R_GEAR;
        } else {
            int ix = app_menu_setting_index(name);
            if (ix >= 0) {
                s_rows[s_nrows].kind = R_SETTING;
                s_rows[s_nrows++].setting = ix;
            }
        }
    }
    if (s_tab == TAB_CONTROLS) {
        for (i = 0; i < kb_action_count && s_nrows < 60; i++) {
            s_rows[s_nrows].kind = R_KEY;
            s_rows[s_nrows++].setting = i;
        }
        s_rows[s_nrows++].kind = R_KEYS_RESET;
        s_rows[s_nrows++].kind = R_KEYS_CLEAR;
    }
    if (s_tab == TAB_PAD) s_rows[s_nrows++].kind = R_PAD_RESET;
    if (update_row_shown()) s_rows[s_nrows++].kind = R_UPDATE;
    s_rows[s_nrows++].kind = R_CLOSE;
    s_rows[s_nrows++].kind = R_QUIT;
}

static const Text *row_text_en(int r)
{
    static Text key;
    static char help[200];
    if (s_rows[r].kind == R_SETTING) return setting_text(app_menu_setting(s_rows[r].setting, NULL, NULL, NULL, NULL));
    if (s_rows[r].kind == R_FULLSCREEN) return &T_FULLSCREEN;
    if (s_rows[r].kind == R_GEAR) return &T_GEAR;
    if (s_rows[r].kind == R_KEYS_RESET) return &T_KEYS_RESET;
    if (s_rows[r].kind == R_KEYS_CLEAR) return s_clear_armed ? &T_KEYS_CLEAR2 : &T_KEYS_CLEAR;
    if (s_rows[r].kind == R_PAD_RESET) return &T_PAD_RESET;
    if (s_rows[r].kind == R_KEY) {
        const KbAction *a = &kb_actions[s_rows[r].setting];
        key.name = "";      /* row_text compares it */
        key.label = T(a->label);
        if (s_listen)
            snprintf(help, sizeof help, T("Press a key, a mouse button or the wheel for \"%s\". Esc cancels, Delete "
                     "clears the key."), T(a->label));
        else if (s_key_note[0])
            snprintf(help, sizeof help, "%s", s_key_note);
        else
            snprintf(help, sizeof help, T("%s%s%s. Enter or A sets the chosen key (left and right choose one of the "
                     "three), Delete clears it. Mouse buttons and the wheel count while Mouse aim is on."),
                     T(a->section ? a->section : "Keys"), a->dual ? ": " : "", a->dual ? T(a->dual) : "");
        key.help = help;
        return &key;
    }
    if (s_rows[r].kind == R_UPDATE) {
        static Text upd = { "", "Game update", "" };
        upd.help = update_help();
        return &upd;
    }
    return s_rows[r].kind == R_CLOSE ? &T_CLOSE : &T_QUIT;
}

/* the Language row: whether the chosen language has a voice pack (Voices/<Language>, h2_voices.h) */
static const char *voices_help(int lang)
{
    static int have, last = -1;
    static Uint64 at;
    Uint64 now = SDL_GetTicks();
    if (lang != last || now - at > 2000) { last = lang; at = now; have = h2_voices_installed(getenv("H2_DIR"), lang, NULL, 0); }
    if (!lang && have) return NULL;         /* English is the game's own: the row's plain help */
    return T(have ? "Text and campaign voices: you have this language's voice pack. The game changes the next time it starts."
                  : "Text only. The campaign's voices in this language need a voice pack: add one in the Halo 2 Settings app.");
}

/* row r's name and help in the menu's language */
static const Text *row_text(int r)
{
    static Text t;
    const Text *e = row_text_en(r);
    if (!e) return NULL;
    t.name = e->name;
    t.label = T(e->label);
    t.help = T(e->help);
    if (is_hires_row(r) && hires_help()) t.help = hires_help();
    if (!strncmp(e->name, "pad_", 4)) {         /* a button with two actions says so */
        static char note[160];
        int v[H2P_COUNT], i, first = app_menu_setting_index("pad_jump"), other;
        for (i = 0; i < H2P_COUNT; i++) app_menu_setting(first + i, &v[i], NULL, NULL, NULL);
        other = h2_padmap_shared(v, s_rows[r].setting - first);
        if (other >= 0) {
            snprintf(note, sizeof note, T("This button also does: %s."),
                     T(setting_text(app_menu_setting(first + other, NULL, NULL, NULL, NULL))->label));
            t.help = note;
        }
    }
    if (!strcmp(e->name, "language") && voices_help(app_menu_value("language"))) t.help = voices_help(app_menu_value("language"));
    return &t;
}

static void value_text(int r, char *out, size_t n)
{
    int v, lo, hi, step;
    const char *name;
    out[0] = 0;
    if (s_rows[r].kind == R_FULLSCREEN) { snprintf(out, n, "%s", app_linux_fullscreen(-1) > 0 ? T("On") : T("Off")); return; }
    if (s_rows[r].kind == R_GEAR) { snprintf(out, n, "%s", app_menu_value("touch_gear") ? T("On") : T("Off")); return; }
    if (s_rows[r].kind == R_UPDATE) {
        int st = ul_state();
        if (st == UL_RUNNING) ul_short(out, n);
        else snprintf(out, n, "%s", T(st == UL_DONE ? "Restart" : st == UL_FAILED ? "Retry download"
                                      : st == UL_STOPPED ? "Resume download" : "Update"));
        return;
    }
    if (s_rows[r].kind != R_SETTING) return;
    name = app_menu_setting(s_rows[r].setting, &v, &lo, &hi, &step);
    if (!strcmp(name, "hires_textures") && !hires_installed()) {     /* the download's state, short */
        int st = tj_state();
        if (st == TJ_RUNNING) tj_short(out, n);
        else snprintf(out, n, "%s", T(st == TJ_FAILED ? "Retry download" : st == TJ_STOPPED ? "Resume download"
                                      : hires_outdated() ? "Update" : "Download"));
        return;
    }
    if (!strcmp(name, "resolution")) {
        if (v == 1) snprintf(out, n, T("Match display (%.2fx)"), app_menu_match_display_x100() / 100.0);
        else if (v >= 2 && !(v & 1)) snprintf(out, n, "%d.5x", v / 2);     /* 2 = 1.5x, 4 = 2.5x ... */
        else snprintf(out, n, "%dx", v >= 2 ? (v + 1) / 2 : 1);          /* 0 = 1x, 3 = 2x ... 9 = 5x */
    } else if (!strcmp(name, "frame_rate")) {
        if (v == 2) snprintf(out, n, T("Auto (%d fps)"), g_halo2_single_vblank ? 60 : 30);     /* what it plays at now */
        else snprintf(out, n, "%d fps", v ? 60 : 30);
    }
    else if (!strcmp(name, "fov")) snprintf(out, n, "%d\xC2\xB0", v);
    else if (!strcmp(name, "anisotropy")) { if (v < 2) snprintf(out, n, "%s", T("Off")); else snprintf(out, n, "%dx", v); }
    else if (!strcmp(name, "draw_distance") || !strcmp(name, "mouse_sens") || !strcmp(name, "gyro_sens") || !strncmp(name, "vol_", 4)
             || !strcmp(name, "mic_volume"))
        snprintf(out, n, "%d%%", v);
    else if (!strcmp(name, "speakers")) snprintf(out, n, "%s", T(v == 2 ? "5.1 surround" : v ? "Headphones (3D)" : "Stereo"));
    else if (!strcmp(name, "aa")) snprintf(out, n, "%s", v ? "SMAA" : T("Off"));
    else if (!strcmp(name, "widescreen")) {
        static const char *const W[] = { "Off (4:3)", "Auto (monitor)", "16:9", "16:10", "21:9" };
        snprintf(out, n, "%s", v >= 0 && v <= 4 ? T(W[v]) : "?");
    }
    else if (!strcmp(name, "gyro_aim")) snprintf(out, n, "%s", T(v == 2 ? "While zoomed" : v ? "Always" : "Off"));
    else if (!strcmp(name, "pad_sticks")) snprintf(out, n, "%s", T(STICK_NAMES[v % 3]));
    else if (!strncmp(name, "pad_", 4)) snprintf(out, n, "%s", T(PAD_NAMES[v & 15]));
    else if (!strcmp(name, "mic_mode")) snprintf(out, n, "%s", T(v == 2 ? "Push to talk" : v ? "Always on" : "Off"));
    else if (!strcmp(name, "mic_noise")) snprintf(out, n, "%s", T(v == 3 ? "High" : v == 2 ? "Medium" : v ? "Low" : "Off"));
    else if (!strcmp(name, "crouch_toggle")) snprintf(out, n, "%s", T(v ? "Toggle" : "Hold"));
    else if (!strcmp(name, "zoom_hold")) snprintf(out, n, "%s", T(v ? "Hold" : "Toggle"));
    else if (!strcmp(name, "button_prompts")) snprintf(out, n, "%s", v >= 0 && v <= 6 ? T(PROMPT_NAMES[v]) : "?");
    else if (!strcmp(name, "language")) snprintf(out, n, "%s", v >= 0 && v <= 7 ? LANG_NAMES[v] : "?");
    else if (!strcmp(name, "bot_difficulty")) {
        static const char *const D[] = { "Auto", "Easy", "Normal", "Heroic", "Legendary", "Mythic", "Mixed" };
        extern volatile int g_h2_bot_difficulty;
        int m = g_h2_bot_difficulty & 0x3E;
        if (v == 6 && m != 0x3E && (m & (m - 1))) {     /* a list of some levels (a server.ini's): those levels */
            size_t at = 0;
            int i;
            for (i = 1; i <= 5 && at < n; i++)
                if (m & (1 << i)) at += (size_t)snprintf(out + at, n - at, "%s%s", at ? ", " : "", T(D[i]));
        } else snprintf(out, n, "%s", v >= 0 && v <= 6 ? T(D[v]) : "?");
    }
    else if (lo == 0 && hi == 1) snprintf(out, n, "%s", v ? T("On") : T("Off"));
    else snprintf(out, n, "%d", v);
}

/* ---- state (s_lock) ---- */
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static int s_open;              /* the menu shows */
static int s_releasing;         /* closed, the game still held until the pad is let go */
static int s_sel;               /* the selected row */
static int s_quit;              /* a Yes/No prompt shows: 1 quit (No by default), 3 the one-time "allow System Link
                                   through the firewall?" (Yes first); s_quit_yes: Yes selected. (2 was the "share
                                   new shaders?" question: the Linux game shares no shaders, the user, 2026-12-15) */
static int s_quit_yes;
/* 4: "RESTART GAME", asked when the menu closes with a new language (the game's own text takes it only at a start;
 * overlay.c open_restart). YES quits as QUIT GAME does (a campaign saves first), then app_linux.c starts the game
 * again in the same process (linux_menu_restart_wanted). */
static int s_lang_running = -1; /* the language the game started with */
static int s_lang_asked = -1;   /* the language the player already said NO to */
static volatile int s_restart_wanted;
int linux_menu_restart_wanted(void) { return s_restart_wanted; }
static int s_dirty = 1;
static int s_keyboard_style;    /* the prompts show keys (the last input was the keyboard) */
static int s_hold_dir;          /* a held direction (1 up, 2 down, 3 left, 4 right) repeats */
static uint64_t s_hold_next;
static int s_stick_dir;         /* the left stick's direction as a held direction */

/* ---- drawing ---- */
static uint8_t *s_px;
static uint32_t s_w, s_h;
static float s_u;               /* pixels per design unit (the design is 900 x 600) */

#define RGB(r, g, b) ((uint32_t)(r) | ((uint32_t)(g) << 8) | ((uint32_t)(b) << 16))
/* halo_ui.c's colours */
#define C_BG_TOP    RGB(14, 52, 104)
#define C_BG_BOT    RGB(3, 13, 32)
#define C_PANEL     RGB(6, 24, 54)
#define C_EDGE      RGB(38, 92, 156)
#define C_BAND_EDGE RGB(70, 140, 214)
#define C_LIT       RGB(20, 74, 140)
#define C_LIT_EDGE  RGB(130, 206, 255)
#define C_WHITE     RGB(242, 246, 251)
#define C_TEXT      RGB(210, 224, 240)
#define C_DIM       RGB(120, 150, 186)
#define C_CYAN      RGB(130, 206, 255)
#define C_YELLOW    RGB(236, 214, 96)
#define C_HELP_BG   RGB(5, 18, 40)
#define C_HELP_EDGE RGB(26, 56, 96)
#define C_TRACE     RGB(17, 54, 102)

static int U(float v) { return (int)lroundf(v * s_u); }

static void put(int x, int y, uint32_t c, int a)
{
    uint8_t *p;
    if (x < 0 || y < 0 || (uint32_t)x >= s_w || (uint32_t)y >= s_h || a <= 0) return;
    p = s_px + ((size_t)y * s_w + (size_t)x) * 4;
    if (a >= 255) { p[0] = c & 255; p[1] = (c >> 8) & 255; p[2] = (c >> 16) & 255; }
    else {
        p[0] = (uint8_t)(p[0] + (((int)(c & 255) - p[0]) * a) / 255);
        p[1] = (uint8_t)(p[1] + (((int)((c >> 8) & 255) - p[1]) * a) / 255);
        p[2] = (uint8_t)(p[2] + (((int)((c >> 16) & 255) - p[2]) * a) / 255);
    }
    p[3] = 255;
}

static void fill(int x0, int y0, int x1, int y1, uint32_t c)
{
    int x, y;
    for (y = y0; y < y1; y++)
        for (x = x0; x < x1; x++) put(x, y, c, 255);
}

/* a box with its top left and bottom right corners cut (the Halo 2 menus' shape), cut px; edge drawn w px wide */
static int chamfer_in(int x, int y, int x0, int y0, int x1, int y1, int cut)
{
    if (x < x0 || x >= x1 || y < y0 || y >= y1) return 0;
    if ((x - x0) + (y - y0) < cut) return 0;
    if ((x1 - 1 - x) + (y1 - 1 - y) < cut) return 0;
    return 1;
}
static void chamfer(int x0, int y0, int x1, int y1, int cut, uint32_t inside, uint32_t edge, int w)
{
    int x, y;
    for (y = y0; y < y1; y++)
        for (x = x0; x < x1; x++) {
            if (!chamfer_in(x, y, x0, y0, x1, y1, cut)) continue;
            put(x, y, chamfer_in(x, y, x0 + w, y0 + w, x1 - w, y1 - w, cut > w ? cut - w / 2 : 0) ? inside : edge, 255);
        }
}

/* the glyph for code point c (mf_glyphs is sorted by code: Latin-1, then the letters the translations use) */
static const MfGlyph *glyph(unsigned c)
{
    int lo = 0, hi = (int)(sizeof mf_glyphs / sizeof mf_glyphs[0]) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (mf_glyphs[mid].code == c) return &mf_glyphs[mid];
        if (mf_glyphs[mid].code < c) lo = mid + 1;
        else hi = mid - 1;
    }
    return &mf_glyphs['?' - 32];
}

/* the next code point of UTF-8 text (the menu's text and the translations, h2_lang.c, are UTF-8); a stray byte
 * counts as itself */
static unsigned utf8_next(const char **ps)
{
    const unsigned char *s = (const unsigned char *)*ps;
    unsigned c = s[0];
    int n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0, i;
    for (i = 1; i <= n; i++)
        if ((s[i] & 0xC0) != 0x80) { n = 0; break; }
    if (n) {
        c &= 0x3F >> n;
        for (i = 1; i <= n; i++) c = (c << 6) | (s[i] & 0x3F);
    }
    *ps += n + 1;
    return c;
}

/* Chinese, Japanese and Korean letters: a line may break before any of them (they use no spaces) */
static int cjk(unsigned c) { return c >= 0x2E80 && !(c >= 0xFF01 && c <= 0xFF0F); }

/* the text's width at size px (the line's height) */
static float text_w(const char *s, float px)
{
    float w = 0, k = px / MF_PX;
    while (*s) w += glyph(utf8_next(&s))->adv4 * 0.25f * k;
    return w;
}

/* the glyphs scaled from 48 px (CJK: from 32 px, a bitmap pixel is g->q / 2 units): each target pixel averages the
 * source area it covers (a box filter) */
static float text(float x, int top, const char *s, float px, uint32_t c)
{
    float k = px / MF_PX;
    while (*s) {
        const MfGlyph *g = glyph(utf8_next(&s));
        if (g->w && g->h) {
            float kb = k * g->q * 0.5f;                 /* target pixels per bitmap pixel */
            float gx = x + g->x * k, gy = top + g->y * k;
            int tx0 = (int)floorf(gx), ty0 = (int)floorf(gy);
            int tx1 = (int)ceilf(gx + g->w * kb), ty1 = (int)ceilf(gy + g->h * kb);
            int tx, ty;
            const uint8_t *bits = mf_bits + g->off;
            for (ty = ty0; ty < ty1; ty++)
                for (tx = tx0; tx < tx1; tx++) {
                    /* source rectangle of this target pixel */
                    float sx0 = (tx - gx) / kb, sy0 = (ty - gy) / kb, sx1 = (tx + 1 - gx) / kb, sy1 = (ty + 1 - gy) / kb;
                    int ix0 = (int)floorf(sx0), iy0 = (int)floorf(sy0), ix1 = (int)ceilf(sx1), iy1 = (int)ceilf(sy1);
                    float sum = 0, area = 0;
                    int ix, iy;
                    for (iy = iy0; iy < iy1; iy++)
                        for (ix = ix0; ix < ix1; ix++) {
                            float ox = fminf(sx1, ix + 1.0f) - fmaxf(sx0, (float)ix);
                            float oy = fminf(sy1, iy + 1.0f) - fmaxf(sy0, (float)iy);
                            float a;
                            if (ox <= 0 || oy <= 0) continue;
                            a = ox * oy;
                            area += a;
                            if (ix >= 0 && iy >= 0 && ix < g->w && iy < g->h) sum += bits[iy * g->w + ix] * a;
                        }
                    if (area > 0) put(tx, ty, c, (int)(sum / area + 0.5f));
                }
        }
        x += g->adv4 * 0.25f * k;
    }
    return x;
}

/* words wrapped into the width; returns the lines drawn (only counted while s_count_lines) */
static int s_count_lines;
static int text_wrap(int x, int top, int width, const char *s, float px, uint32_t c, int line_h, int max_lines)
{
    char line[512];
    int lines = 0;
    while (*s && lines < max_lines) {
        /* whole letters (UTF-8) until the line is too wide; it breaks at the last space, or before the last CJK
         * letter (those use no spaces) */
        size_t n = 0, brk = 0;
        while (s[n]) {
            const char *p = s + n;
            unsigned cp = utf8_next(&p);
            size_t next = (size_t)(p - s);
            if (next >= sizeof line) break;
            if (cp == ' ') brk = n;
            else if (cjk(cp) && n) brk = n;
            memcpy(line, s, next);
            line[next] = 0;
            if (text_w(line, px) > width && brk) { n = brk; break; }
            n = next;
        }
        memcpy(line, s, n);
        line[n] = 0;
        if (!s_count_lines) text((float)x, top + lines * line_h, line, px, c);
        lines++;
        s += n;
        while (*s == ' ') s++;
    }
    return lines;
}

/* a controller button (a filled circle with its letter) or a key cap; returns the x after it */
static int prompt(int x, int top, int size, const char *pad_letter, uint32_t pad_colour, const char *key,
                  const char *what)
{
    float px = size * 0.62f;
    if (!s_keyboard_style) {
        int r = size / 2, cx = x + r, cy = top + r, xx, yy;
        for (yy = -r; yy <= r; yy++)
            for (xx = -r; xx <= r; xx++) {
                float d = sqrtf((float)(xx * xx + yy * yy));
                if (d <= r) put(cx + xx, cy + yy, pad_colour, d > r - 1 ? (int)((r - d) * 255) : 255);
            }
        text(cx - text_w(pad_letter, px) / 2, top + (int)(size * 0.16f), pad_letter, px, RGB(255, 255, 255));
        x += size;
    } else {
        int w = (int)text_w(key, px) + U(10);
        chamfer(x, top, x + w, top + size, U(3), RGB(20, 40, 70), C_DIM, U(1.5f) > 0 ? U(1.5f) : 1);
        text(x + U(5), top + (int)(size * 0.16f), key, px, C_WHITE);
        x += w;
    }
    x += U(6);
    return (int)text((float)x, top + (int)(size * 0.14f), what, size * 0.66f, C_TEXT) + U(22);
}

/* the hit boxes of the last picture, in its own pixels (the mouse: linux_menu_event) */
#define MAX_VIS 12
static int s_hit_tab[TAB_COUNT][4];
static int s_hit_row_y0[MAX_VIS], s_hit_row_y1[MAX_VIS], s_hit_rows, s_hit_first;
static int s_hit_slot_x[KB_SLOTS][2];
static int s_hit_yes[2][4];     /* the prompt's NO and YES */
static int s_scroll;            /* the first row shown */
/* s_quit 7: Bot difficulty leaves Auto, where the bots stop learning to fight (overlay.c diff_ask): the level asked about */
static int s_diff_ask;
static int s_quit_only;         /* the ESC prompt: only "Quit Halo 2?", no settings behind it */
/* s_quit 5: a server's maps this game lacks (h2_maps.c), alone over the game like the ESC prompt */
static int s_maps_kind;
static char s_maps_title[120], s_maps_msg[800];
/* s_quit 6: the server's map vote (h2_maps.h), alone over the game too; it opens by itself once per vote */
static H2Vote s_vote;
static uint32_t s_vote_seen;
static int s_vote_sel, s_hit_vote[H2_VOTE_MAX][4];
static volatile int s_quitting; /* yes was said: saving the campaign, then the game ends */

/* the Yes/No box (the quit prompt, the firewall question) at bx, by */
static void draw_prompt_box(int bx, int by, int bw, int bh)
{
    int fw = s_quit == 3, rs = s_quit == 4, mp = s_quit == 5, bd = s_quit == 7, big = fw || rs || bd, i;
    const char *q = mp ? s_maps_title : fw ? T("Allow System Link through the firewall?") : rs ? T("RESTART GAME") : bd ? T("BOT DIFFICULTY") : T("Quit Halo 2?");
    chamfer(bx, by, bx + bw, by + bh, U(18), C_PANEL, C_LIT_EDGE, U(2) > 0 ? U(2) : 1);
    {
        float px = (float)U(26), tw = text_w(q, px), room = bw - 2 * U(20);
        if (tw > room) { px *= room / tw; tw = text_w(q, px); }
        text(bx + (bw - tw) / 2, by + U(22), q, px, C_WHITE);
    }
    if (mp) text_wrap(bx + U(30), by + U(66), bw - U(60), s_maps_msg, (float)U(18), C_TEXT, U(24), 6);
    else if (bd)
        text_wrap(bx + U(30), by + U(66), bw - U(60), T("Bots stop learning to fight on a fixed level: their skill does not grow until you go back to Auto. What they have learned is kept. Use this level?"),
                  (float)U(18), C_TEXT, U(25), 4);
    else if (fw) {
        char m[240];
        snprintf(m, sizeof m, T("This PC's firewall (%s) blocks the answers of other machines, so their System Link "
                 "games and servers do not show here. Yes opens UDP port 30740 for the game."), h2_fw_tool());
        text_wrap(bx + U(30), by + U(66), bw - U(60), m, (float)U(17), C_TEXT, U(23), 3);
    } else if (rs) {
        char m[200], ver[32];
        ul_version(ver, sizeof ver);
        if (s_restart_update) snprintf(m, sizeof m, T("Restart Halo 2 now to use version %s?"), ver);
        else snprintf(m, sizeof m, "%s", T("Restart Halo 2 now to use the new language?"));
        text_wrap(bx + U(30), by + U(72), bw - U(60), m, (float)U(20), C_TEXT, U(27), 2);
    } else if (s_quit_only) {
        const char *m = T("A campaign saves first.");
        text(bx + (bw - text_w(m, (float)U(16))) / 2, by + U(58), m, (float)U(16), C_DIM);
    }
    for (i = 0; i < 2; i++) {
        const char *s = mp ? (!i ? T("NOT NOW") : s_maps_kind == H2_MAPS_ASK_DISC ? T("ADD FROM DISC") : T("DOWNLOAD"))
                      : i ? (fw ? T("YES, ALLOW") : T("YES")) : T("NO");
        int w = U(mp ? 220 : big ? 180 : 140), x0 = bx + bw / 2 + (i ? U(20) : -U(20) - w);
        int y0 = by + bh - U(78), on = s_quit_yes == i;
        chamfer(x0, y0, x0 + w, y0 + U(44), U(8), on ? C_LIT : C_HELP_BG, on ? C_LIT_EDGE : C_EDGE,
                U(1.5f) > 0 ? U(1.5f) : 1);
        {
            float px = (float)U(22), tw = text_w(s, px), room = (float)(w - 2 * U(10));
            int top = y0 + U(10);
            if (tw > room) { top += (int)(px * (1 - room / tw) * 0.6f); px *= room / tw; tw = text_w(s, px); }
            text(x0 + (w - tw) / 2, top, s, px, on ? C_YELLOW : C_TEXT);
        }
        s_hit_yes[i][0] = x0; s_hit_yes[i][1] = y0; s_hit_yes[i][2] = x0 + w; s_hit_yes[i][3] = y0 + U(44);
    }
}

/* three cards: the map's picture (the game's own, from the player's files), its name, the game type, the votes */
static uint8_t s_vote_pic[H2_VOTE_MAX][2][H2_PIC_W * H2_PIC_H * 4];     /* [1]: selected */
#define VOTE_CARD 248       /* a card's width, in the menu's units */
#define VOTE_GAP 16
#define VOTE_PIC (VOTE_CARD * H2_PIC_H / H2_PIC_W)
static uint32_t vote_width(int n) { int w = n * VOTE_CARD + (n - 1) * VOTE_GAP + 52; return (uint32_t)(w < 560 ? 560 : w); }
#define VOTE_HEIGHT (74 + VOTE_PIC + 42)
static void text_fit(int x, int y, const char *s, float px, int room, uint32_t c)
{
    float w = text_w(s, px);
    if (w > room) { y += (int)(px * (1 - room / w) * 0.6f); px *= room / w; }
    text(x, y, s, px, c);
}
static void vote_picture(int x0, int y0, int w, int h, const uint8_t *p)
{
    int x, y, k;
    for (y = 0; y < h; y++) {
        float v = (y + 0.5f) * H2_PIC_H / h - 0.5f;
        int j = v < 0 ? 0 : (int)v, j2 = j + 1 < H2_PIC_H ? j + 1 : j;
        float b = v < 0 ? 0 : v - j;
        for (x = 0; x < w; x++) {
            float u = (x + 0.5f) * H2_PIC_W / w - 0.5f, c[3];
            int i = u < 0 ? 0 : (int)u, i2 = i + 1 < H2_PIC_W ? i + 1 : i;
            float a = u < 0 ? 0 : u - i;
            const uint8_t *q = p + (j * H2_PIC_W + i) * 4, *q2 = p + (j * H2_PIC_W + i2) * 4;
            const uint8_t *r = p + (j2 * H2_PIC_W + i) * 4, *r2 = p + (j2 * H2_PIC_W + i2) * 4;
            for (k = 0; k < 3; k++) c[k] = (q[k] * (1 - a) + q2[k] * a) * (1 - b) + (r[k] * (1 - a) + r2[k] * a) * b;
            put(x0 + x, y0 + y, RGB((int)(c[2] + 0.5f), (int)(c[1] + 0.5f), (int)(c[0] + 0.5f)), 255);
        }
    }
}
static void draw_vote_box(int bw, int bh)
{
    char t[128];
    const char *m;
    float px = (float)U(24), tw;
    int i, k, cw = U(VOTE_CARD), ch = U(VOTE_PIC), top = U(74), total = s_vote.total > 0 ? s_vote.total : 1;
    int x0 = (bw - s_vote.n * cw - (s_vote.n - 1) * U(VOTE_GAP)) / 2;
    chamfer(0, 0, bw, bh, U(18), C_PANEL, C_LIT_EDGE, U(2) > 0 ? U(2) : 1);
    snprintf(t, sizeof t, "%s  %d", T("VOTE FOR THE NEXT MAP"), s_vote.secs);
    tw = text_w(t, px);
    if (tw > bw - 2 * U(20)) { px *= (bw - 2 * U(20)) / tw; tw = text_w(t, px); }
    text((bw - tw) / 2, U(18), t, px, C_WHITE);
    fill(U(26), U(56), bw - U(26), U(60), RGB(16, 44, 88));             /* the time left */
    fill(U(26), U(56), U(26) + (bw - 2 * U(26)) * s_vote.secs / total, U(60), s_vote.secs <= 5 ? RGB(247, 148, 29) : RGB(96, 178, 250));
    for (i = 0; i < s_vote.n; i++, x0 += cw + U(VOTE_GAP)) {
        int on = i == s_vote_sel, mine = i == s_vote.mine, x1 = x0 + cw, y1 = top + ch, e = mine || on ? U(3) : U(1);
        uint32_t c = mine ? RGB(247, 200, 60) : on ? RGB(140, 204, 255) : C_EDGE;
        if (e < 1) e = 1;
        vote_picture(x0, top, cw, ch, s_vote_pic[i][on]);
        if (s_vote.lacks[i]) text(x0 + (cw - text_w("?", (float)U(76))) / 2, top + U(42), "?", (float)U(76), RGB(96, 150, 210));
        fill(x1 - U(46), top + U(8), x1 - U(8), top + U(40), s_vote.votes[i] ? RGB(247, 200, 60) : RGB(8, 28, 60));      /* the votes */
        snprintf(t, sizeof t, "%d", s_vote.votes[i]);
        text(x1 - U(27) - text_w(t, (float)U(20)) / 2, top + U(14), t, (float)U(20), s_vote.votes[i] ? RGB(20, 24, 40) : C_TEXT);
        k = y1 - U(30);                                                 /* the text on the picture's dark foot, from the bottom up */
        if (s_vote.lacks[i]) { text_fit(x0 + U(14), k, T("You don't have this map"), (float)U(14), cw - U(26), RGB(255, 168, 60)); k -= U(20); }
        text_fit(x0 + U(14), k, s_vote.type[i], (float)U(15), cw - U(26), RGB(176, 208, 242));
        text_fit(x0 + U(14), k - U(30), s_vote.map[i], (float)U(24), cw - U(26), mine ? C_YELLOW : C_WHITE);
        for (k = 0; k < e; k++) {
            fill(x0 + k, top + k, x1 - k, top + k + 1, c); fill(x0 + k, y1 - k - 1, x1 - k, y1 - k, c);
            fill(x0 + k, top + k, x0 + k + 1, y1 - k, c); fill(x1 - k - 1, top + k, x1 - k, y1 - k, c);
        }
        s_hit_vote[i][0] = x0; s_hit_vote[i][1] = top; s_hit_vote[i][2] = x1; s_hit_vote[i][3] = y1;
    }
    m = s_vote.mine >= 0 ? T("Your vote is in. You can change it until the time is up.") : T("The map with the most votes is played next.");
    px = (float)U(15); tw = text_w(m, px);
    if (tw > bw - 2 * U(20)) { px *= (bw - 2 * U(20)) / tw; tw = text_w(m, px); }
    text((bw - tw) / 2, bh - U(29), m, px, C_DIM);
}

/* the ESC prompt alone: the picture is the box */
static void draw_quit_only(void)
{
    memset(s_px, 0, (size_t)s_w * s_h * 4);
    if (s_quit == 6) { draw_vote_box((int)s_w, (int)s_h); return; }
    draw_prompt_box(0, 0, (int)s_w, (int)s_h);
}

static int visible_rows(void) { return s_nrows < MAX_VIS ? s_nrows : MAX_VIS; }

static void scroll_to_sel(void)
{
    int v = visible_rows();
    if (s_sel < s_scroll) s_scroll = s_sel;
    if (s_sel >= s_scroll + v) s_scroll = s_sel - v + 1;
    if (s_scroll > s_nrows - v) s_scroll = s_nrows - v;
    if (s_scroll < 0) s_scroll = 0;
}

static void draw_menu(void)
{
    int pw = (int)s_w, ph = (int)s_h, r, y, cut = U(30), i;
    int tab_top = U(80), tab_h = U(34);
    int list_top = tab_top + tab_h + U(10), lx = U(46), rx = pw - U(46);
    int vis = visible_rows();
    /* the rows share the room between the tabs and the help box (a gap before CLOSE MENU) */
    int row_h = (ph - U(130) - list_top - U(8)) / (vis ? vis : 1);
    char v[96];
    const Text *t;

    if (s_quit_only) { draw_quit_only(); return; }
    if (row_h > U(40)) row_h = U(40);
    scroll_to_sel();
    memset(s_px, 0, (size_t)s_w * s_h * 4);
    /* the panel: a top-to-bottom gradient inside a bright edge, with faint lines across */
    {
        int ew = U(2.5f) > 1 ? U(2.5f) : 2, x;
        for (y = 0; y < ph; y++) {
            float f = (float)y / (ph - 1);
            uint32_t c = RGB((int)((C_BG_TOP & 255) * (1 - f) + (C_BG_BOT & 255) * f),
                             (int)(((C_BG_TOP >> 8) & 255) * (1 - f) + ((C_BG_BOT >> 8) & 255) * f),
                             (int)(((C_BG_TOP >> 16) & 255) * (1 - f) + ((C_BG_BOT >> 16) & 255) * f));
            for (x = 0; x < pw; x++) {
                if (!chamfer_in(x, y, 0, 0, pw, ph, cut)) continue;
                put(x, y, chamfer_in(x, y, ew, ew, pw - ew, ph - ew, cut - ew / 2) ? c : C_BAND_EDGE, 255);
            }
        }
        for (r = s_scroll; r < s_scroll + vis && r < s_nrows && s_rows[r].kind < R_CLOSE; r++) {     /* one under each row, however high the rows are */
            int yy = list_top + (r - s_scroll + 1) * row_h - U(2);
            fill(U(24), yy, pw - U(24), yy + 1, C_TRACE);
        }
    }

    /* title */
    text((float)U(40), U(22), T("SETTINGS"), (float)U(36), C_WHITE);
    {
        const char *s = "HALO 2 RECOMP";
        text(pw - U(40) - text_w(s, (float)U(18)), U(34), s, (float)U(18), C_DIM);
    }
    fill(U(36), U(72), pw - U(36), U(72) + (U(2) > 0 ? U(2) : 1), C_BAND_EDGE);

    /* tabs */
    {
        int tw = (pw - U(64)) / TAB_COUNT;
        for (i = 0; i < TAB_COUNT; i++) {
            int x0 = U(32) + i * tw + U(3), x1 = U(32) + (i + 1) * tw - U(3), on = i == s_tab;
            float px = (float)U(18), nw = text_w(T(TAB_NAMES[i]), px);
            if (nw > x1 - x0 - U(8)) px *= (x1 - x0 - U(8)) / nw;      /* a long name in another language */
            chamfer(x0, tab_top, x1, tab_top + tab_h, U(8), on ? C_LIT : C_HELP_BG, on ? C_LIT_EDGE : C_EDGE,
                    U(1.5f) > 0 ? U(1.5f) : 1);
            text(x0 + (x1 - x0 - text_w(T(TAB_NAMES[i]), px)) / 2, tab_top + (tab_h - (int)(px * 1.17f)) / 2,
                 T(TAB_NAMES[i]), px, on ? C_YELLOW : C_TEXT);
            s_hit_tab[i][0] = x0; s_hit_tab[i][1] = tab_top; s_hit_tab[i][2] = x1; s_hit_tab[i][3] = tab_top + tab_h;
        }
    }

    /* rows */
    s_hit_first = s_scroll;
    s_hit_rows = 0;
    for (r = s_scroll; r < s_scroll + vis && r < s_nrows; r++) {
        int top = list_top + (r - s_scroll) * row_h + (s_rows[r].kind >= R_CLOSE ? U(8) : 0);
        int sel = r == s_sel && !s_quit;
        float px = row_h * 0.58f > U(21) ? (float)U(21) : row_h * 0.58f;
        int ty = top + (int)((row_h - U(4) - px * 1.17f) / 2);
        int kind = s_rows[r].kind;
        s_hit_row_y0[s_hit_rows] = top; s_hit_row_y1[s_hit_rows++] = top + row_h - U(4);
        t = row_text(r);
        if (sel)
            chamfer(U(32), top, pw - U(32), top + row_h - U(4), U(8), C_LIT, C_LIT_EDGE, U(1.5f) > 0 ? U(1.5f) : 1);
        text((float)lx, ty, t->label, px, kind >= R_KEYS_RESET ? (sel ? C_YELLOW : C_CYAN)
                                                                 : (sel ? C_WHITE : C_TEXT));
        if (kind == R_KEY) {    /* the action's three keys */
            int sw = U(128), gap = U(8), k;
            int x0 = rx - KB_SLOTS * sw - (KB_SLOTS - 1) * gap;
            for (k = 0; k < KB_SLOTS; k++) {
                int a = x0 + k * (sw + gap), on = sel && k == s_col;
                char name[48];
                const char *key = kb_slot(&s_km, s_rows[r].setting, k);
                if (on && s_listen) snprintf(name, sizeof name, "%s", T("press a key"));
                else if (key) kb_display(key, name, sizeof name);
                else snprintf(name, sizeof name, "-");
                chamfer(a, top + U(3), a + sw, top + row_h - U(7), U(5), on ? RGB(30, 96, 170) : C_HELP_BG,
                        on ? C_LIT_EDGE : C_EDGE, U(1) > 0 ? U(1) : 1);
                {
                    float kp = px * 0.86f;
                    while (text_w(name, kp) > sw - U(8) && kp > U(10)) kp -= 1.0f;
                    text(a + (sw - text_w(name, kp)) / 2, top + (int)((row_h - U(4) - kp * 1.17f) / 2), name, kp,
                         on && s_listen ? C_YELLOW : key ? C_WHITE : C_DIM);
                }
                s_hit_slot_x[k][0] = a; s_hit_slot_x[k][1] = a + sw;
            }
            continue;
        }
        value_text(r, v, sizeof v);
        if (v[0]) {
            float w = text_w(v, px);
            float vx = rx - w - (sel ? U(22) : 0);
            text(vx, ty, v, px, sel ? C_WHITE : C_CYAN);
            if (sel) {
                text(vx - U(22), ty, "<", px, C_CYAN);
                text((float)(rx - U(14)), ty, ">", px, C_CYAN);
            }
        }
    }
    if (s_nrows > vis) {    /* where the list is: a bar at the right edge */
        int top = list_top, bot = list_top + vis * row_h, h = bot - top;
        int y0 = top + h * s_scroll / s_nrows, y1 = top + h * (s_scroll + vis) / s_nrows;
        fill(pw - U(30), top, pw - U(27), bot, C_HELP_EDGE);
        fill(pw - U(30), y0, pw - U(27), y1, C_LIT_EDGE);
    }

    /* the help box */
    {
        int top = ph - U(122), bot = ph - U(56);
        chamfer(U(32), top, pw - U(32), bot, U(8), C_HELP_BG, C_HELP_EDGE, U(1.5f) > 0 ? U(1.5f) : 1);
        const char *say;
        int long3;
        t = s_quit ? NULL : row_text(s_sel);
        say = t ? t->help : s_quit == 3 ? (s_quit_yes ? T("Your system asks for your password (a window may open behind the "
                                   "game), then System Link games from other machines show up.") : s_fw_no_help)
                  : "";
        s_count_lines = 1;                      /* more than two lines: three smaller ones */
        long3 = text_wrap(U(46), top, pw - U(92), say, (float)U(17), C_DIM, U(23), 3) > 2;
        s_count_lines = 0;
        if (long3) text_wrap(U(46), top + U(6), pw - U(92), say, 15.0f * s_u, C_DIM, U(18), 3);
        else text_wrap(U(46), top + U(10), pw - U(92), say, (float)U(17), C_DIM, U(23), 2);
    }

    /* the prompts */
    {
        int top = ph - U(44), size = U(26), x = U(40);
        x = prompt(x, top, size, "A", RGB(60, 160, 60), "Enter", s_quit ? T("Select") : T("Change"));
        x = prompt(x, top, size, "B", RGB(190, 50, 40), "Esc", s_quit ? T("Back") : T("Close"));
        if (!s_quit) {
            text((float)x, top + (int)(size * 0.14f), s_keyboard_style ? T("Arrows: move and change   Tab: tabs") :
                 T("D-pad: move and change   LB/RB: tabs"), size * 0.66f, C_DIM);
        }
    }

    /* the quit prompt over the list */
    if (s_quit) {
        int big = s_quit == 3 || s_quit == 4 || s_quit == 7;
        int bw = U(big ? 600 : 440), bh = U(big ? 250 : 170);
        draw_prompt_box((pw - bw) / 2, U(big ? 110 : 160), bw, bh);
    }
}

/* the picture's rows outside the cut corners, as rectangles (the presenter copies only these) */
static void corner_rects(VkrOverlay *o, int cut)
{
    int step = cut / 10 > 2 ? cut / 10 : 2, n = 0, y;
    int pw = (int)o->w, ph = (int)o->h;
    /* top band: rows 0..cut, the left edge moving in from cut to 0 */
    for (y = 0; y < cut && n < VKR_OVERLAY_RECTS - 4; y += step) {
        int y1 = y + step > cut ? cut : y + step;
        o->rect[n][0] = cut - y1 + 1 > 0 ? cut - y1 + 1 : 0; o->rect[n][1] = y; o->rect[n][2] = pw; o->rect[n][3] = y1;
        n++;
    }
    o->rect[n][0] = 0; o->rect[n][1] = cut; o->rect[n][2] = pw; o->rect[n][3] = ph - cut;
    n++;
    for (y = ph - cut; y < ph && n < VKR_OVERLAY_RECTS; y += step) {
        int y1 = y + step > ph ? ph : y + step;
        int dy = y - (ph - cut);    /* 0 at the band's top */
        o->rect[n][0] = 0; o->rect[n][1] = y; o->rect[n][2] = pw - dy; o->rect[n][3] = y1;
        n++;
    }
    o->nrect = n;
}

/* ---- the FPS counter ---- */
static uint8_t *s_fps_px;
static uint32_t s_fps_w, s_fps_h;
static int s_fps_shown = -1;
static uint32_t s_fps_frames;
static uint64_t s_fps_t;

static int fps_setting(void)            /* fps_counter: settings.txt only, no row (app_menu.c) */
{
#ifdef H2_BUGCAPTURE
    if (app_menu_value("show_fps") == 1) return 1;
#endif
    return app_menu_value("fps_counter") == 1;
}

static int fps_overlay(uint32_t sh, VkrOverlay *o)
{
    uint64_t now = SDL_GetTicks();
    uint32_t f = halo2_gpu_flip_count();
    int dirty = 0;
    float k = sh / 800.0f;
    uint32_t w = (uint32_t)(96 * k), h = (uint32_t)(34 * k);
    if (w < 60) w = 60;
    if (h < 22) h = 22;
    if (!s_fps_t) { s_fps_t = now; s_fps_frames = f; }
    if (now - s_fps_t >= 500) {
        int fps = (int)((f - s_fps_frames) * 1000.0 / (double)(now - s_fps_t) + 0.5);
        s_fps_t = now;
        s_fps_frames = f;
        if (fps != s_fps_shown) { s_fps_shown = fps; dirty = 1; }
    }
    if (w != s_fps_w || h != s_fps_h || !s_fps_px) {
        free(s_fps_px);
        s_fps_px = (uint8_t *)malloc((size_t)w * h * 4);
        if (!s_fps_px) return 0;
        s_fps_w = w; s_fps_h = h;
        dirty = 1;
    }
    if (dirty) {
        uint8_t *keep = s_px;
        uint32_t kw = s_w, kh = s_h;
        char t[32];
        s_px = s_fps_px; s_w = w; s_h = h;
        memset(s_px, 0, (size_t)w * h * 4);
        fill(0, 0, (int)w, (int)h, RGB(4, 14, 32));
        fill(0, 0, (int)w, 2, C_BAND_EDGE);
        if (s_fps_shown >= 0) snprintf(t, sizeof t, "%d FPS", s_fps_shown);
        else snprintf(t, sizeof t, "-- FPS");
        text((w - text_w(t, h * 0.6f)) / 2, (int)(h * 0.2f), t, h * 0.6f, s_fps_shown >= 50 ? C_CYAN :
             s_fps_shown >= 28 ? C_WHITE : C_YELLOW);
        s_px = keep; s_w = kw; s_h = kh;
    }
    o->px = s_fps_px; o->w = w; o->h = h; o->pitch = w * 4;
    o->x = (int32_t)(10 * k); o->y = (int32_t)(10 * k);
    o->dirty = dirty;
    o->nrect = 0;
    return 1;
}

/* centred in a panel w wide, smaller when the words of a language need it */
static void text_mid(float w, int top, const char *s, float px, uint32_t c)
{
    float tw = text_w(s, px), room = w - 2 * U(20);
    if (tw > room && tw > 0) { top += (int)(px * (1 - room / tw) * 0.6f); px *= room / tw; tw = text_w(s, px); }
    text((w - tw) / 2, top, s, px, c);
}
/* ---- the first start's shader build (as the PC's "PREPARING SHADERS", overlay.c draw_build) ---- */
static uint8_t *s_bld_px;
static uint32_t s_bld_w, s_bld_h;
static int s_bld_done = -1;
static volatile int s_bld_showing;

static int build_overlay(uint32_t sw, uint32_t sh, VkrOverlay *o)
{
    int done = 0, total = 0, dirty = 0;
    float k;
    uint32_t w, h;
    if (!halo2_shader_build_status(&done, &total)) { s_bld_showing = 0; s_bld_done = -1; return 0; }
    s_bld_showing = 1;
    k = sh / 640.0f;
    if (sw / 960.0f < k) k = sw / 960.0f;
    w = (uint32_t)(560 * k); h = (uint32_t)(220 * k);
    if (w != s_bld_w || h != s_bld_h || !s_bld_px) {
        free(s_bld_px);
        s_bld_px = (uint8_t *)malloc((size_t)w * h * 4);
        if (!s_bld_px) return 0;
        s_bld_w = w; s_bld_h = h;
        dirty = 1;
    }
    if (done != s_bld_done) { s_bld_done = done; dirty = 1; }
    if (dirty) {
        uint8_t *keep = s_px;
        uint32_t kw = s_w, kh = s_h;
        float ku = s_u;
        char line[64];
        int bx0, bx1, by, fillx;
        s_px = s_bld_px; s_w = w; s_h = h; s_u = k;
        memset(s_px, 0, (size_t)w * h * 4);
        chamfer(0, 0, (int)w, (int)h, U(22), C_PANEL, C_BAND_EDGE, U(2) > 1 ? U(2) : 2);
        {
            const char *t = T("PREPARING SHADERS");
            text_mid(w, U(18), t, (float)U(28), C_WHITE);
            t = T("Building shaders so the game plays smoothly.");
            text_mid(w, U(62), t, (float)U(17), C_TEXT);
        }
        bx0 = U(40); bx1 = (int)w - U(40); by = U(96);
        fill(bx0, by, bx1, by + U(22), RGB(16, 44, 86));
        fillx = total > 0 ? bx0 + (int)((double)(bx1 - bx0) * done / total) : bx0;
        fill(bx0, by, fillx, by + U(22), C_CYAN);
        snprintf(line, sizeof line, T("%d of %d"), done, total);
        text_mid(w, U(126), line, (float)U(17), C_WHITE);
        {
            const char *t = T("First start only. B or Esc: play now, the rest builds behind.");
            text_mid(w, (int)h - U(40), t, (float)U(14), C_DIM);
        }
        s_px = keep; s_w = kw; s_h = kh; s_u = ku;
    }
    o->px = s_bld_px; o->w = w; o->h = h; o->pitch = w * 4;
    o->x = (int32_t)(sw - w) / 2; o->y = (int32_t)(sh - h) / 2;
    o->dirty = dirty;
    corner_rects(o, (int)(22 * k));
    return 1;
}

/* ---- the touch gear: a tap shows it for 3 s in the top right corner; a tap on it opens the menu ---- */
static uint64_t s_gear_until;           /* SDL ticks */
static float s_gear_f[4];               /* where it is (tap area, a bit larger), fractions of the window: x0 y0 x1 y1 */
static float s_panel_f[4];              /* the open menu's panel, the same way */
static uint8_t *s_gear_px;
static uint32_t s_gear_sz;

static int gear_overlay(uint32_t sw, uint32_t sh, VkrOverlay *o)
{
    uint32_t g = (uint32_t)(sh * 0.085f), m = (uint32_t)(sh * 0.025f);
    int dirty = 0;
    if (g < 56) g = 56;
    if (g != s_gear_sz || !s_gear_px) {
        free(s_gear_px);
        s_gear_px = (uint8_t *)malloc((size_t)g * g * 4);
        if (!s_gear_px) return 0;
        s_gear_sz = g;
        dirty = 1;
    }
    if (dirty) {
        uint8_t *keep = s_px;
        uint32_t kw = s_w, kh = s_h;
        float ku = s_u, c = (g - 1) / 2.0f, R = g * 0.34f;
        int x, y;
        s_px = s_gear_px; s_w = g; s_h = g; s_u = g / 80.0f;
        memset(s_px, 0, (size_t)g * g * 4);
        chamfer(0, 0, (int)g, (int)g, U(14), C_PANEL, C_BAND_EDGE, U(2) > 1 ? U(2) : 2);
        for (y = 0; y < (int)g; y++)        /* the gear: 8 teeth, a hole, edges smoothed */
            for (x = 0; x < (int)g; x++) {
                float dx = x - c, dy = y - c, r = sqrtf(dx * dx + dy * dy), t = cosf(8.0f * atan2f(dy, dx));
                float k = t < -0.1f ? 0.0f : t > 0.35f ? 1.0f : (t + 0.1f) / 0.45f;
                float outer = R * (0.76f + 0.24f * k), hole = R * 0.36f;
                float a = (outer - r + 0.5f), b = (r - hole + 0.5f);
                if (a > 1) a = 1;
                if (b > 1) b = 1;
                if (a > 0 && b > 0) put(x, y, C_CYAN, (int)(255 * a * b));
            }
        s_px = keep; s_w = kw; s_h = kh; s_u = ku;
    }
    o->px = s_gear_px; o->w = g; o->h = g; o->pitch = g * 4;
    o->x = (int32_t)(sw - g - m); o->y = (int32_t)m;
    o->dirty = dirty;
    corner_rects(o, (int)(14 * g / 80.0f));
    s_gear_f[0] = (o->x - g * 0.3f) / sw; s_gear_f[1] = 0.0f;       /* to the screen's edges: easy to hit */
    s_gear_f[2] = 1.0f; s_gear_f[3] = (o->y + g * 1.3f) / sh;
    return 1;
}

/* ---- the settings hint: once, on the first start (settings_hint), how to open this menu ---- */
static uint64_t s_hint_from, s_hint_until, s_hint_seen;  /* s_hint_seen: the last call (the clock stops between) */
static uint8_t *s_hint_px;
static uint32_t s_hint_w, s_hint_h;
static char s_hint_line[2][240];
extern int g_h2_vista_removed;          /* h2_content.c: 1.2.4's Uplift and District were deleted: said here instead */

static int hint_overlay(uint32_t sw, uint32_t sh, VkrOverlay *o)
{
    uint64_t now = SDL_GetTicks();
    float k = sh / 800.0f;
    uint32_t w, h;
    int dirty = 0;
    static int note_seq, note_on;       /* a map download's line (h2_maps.c) takes the hint's place */
    char line[240];
    if (h2_maps_note(&note_seq, line, sizeof line)) {
        snprintf(s_hint_line[0], sizeof s_hint_line[0], "%s", line);
        s_hint_line[1][0] = 0;
        s_hint_from = s_hint_seen = now;
        s_hint_until = now + 6000;
        note_on = dirty = 1;
    }
    if (!s_hint_from) {         /* the first frame: 10 s in (past the start screens), for 12 s */
        if (getenv("H2_TEST_TOUCH") && getenv("H2_TEST_TOUCH")[0] == '1') s_has_touch = 1;
        if (app_menu_value("settings_hint") != 0 && !g_h2_vista_removed) { s_hint_from = UINT64_MAX; return 0; }
        s_hint_from = now + 10000;
        s_hint_until = s_hint_from + (g_h2_vista_removed ? 20000 : 12000);
    } else if (s_hint_until && now - s_hint_seen > 300) {   /* hidden meanwhile (shader build, menu): not counted */
        s_hint_from += now - s_hint_seen;
        s_hint_until += now - s_hint_seen;
    }
    s_hint_seen = now;
    if (now < s_hint_from || now >= s_hint_until) {
        if (now >= s_hint_until && s_hint_until) {
            s_hint_until = 0;
            if (note_on) { note_on = 0; return 0; }
            if (!g_h2_vista_removed) app_menu_set_value("settings_hint", 1);
            fprintf(stderr, "[MENU] settings hint shown\n");
        }
        return 0;
    }
    if (!s_hint_line[0][0] && g_h2_vista_removed) {
        snprintf(s_hint_line[0], sizeof s_hint_line[0], "%s", T("Uplift and District were made by an older version and have been removed"));
        snprintf(s_hint_line[1], sizeof s_hint_line[1], "%s", T("To play them again, open Halo 2 Settings > EXTRAS with your Halo 2 for Windows Vista disc"));
        dirty = 1;
    } else if (!s_hint_line[0][0]) {
        int pads = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&pads);
        SDL_free(ids);
        snprintf(s_hint_line[0], sizeof s_hint_line[0], "%s", pads > 0 || s_has_touch == 1 ?
                 T("SETTINGS: press VIEW + MENU together (BACK + START)") : T("SETTINGS: press F1"));
        snprintf(s_hint_line[1], sizeof s_hint_line[1], "%s", s_has_touch == 1 && app_menu_value("touch_gear") ?
                 T("or tap the screen, then the gear in the top right corner") :
                 pads > 0 ? T("or F1 on the keyboard") : "");
        dirty = 1;
    }
    {   /* as wide as its text */
        float t0 = text_w(s_hint_line[0], 25 * k), t1 = text_w(s_hint_line[1], 25 * k * 0.85f);
        w = (uint32_t)((t0 > t1 ? t0 : t1) + 64 * k);
    }
    h = (uint32_t)((s_hint_line[1][0] ? 92 : 60) * k);
    if (w > sw) w = sw;
    if (w != s_hint_w || h != s_hint_h || !s_hint_px) {
        free(s_hint_px);
        s_hint_px = (uint8_t *)malloc((size_t)w * h * 4);
        if (!s_hint_px) return 0;
        s_hint_w = w; s_hint_h = h;
        dirty = 1;
    }
    if (dirty) {
        uint8_t *keep = s_px;
        uint32_t kw = s_w, kh = s_h;
        float ku = s_u, px = 25 * k;
        s_px = s_hint_px; s_w = w; s_h = h; s_u = k;
        memset(s_px, 0, (size_t)w * h * 4);
        chamfer(0, 0, (int)w, (int)h, U(14), C_PANEL, C_BAND_EDGE, U(2) > 1 ? U(2) : 2);
        text((w - text_w(s_hint_line[0], px)) / 2, U(16), s_hint_line[0], px, C_WHITE);
        if (s_hint_line[1][0])
            text((w - text_w(s_hint_line[1], px * 0.85f)) / 2, U(54), s_hint_line[1], px * 0.85f, C_TEXT);
        s_px = keep; s_w = kw; s_h = kh; s_u = ku;
    }
    o->px = s_hint_px; o->w = w; o->h = h; o->pitch = w * 4;
    o->x = (int32_t)(sw - w) / 2; o->y = (int32_t)(sh - h - (uint32_t)(70 * k));
    o->dirty = dirty;
    corner_rects(o, (int)(14 * k));
    return 1;
}

/* ---- input, on the main thread ---- */
static void close_menu(void);

/* the maps question answered (s_quit 5) */
static void maps_answer(int yes)
{
    int kind = s_maps_kind;
    h2_maps_answer(kind, yes);
    fprintf(stderr, "[MENU] this server's maps: %s\n", yes ? "yes" : "not now");
    close_menu();
    if (yes && kind == H2_MAPS_ASK_DISC && getenv("APPIMAGE")) {    /* Halo 2 Settings, EXTRAS: beside the game */
        pid_t c = fork();
        if (c == 0) {
            if (fork() == 0) { setsid(); execl(getenv("APPIMAGE"), getenv("APPIMAGE"), "--settings", (char *)NULL); }
            _exit(0);
        }
        if (c > 0) waitpid(c, NULL, 0);
    }
}

/* the player closes the menu (Close, B/Esc, F1, a tap outside): with a new language, ask to restart first */
static void close_menu_player(void)
{
    int lang = app_menu_value("language");
    if (s_open && !s_quit && s_lang_running >= 0 && lang != s_lang_running && lang != s_lang_asked) {
        s_quit = 4;
        s_restart_update = 0;
        s_quit_yes = 1;
        s_lang_asked = lang;            /* NO: not asked again for this language */
        s_dirty = 1;
        fprintf(stderr, "[MENU] restart prompt (language %d, running %d)\n", lang, s_lang_running);
        return;
    }
    close_menu();
}

static void close_menu(void)
{
    s_clear_armed = 0;
    s_open = 0;
    s_quit = 0;
    s_quit_only = 0;
    s_listen = 0;
    s_releasing = 1;            /* the game reads a neutral pad until this press is let go (linux_menu_event) */
    s_hold_dir = 0;
    s_dirty = 1;
}

static int pads_released(void)
{
    int n = 0, i, b;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    int idle = 1;
    for (i = 0; ids && i < n && idle; i++) {
        SDL_Gamepad *gp = SDL_GetGamepadFromID(ids[i]);
        if (!gp) continue;
        for (b = 0; b < SDL_GAMEPAD_BUTTON_COUNT && idle; b++)
            if (SDL_GetGamepadButton(gp, (SDL_GamepadButton)b)) idle = 0;
        if (abs(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX)) > 12000 ||
            abs(SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY)) > 12000 ||
            SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 8000 ||
            SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 8000)
            idle = 0;
    }
    SDL_free(ids);
    return idle;
}

/* the next value of a list (ord, n entries) from v, no wrap */
static int ord_step(const int *ord, int n, int v, int dir)
{
    int i, pos = 0;
    for (i = 0; i < n; i++) if (ord[i] == v) pos = i;
    pos += dir;
    if (pos < 0) pos = 0;
    if (pos >= n) pos = n - 1;
    return ord[pos];
}

/* ---- the key binding rows ---- */
static void keys_load(void)
{
    char root[2048];
    install_root(root, sizeof root);
    kb_load(root, &s_km);
}

static void keys_save(void)
{
    char root[2048];
    install_root(root, sizeof root);
    if (!kb_save(root, &s_km))
        snprintf(s_key_note, sizeof s_key_note, "%s", T("The keys could not be saved (data/keymap.ini)."));
    linux_keys_changed();
}

/* the chosen slot of the selected action takes the key (a Win32 code from the toolkit's SDL keyboard) */
static void key_bind_vk(int vk)
{
    int action = s_rows[s_sel].setting, from;
    const char *name = vk ? kb_name_from_vk(vk) : NULL;
    s_listen = 0;
    s_dirty = 1;
    if (!name) {
        snprintf(s_key_note, sizeof s_key_note, "%s", T("That key cannot be set (F1 opens this menu; Esc is the quit "
                 "prompt). Choose another."));
        return;
    }
    s_key_note[0] = 0;
    from = kb_bind(&s_km, action, s_col, name);
    if (from >= 0 && from != action) {
        char shown[48];
        kb_display(name, shown, sizeof shown);
        snprintf(s_key_note, sizeof s_key_note, T("%s was taken off \"%s\"."), shown, T(kb_actions[from].label));
    }
    keys_save();
    fprintf(stderr, "[MENU] key %s for \"%s\"\n", name, kb_actions[action].label);
}

static void key_clear(void)
{
    kb_clear(&s_km, s_rows[s_sel].setting, s_col);
    s_listen = 0;
    s_key_note[0] = 0;
    keys_save();
    s_dirty = 1;
}

static void keys_reset(void)
{
    char root[2048], p[2200];
    install_root(root, sizeof root);
    snprintf(p, sizeof p, "%s/data/keymap.ini", root);
    unlink(p);
    keys_load();
    linux_keys_changed();
    snprintf(s_key_note, sizeof s_key_note, "%s", T("Every key is back to the defaults."));
    fprintf(stderr, "[MENU] keys reset to the defaults\n");
    s_dirty = 1;
}

/* Clear All: no key on any action, for a player who sets every one (h2_keys.c keeps the menus' own keys working) */
static void keys_clear(void)
{
    s_dirty = 1;
    if (!s_clear_armed) { s_clear_armed = 1; return; }
    s_clear_armed = 0;
    kb_clear_all(&s_km);
    s_key_note[0] = 0;
    keys_save();
    fprintf(stderr, "[MENU] every key cleared\n");
}

static void pad_reset(void)
{
    static const int d[H2P_COUNT] = H2P_DEFAULTS;
    int i, first = app_menu_setting_index("pad_jump");
    for (i = 0; i < H2P_COUNT; i++) app_menu_setting_set(first + i, d[i]);
    s_dirty = 1;
}

static void change(int dir)
{
    Row *row = &s_rows[s_sel];
    if (is_hires_row(s_sel) && !hires_installed()) {
        hires_press();
        s_dirty = 1;
        return;
    }
    if (row->kind == R_SETTING) {
        int v, lo, hi, step;
        const char *name = app_menu_setting(row->setting, &v, &lo, &hi, &step);
        if (!strcmp(name, "resolution") && hi > 1) {
            /* the list: Match display (1, the default), then 1x (0), 2x (3), 3x (5), 4x (7), 5x (9); no wrap (the
             * user, 2026-12-15: whole steps only) */
            static const int ORD[] = { 1, 0, 3, 5, 7, 9 };
            app_menu_setting_set(row->setting, ord_step(ORD, (int)(sizeof ORD / sizeof ORD[0]), v, dir));
            s_dirty = 1;
            return;
        }
        if (!strcmp(name, "anisotropy")) v = ord_step(ANISO_ORDER, 5, v, dir);
        else if (!strcmp(name, "button_prompts")) v = ord_step(PROMPT_ORDER, 7, v, dir);
        else if (!strcmp(name, "mouse_sens") || !strcmp(name, "gyro_sens")) v = ord_step(SENS_ORDER, (int)(sizeof SENS_ORDER / sizeof SENS_ORDER[0]), v, dir);
        else {
            v += dir * step;
            if (hi - lo == 1 || !strncmp(name, "pad_", 4)) v = v > hi ? lo : (v < lo ? hi : v);     /* a switch wraps */
        }
        if (v < lo) v = lo;
        if (v > hi) v = hi;
        if (!strcmp(name, "bot_difficulty") && v && !app_menu_value(name)) {    /* off Auto: only after a YES */
            s_diff_ask = v;
            s_quit = 7;
            s_quit_yes = 0;
            s_dirty = 1;
            fprintf(stderr, "[MENU] bot difficulty %d: asking, the bots stop learning to fight\n", v);
            return;
        }
        app_menu_setting_set(row->setting, v);
    } else if (row->kind == R_FULLSCREEN) {
        app_linux_fullscreen(!(app_linux_fullscreen(-1) > 0));
    } else if (row->kind == R_GEAR) {
        app_menu_set_value("touch_gear", !app_menu_value("touch_gear"));
    } else if (row->kind == R_KEY) {
        s_col += dir;
        if (s_col < 0) s_col = 0;
        if (s_col >= KB_SLOTS) s_col = KB_SLOTS - 1;
    }
    s_dirty = 1;
}

static void switch_tab(int tab)
{
    s_tab = (tab + TAB_COUNT) % TAB_COUNT;
    s_clear_armed = 0;
    rows_build();
    s_sel = 0;
    s_scroll = 0;
    s_col = 0;
    s_listen = 0;
    s_key_note[0] = 0;
    s_dirty = 1;
}

static void *fw_allow_thread(void *arg)
{
    (void)arg;
    h2_fw_allow();
    s_fw_done = 1;
    return NULL;
}

static void fw_answer(int yes)
{
    fprintf(stderr, "[FIREWALL] the player said %s\n", yes ? "yes" : "no");
    close_menu();
    if (yes) {
        pthread_t t;
        /* the password window is the system's: out of full screen while it shows (back when it is done) */
        if (app_linux_fullscreen(-1) == 1 && app_linux_fullscreen(0) == 0) s_fw_refull = 1;
        if (pthread_create(&t, NULL, fw_allow_thread, NULL) == 0) pthread_detach(t);
    } else {
        h2_fw_remember("the player said no in the game");
    }
}

/* ---- quitting: a campaign saves first (overlay.c quit_game_now, #19) ---- */
static int campaign_can_save(void)
{
    const volatile uint8_t *m = (const volatile uint8_t *)g_xbox_mem_offset;
    uint32_t opt;
#ifdef H2_DOWNLOADER
    return 0;                           /* the content downloader: no campaign, other code at these addresses */
#endif
    if (!m) return 0;
    opt = *(const volatile uint32_t *)(m + 0x4F3218u);
    if (!((opt >= 0x10000u && opt < 0x8000000u) || (opt >= 0x80000000u && opt < 0x88000000u))) return 0;
    return *(const volatile int32_t *)(m + opt + 0x08) == 1 &&
           !(*(const volatile int8_t *)(m + opt + 0x0C) >= 2 && *(const volatile int8_t *)(m + opt + 0x0C) <= 5) &&
           !*(const volatile uint8_t *)(m + opt + 0x134);
}

/* the newest write time (ns) of any file under dir (the saved games) */
static int64_t udata_newest(const char *dir, int depth)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    int64_t newest = 0;
    if (!d) return 0;
    while ((de = readdir(d)) != NULL) {
        char p[4096];
        struct stat st;
        int64_t t;
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) t = depth < 8 ? udata_newest(p, depth + 1) : 0;
        else t = (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
        if (t > newest) newest = t;
    }
    closedir(d);
    return newest;
}

static char s_udata[2300];
static int64_t s_udata_start;

static void quit_now(const char *why)
{
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = SDL_EVENT_QUIT;
    fprintf(stderr, "[MENU] quit%s%s\n", why ? ": " : "", why ? why : "");
    SDL_PushEvent(&e);
}

static void *save_quit_thread(void *arg)
{
    int64_t last = s_udata_start;
    uint64_t t0 = SDL_GetTicks(), changed_at = 0;
    const char *why = "the save timed out";
    (void)arg;
    for (;;) {
        int64_t now = udata_newest(s_udata, 0);
        if (now != last) { last = now; changed_at = SDL_GetTicks(); }
        if (changed_at && SDL_GetTicks() - changed_at >= 1000) { why = "the campaign saved"; break; }
        if (!changed_at && SDL_GetTicks() - t0 >= 6000 && !campaign_can_save()) {
            why = "the campaign ended without a write";
            break;
        }
        if (SDL_GetTicks() - t0 >= 15000) break;
        SDL_Delay(100);
    }
    fprintf(stderr, "[MENU] save before quit after %llu ms (%s)\n", (unsigned long long)(SDL_GetTicks() - t0),
            s_udata);
    quit_now(why);
    return NULL;
}

static void quit_game(void)
{
    pthread_t t;
    if (s_quitting) return;
    if (campaign_can_save()) {
        const char *ov = getenv("RECOMP_SAVE_DIR");
        char root[2048];
        install_root(root, sizeof root);
        if (ov && *ov) snprintf(s_udata, sizeof s_udata, "%s/UDATA", ov);
        else snprintf(s_udata, sizeof s_udata, "%s/data/UDATA", root);
        s_udata_start = udata_newest(s_udata, 0);
        s_quitting = 1;
        close_menu();                   /* the game's clock runs again for the save screen */
        *(volatile uint8_t *)((uint8_t *)g_xbox_mem_offset + 0x556E01u) = 1;   /* Save & Quit */
        fprintf(stderr, "[MENU] quit: campaign running, saving first (Save & Quit)\n");
        if (pthread_create(&t, NULL, save_quit_thread, NULL) == 0) { pthread_detach(t); return; }
    }
    quit_now(NULL);
}

static void press(void)
{
    if (s_quit == 3) { fw_answer(s_quit_yes); return; }
    if (s_quit == 5) { maps_answer(s_quit_yes); return; }
    if (s_quit == 6) { h2_vote_cast(s_vote_sel); h2_vote_get(&s_vote); s_dirty = 1; return; }
    if (s_quit == 7) {
        if (s_quit_yes) app_menu_set_value("bot_difficulty", s_diff_ask);
        fprintf(stderr, "[MENU] bot difficulty %d: %s\n", s_diff_ask, s_quit_yes ? "yes" : "no, still auto");
        s_quit = 0;
        s_dirty = 1;
        return;
    }
    if (s_quit == 4) {
        if (s_quit_yes) {
            s_restart_wanted = 1;
            fprintf(stderr, "[MENU] restart confirmed (%s)\n", s_restart_update ? "game update" : "new language");
            s_quit = 0;
            quit_game();
            return;
        }
        close_menu();
        return;
    }
    if (s_quit) {
        if (s_quit_yes) { s_quit = 0; quit_game(); return; }
        if (s_quit_only) close_menu();
        s_quit = 0;
        s_dirty = 1;
        return;
    }
    switch (s_rows[s_sel].kind) {
    case R_CLOSE: close_menu_player(); break;
    case R_QUIT: s_quit = 1; s_quit_yes = 0; s_dirty = 1; break;
    case R_KEY: s_listen = 1; s_key_note[0] = 0; s_dirty = 1; break;
    case R_KEYS_RESET: keys_reset(); break;
    case R_KEYS_CLEAR: keys_clear(); break;
    case R_PAD_RESET: pad_reset(); break;
    case R_UPDATE: update_press(); break;
    default: change(+1); break;
    }
}

static void back(void)
{
    if (s_listen) { s_listen = 0; s_dirty = 1; }
    else if (s_quit == 3) fw_answer(0);
    else if (s_quit == 5) maps_answer(0);
    else if (s_quit == 4) close_menu();
    else if (s_quit && s_quit_only) close_menu();
    else if (s_quit) { s_quit = 0; s_dirty = 1; }
    else close_menu_player();
}

/* dir: 1 up, 2 down, 3 left, 4 right */
static void move(int dir)
{
    if (s_listen) return;
    if (s_quit == 6) {
        s_vote_sel = (s_vote_sel + (dir == 2 || dir == 4 ? 1 : s_vote.n - 1)) % s_vote.n;
        s_dirty = 1;
        return;
    }
    if (s_quit) {
        if (dir == 3 || dir == 4) { s_quit_yes = dir == 4; s_dirty = 1; }
        return;
    }
    if (dir == 1 || dir == 2) s_clear_armed = 0;
    if (dir == 1) { s_sel = (s_sel + s_nrows - 1) % s_nrows; s_key_note[0] = 0; }
    else if (dir == 2) { s_sel = (s_sel + 1) % s_nrows; s_key_note[0] = 0; }
    else change(dir == 3 ? -1 : +1);
    s_dirty = 1;
}

static void hold(int dir)
{
    s_hold_dir = dir;
    if (dir) {
        move(dir);
        s_hold_next = SDL_GetTicks() + 400;
    }
}

/* path was written by anyone and then left alone for one look: 1, once. The first look only takes its time. */
typedef struct { int known; struct timespec seen, last; } FileWatch;
static int same_time(const struct timespec *a, const struct timespec *b) { return a->tv_sec == b->tv_sec && a->tv_nsec == b->tv_nsec; }
static int file_changed(const char *path, FileWatch *w)
{
    struct stat st;
    memset(&st, 0, sizeof st);
    if (stat(path, &st) != 0 && w->known) return 0;
    if (!w->known) { w->known = 1; w->seen = w->last = st.st_mtim; return 0; }
    if (same_time(&st.st_mtim, &w->seen)) return 0;
    if (!same_time(&st.st_mtim, &w->last)) { w->last = st.st_mtim; return 0; }
    w->seen = st.st_mtim;
    return 1;
}

/* The Halo 2 Settings app (settings_app.py) saved while the game runs: its changes are taken, and an open menu shows
 * them, so the menu's next change no longer writes the old values back over them. On the main thread, as every
 * change of a setting; app_linux.c calls it between events. */
void linux_menu_follow_files(void)
{
    static FileWatch set, keys;
    static Uint64 last;
    char root[2048], p[2200];
    Uint64 now = SDL_GetTicks();
    int full, was;
    if (last && now - last < 500) return;
    last = now ? now : 1;
    install_root(root, sizeof root);
    pthread_mutex_lock(&s_lock);
    if (s_lang_running < 0) s_lang_running = app_menu_value("language");   /* the game's start */
    was = full = app_menu_value("fullscreen");
    snprintf(p, sizeof p, "%s/settings.txt", root);
    if (file_changed(p, &set) && app_menu_follow_file()) {
        full = app_menu_value("fullscreen");
        if (s_open) { rows_build(); s_dirty = 1; }
    }
    snprintf(p, sizeof p, "%s/data/keymap.ini", root);
    if (file_changed(p, &keys)) {             /* this menu's own saves come by here too: the same keys again */
        if (s_open && !s_listen) { keys_load(); s_dirty = 1; }
        linux_keys_changed();
        fprintf(stderr, "[MENU] key map read again\n");
    }
    pthread_mutex_unlock(&s_lock);
    if (full != was) app_linux_fullscreen(full);
}

static void open_menu(void)
{
    if (s_open) return;
    keys_load();
    rows_build();
    if (s_lang_running < 0) s_lang_running = app_menu_value("language");   /* the first open: the game's start */
    s_open = 1;
    s_releasing = 0;
    s_quit = 0;
    s_quit_only = 0;
    s_listen = 0;
    s_key_note[0] = 0;
    s_sel = 0;
    s_scroll = 0;
    s_col = 0;
    s_dirty = 1;
    s_stick_dir = 0;
    s_hold_dir = 0;
    s_gear_until = 0;
    app_menu_shown(1);
}

/* the player opened the menu (not one of its one-time questions): the hint did its job */
static void open_menu_player(void)
{
    if (s_hint_until) { s_hint_from = s_hint_seen = SDL_GetTicks(); s_hint_until = s_hint_from + 1; }
    open_menu();
}

/* Esc with the menu closed: the PC's "Quit Halo 2?" (overlay.c open_quit), No first */
static void open_quit_only(void)
{
    open_menu();
    s_quit = 1;
    s_quit_yes = 0;
    s_quit_only = 1;
    fprintf(stderr, "[MENU] quit prompt\n");
}

void app_menu_request(void)
{
    pthread_mutex_lock(&s_lock);
    open_menu_player();
    pthread_mutex_unlock(&s_lock);
}

int linux_menu_open(void) { return s_open; }

/* the one-time firewall question: 1 when it shows now, 0 while the menu or the shader build is up */
static int linux_menu_ask_firewall(void)
{
    int shown = 0;
    pthread_mutex_lock(&s_lock);
    if (!s_open && !s_releasing && !s_bld_showing && !s_quitting) {
        snprintf(s_fw_no_help, sizeof s_fw_no_help, T("Other machines' games will not show. To allow it later, in a "
                 "terminal: %s"), h2_fw_command());
        open_menu();
        s_quit = 3;
        s_quit_yes = 1;
        shown = 1;
        fprintf(stderr, "[FIREWALL] asking the player\n");
    }
    pthread_mutex_unlock(&s_lock);
    return shown;
}

/* 20 s after the start (past the start screens), once: a firewall that drops System Link answers is asked about */
static void *fw_check_thread(void *arg)
{
    (void)arg;
    sleep(20);
    if (!h2_fw_blocked()) return NULL;
    fprintf(stderr, "[FIREWALL] %s is on and may drop System Link answers (UDP 30740); by hand: %s\n",
            h2_fw_tool(), h2_fw_command());
    while (!linux_menu_ask_firewall()) sleep(3);
    return NULL;
}

void linux_menu_firewall_start(void)
{
    pthread_t t;
    if (pthread_create(&t, NULL, fw_check_thread, NULL) == 0) pthread_detach(t);
}

/* where the last picture was (vkr_desktop_overlay): the mouse's place in it */
static int s_pic_x, s_pic_y, s_pic_sw, s_pic_sh;
static int mouse_at(SDL_WindowID id, float mx, float my, int *x, int *y)
{
    SDL_Window *w = SDL_GetWindowFromID(id);
    int ww = 0, wh = 0;
    if (!w || !s_pic_sw || !s_pic_sh) return 0;
    SDL_GetWindowSize(w, &ww, &wh);
    if (ww <= 0 || wh <= 0) return 0;
    *x = (int)(mx / ww * s_pic_sw) - s_pic_x;
    *y = (int)(my / wh * s_pic_sh) - s_pic_y;
    return 1;
}
static int in_box(int x, int y, const int *b) { return x >= b[0] && x < b[2] && y >= b[1] && y < b[3]; }
/* the row under the mouse, -1 for none */
static int row_at(int x, int y)
{
    int i;
    if (x < U(32) || x >= (int)s_w - U(32)) return -1;
    for (i = 0; i < s_hit_rows; i++)
        if (y >= s_hit_row_y0[i] && y < s_hit_row_y1[i]) return s_hit_first + i;
    return -1;
}

/* a mouse event while the menu is open */
static void menu_mouse(const SDL_Event *e)
{
    int x, y, i, r;
    if (e->type == SDL_EVENT_MOUSE_MOTION) {
        if (s_listen || !mouse_at(e->motion.windowID, e->motion.x, e->motion.y, &x, &y)) return;
        s_keyboard_style = 1;
        if (s_quit == 6) {
            for (i = 0; i < s_vote.n; i++)
                if (in_box(x, y, s_hit_vote[i]) && s_vote_sel != i) { s_vote_sel = i; s_dirty = 1; }
            return;
        }
        if (s_quit) {
            for (i = 0; i < 2; i++)
                if (in_box(x, y, s_hit_yes[i]) && s_quit_yes != i) { s_quit_yes = i; s_dirty = 1; }
            return;
        }
        r = row_at(x, y);
        if (r >= 0 && r != s_sel) { s_clear_armed = 0; s_sel = r; s_key_note[0] = 0; s_dirty = 1; }
        return;
    }
    if (e->type == SDL_EVENT_MOUSE_WHEEL) {
        if (s_listen) { key_bind_vk(e->wheel.y > 0 ? 0x0E : 0x0F); return; }
        if (!s_quit && e->wheel.y != 0) move(e->wheel.y > 0 ? 1 : 2);
        return;
    }
    if (e->type != SDL_EVENT_MOUSE_BUTTON_DOWN) return;
    if (s_listen) { key_bind_vk(xbox_InputSdlButtonToVk(e->button.button)); return; }
    if (!mouse_at(e->button.windowID, e->button.x, e->button.y, &x, &y)) return;
    s_keyboard_style = 1;
    if (s_quit == 6) {
        for (i = 0; i < s_vote.n; i++)
            if (in_box(x, y, s_hit_vote[i])) { s_vote_sel = i; press(); return; }
        return;
    }
    if (s_quit) {
        for (i = 0; i < 2; i++)
            if (in_box(x, y, s_hit_yes[i])) { s_quit_yes = i; press(); return; }
        if (s_quit_only && (x < 0 || y < 0 || x >= (int)s_w || y >= (int)s_h)) back();     /* outside the box */
        return;
    }
    if (x < 0 || y < 0 || x >= (int)s_w || y >= (int)s_h) { close_menu_player(); return; } /* outside the panel */
    for (i = 0; i < TAB_COUNT; i++)
        if (in_box(x, y, s_hit_tab[i])) { if (i != s_tab) switch_tab(i); return; }
    r = row_at(x, y);
    if (r < 0) return;
    if (r != s_sel) s_clear_armed = 0;
    s_sel = r;
    s_dirty = 1;
    if (s_rows[r].kind == R_KEY) {
        for (i = 0; i < KB_SLOTS; i++)
            if (x >= s_hit_slot_x[i][0] && x < s_hit_slot_x[i][1]) s_col = i;
        if (e->button.button == SDL_BUTTON_RIGHT) key_clear();
        else { s_listen = 1; s_key_note[0] = 0; }
        return;
    }
    if (e->button.button == SDL_BUTTON_RIGHT) change(-1);
    else if (e->button.button == SDL_BUTTON_LEFT) press();
}

/* a key while a key row listens */
static void listen_key(const SDL_Event *e)
{
    int vk;
    if (e->key.repeat) return;
    if (e->key.key == SDLK_ESCAPE || e->key.key == SDLK_F1) { s_listen = 0; s_dirty = 1; return; }
    if (e->key.key == SDLK_DELETE) { key_clear(); return; }
    vk = xbox_InputSdlKeyToSideVk(e->key.key);
    if (!vk) vk = xbox_InputSdlKeyToVk(e->key.key);
    key_bind_vk(vk);
}

/* An event from the main loop. Returns 1 when the menu took it (the game must not see it). */
int linux_menu_event(const SDL_Event *e)
{
    if (s_fw_done && s_fw_refull) { s_fw_refull = 0; app_linux_fullscreen(1); }
    int took = 0;
    pthread_mutex_lock(&s_lock);
    if (s_bld_showing && !s_open &&
        ((e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && (e->gbutton.button == SDL_GAMEPAD_BUTTON_EAST ||
                                                     e->gbutton.button == SDL_GAMEPAD_BUTTON_START ||
                                                     e->gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH)) ||
         (e->type == SDL_EVENT_KEY_DOWN && (e->key.key == SDLK_ESCAPE || e->key.key == SDLK_RETURN)))) {
        halo2_shader_build_background();       /* play now; the rest builds at idle priority */
        s_bld_showing = 0;
        fprintf(stderr, "[MENU] shader build sent to the background\n");
        took = 1;
    } else if (e->type == SDL_EVENT_FINGER_DOWN) {
        float x = e->tfinger.x, y = e->tfinger.y;
        uint64_t now = SDL_GetTicks();
        if (s_has_touch != 1) { s_has_touch = 1; s_hint_line[0][0] = 0; }
        if (s_open && !s_quit) {
            if (x < s_panel_f[0] || x > s_panel_f[2] || y < s_panel_f[1] || y > s_panel_f[3]) close_menu_player();
        } else if (!s_open && !s_releasing && app_menu_value("touch_gear")) {
            if (now < s_gear_until && x >= s_gear_f[0] && x <= s_gear_f[2] && y >= s_gear_f[1] && y <= s_gear_f[3]) {
                fprintf(stderr, "[MENU] opened by the touch gear\n");
                open_menu_player();
            } else {
                s_gear_until = now + 3000;
            }
        }
        took = 1;
    } else if (e->type == SDL_EVENT_FINGER_UP || e->type == SDL_EVENT_FINGER_MOTION) {
        took = 1;
    } else if (e->type == SDL_EVENT_KEY_DOWN && e->key.key == SDLK_F1 && !e->key.repeat && !s_listen) {
        s_keyboard_style = 1;
        if (s_open) { if (s_quit == 5) maps_answer(0); else if (s_quit == 4) close_menu(); else close_menu_player(); }
        else if (!s_quitting) open_menu_player();
        took = 1;
    } else if (e->type == SDL_EVENT_KEY_DOWN && e->key.key == SDLK_ESCAPE && !s_open) {
        /* the PC's ESC: "Quit Halo 2?" (not while a campaign is saving to quit) */
        if (!e->key.repeat && !s_quitting) {
            s_keyboard_style = 1;
            open_quit_only();
        }
        took = 1;
    } else if (s_open) {
        switch (e->type) {
        case SDL_EVENT_KEY_DOWN:
            s_keyboard_style = 1;
            if (s_listen) { listen_key(e); took = 1; break; }
            switch (e->key.key) {
            case SDLK_UP: case SDLK_W: move(1); break;
            case SDLK_DOWN: case SDLK_S: move(2); break;
            case SDLK_LEFT: case SDLK_A: move(3); break;
            case SDLK_RIGHT: case SDLK_D: move(4); break;
            case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SPACE: case SDLK_Z:
                if (!e->key.repeat) press();
                break;
            case SDLK_ESCAPE: case SDLK_BACKSPACE: case SDLK_X:
                if (!e->key.repeat) back();
                break;
            case SDLK_TAB:
                if (!e->key.repeat && !s_quit) switch_tab(s_tab + ((e->key.mod & SDL_KMOD_SHIFT) ? -1 : 1));
                break;
            case SDLK_Q: case SDLK_PAGEUP:
                if (!e->key.repeat && !s_quit) switch_tab(s_tab - 1);
                break;
            case SDLK_E: case SDLK_PAGEDOWN:
                if (!e->key.repeat && !s_quit) switch_tab(s_tab + 1);
                break;
            case SDLK_DELETE:
                if (!s_quit && s_rows[s_sel].kind == R_KEY) key_clear();
                break;
            default: break;
            }
            took = 1;
            break;
        case SDL_EVENT_KEY_UP:
            took = 1;
            break;
        case SDL_EVENT_MOUSE_MOTION: case SDL_EVENT_MOUSE_WHEEL:
        case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
            menu_mouse(e);
            took = 1;
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            if (s_keyboard_style) { s_keyboard_style = 0; s_dirty = 1; }
            if (s_listen) {     /* a pad sets no keys: B (or Start) stops listening */
                if (e->gbutton.button == SDL_GAMEPAD_BUTTON_EAST || e->gbutton.button == SDL_GAMEPAD_BUTTON_START)
                    back();
                took = 1;
                break;
            }
            switch (e->gbutton.button) {
            case SDL_GAMEPAD_BUTTON_DPAD_UP: hold(1); break;
            case SDL_GAMEPAD_BUTTON_DPAD_DOWN: hold(2); break;
            case SDL_GAMEPAD_BUTTON_DPAD_LEFT: hold(3); break;
            case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: hold(4); break;
            case SDL_GAMEPAD_BUTTON_SOUTH: press(); break;
            case SDL_GAMEPAD_BUTTON_EAST: case SDL_GAMEPAD_BUTTON_START: back(); break;
            case SDL_GAMEPAD_BUTTON_WEST:
                if (!s_quit && s_rows[s_sel].kind == R_KEY) key_clear();
                break;
            case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: if (!s_quit) switch_tab(s_tab - 1); break;
            case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: if (!s_quit) switch_tab(s_tab + 1); break;
            default: break;
            }
            took = 1;
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
            if (e->gbutton.button >= SDL_GAMEPAD_BUTTON_DPAD_UP && e->gbutton.button <= SDL_GAMEPAD_BUTTON_DPAD_RIGHT)
                s_hold_dir = 0;
            took = 1;
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            if (s_listen) { took = 1; break; }
            if (e->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || e->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
                SDL_Gamepad *gp = SDL_GetGamepadFromID(e->gaxis.which);
                int x = gp ? SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX) : 0;
                int y = gp ? SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY) : 0;
                int dir = 0;
                if (abs(y) > 20000 && abs(y) >= abs(x)) dir = y < 0 ? 1 : 2;
                else if (abs(x) > 20000) dir = x < 0 ? 3 : 4;
                else if (abs(x) < 12000 && abs(y) < 12000) dir = 0;
                else dir = s_stick_dir;     /* between the thresholds: as it was */
                if (dir != s_stick_dir) {
                    s_stick_dir = dir;
                    hold(dir);
                }
            }
            took = 1;
            break;
        default: break;
        }
    } else if (s_releasing) {
        if (pads_released()) {
            s_releasing = 0;
            app_menu_shown(0);
        }
    }
    pthread_mutex_unlock(&s_lock);
    return took;
}

/* ---- the pictures, on the presenting thread (vk_output.c) ---- */
int vkr_desktop_overlay(uint32_t sw, uint32_t sh, VkrOverlay *o, int max)
{
    int n = 0;
    static int asked;
    if (!asked) {   /* the game's update check, once, at the first frame (Setup asks GitHub in the background) */
        char root[2048];
        asked = 1;
        install_root(root, sizeof root);
        ul_check(root);
    }
    pthread_mutex_lock(&s_lock);
    if (s_releasing && !s_open) {   /* the pad may be let go with no event (a disconnect): look again */
        static uint64_t next;
        uint64_t now = SDL_GetTicks();
        if (now >= next) {
            next = now + 100;
            if (pads_released()) { s_releasing = 0; app_menu_shown(0); }
        }
    }
    {   /* the first-start shader build holds the game (no intro behind it) until it is done or the player goes on */
        static int held;
        int running = halo2_shader_build_status(NULL, NULL);
        if (running != held) {
            held = running;
            app_menu_hold(running);
        }
    }
    if (s_open && s_quit == 5) {            /* the lobby is over: the question goes with it */
        char t1[120], m1[800];
        if (!h2_maps_ask(t1, sizeof t1, m1, sizeof m1)) close_menu();
    }
    {
        H2Vote v;
        int on = h2_vote_get(&v);
        if (s_open && s_quit == 6) {
            if (!on || v.id != s_vote_seen) close_menu();
            else if (memcmp(&v, &s_vote, sizeof v)) { s_vote = v; s_dirty = 1; }
        } else if (on && v.id != s_vote_seen && !s_open && !s_releasing && !s_bld_showing && !s_quitting) {
            s_vote_seen = v.id;
            s_vote = v;
            s_vote_sel = 0;
            for (int i = 0; i < v.n * 2; i++) h2_vote_card(i / 2, i & 1, s_vote_pic[i / 2][i & 1]);
            open_menu();
            s_quit = 6;
            s_quit_only = 1;
            fprintf(stderr, "[MENU] map vote: %s, %s, %s\n", v.map[0], v.n > 1 ? v.map[1] : "-", v.n > 2 ? v.map[2] : "-");
        }
    }
    if (!s_open && !s_releasing && !s_bld_showing && !s_quitting) {      /* a server's maps this game lacks */
        static uint64_t at;
        if (SDL_GetTicks() - at > 1000) {
            at = SDL_GetTicks();
            if ((s_maps_kind = h2_maps_ask(s_maps_title, sizeof s_maps_title, s_maps_msg, sizeof s_maps_msg)) != 0) {
                open_menu();
                s_quit = 5;
                s_quit_yes = 1;
                s_quit_only = 1;
            }
        }
    }
    if (s_open && s_hold_dir && SDL_GetTicks() >= s_hold_next) {
        move(s_hold_dir);
        s_hold_next = SDL_GetTicks() + 110;
    }
    if (s_open && n < max) {
        /* the panel: 3:2, most of the screen's height, at the window's own pixel size */
        uint32_t ph = (uint32_t)(sh * 0.86f), pw = (uint32_t)(ph * 1.5f);
        float u;
        if (pw > sw * 0.94f) { pw = (uint32_t)(sw * 0.94f); ph = (uint32_t)(pw / 1.5f); }
        if (pw < 300 || ph < 200) { pw = sw; ph = sh; }
        u = ph / 600.0f;
        if (s_quit_only) {      /* the ESC prompt: only its box, over the game */
            pw = (uint32_t)lroundf((s_quit == 6 ? vote_width(s_vote.n) : s_quit == 5 ? 640 : 440) * u);
            ph = (uint32_t)lroundf((s_quit == 6 ? VOTE_HEIGHT : s_quit == 5 ? 300 : 170) * u);
        }
        if (pw != s_w || ph != s_h || !s_px) {
            free(s_px);
            s_px = (uint8_t *)malloc((size_t)pw * ph * 4);
            s_w = pw; s_h = ph;
            s_dirty = 1;
        }
        s_u = u;
        {   /* the game's update: asked once at the start; its row comes (or goes) and follows the download */
            static int last_ust = -1;
            static char ulast[220];
            char now[220] = "";
            int ust = ul_state();
            if (ust == UL_RUNNING) ul_text(now, sizeof now);
            if (ust != last_ust || strcmp(now, ulast)) {
                if (s_open && (last_ust >= UL_AVAILABLE) != (ust >= UL_AVAILABLE)) {
                    int kind = s_sel < s_nrows ? s_rows[s_sel].kind : R_CLOSE, set = s_rows[s_sel].setting, i;
                    rows_build();
                    for (i = 0; i < s_nrows; i++)
                        if (s_rows[i].kind == kind && s_rows[i].setting == set) { s_sel = i; break; }
                }
                last_ust = ust;
                snprintf(ulast, sizeof ulast, "%s", now);
                s_dirty = 1;
            }
        }
        {   /* the texture download moves on: the row and its help follow */
            static int last_st = -1;
            static char last[220];
            char now[220] = "";
            int st = tj_state();
            if (st == TJ_RUNNING) tj_text(now, sizeof now);
            if (st != last_st || strcmp(now, last)) {
                last_st = st;
                snprintf(last, sizeof last, "%s", now);
                s_dirty = 1;
            }
        }
        if (s_px) {
            VkrOverlay *ov = &o[n++];
            if (s_dirty) draw_menu();
            ov->px = s_px; ov->w = pw; ov->h = ph; ov->pitch = pw * 4;
            ov->x = (int32_t)(sw - pw) / 2;
            ov->y = (int32_t)(sh - ph) / 2;
            ov->dirty = s_dirty;
            corner_rects(ov, U(s_quit_only ? 18 : 30));
            s_pic_x = ov->x; s_pic_y = ov->y; s_pic_sw = (int)sw; s_pic_sh = (int)sh;
            s_panel_f[0] = (float)ov->x / sw; s_panel_f[1] = (float)ov->y / sh;
            s_panel_f[2] = (float)(ov->x + (int32_t)pw) / sw; s_panel_f[3] = (float)(ov->y + (int32_t)ph) / sh;
            s_dirty = 0;
        }
    }
    if (!s_open && n < max)
        n += build_overlay(sw, sh, &o[n]);
    else
        s_bld_showing = 0;
    if (!s_open && n < max && app_menu_value("touch_gear") &&
        (SDL_GetTicks() < s_gear_until || (getenv("H2_TEST_TOUCH") && getenv("H2_TEST_TOUCH")[0] == '1')))
        n += gear_overlay(sw, sh, &o[n]);
    if (!s_open && !s_bld_showing && n < max)
        n += hint_overlay(sw, sh, &o[n]);
    if (n < max && fps_setting())
        n += fps_overlay(sh, &o[n]);
    else {
        s_fps_t = 0;
        s_fps_shown = -1;
    }
    pthread_mutex_unlock(&s_lock);
    return n;
}
