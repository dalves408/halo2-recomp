/* Shared video settings for Halo 2 Native 1.5 (F1 overlay and Config.exe). */
#ifndef HALO2_SETTINGS_H
#define HALO2_SETTINGS_H

#include <stddef.h>
#include "h2_padmap.h"

typedef struct Halo2Settings {
    int resolution_scale; /* 0 = Native, 1..5 */
    int fullscreen;       /* 0/1 */
    int vsync;            /* 0/1 */
    int anisotropy;       /* 1=off, or 2/4/8/16 */
    int aa;               /* anti-aliasing: 0 off, 1 SMAA (high preset); replaced FXAA and MSAA (2026-11-26) */
    int widescreen;       /* 0 off (4:3), 1 auto (the monitor's shape), 2 16:9 (default), 3 16:10; at start */
    int borders;          /* 0/1: a picture in place of the black bars (h2_borders.c, issue #94); default on; live */
    int hires_textures;   /* 0/1: load the hi-res pack in <game folder>\textures (default on); live */
    int mouse_aim;        /* 0/1: mouse turns the view (h2_mouse.c); off in Xbox Live */
    int mouse_sens;       /* percent, 10..500 */
    int mouse_invert;     /* 0/1: mouse up looks down */
    int crouch_toggle;    /* 0/1: the keyboard's crouch keys hold (0) or toggle (1) crouching (h2_keys.c) */
    int zoom_hold;        /* 0/1: the keyboard's zoom keys step in as Halo 2 does (0) or zoom only while held (1) */
    int gyro_aim;         /* gyro aiming (h2_gyro.c, issue #56): 0 off (default), 1 always, 2 while zoomed; off in Xbox Live */
    int gyro_sens;        /* percent, 10..500 */
    int gyro_invert_x, gyro_invert_y;   /* 0/1 */
    int pad[H2P_COUNT];   /* the controller's buttons in play and its sticks (h2_padmap.h, in its order); live; [pad] */
    int vibration;        /* 0/1: controller rumble (input/vibration; xinput_device.c xbox_input_rumble_off) */
    int frame_rate;       /* 0 Auto (60, or 30 when the PC can't hold 60), 1 60 fps, 2 30 fps; live */
    int smooth_motion;    /* 0/1: smooth motion, the in-between frames for the game's 30 Hz updates (h2_interp.c); default on; live */
    int syslink_consoles; /* System Link with 0: recomp players (the shared key, default), 1: Xbox consoles and xemu
                           * (the key from the verified console identity's BIOS); offered only with that identity; at start */
    int fov;              /* field of view, degrees across at 4:3: 70 the game's own (default), 60-120 (h2_interp.c); live */
    int button_prompts;   /* button icons (h2_buttons.c, issue #29): 0 follow the device used last (default), 1 Xbox,
                           * 2 PlayStation, 3 Nintendo, 4 keyboard, 5 PlayStation 5, 6 Joy-Con; live */
    int draw_distance;    /* objects drawn and detailed this far, percent of the game's own (h2_draw_distance.c,
                           * issue #29): 100 (default) - 300; the game's own in Xbox Live and XLink Kai games; live */
    int center_crosshair; /* 0/1: the view looks where the player aims, so the crosshair is in the middle (h2_interp.c);
                           * default off (the game's own, about 5 degrees below the middle); live */
    int language;         /* h2_lang.h's H2_LANG_*: the game's text (the console language it reads at start: next start)
                           * and the F1 menu's and Config.exe's (at once); settings.ini [display] language=en|ja|de|... */
    int bot_difficulty;   /* how well the bots play (h2_bot.c): 0 auto (each bot's learned level, default), 1 easy,
                           * 2 normal, 3 heroic, 4 legendary, 5 mythic, 6 mixed (easy to mythic); live (bots in a match
                           * draw again); the F1 menu only; with H2_BOT_DIFFICULTY_FILE shared with the other programs
                           * on this PC; [gameplay] bot_difficulty */
    int xlinkkai;         /* 0/1: System Link also through XLink Kai when it runs on this PC (the toolkit's DDS client,
                           * nvnet_link.c); default on; live; settings.ini [network] xlinkkai */
    int public_server;    /* 0/1: list the public online servers (h2_public_servers.h) in System Link's Available
                           * Games; default on; live; never on a dedicated server; [network] public_server */
    int mic_mode;         /* the microphone (voice chat): 0 off (default), 1 always on, 2 push to talk; live */
    int mic_volume;       /* percent, 25..300 */
    int mic_auto;         /* 0/1: automatic level */
    int mic_noise;        /* noise gate: 0 off, 1 low, 2 medium (default), 3 high */
    int vol_master, vol_music, vol_dialogue, vol_effects, vol_ambient;
                          /* volume percent 0-100 (h2_audio.c): master (all sound), and by the game's sound classes;
                           * default 100; live; [audio] master, music, dialogue, effects, ambient */
    int speakers;         /* 0 stereo, 1 headphones (3D), 2 5.1 speakers (h2_audio.c); the output at once, the game's
                           * own front/back panning at its next start; [audio] speakers */
    int reverb;           /* 0/1: the game's room reverb send played through a reverb (apu_out.c); default on; live;
                           * [audio] reverb */
    int motion_blur;      /* 0/1: camera motion blur on the 3D view (d3d11_backend.c motion_blur); default off; live;
                           * [display] motion_blur */
} Halo2Settings;

