/* Shared video settings for Halo 2 Native 1.5 (F1 overlay and Config.exe). */
#ifndef HALO2_SETTINGS_H
#define HALO2_SETTINGS_H

#include <stddef.h>

typedef struct Halo2Settings {
    int resolution_scale; /* 0 = Native, 1..5 */
    int fullscreen;       /* 0/1 */
    int vsync;            /* 0/1 */
    int anisotropy;       /* 1=off, or 2/4/8/16 */
    int aa;               /* anti-aliasing: 0 off, 1 SMAA (high preset); replaced FXAA and MSAA (2026-11-26) */
    int widescreen;       /* 0 off (4:3), 1 auto (the monitor's shape), 2 16:9 (default), 3 16:10; at start */
    int hires_textures;   /* 0/1: load the hi-res pack in <game folder>\textures (default on); live */
    int mouse_aim;        /* 0/1: mouse turns the view (h2_mouse.c); off in Xbox Live */
    int mouse_sens;       /* percent, 10..500 */
    int mouse_invert;     /* 0/1: mouse up looks down */
    int frame_rate;       /* 0 Auto (60, or 30 when the PC can't hold 60), 1 60 fps, 2 30 fps; live */
    int smooth_motion;    /* 0/1: smooth motion, the in-between frames for the game's 30 Hz updates (h2_interp.c); default on; live */
    int syslink_consoles; /* System Link with 0: recomp players (the shared key, default), 1: Xbox consoles and xemu
                           * (the key from the verified console identity's BIOS); offered only with that identity; at start */
    int fov;              /* field of view, degrees across at 4:3: 70 the game's own (default), 60-120 (h2_interp.c); live */
    int center_crosshair; /* 0/1: the view looks where the player aims, so the crosshair is in the middle (h2_interp.c);
                           * default off (the game's own, about 5 degrees below the middle); live */
    int language;         /* h2_lang.h's H2_LANG_*: the game's text (the console language it reads at start: next start)
                           * and the F1 menu's and Config.exe's (at once); settings.ini [display] language=en|ja|de|... */
    int xlinkkai;         /* 0/1: System Link also through XLink Kai when it runs on this PC (the toolkit's DDS client,
                           * nvnet_link.c); default on; live; settings.ini [network] xlinkkai */
    int hud_edges;        /* 0/1: in widescreen, HUD pieces at the sides move out to the screen's edges during play
                           * (d3d11_backend.c hud_anchor); default off; live; [display] hud_edges */
    int motion_blur;      /* 0/1: camera motion blur on the 3D view (d3d11_backend.c motion_blur); default off; live;
                           * [display] motion_blur */
} Halo2Settings;

/* The frame rate the game targets now (main.c): 60 or 30. With the Auto
 * setting, *auto_low says it went to 30 because this PC could not hold 60. */
int halo2_fps_current(int *auto_low);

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
/* In Xbox Live: the 4:3 view stretched across (anamorphic), so a wide screen
 * sees no more than 4:3 does; off again: the full widescreen view. */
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
const char *halo2_settings_last_apply(void);

#endif
