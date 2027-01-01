/* app_menu.c - the Android app's settings menu (the PC's F1 menu, overlay.c, as an Android dialog: MainActivity.java
 * draws it). Opened by the system Back button (SDL's AC_BACK key) or a controller's Back held with Start pressed
 * (app_android.c's event loop calls app_menu_request). While it is open the game reads a neutral pad
 * (xbox_input_hold, the toolkit's xinput_device.c), and a single-player campaign is paused with its sound muted,
 * as the PC menu does. Settings: <install>/settings.txt, one name=value a line, applied at start (app_menu_boot) and
 * as they change; the resolution change is made on the game's render thread at its next frame (app_menu_frame). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE             /* clock_gettime in the Linux build (-std=c11) */
#endif
#include <time.h>
#ifdef __ANDROID__
#include <jni.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include "h2_lang.h"      /* h2_tr_set: the menus' text follows the Language setting */
#include "h2_public_servers.h"   /* public_server: the public online servers in Available Games */
#ifdef __ANDROID__
#include <SDL.h>
#else
#include <SDL3/SDL.h>       /* the Linux desktop game (linux-game/) is SDL3 */
#endif

#ifndef JNIEXPORT
#define JNIEXPORT __attribute__((visibility("default")))
#endif

extern volatile int xbox_input_hold;            /* toolkit xinput_device.c */
extern volatile int g_audio_muted;              /* toolkit apu_core.c */
extern ptrdiff_t g_xbox_mem_offset;             /* guest memory */
void xbox_time_pause_begin(void);
void xbox_time_pause_end(void);
extern int g_h2_fov, g_h2_center_crosshair;     /* h2_interp.c */
void halo2_gpu_set_motion_blur(int on);         /* gpu/vk port part5.c */
float gpu_scale_value(void);                    /* gpu/render_scale.c */
int gpu_scale_set_value(float scale);
void halo2_gpu_set_hires(int on);              /* gpu/vk port part2.c: render thread */
void texpack_set_active(int on);                /* gpu/vk/vk_tex_pack.c */

int g_app_cutscene_fill = 1;
int g_app_widescreen = 1;                       /* the picture's shape at this start (app_android.c widescreen_boot; issue #94) */
int g_app_bot;                                  /* h2_bot.c bot_allowed */
extern int g_halo2_single_vblank;               /* linux-server/server_main.c: 1 = 60 fps */                    /* app_android.c halo2_cutscene_view */

#include "h2_padmap.h"
#include "h2_borders.h"
typedef struct { const char *name; int value, lo, hi, step; } Setting;
/* resolution: 0 = 1x (the Xbox's 640x480 made wider), 1 = match the display (its height over 480: a 720-line phone
 * 1.5x). Only these two: a scale above the screen's own draws pixels it cannot show (the Moto G 5G at 2x: 2133x960
 * for a 1600x720 screen, 78% more pixels for the same picture; user, 2026-12-14). settings.txt of older builds kept
 * the scale x100: 100 reads as 1x, more as match display.
 * The desktop (Linux) also has 2..9 = 1.5x..5x in half steps (the user, 2026-12-14: up to 5x for strong GPUs; a
 * GTX 980M held 60 fps at 4x with the GPU a third busy). The menu lists Match display first (linux_menu.c). */
/* frame_rate: 0 = 30 fps (the game's own), 1 = 60 (a frame every vblank; smooth motion, h2_interp.c, moves the
 * in-between frames). Retroid Pocket 5 (Adreno 650) held 60 at 2.25x with the GPU half busy; slower phones stay 30. */
/* share_shaders: 1 = new shaders this device builds are posted to the project's form (ShaderShare.java), asked once
 * (share_asked, saved but not a menu row: S_COUNT counts the rows, S_ALL what settings.txt keeps). */
/* show_fps: the frame rate in the top left corner (MainActivity's text over the game, from nativeFrameCount).
 * bot: the companion bot drives this device's player (h2_bot.c, bot_allowed reads g_app_bot); on writes
 * data/bot.txt with the order "auto" when there is none. env.txt's H2_BOT sets it at the start (a test). */
/* language (issue #31): the game's text, as the PC's Language setting (h2_lang.h's order: 0 English, 1 Japanese,
 * 2 German, 3 French, 4 Spanish, 5 Italian, 6 Korean, 7 Chinese). Halo 2 reads the console's language at its start,
 * which the toolkit answers from RECOMP_XC_LANGUAGE (the Xbox number, the index + 1), so a change applies at the
 * next start. A RECOMP_XC_LANGUAGE in env.txt (a test) wins. The voices are the disc's own. */
/* touch_controls (the user, 2026-12-15): the on-screen controls (MainActivity's TouchPad, app_touch.c) on or off;
 * on, they still step aside while a controller is used and come back at the next touch. touch_opacity 10-100 %,
 * touch_size 60-160 %, touch_look: how far a look finger turns the view (100 = 0.25 degrees per dp),
 * touch_double_tap: a double tap on the aiming side fires too, beside the Fire button (issue #54). Android only:
 * the desktop's menu (linux_menu.c) stops at S_TOUCH. */
/* touch_gear, settings_hint (the user, 2026-12-15; the Linux game, linux_menu.c, kept but not rows here): a tap on a
 * touchscreen shows a gear that opens the menu (its own row in the Linux menu when there is a touchscreen); the
 * "how to open the settings" hint was shown once. */
enum { S_RES, S_FPS, S_SHOWFPS, S_HIRES, S_FOV, S_CROSS, S_BLUR, S_CUT, S_BOT, S_SHARE, S_LANG, S_PUBLIC,
       S_TOUCH, S_TOUCH_ALPHA, S_TOUCH_SIZE, S_TOUCH_LOOK, S_TOUCH_TAP,
       S_GYRO, S_GSENS, S_GINVX, S_GINVY, S_WIDE, S_BORDERS, S_COUNT, S_ASKED = S_COUNT, S_RATELOW, S_RATEKNOWN, S_GEAR, S_HINT,
       S_MOUSE, S_MSENS, S_MINV, S_DRAW, S_PROMPTS, S_SMOOTH, S_ANISO,
       S_SPEAKERS, S_REVERB, S_VMASTER, S_VMUSIC, S_VDIALOGUE, S_VEFFECTS, S_VAMBIENT, S_VIBRATION, S_CROUCH, S_ZOOM,
       S_FULL, S_KAI, S_CONSOLES, S_VSYNC, S_AA, S_COOP, S_BOTDIFF, S_FPSCOUNTER,
       S_MIC, S_MICVOL, S_MICAUTO, S_MICNOISE, S_MICECHO,
       S_PAD, S_PADLAST = S_PAD + H2P_COUNT - 1, S_ALL };
/* pad_*: the player's own controller buttons, in h2_padmap.h's order (the PC's CONTROLLER tab) */
/* mic_*: the microphone (voice chat; the user, 2026-12-28): off until the player turns it on, 1 always on, 2 push to
 * talk (toolkit usb_xblc.c). */
/* fps_counter: the frame rate in a player build, only by editing settings.txt with the game closed: not a row anywhere
 * (the user, 2026-12-29). Not show_fps, which the menus of 1.2.6 and older may have left on. */