/* The frame rate the game targets now (main.c): 60 or 30. With the Auto
 * setting, *auto_low says it went to 30 because this PC could not hold 60. */
int halo2_fps_current(int *auto_low);

/* The F1 menu opens: s_cur's Bot difficulty from the bots' level now (the shared file may have changed it). */
void halo2_settings_bot_difficulty_now(void);

/* Settings live in the install folder: <install>\SaveData\settings.ini
 * (the folder that holds build-ninja\). An older %LOCALAPPDATA% copy is
 * moved there the first time. */
void halo2_install_root(char *buf, size_t n);
void h2_release_startup(void);                 /* h2_release.c */
int  h2_start_fullscreen(int saved);
void h2_diag_start_log(void);                  /* h2_diag.c */
void h2_diag_video(const char *why);
void h2_diag_frame(void);

/* The picture's shape this run (width / height): 4/3, or the widescreen
 * shape chosen at start. Widescreen is fixed for the run (the game reads its
 * TV type once, at boot). */
float halo2_picture_aspect(void);
/* The shape a widescreen setting (0-3) gives on this monitor: 4/3, 1.6 or 16/9. */
float halo2_widescreen_aspect(int mode);
/* Online with consoles (Xbox Live, XLink Kai): the game's field of view, and a 21:9 picture shows its middle 16:9
 * (what a widescreen Xbox sees, issue #48); off again: the settings' view. */
void halo2_widescreen_live(int live);
/* While a cutscene shows its letterbox bars: the game's own 4:3 view, zoomed so the picture
 * between the bars fills the widescreen width (the bars fall outside the window). */
void halo2_cutscene_view(float amount);   /* the letterbox amount, 0..1 */

/* Smooth motion on or off (h2_interp.c); takes effect at the next frame. */
void h2_interp_set_enabled(int on);

/* The render scale for logs: "native", "1x" .. "5x". */
const char *halo2_scale_name(int scale);

void halo2_settings_defaults(Halo2Settings *s);
void halo2_settings_ini_path(char *buf, size_t n);
int  halo2_settings_load(Halo2Settings *s);
int  halo2_settings_save(const Halo2Settings *s);

/* Apply environment overrides from the ini (only keys not already in the
 * environment) and remember the loaded values. Call before the D3D11 back
 * end is installed. */
void halo2_settings_boot(void);

const Halo2Settings *halo2_settings_get(void);
void halo2_settings_copy(Halo2Settings *s);

/* Write the struct, save the ini, and queue a live GPU apply. The GPU
 * thread picks the change up through halo2_settings_pump(). */
int  halo2_settings_apply(const Halo2Settings *s, int save);

void halo2_gpu_apply_live(const Halo2Settings *s);
void halo2_settings_pump(void);

/* Settings changed outside this program while it runs (Config.exe, the window program's F11, a text editor): the
 * overlay calls this about twice a second. What changed in settings.ini since this program last read or wrote it is
 * applied as the F1 menu applies it, and copied into edit too (the open menu's values); what this program changed
 * since stays. Returns how many settings changed. */
int halo2_settings_follow_file(Halo2Settings *edit);
/* 1 once after path was written by anyone and then left alone for one call (never half a save); seen is the caller's,
 * 0 at first, when it answers 1 for the file as it is. */
typedef struct { unsigned long long seen, last; } H2FileWatch;
int h2_file_changed(const char *path, H2FileWatch *w);
const char *halo2_settings_last_apply(void);

#endif