/* systemlink_coop: System Link campaign co-op, on as in the Windows build (h2_coop.c); not a row anywhere */
/* fullscreen, xlinkkai, syslink_consoles (the user, 2026-12-22: the Halo 2 Settings app, settings_app.py; the Linux
 * game only, not rows here): read once at the start (app_menu_saved, app_linux.c). */
/* vibration (the user, 2026-12-17; the PC's Controller vibration, #36): 0 keeps every pad still
 * (overrides/xinput_device.c g_h2_vibration_off, which the Linux game builds too). */
/* The Linux game's AUDIO tab (the user, 2026-12-17; the PC's AUDIO tab, settings_table.json): speakers (0 stereo,
 * 1 headphones 3D, 2 5.1: apu_sdl3.c), reverb (the room reverb, apu_out.c), and the
 * volumes in percent: master, music, dialogue, effects, ambient (the game's sound classes, h2_audio.c). Applied
 * through h2_audio_apply as on the PC; speakers' front/back panning takes the game's next start. Android keeps
 * them at these defaults (no h2_audio.c there). */
/* The Linux game's rows of the PC's F1 menu (the user, 2026-12-15: "match the Windows version"; kept but not
 * Android rows, linux_menu.c lists them by name): mouse_aim, mouse_sens (percent), mouse_invert (linux_mouse.c, as
 * h2_mouse.c), draw_distance (percent, h2_draw_distance.c), button_prompts (h2_buttons.c: 0 match device, 1 Xbox,
 * 2 PS4, 5 PS5, 3 Switch Pro, 6 Joy-Con, 4 keyboard), smooth_motion (h2_interp.c), anisotropy (1 off, 2-16x: the
 * renderer's mip chains, set between frames). Mouse aim is on by default here: the Windows key map's fire button
 * is the left mouse button, which counts only while mouse aim is on. */
static Setting s_set[S_ALL] = {
#ifdef __ANDROID__
    { "resolution", 0, 0, 1, 1 },
#else
    { "resolution", 1, 0, 9, 1 },       /* the desktop (Steam Deck 1280x800 -> 1.67x): match the display */
#endif
    { "frame_rate", 2, 0, 2, 1 },       /* 2 Auto: 60, or 30 where 60 cannot be held (auto_rate) */
    { "show_fps", 0, 0, 1, 1 },
    { "hires_textures", 1, 0, 1, 1 },
    { "fov", 70, 60, 120, 5 },
    { "center_crosshair", 1, 0, 1, 1 },
    { "motion_blur", 0, 0, 1, 1 },
    { "cutscene_fill", 1, 0, 1, 1 },
    { "bot", 0, 0, 1, 1 },
    { "share_shaders", 0, 0, 1, 1 },
    { "language", 0, 0, 7, 1 },
    { "public_server", 1, 0, 1, 1 },
    { "touch_controls", 1, 0, 1, 1 },
    { "touch_opacity", 50, 10, 100, 10 },
    { "touch_size", 100, 60, 160, 10 },
    { "touch_look", 100, 25, 300, 25 },
    { "touch_double_tap", 0, 0, 1, 1 },
    { "gyro_aim", 0, 0, 2, 1 },         /* gyro aiming (src/h2_gyro.c, issue #56): 0 off, 1 always, 2 while zoomed */
    { "gyro_sens", 100, 25, 500, 25 },
    { "gyro_invert_x", 0, 0, 1, 1 },
    { "gyro_invert_y", 0, 0, 1, 1 },
    { "widescreen", 1, 0, 4, 1 },       /* the next start: 0 4:3, 1 the monitor's shape, 2 16:9, 3 16:10, 4 21:9 */
    { "borders", 1, 0, 1, 1 },          /* a picture in place of the black bars (h2_borders.c) */
    { "share_asked", 0, 0, 1, 1 },
    { "auto_rate_low", 0, 0, 1, 1 },    /* Auto found this device cannot hold 60 fps */
    { "auto_rate_known", 0, 0, 1, 1 },  /* 0: settings from a build without Auto, where 0 was only the default */
    { "touch_gear", 1, 0, 1, 1 },
    { "settings_hint", 0, 0, 1, 1 },
    { "mouse_aim", 1, 0, 1, 1 },
    { "mouse_sens", 100, 25, 500, 25 },
    { "mouse_invert", 0, 0, 1, 1 },
    { "draw_distance", 100, 100, 300, 50 },
    { "button_prompts", 0, 0, 7, 1 },
    { "smooth_motion", 1, 0, 1, 1 },
    { "anisotropy", 1, 1, 16, 1 },
    { "speakers", 0, 0, 2, 1 },
    { "reverb", 1, 0, 1, 1 },
    { "vol_master", 100, 0, 100, 10 },
    { "vol_music", 100, 0, 100, 10 },
    { "vol_dialogue", 100, 0, 100, 10 },
    { "vol_effects", 100, 0, 100, 10 },
    { "vol_ambient", 100, 0, 100, 10 },
    { "vibration", 1, 0, 1, 1 },
    { "crouch_toggle", 0, 0, 1, 1 },    /* the keyboard's crouch keys: 0 hold, 1 toggle (h2_keys.c) */
    { "zoom_hold", 0, 0, 1, 1 },        /* the keyboard's zoom keys: 0 step in (Halo 2), 1 zoom while held */
    { "fullscreen", 1, 0, 1, 1 },
    { "xlinkkai", 1, 0, 1, 1 },         /* used only while XLink Kai runs on this PC */
    { "syslink_consoles", 0, 0, 1, 1 }, /* System Link with real Xbox consoles and xemu (issue #47) */
    { "vsync", 1, 0, 1, 1 },            /* vk_output.c */
    { "aa", 0, 0, 1, 1 },               /* 1 SMAA (vk_smaa.c) */
    { "systemlink_coop", 1, 0, 1, 1 },
    { "bot_difficulty", 0, 0, 6, 1 },  /* the PC's Bot difficulty (h2_bot.c): 0 auto, 1 easy .. 5 mythic, 6 mixed */
    { "fps_counter", 0, 0, 1, 1 },
    { "mic_mode", 0, 0, 2, 1 },
    { "mic_volume", 100, 25, 300, 25 },
    { "mic_auto", 1, 0, 1, 1 },
    { "mic_noise", 2, 0, 3, 1 },
    { "mic_echo", 1, 0, 1, 1 },         /* Android only: the phone takes its own sound out */
    { "pad_jump", 0, 0, 15, 1 },
    { "pad_melee", 1, 0, 15, 1 },
    { "pad_action", 2, 0, 15, 1 },
    { "pad_switch", 3, 0, 15, 1 },
    { "pad_grenade_type", 4, 0, 15, 1 },
    { "pad_light", 5, 0, 15, 1 },
    { "pad_fire", 7, 0, 15, 1 },
    { "pad_grenade", 6, 0, 15, 1 },
    { "pad_crouch", 8, 0, 15, 1 },
    { "pad_zoom", 9, 0, 15, 1 },
    { "pad_score", 14, 0, 15, 1 },
    { "pad_pause", 15, 0, 15, 1 },
    { "pad_sticks", 0, 0, 2, 1 },
};
#ifndef __ANDROID__
int app_menu_value(const char *name);
#endif
#include "h2_gyro.h"
void vkr_output_set_scale(float scale);         /* gpu/vk/vk_output.c */
static volatile int s_res_pending;              /* scale x100000, 0 = none: made by app_menu_frame */
static volatile int s_hires_pending;            /* 1 off, 2 on: made by app_menu_frame */
static volatile int s_aniso_pending;            /* the anisotropic filter to set, 1 off .. 16 (app_menu_flip) */
void h2_bot_difficulty_set(int mask);           /* h2_bot.c */
int h2_bot_difficulty_of_choice(int v);
extern int g_h2_button_prompts;                 /* h2_buttons.c (Android too: issue #53) */
#ifndef __ANDROID__
extern int g_h2_draw_distance;                  /* h2_draw_distance.c */
void h2_interp_set_enabled(int on);             /* h2_interp.c */
void vkr_set_vsync(int on);                     /* gpu/vk/vk_output.c */
void halo2_gpu_set_smaa(int on);                /* gpu/vk port part2.c */
void halo2_gpu_set_aniso(int level);            /* gpu/vk port part2.c: render thread */
void linux_mouse_apply(int on, int sens, int invert);  /* linux-game/linux_mouse.c */
#include "settings.h"                           /* Halo2Settings: h2_audio_apply's fields */
void h2_audio_apply(const Halo2Settings *s, int at_start);     /* h2_audio.c */
extern volatile int g_h2_vibration_off;         /* overrides/xinput_device.c */
#endif
static volatile int s_open, s_paused;
static volatile int s_hold;                     /* the first-start shader build holds the game (app_menu_hold) */

/* The Bot row is for testing (the user, 2026-12-14): in the menu only when env.txt has H2_BOT (any value) or
 * H2_TEST_MENU=1. Otherwise the bot stays off, also when an earlier test build saved bot=1. */
static int bot_row_shown(void)
{
    const char *b = getenv("H2_BOT"), *t = getenv("H2_TEST_MENU");
    return (b && *b) || (t && t[0] == '1');
}

static int settings_path(char *out, size_t n)
{
    const char *d = getenv("H2_DIR");
    int w;
    if (!d || !*d) return 0;
    w = snprintf(out, n, "%s/settings.txt", d);
    return w > 0 && (size_t)w < n;
}

#ifndef __ANDROID__
static int s_file[S_ALL];               /* settings.txt as the game last read or wrote it (app_menu_follow_file) */
#endif

static void settings_save(void)
{
    char p[1024], tmp[1100];
    FILE *f;
    int i;
    if (!settings_path(p, sizeof p)) return;
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    if (!(f = fopen(tmp, "w"))) return;
    for (i = 0; i < S_ALL; i++)
        fprintf(f, "%s=%d\n", s_set[i].name, s_set[i].value);
    if (fclose(f) == 0) rename(tmp, p);
    else remove(tmp);
#ifndef __ANDROID__
    for (i = 0; i < S_ALL; i++) s_file[i] = s_set[i].value;
#endif
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* settings.txt's values into v, one for each setting (one it does not name stays as it is); 0 without the file */
static int settings_read(int *v)
{
    char p[1024], line[256];
    FILE *f;
    int i;
    if (!settings_path(p, sizeof p) || !(f = fopen(p, "r"))) return 0;
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        for (i = 0; i < S_ALL; i++)
            if (!strcmp(line, s_set[i].name)) {
                int n = atoi(eq + 1);
                if (i == S_RES && n >= 100) n = n > 100;    /* an older build's scale x100 */
#ifndef __ANDROID__
                if (i == S_RES && n >= 2 && !(n & 1)) n++;  /* an older build's half step (1.5x..4.5x): the next whole */
#endif
                v[i] = clampi(n, s_set[i].lo, s_set[i].hi);
            }
    }
    fclose(f);
    return 1;
}

/* The "Server address" setting: one line in <H2_DIR>/data/server_address.txt (host[:port], several with commas) */
void nvlink_set_extra_peers(const char *peers);  /* toolkit nvnet_link.c */
void nvlink_set_public_peers(const char *peers); /* toolkit nvnet_link.c */
static int server_address_path(char *out, size_t n)
{
    const char *d = getenv("H2_DIR");
    int w;
    if (!d || !*d) return 0;
    w = snprintf(out, n, "%s/data/server_address.txt", d);
    return w > 0 && (size_t)w < n;
}
static int server_address_read(char *out, size_t n)
{
    char p[1100];
    FILE *f;
    size_t k;
    out[0] = 0;
    if (!server_address_path(p, sizeof p) || !(f = fopen(p, "r"))) return 0;
    if (!fgets(out, (int)n, f)) out[0] = 0;
    fclose(f);
    k = strlen(out);
    while (k && (out[k - 1] == '\n' || out[k - 1] == '\r' || out[k - 1] == ' ')) out[--k] = 0;
    return 1;
}

/* The scale that matches the display: its shorter side (the game runs landscape) over the game's 480 lines, 1x at
 * least and 3.5x at most (a 1600-line tablet; the automatic resolution steps down where that is too much). Exact, so
 * the picture has the display's own lines: in whole hundredths an 800-line screen got 797 of them, stretched to 800
 * (until 2026-12-26). */
static double match_display(void)
{
    int h;
#ifdef __ANDROID__
    SDL_DisplayMode m;
    if (SDL_GetDesktopDisplayMode(0, &m) != 0 || m.w <= 0 || m.h <= 0) return 1.0;
    h = m.w < m.h ? m.w : m.h;
#else
    /* the desktop: the game window's display (a window smaller than the display still gets the display's
     * sharpness; the presenter scales the frame into the window) */
    const SDL_DisplayMode *m = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
    if (!m || m->w <= 0 || m->h <= 0) return 1.0;
    h = m->w < m->h ? m->w : m->h;
    {   /* H2_MATCH_X100=<scale x100> (test): what "match display" means, whatever the display */
        const char *e = getenv("H2_MATCH_X100");
        if (e && atoi(e) >= 100) return clampi(atoi(e), 100, 500) / 100.0;
    }
#endif
#ifdef __ANDROID__
    return clampi(h, 480, 1680) / 480.0;
#else
    return clampi(h, 480, 2400) / 480.0;    /* a 4K screen: 4.5x */
#endif
}
static double res_scale(int v) { return v >= 2 ? 1.0 + (v - 1) * 0.5 : v ? match_display() : 1.0; }

void xbox_mic_set(int mode, int volume, int auto_level, int noise, int echo);      /* toolkit usb_xblc.c */
static void apply(int id, int boot)
{
    int v = s_set[id].value;
    switch (id) {
    case S_RES:
        if (!boot) s_res_pending = (int)(res_scale(v) * 100000.0 + 0.5);
#ifndef __ANDROID__
        if (!boot && s_set[S_FPS].value == 2 && s_set[S_RATELOW].value) apply(S_FPS, 0);    /* another load: judge afresh */
#endif
        break;
    case S_HIRES:
        if (boot) texpack_set_active(v);        /* before the first texture */
        else s_hires_pending = v ? 2 : 1;
        break;
    case S_FPS:
        if (!boot) s_set[S_RATELOW].value = 0;  /* chosen again: Auto judges afresh */
        g_halo2_single_vblank = v == 1 || (v == 2 && !s_set[S_RATELOW].value);  /* at the next frame, as the PC's */
        if (!boot) fprintf(stderr, "[MENU] frame rate %s\n", v == 2 ? "Auto" : v ? "60 fps" : "30 fps");
        break;
    case S_FOV: g_h2_fov = v; break;
    case S_CROSS: g_h2_center_crosshair = v; break;
    case S_BLUR: halo2_gpu_set_motion_blur(v); break;
    case S_CUT: g_app_cutscene_fill = v; break;
    case S_BORDERS:
        if (boot) h2_borders_boot(getenv("H2_DIR"));
        h2_borders_set(v);
        break;
    case S_WIDE:
        if (boot) g_app_widescreen = v;
        else fprintf(stderr, "[MENU] widescreen %d: from the next start\n", v);
        break;
    case S_LANG:
        h2_tr_set(v);                           /* the menu's own text: at once */
        if (boot) {
            char n[4];
            snprintf(n, sizeof n, "%d", v + 1);
            if (!getenv("RECOMP_XC_LANGUAGE")) setenv("RECOMP_XC_LANGUAGE", n, 1);
            fprintf(stderr, "[MENU] language %d (console language %s)\n", v, getenv("RECOMP_XC_LANGUAGE"));
            {
                extern int h2_voices_boot(int lang);
                h2_voices_boot(v);              /* Voices/<language>: the campaign's voices (src/h2_voices.h) */
            }
        } else {
            fprintf(stderr, "[MENU] language %d: the menu now, the game's text from the next start\n", v);
        }
        break;
    case S_PUBLIC:      /* h2_public_servers.h: listed from the next rescan (nvnet_link.c); the app is never a server */
        {
            char list[256];
            if (v && h2_public_servers_get(list, sizeof list)) {
                nvlink_set_public_peers(list);  /* it keeps its own copy */
                h2_public_servers_wipe(list, sizeof list);
            } else
                nvlink_set_public_peers(NULL);
        }
        break;
    case S_BOT:
        if (v) {    /* the order file the bot reads (bot_path: <H2_DIR>/data/bot.txt); kept when there is one */
            char p[1100];
            const char *d = getenv("H2_DIR");
            FILE *f;
            if (d && *d) {
                snprintf(p, sizeof p, "%s/data/bot.txt", d);
                if (!(f = fopen(p, "r")) && (f = fopen(p, "w")) != NULL) fputs("auto\n", f);
                if (f) fclose(f);
            }
        }
        g_app_bot = v;
        if (!boot) fprintf(stderr, "[MENU] bot %s\n", v ? "on (drives this player)" : "off");
        break;
    case S_GYRO: case S_GSENS: case S_GINVX: case S_GINVY:
        h2_gyro_apply(s_set[S_GYRO].value, s_set[S_GSENS].value, s_set[S_GINVX].value, s_set[S_GINVY].value);
        break;
    case S_MIC: case S_MICVOL: case S_MICAUTO: case S_MICNOISE: case S_MICECHO:
        xbox_mic_set(s_set[S_MIC].value, s_set[S_MICVOL].value, s_set[S_MICAUTO].value, s_set[S_MICNOISE].value,
                     s_set[S_MICECHO].value);
        break;
    case S_PADLAST: default:
        if (id >= S_PAD && id <= S_PADLAST && (!boot || id == S_PADLAST)) {     /* at the start once, the last of them */
            int b[H2P_COUNT], i;
            for (i = 0; i < H2P_COUNT; i++) b[i] = s_set[S_PAD + i].value;
            h2_padmap_apply(b);
        }
        break;
    case S_BOTDIFF: h2_bot_difficulty_set(h2_bot_difficulty_of_choice(v)); break;
    case S_PROMPTS: g_h2_button_prompts = v; break;     /* the next icon drawn is in the new style (h2_buttons.c) */
#ifndef __ANDROID__
    case S_MOUSE: case S_MSENS: case S_MINV:
        linux_mouse_apply(s_set[S_MOUSE].value, s_set[S_MSENS].value, s_set[S_MINV].value);
        break;
    case S_DRAW: g_h2_draw_distance = v; break;
    case S_SMOOTH: h2_interp_set_enabled(v); break;
    case S_SPEAKERS: case S_REVERB: case S_VMASTER: case S_VMUSIC: case S_VDIALOGUE: case S_VEFFECTS: case S_VAMBIENT:
        if (!boot || id == S_VAMBIENT) {        /* at the start once, the last of them: every value read */
            Halo2Settings a;
            memset(&a, 0, sizeof a);
            a.speakers = s_set[S_SPEAKERS].value;
            a.reverb = s_set[S_REVERB].value;
            a.vol_master = s_set[S_VMASTER].value;
            a.vol_music = s_set[S_VMUSIC].value;
            a.vol_dialogue = s_set[S_VDIALOGUE].value;
            a.vol_effects = s_set[S_VEFFECTS].value;
            a.vol_ambient = s_set[S_VAMBIENT].value;
            h2_audio_apply(&a, boot);
        }
        break;
    case S_VIBRATION: g_h2_vibration_off = !v; break;
    case S_VSYNC: vkr_set_vsync(v); break;
    case S_AA:
        if (boot) setenv("RECOMP_GPU_SMAA", v ? "1" : "0", 1);      /* the renderer reads it at its start (part6.c) */
        else halo2_gpu_set_smaa(v);
        break;
    case S_ANISO:
        if (boot) {     /* the renderer reads it at its start (part6.c: RECOMP_GPU_ANISO, 0 off) */
            char a[8];
            snprintf(a, sizeof a, "%d", v >= 2 ? v : 0);
            setenv("RECOMP_GPU_ANISO", a, 1);
        } else {
            s_aniso_pending = v;
        }
        break;
#endif
    }
}

#ifndef __ANDROID__
/* one saved setting before app_menu_boot has run (the window is made first), or its default */
int app_menu_saved(const char *name)
{
    char p[1024], line[256];
    int i, v = app_menu_value(name);
    size_t n = strlen(name);
    FILE *f;
    if (!settings_path(p, sizeof p) || !(f = fopen(p, "r"))) return v;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, name, n) && line[n] == '=')
            for (i = 0; i < S_ALL; i++)
                if (!strcmp(name, s_set[i].name)) v = clampi(atoi(line + n + 1), s_set[i].lo, s_set[i].hi);
    fclose(f);
    return v;
}
#endif

/* At start, before the game thread: the saved settings. env.txt's test settings win (they are set already):
 * RECOMP_GPU_SCALE, RECOMP_HALO2_CENTER_CROSSHAIR, RECOMP_HALO2_CUTSCENE_FILL. */
void app_menu_boot(void)
{
    char p[1024];
    int i, v[S_ALL];
    {   /* a game set up from another region's disc starts in that disc's language (h2_voices.h) */
        extern int h2_voices_default(const char *root);
        extern void h2_voices_tidy(void);
        h2_voices_tidy();                       /* another disc's files in game_files become a voice pack first */
        s_set[S_LANG].value = h2_voices_default(getenv("H2_DIR"));
    }
    for (i = 0; i < S_ALL; i++) v[i] = s_set[i].value;
    if (settings_read(v))
        for (i = 0; i < S_ALL; i++) s_set[i].value = v[i];
#ifndef __ANDROID__
    memcpy(s_file, v, sizeof s_file);
#endif
    if (getenv("RECOMP_GPU_SCALE") && atof(getenv("RECOMP_GPU_SCALE")) >= 1.0)    /* a test scale, as given */
        s_set[S_RES].value = atof(getenv("RECOMP_GPU_SCALE")) > 1.0;
    else {
        char v[16];
        snprintf(v, sizeof v, "%.5f", res_scale(s_set[S_RES].value));
        setenv("RECOMP_GPU_SCALE", v, 1);
    }
#ifdef __ANDROID__
    if (!s_set[S_RATEKNOWN].value && s_set[S_FPS].value == 0) s_set[S_FPS].value = 2;
#else
    s_set[S_RATELOW].value = 0;         /* a PC: for one session, as on Windows (what else it was doing passes) */
#endif
    s_set[S_RATEKNOWN].value = 1;
    if (getenv("RECOMP_HALO2_SINGLE_VBLANK"))     /* test: 1 = 60 fps, 0 = 30 */
        s_set[S_FPS].value = getenv("RECOMP_HALO2_SINGLE_VBLANK")[0] == '1';
    if (getenv("H2_BOT"))                       /* test: 1 = bot on */
        s_set[S_BOT].value = getenv("H2_BOT")[0] == '1';
    if (!bot_row_shown()) s_set[S_BOT].value = 0;   /* no Bot row: no bot */
    if (getenv("RECOMP_HALO2_CENTER_CROSSHAIR"))
        s_set[S_CROSS].value = getenv("RECOMP_HALO2_CENTER_CROSSHAIR")[0] != '0';
    if (getenv("RECOMP_HALO2_CUTSCENE_FILL"))
        s_set[S_CUT].value = getenv("RECOMP_HALO2_CUTSCENE_FILL")[0] != '0';
    {   /* anisotropy: one of 1 (off), 2, 4, 8, 16 */
        int a = s_set[S_ANISO].value;
        s_set[S_ANISO].value = a >= 16 ? 16 : a >= 8 ? 8 : a >= 4 ? 4 : a >= 2 ? 2 : 1;
    }
    for (i = 0; i < S_ALL; i++)
        apply(i, 1);
    {   /* System Link over a VPN (nvnet_link.c): machines heard over one are remembered in data/vpn_peers.txt and
         * searched from the start; the "Server address" setting (data/server_address.txt) is searched too */
        const char *d = getenv("H2_DIR");
        if (d && *d) {
            char addr[256];
            snprintf(p, sizeof p, "%s/data/vpn_peers.txt", d);
            if (!getenv("RECOMP_NET_PEERS_FILE")) setenv("RECOMP_NET_PEERS_FILE", p, 1);
            if (server_address_read(addr, sizeof addr) && addr[0]) {
                nvlink_set_extra_peers(addr);
                fprintf(stderr, "[MENU] server address set (searched besides the Wi-Fi)\n");
            }
        }
    }
    fprintf(stderr, "[MENU] settings: resolution %s (%.2fx), %d fps, hi-res textures %d, field of view %d, centred crosshair %d, "
            "motion blur %d, full-screen cutscenes %d, show fps %d, bot %d, share shaders %d%s\n", s_set[S_RES].value == 1 ? "match display" : "fixed",
            atof(getenv("RECOMP_GPU_SCALE")), g_halo2_single_vblank ? 60 : 30, s_set[S_HIRES].value,
            s_set[S_FOV].value, s_set[S_CROSS].value,
            s_set[S_BLUR].value, s_set[S_CUT].value, s_set[S_SHOWFPS].value, s_set[S_BOT].value, s_set[S_SHARE].value,
            s_set[S_ASKED].value ? "" : " (not asked yet)");
}

/* Between frames on the render thread (part6.c d3d_flip, where the PC applies its settings): hi-res textures on or
 * off. It drops cached textures, so never mid-frame: a draw still holding one crashed (a level, the switch turned
 * off, on and off). */
/* Auto, as on the PC (src/main.c halo2_fps_policy): 60 fps, and 30 once four 5-second windows of play in a row stayed
 * under 52 fps and 45 on average. A window with a pause in it (a load, the menu) is not judged, nor one in which new
 * shaders were still being built (a Unisoc T7280 tablet's first level, 2026-12-25: 30 fps for good after it). Kept for the next
 * start: a device that cannot hold 60 would stutter through the first 20 seconds of every game. The Linux game
 * (2026-12-29) judges each session afresh, and not while its window is behind another one. */
int app_auto_rate_60(void) { return s_set[S_FPS].value == 2 && g_halo2_single_vblank; }
void app_auto_rate_drop(const char *why)
{
    if (!app_auto_rate_60()) return;
    fprintf(stderr, "[MENU] Auto: %s; 30 fps from here\n", why);
    s_set[S_RATELOW].value = 1;
    g_halo2_single_vblank = 0;
    settings_save();
}
static void auto_rate(void)
{
    extern int h2_game_in_map(void) __attribute__((weak));
    static struct timespec t0, tl;
    extern unsigned vkr_pipes_behind(void);
    extern int app_linux_in_front(void) __attribute__((weak));
    extern int linux_menu_open(void) __attribute__((weak));
    static int frames, slow, paused;
    static unsigned behind;
    static double sum;
    struct timespec t;
    double dt, gap;
    if (s_set[S_FPS].value != 2 || !g_halo2_single_vblank) { frames = slow = 0; sum = 0; t0.tv_sec = 0; return; }
    clock_gettime(CLOCK_MONOTONIC, &t);
    gap = (double)(t.tv_sec - tl.tv_sec) + (t.tv_nsec - tl.tv_nsec) / 1e9;
    tl = t;
    if (gap > 0.5 || !h2_game_in_map || !h2_game_in_map()) paused = 1;
    if ((app_linux_in_front && !app_linux_in_front()) || (linux_menu_open && linux_menu_open())) paused = 1;
    if (!t0.tv_sec) { t0 = t; frames = 0; paused = 0; behind = vkr_pipes_behind(); return; }
    frames++;
    dt = (double)(t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9;
    if (dt < 5.0) return;
    if (vkr_pipes_behind() - behind > 60) paused = 1;       /* more than a few draws waited for their shaders */
    behind = vkr_pipes_behind();
    if (!paused) {
        double fps = frames / dt;
        if (fps < 52.0) { slow++; sum += fps; } else { slow = 0; sum = 0; }
        if (slow >= 4 && sum / slow < 45.0) {
            char why[80];
            snprintf(why, sizeof why, "%.1f fps over the last %d s of play", sum / slow, slow * 5);
            app_auto_rate_drop(why);
        }
    }
    t0 = t;
    frames = 0;
    paused = 0;
}

void app_menu_flip(void)
{
    auto_rate();
    int hr = s_hires_pending, an = s_aniso_pending;
#ifndef __ANDROID__
    if (an) {
        s_aniso_pending = 0;
        halo2_gpu_set_aniso(an >= 2 ? an : 0);
        fprintf(stderr, "[MENU] anisotropic filter %s\n", an >= 2 ? "on" : "off");
    }
#else
    (void)an;
#endif
    if (hr) {
        s_hires_pending = 0;
        halo2_gpu_set_hires(hr == 2);
        fprintf(stderr, "[MENU] hi-res textures %s\n", hr == 2 ? "on" : "off");
    }
}

/* Every frame on the game's render thread (app_android.c halo2_cutscene_view): a resolution chosen in the menu. The
 * automatic resolution (vk_core.c) takes a new value as the player's and steps down from it if the GPU falls behind. */
void app_menu_frame(void)
{
    int r = s_res_pending;
    if (r) {
        s_res_pending = 0;
#ifdef __ANDROID__
        vkr_output_set_scale(r / 100000.0f);
#endif
        if (gpu_scale_set_value(r / 100000.0f))
            fprintf(stderr, "[MENU] resolution %.2fx\n", r / 100000.0);
    }
}

/* As the PC menu (overlay.c game_may_pause): only a campaign with one local player and no network pauses. */
static int game_may_pause(void)
{
    const volatile uint8_t *m = (const volatile uint8_t *)g_xbox_mem_offset;
    uint32_t opt;
    int i, local = 0;
#ifdef H2_DOWNLOADER
    return 0;                           /* the content downloader: other code at these addresses */
#endif
    if (!m) return 0;
    opt = *(const volatile uint32_t *)(m + 0x4F3218u);
    /* the game's options live in the Xbox's contiguous memory (0x82D486E0 on Linux, 2026-12-14): the window at
     * 0x80000000 is mapped like the rest (an earlier check took only addresses below 0x08000000, and no campaign
     * ever paused) */
    if (!((opt >= 0x10000u && opt < 0x8000000u) || (opt >= 0x80000000u && opt < 0x88000000u))) return 0;
    for (i = 0; i < 4; i++)
        local += (*(const volatile uint32_t *)(m + 0x55D770u + 0xC74u * i) >> 4) & 1;
    if (local > 1) return 0;
    return *(const volatile int32_t *)(m + opt + 0x08) == 1 &&
           !(*(const volatile int8_t *)(m + opt + 0x0C) >= 2 && *(const volatile int8_t *)(m + opt + 0x0C) <= 5);
}

int halo2_overlay_active(void) { return s_open || s_hold; }

/* any kept setting by its settings.txt name, rows or not (share_asked); -1 for a name not kept */
int app_menu_value(const char *name)
{
    int i;
    for (i = 0; i < S_ALL; i++)
        if (!strcmp(name, s_set[i].name)) return s_set[i].value;
    return -1;
}

#ifndef __ANDROID__
/* The Linux desktop game: the menu is drawn over the game by linux-game/linux_menu.c (app_menu_request there); these
 * give it the settings. While it is open (and until the press that closed it is let go) halo2_overlay_active()
 * answers 1, so the pads read neutral (overrides/xinput_device.c), and a single-player campaign is paused with its
 * sound muted, as the PC menu does. */
#ifdef __ANDROID__
int app_menu_setting_count(void) { return S_COUNT; }
#else
int app_menu_setting_count(void) { return S_TOUCH; }   /* no touch controls on the desktop */
#endif

/* row i's name (settings.txt's) and value range; NULL past the end */
const char *app_menu_setting(int i, int *value, int *lo, int *hi, int *step)
{
    if (i < 0 || i >= S_ALL) return NULL;       /* past the rows: the kept settings (the Linux menu's own rows) */
    if (value) *value = s_set[i].value;
    if (lo) *lo = s_set[i].lo;
    if (hi) *hi = s_set[i].hi;
    if (step) *step = s_set[i].step;
    return s_set[i].name;
}

void app_menu_setting_set(int i, int value)
{
    if (i < 0 || i >= S_ALL) return;
    s_set[i].value = clampi(value, s_set[i].lo, s_set[i].hi);
    apply(i, 0);
    settings_save();
    fprintf(stderr, "[MENU] %s = %d\n", s_set[i].name, s_set[i].value);
}

void app_menu_set_value(const char *name, int value)
{
    int i;
    for (i = 0; i < S_ALL; i++)
        if (!strcmp(name, s_set[i].name)) {
            s_set[i].value = clampi(value, s_set[i].lo, s_set[i].hi);
            apply(i, 0);
            settings_save();
            fprintf(stderr, "[MENU] %s = %d\n", name, s_set[i].value);
        }
}

/* settings.txt was written outside the game while it runs (the Halo 2 Settings app, a text editor; linux_menu.c
 * watches its time): what changed there since the game last read or wrote it is applied as the menu applies it, and
 * what the game itself changed since stays. Returns how many settings changed. The start's own notes (asked, hint,
 * what Auto found out) are the game's; the Bot row is for tests. */
int app_menu_follow_file(void)
{
    int i, n = 0, now[S_ALL];
    memcpy(now, s_file, sizeof now);
    if (!settings_read(now)) return 0;
    for (i = 0; i < S_ALL; i++) {
        int was = s_file[i];
        s_file[i] = now[i];
        if (now[i] == was || i == S_ASKED || i == S_RATELOW || i == S_RATEKNOWN || i == S_HINT || i == S_BOT) continue;
        if (now[i] == s_set[i].value) continue;
        s_set[i].value = now[i];
        apply(i, 0);
        n++;
        fprintf(stderr, "[MENU] %s = %d (changed outside the game)\n", s_set[i].name, now[i]);
    }
    return n;
}

/* a setting's index by its settings.txt name (for app_menu_setting), -1 for none */
int app_menu_setting_index(const char *name)
{
    int i;
    for (i = 0; i < S_ALL; i++)
        if (!strcmp(name, s_set[i].name)) return i;
    return -1;
}

/* the scale "match display" means here (x100) */
int app_menu_match_display_x100(void) { return (int)(match_display() * 100.0 + 0.5); }

/* The first-start shader build (linux_menu.c, as the PC's overlay.c pause_on_if(1)): the game waits wherever it is,
 * the intro videos too. Its clock stops, its sound is muted and the pads read neutral until the build is done or the
 * player goes on. The clock's pause is one switch (kernel_hal.c), shared with the menu's: whichever ends last ends it. */
void app_menu_hold(int on)
{
    if (on && !s_hold) {
        s_hold = 1;
        if (!s_paused) {
            xbox_time_pause_begin();
            g_audio_muted = 1;
        }
        fprintf(stderr, "[MENU] the game waits for the shader build\n");
    } else if (!on && s_hold) {
        s_hold = 0;
        if (!s_paused) {
            g_audio_muted = 0;
            xbox_time_pause_end();
        }
        fprintf(stderr, "[MENU] the game goes on\n");
    }
}

void app_menu_shown(int on)
{
    if (on && !s_open) {
        s_open = 1;
        if (game_may_pause()) {
            s_paused = 1;
            if (!s_hold) xbox_time_pause_begin();
            g_audio_muted = 1;
        }
        {
            const volatile uint8_t *m = (const volatile uint8_t *)g_xbox_mem_offset;
            uint32_t opt = m ? *(const volatile uint32_t *)(m + 0x4F3218u) : 0;
            fprintf(stderr, "[MENU] open%s (game options at 0x%08X)\n", s_paused ? " (campaign paused)" :
                    " (the game keeps running)", opt);
        }
    } else if (!on && s_open) {
        if (s_paused) {
            s_paused = 0;
            if (!s_hold) {
                g_audio_muted = 0;
                xbox_time_pause_end();
            }
        }
        s_open = 0;
        fprintf(stderr, "[MENU] closed\n");
    }
}
#else
/* Back pressed, or Back + Start on a controller: MainActivity.openMenu() (it shows the dialog on the UI thread). */
void app_menu_request(void)
{
    JNIEnv *env = (JNIEnv *)SDL_AndroidGetJNIEnv();
    jobject act = (jobject)SDL_AndroidGetActivity();
    jclass cls;
    jmethodID m;
    if (s_open || !env || !act) return;
    cls = (*env)->GetObjectClass(env, act);
    m = cls ? (*env)->GetStaticMethodID(env, cls, "openMenu", "()V") : NULL;
    if (m) (*env)->CallStaticVoidMethod(env, cls, m);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (cls) (*env)->DeleteLocalRef(env, cls);
    (*env)->DeleteLocalRef(env, act);
}

JNIEXPORT void JNICALL Java_org_halo2recomp_game_MainActivity_nativeMenuShown(JNIEnv *env, jclass c, jboolean on)
{
    (void)env; (void)c;
    if (on) {
        s_open = 1;
        xbox_input_hold = 1;
        if (game_may_pause()) {
            s_paused = 1;
            xbox_time_pause_begin();
            g_audio_muted = 1;
        }
        fprintf(stderr, "[MENU] open%s\n", s_paused ? " (campaign paused)" : " (the game keeps running)");
    } else {
        if (s_paused) {
            s_paused = 0;
            if (!s_hold) {              /* the shader build's hold keeps the clock stopped */
                g_audio_muted = 0;
                xbox_time_pause_end();
            }
        }
        xbox_input_hold = s_hold ? 1 : 2;   /* neutral until the pad is let go */
        s_open = 0;
        fprintf(stderr, "[MENU] closed\n");
    }
}

/* The first-start shader build (as the PC's overlay.c and linux_menu.c): the game waits wherever it is, the intro
 * videos too, behind MainActivity's PREPARING SHADERS panel, until the build is done or the player goes on (user,
 * 2026-12-15: the Android build compiled them unseen while the game ran). Clock stopped, sound muted, pads neutral. */
extern int halo2_shader_build_status(int *done, int *total);    /* vk_backend.c */
extern void halo2_shader_build_background(void);
static void build_hold(int on)
{
    if (on && !s_hold) {
        s_hold = 1;
        xbox_input_hold = 1;
        if (!s_paused) {
            xbox_time_pause_begin();
            g_audio_muted = 1;
        }
        fprintf(stderr, "[MENU] the game waits for the shader build\n");
    } else if (!on && s_hold) {
        s_hold = 0;
        if (!s_open) xbox_input_hold = 2;
        if (!s_paused) {
            g_audio_muted = 0;
            xbox_time_pause_end();
        }
        fprintf(stderr, "[MENU] the game goes on\n");
    }
}

/* MainActivity's panel, a few times a second: -1 when no build holds the game, else (built << 16) | total */
JNIEXPORT jint JNICALL Java_org_halo2recomp_game_MainActivity_nativeShaderBuild(JNIEnv *env, jclass c)
{
    int done = 0, total = 0, running;
    (void)env; (void)c;
    running = halo2_shader_build_status(&done, &total);
    build_hold(running);
    if (!running) return -1;
    if (total > 0xFFFF) { done = (int)((long long)done * 0xFFFF / total); total = 0xFFFF; }
    return (jint)(((unsigned)done << 16) | (unsigned)total);
}

/* the panel's PLAY NOW (or B / Back / Start): the rest builds in the background */
JNIEXPORT void JNICALL Java_org_halo2recomp_game_MainActivity_nativeShaderSkip(JNIEnv *env, jclass c)
{
    (void)env; (void)c;
    halo2_shader_build_background();
    fprintf(stderr, "[MENU] shader build sent to the background\n");
    build_hold(0);
}

static int voice_on(void)
{
    const char *e = getenv("RECOMP_USB_XBLC");
    return !e || *e != '0';
}

/* "name=value,lo,hi,step;..." in menu order */
JNIEXPORT jstring JNICALL Java_org_halo2recomp_game_MainActivity_nativeSettingsGet(JNIEnv *env, jclass c)
{
    char out[3072];
    size_t n = 0;
    int i;
    (void)c;
    out[0] = 0;
    for (i = 0; i < S_COUNT && n < sizeof out; i++) {
        if (i == S_BOT && !bot_row_shown()) continue;   /* a test row (bot_row_shown) */
        if (i == S_TOUCH) {                             /* button prompts (issue #53): before the touch rows */
            n += (size_t)snprintf(out + n, sizeof out - n, "%s=%d,%d,%d,%d;", s_set[S_PROMPTS].name,
                                  s_set[S_PROMPTS].value, s_set[S_PROMPTS].lo, s_set[S_PROMPTS].hi, s_set[S_PROMPTS].step);
            if (n >= sizeof out) break;
        }
        n += (size_t)snprintf(out + n, sizeof out - n, "%s=%d,%d,%d,%d;", s_set[i].name, s_set[i].value,
                              s_set[i].lo, s_set[i].hi, s_set[i].step);
    }
    {
        if (voice_on())
            for (i = S_MIC; i <= S_MICECHO && n < sizeof out; i++)
                n += (size_t)snprintf(out + n, sizeof out - n, "%s=%d,%d,%d,%d;", s_set[i].name, s_set[i].value,
                                      s_set[i].lo, s_set[i].hi, s_set[i].step);
    }
    for (i = S_PAD; i <= S_PADLAST && n < sizeof out; i++)
        n += (size_t)snprintf(out + n, sizeof out - n, "%s=%d,%d,%d,%d;", s_set[i].name, s_set[i].value,
                              s_set[i].lo, s_set[i].hi, s_set[i].step);
    return (*env)->NewStringUTF(env, out);
}

JNIEXPORT void JNICALL Java_org_halo2recomp_game_MainActivity_nativeSettingSet(JNIEnv *env, jclass c, jstring name,
                                                                               jint value)
{
    const char *k = (*env)->GetStringUTFChars(env, name, NULL);
    int i;
    (void)c;
    if (!k) return;
    for (i = 0; i < S_ALL; i++)
        if (!strcmp(k, s_set[i].name)) {
            s_set[i].value = clampi((int)value, s_set[i].lo, s_set[i].hi);
            apply(i, 0);
            settings_save();
            fprintf(stderr, "[MENU] %s = %d\n", k, s_set[i].value);
        }
    (*env)->ReleaseStringUTFChars(env, name, k);
}

/* the menu's text in the Language setting's language (h2_lang.c's table); NULL keeps the English */
JNIEXPORT jstring JNICALL Java_org_halo2recomp_game_MainActivity_nativeTr(JNIEnv *env, jclass c, jstring en)
{
    const char *k = en ? (*env)->GetStringUTFChars(env, en, NULL) : NULL;
    const char *t;
    jstring out = NULL;
    (void)c;
    if (!k) return NULL;
    t = h2_tr(k);
    if (t != k) out = (*env)->NewStringUTF(env, t);
    (*env)->ReleaseStringUTFChars(env, en, k);
    return out;
}

JNIEXPORT void JNICALL Java_org_halo2recomp_game_MainActivity_nativeQuitGame(JNIEnv *env, jclass c)
{
    SDL_Event e;
    (void)env; (void)c;
    memset(&e, 0, sizeof e);
    e.type = SDL_QUIT;
    SDL_PushEvent(&e);
}

/* one setting's value (ShaderShare.java), -1 for a name not kept */
/* a server's maps this game lacks (h2_maps.h) */
#include "../src/h2_maps.h"
JNIEXPORT jstring JNICALL Java_org_halo2recomp_game_MainActivity_nativeMapsAsk(JNIEnv *env, jclass cls)
{
    char t[120], m[800], out[940];
    int k = h2_maps_ask(t, sizeof t, m, sizeof m);
    (void)cls;
    if (!k) return NULL;
    snprintf(out, sizeof out, "%d\n%s\n%s", k, t, m);
    return (*env)->NewStringUTF(env, out);
}
/* the server's map vote: NULL, or "id\nseconds\nmine\n" and "votes\tmap  -  type\t1 when this game lacks it\n" of each */
JNIEXPORT jstring JNICALL Java_org_halo2recomp_game_MainActivity_nativeVote(JNIEnv *env, jclass cls)
{
    H2Vote v;
    char out[600];
    int i, o;
    (void)cls;
    if (!h2_vote_get(&v)) return NULL;
    o = snprintf(out, sizeof out, "%u\n%d\n%d", v.id, v.secs, v.mine);
    for (i = 0; i < v.n; i++) o += snprintf(out + o, sizeof out - (size_t)o, "\n%d\t%s  -  %s\t%d", v.votes[i], v.map[i], v.type[i], v.lacks[i]);
    return (*env)->NewStringUTF(env, out);
}
/* a choice's picture as its card shows it, 220 x 207 ARGB pixels */
JNIEXPORT jintArray JNICALL Java_org_halo2recomp_game_MainActivity_nativeVoteCard(JNIEnv *env, jclass cls, jint i)
{
    static uint8_t px[H2_PIC_W * H2_PIC_H * 4];         /* blue, green, red, alpha: an int's bytes here */
    jintArray a;
    (void)cls;
    if (i < 0 || i >= H2_VOTE_MAX || !(a = (*env)->NewIntArray(env, H2_PIC_W * H2_PIC_H))) return NULL;
    h2_vote_card(i, 1, px);
    (*env)->SetIntArrayRegion(env, a, 0, H2_PIC_W * H2_PIC_H, (const jint *)px);
    return a;
}
JNIEXPORT void JNICALL Java_org_halo2recomp_game_MainActivity_nativeVoteCast(JNIEnv *env, jclass cls, jint choice)
{
    (void)env; (void)cls;
    h2_vote_cast(choice);
}
JNIEXPORT void JNICALL Java_org_halo2recomp_game_MainActivity_nativeMapsAnswer(JNIEnv *env, jclass cls, jint kind, jboolean yes)
{
    (void)env; (void)cls;
    h2_maps_answer(kind, yes);
}
JNIEXPORT jstring JNICALL Java_org_halo2recomp_game_MainActivity_nativeMapsNote(JNIEnv *env, jclass cls)
{
    static int seq;
    char line[260];
    (void)cls;
    return h2_maps_note(&seq, line, sizeof line) ? (*env)->NewStringUTF(env, line) : NULL;
}
/* which languages have a voice pack (h2_voices.h): bit <language index> (0: the English ones) */
JNIEXPORT jint JNICALL Java_org_halo2recomp_game_MainActivity_nativeVoicePacks(JNIEnv *env, jclass cls)
{
    extern int h2_voices_installed(const char *root, int lang, char *out, size_t n);
    int i, bits = 0;
    (void)env; (void)cls;
    for (i = 0; i < 8; i++) if (h2_voices_installed(getenv("H2_DIR"), i, NULL, 0)) bits |= 1 << i;
    return bits;
}
JNIEXPORT jint JNICALL Java_org_halo2recomp_game_MainActivity_nativeSettingValue(JNIEnv *env, jclass c, jstring name)
{
    const char *k = (*env)->GetStringUTFChars(env, name, NULL);
    int i, v = -1;
    (void)c;
    if (!k) return -1;
    for (i = 0; i < S_ALL; i++)
        if (!strcmp(k, s_set[i].name)) v = s_set[i].value;
    if (!strncmp(k, "mic_", 4) && !voice_on()) v = -1;      /* no voice chat here: no Talk button either */
    (*env)->ReleaseStringUTFChars(env, name, k);
    return v;
}

/* The "Server address" row: the saved address ("" = none) */
JNIEXPORT jstring JNICALL Java_org_halo2recomp_game_MainActivity_nativeServerAddress(JNIEnv *env, jclass c)
{
    char a[256];
    (void)c;
    server_address_read(a, sizeof a);
    return (*env)->NewStringUTF(env, a);
}

/* ... and a new one: saved, and searched from the next frame sent ("" clears it) */
JNIEXPORT void JNICALL Java_org_halo2recomp_game_MainActivity_nativeServerAddressSet(JNIEnv *env, jclass c, jstring addr)
{
    const char *s = (*env)->GetStringUTFChars(env, addr, NULL);
    char p[1100], v[256];
    size_t i, k = 0;
    FILE *f;
    (void)c;
    if (!s) return;
    for (i = 0; s[i] && k < sizeof v - 1; i++)  /* letters, digits and . : - , only (an address or a name) */
        if ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9') ||
            s[i] == '.' || s[i] == ':' || s[i] == '-' || s[i] == ',')
            v[k++] = s[i];
    v[k] = 0;
    (*env)->ReleaseStringUTFChars(env, addr, s);
    if (server_address_path(p, sizeof p)) {
        if (!v[0]) remove(p);
        else if ((f = fopen(p, "w")) != NULL) { fprintf(f, "%s\n", v); fclose(f); }
    }
    nvlink_set_extra_peers(v);
    fprintf(stderr, "[MENU] server address %s\n", v[0] ? "set" : "cleared");
}

/* frames presented so far (the FPS display, MainActivity) */
JNIEXPORT jint JNICALL Java_org_halo2recomp_game_MainActivity_nativeFrameCount(JNIEnv *env, jclass c)
{
    extern uint32_t halo2_gpu_flip_count(void);
    (void)env; (void)c;
    return (jint)halo2_gpu_flip_count();
}
#endif /* __ANDROID__ */
