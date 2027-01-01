#include "h2_layout.h"
#include "settings.h"
#include "h2_voices.h"
#include "h2_lang.h"
#include "version.h"

extern void nvlink_kai_enable(int on);   /* the toolkit's XLink Kai client (nvnet_link.c) */
extern void nvlink_set_public_peers(const char *peers);   /* nvnet_link.c */
#include "h2_public_servers.h"

/* 1 on a dedicated server (main.c, from h2_server_on): it never lists the public servers itself */
int g_h2_no_public_servers;
static void public_servers_apply(int on)
{
    char list[256];
    if (on && !g_h2_no_public_servers && h2_public_servers_get(list, sizeof list)) {
        nvlink_set_public_peers(list);          /* it keeps its own copy */
        h2_public_servers_wipe(list, sizeof list);
    } else
        nvlink_set_public_peers(NULL);
}

#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "gpu/d3d11_backend.h"
#include "gpu/fxaa.h"
#include "gpu/render_scale.h"
#include "gpu/tex_pack.h"
#include "video/gpu_present.h"

extern void xbox_FramebufferWindowSetFullscreen(int on);
extern void h2_mouse_apply(void);       /* h2_mouse.c */

static Halo2Settings s_cur;
static Halo2Settings s_file;     /* settings.ini as this program last read or wrote it (halo2_settings_follow_file) */
static int s_file_known;
static int s_loaded;
static CRITICAL_SECTION s_pending_lock;
static int s_pending_inited;
static Halo2Settings s_pending;
static volatile LONG s_pending_live;
static char s_last_apply[256];

static void pending_init(void)
{
    if (s_pending_inited)
        return;
    InitializeCriticalSection(&s_pending_lock);
    s_pending_inited = 1;
}

/* resolution_scale: 0 = Native (the output's own resolution), 1..5 = 640x480 times n. Native is the default (the
 * user, 2026-12-14: match the display by default, as the Linux game); a settings.ini that has a value keeps it. */
static int clamp_scale(int v)
{
    if (v < 0) return 1;
    if (v > 5) return 5;
    return v;
}

static int clamp_aniso(int v)
{
    if (v >= 16) return 16;
    if (v >= 8) return 8;
    if (v >= 4) return 4;
    if (v >= 2) return 2;
    return 1;
}

const char *halo2_scale_name(int scale)
{
    static const char *const names[] = { "native", "1x", "2x", "3x", "4x", "5x" };
    return scale >= 0 && scale <= 5 ? names[scale] : "?";
}

void halo2_settings_defaults(Halo2Settings *s)
{
    if (!s)
        return;
    s->resolution_scale = 0;
    s->fullscreen = 0;
    s->vsync = 1;
    s->anisotropy = 1;
    s->aa = 1;            /* SMAA */
    s->widescreen = 2;     /* 16:9 by default */
    s->borders = 1;
    s->hires_textures = 1;
    s->mouse_aim = 0;
    s->mouse_sens = 100;
    s->mouse_invert = 0;
    s->vibration = 1;
    s->gyro_aim = 0;
    s->gyro_sens = 100;
    s->gyro_invert_x = s->gyro_invert_y = 0;
    { static const int d[H2P_COUNT] = H2P_DEFAULTS; memcpy(s->pad, d, sizeof s->pad); }
    s->crouch_toggle = 0;
    s->zoom_hold = 0;
    s->frame_rate = 0;     /* Auto */
    s->smooth_motion = 1;  /* on */
    s->syslink_consoles = 0;   /* recomp players */
    s->fov = 70;               /* the game's own */
    s->center_crosshair = 0;   /* the game's own */
    s->button_prompts = 0;     /* follow the device */
    s->draw_distance = 100;    /* the game's own */
    s->language = H2_LANG_EN;
    s->bot_difficulty = 0;     /* auto: each bot's learned level */
    s->xlinkkai = 1;           /* used only while XLink Kai runs on this PC */
    s->public_server = 1;      /* the public online servers in Available Games */
    s->motion_blur = 0;
    s->mic_mode = 0;       /* the microphone stays closed until the player turns it on (the user, 2026-12-28) */
    s->mic_volume = 100;
    s->mic_auto = 1;
    s->mic_noise = 2;
    s->vol_master = s->vol_music = s->vol_dialogue = s->vol_effects = s->vol_ambient = 100;
    s->speakers = 0;           /* stereo */
    s->reverb = 1;
}

static int clamp_sens(int v) { return v < 10 ? 10 : (v > 500 ? 500 : v); }
static int clamp_fov(int v) { return v < 60 ? 60 : (v > 120 ? 120 : v); }

/* h2_interp.c: the field of view and the centred crosshair, read every frame */
extern int g_h2_fov, g_h2_center_crosshair;
extern int g_h2_button_prompts;   /* h2_buttons.c */
extern int g_h2_draw_distance;    /* h2_draw_distance.c */
static int clamp_draw(int v) { return v < 100 ? 100 : (v > 300 ? 300 : v); }
/* gpu/d3d11_backend.c: motion blur (read every frame) */
extern void halo2_gpu_set_motion_blur(int on);
#include "h2_borders.h"
extern volatile int g_h2_vibration_off;   /* overrides/xinput_device.c */
void h2_audio_apply(const Halo2Settings *s, int at_start);   /* h2_audio.c */
static int clamp_vol(int v) { return v < 0 ? 0 : (v > 100 ? 100 : v); }
void xbox_mic_set(int mode, int volume, int auto_level, int noise, int echo);      /* toolkit usb_xblc.c */
static void mic_clamp(Halo2Settings *s)
{
    if (s->mic_mode < 0 || s->mic_mode > 2) s->mic_mode = 0;
    if (s->mic_volume < 25 || s->mic_volume > 300) s->mic_volume = 100;
    s->mic_auto = s->mic_auto ? 1 : 0;
    if (s->mic_noise < 0 || s->mic_noise > 3) s->mic_noise = 2;
}
/* the controller's buttons (h2_padmap.h's order); an unknown value: its default */
static const char *const PAD_KEY[H2P_COUNT] = { "jump", "melee", "action", "switch", "grenade_type", "light", "fire", "grenade",
                                                "crouch", "zoom", "score", "pause", "sticks" };
static void pad_clamp(Halo2Settings *s)
{
    static const int d[H2P_COUNT] = H2P_DEFAULTS;
    int i;
    for (i = 0; i < H2P_COUNT; i++)
        if (s->pad[i] < 0 || s->pad[i] >= (i == H2P_STICKS ? 3 : H2P_NBUTTON)) s->pad[i] = d[i];
}
static void view_settings(const Halo2Settings *s)
{
    h2_padmap_apply(s->pad);
    xbox_mic_set(s->mic_mode, s->mic_volume, s->mic_auto, s->mic_noise, 1);
    static int s_audio_started;
    h2_audio_apply(s, !s_audio_started);      /* the first call is the start: the game's speaker setting */
    s_audio_started = 1;
    g_h2_vibration_off = !s->vibration;
    g_h2_fov = clamp_fov(s->fov);
    g_h2_center_crosshair = s->center_crosshair ? 1 : 0;
    g_h2_button_prompts = s->button_prompts >= 0 && s->button_prompts <= 6 ? s->button_prompts : 0;
    g_h2_draw_distance = clamp_draw(s->draw_distance);
    halo2_gpu_set_motion_blur(s->motion_blur);
    h2_borders_set(s->borders);
}

/* The install folder: the exe's folder, or its parent when that is build-ninja. */
void halo2_install_root(char *buf, size_t n)
{
    char *sl;
    if (!buf || !n)
        return;
    buf[0] = 0;
    if (!GetModuleFileNameA(NULL, buf, (DWORD)n))
        return;
    if ((sl = strrchr(buf, '\\')) != NULL) *sl = 0;
    if ((sl = strrchr(buf, '\\')) != NULL && _stricmp(sl + 1, "build-ninja") == 0) *sl = 0;
}

void halo2_settings_ini_path(char *buf, size_t n)
{
    char root[MAX_PATH], old[MAX_PATH], dir[MAX_PATH];

    if (!buf || !n)
        return;
    buf[0] = 0;
    halo2_install_root(root, sizeof root);
    if (!root[0])
        return;
    h2_data_path(root, "", dir, sizeof dir);
    snprintf(buf, n, "%s\\settings.ini", dir);
    /* Portable install: an older build kept the file in %LOCALAPPDATA%. */
    if (GetFileAttributesA(buf) == INVALID_FILE_ATTRIBUTES &&
        SUCCEEDED(SHGetFolderPathA(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, old))) {
        strncat(old, "\\Halo2Native\\settings.ini", sizeof old - strlen(old) - 1);
        if (GetFileAttributesA(old) != INVALID_FILE_ATTRIBUTES) {
            CreateDirectoryA(dir, NULL);
            CopyFileA(old, buf, TRUE);
        }
    }
}

static int cfg_get(const char *key, int def, const char *path)
{
    return (int)GetPrivateProfileIntA("display", key, def, path);
}

static int cfg_get_input(const char *key, int def, const char *path)
{
    return (int)GetPrivateProfileIntA("input", key, def, path);
}

int halo2_settings_load(Halo2Settings *s)
{
    char path[MAX_PATH];

    halo2_settings_defaults(s);
    halo2_settings_ini_path(path, sizeof path);
    if (!path[0])
        return 0;
    s->resolution_scale = clamp_scale(cfg_get("resolution_scale", 0, path));
    s->fullscreen = cfg_get("fullscreen", 0, path) != 0;
    s->vsync = cfg_get("vsync", 1, path) != 0;
    s->anisotropy = clamp_aniso(cfg_get("anisotropy", 1, path));
    /* One anti-aliasing setting, SMAA (2026-11-26): FXAA cost about the same, blurred textures
     * and HUD text; MSAA cost 42-51% of the frame rate. A file from before it has no "aa" key
     * and gets SMAA, whatever its old fxaa/msaa said. */
    s->aa = cfg_get("aa", 1, path) != 0;
    s->widescreen = cfg_get("widescreen", 2, path);
    if (s->widescreen < 0 || s->widescreen > 4) s->widescreen = 2;
    s->borders = cfg_get("borders", 1, path) != 0;
    s->hires_textures = cfg_get("hires_textures", 1, path) != 0;
    s->mouse_aim = cfg_get_input("mouse_aim", 0, path) != 0;
    s->mouse_sens = clamp_sens(cfg_get_input("mouse_sens", 100, path));
    s->mouse_invert = cfg_get_input("mouse_invert", 0, path) != 0;
    s->vibration = cfg_get_input("vibration", 1, path) != 0;
    s->gyro_aim = cfg_get_input("gyro_aim", 0, path);
    if (s->gyro_aim < 0 || s->gyro_aim > 2) s->gyro_aim = 0;
    s->gyro_sens = clamp_sens(cfg_get_input("gyro_sens", 100, path));
    s->gyro_invert_x = cfg_get_input("gyro_invert_x", 0, path) != 0;
    s->gyro_invert_y = cfg_get_input("gyro_invert_y", 0, path) != 0;
    {
        static const int d[H2P_COUNT] = H2P_DEFAULTS;
        int i;
        for (i = 0; i < H2P_COUNT; i++) s->pad[i] = (int)GetPrivateProfileIntA("pad", PAD_KEY[i], d[i], path);
        pad_clamp(s);
    }
    s->crouch_toggle = cfg_get_input("crouch_toggle", 0, path) != 0;
    s->zoom_hold = cfg_get_input("zoom_hold", 0, path) != 0;
    s->frame_rate = cfg_get("frame_rate", 0, path);
    if (s->frame_rate < 0 || s->frame_rate > 2) s->frame_rate = 0;
    s->smooth_motion = cfg_get("smooth_motion", 1, path) != 0;
    s->syslink_consoles = (int)GetPrivateProfileIntA("network", "syslink_consoles", 0, path) != 0;
    s->xlinkkai = (int)GetPrivateProfileIntA("network", "xlinkkai", 1, path) != 0;
    s->public_server = (int)GetPrivateProfileIntA("network", "public_server", 1, path) != 0;
    s->fov = clamp_fov(cfg_get("fov", 70, path));
    s->center_crosshair = cfg_get("center_crosshair", 0, path) != 0;
    s->button_prompts = cfg_get("button_prompts", 0, path);
    if (s->button_prompts < 0 || s->button_prompts > 6) s->button_prompts = 0;
    s->draw_distance = clamp_draw(cfg_get("draw_distance", 100, path));
    s->motion_blur = cfg_get("motion_blur", 0, path) != 0;
    s->vol_master = clamp_vol((int)GetPrivateProfileIntA("audio", "master", 100, path));
    s->vol_music = clamp_vol((int)GetPrivateProfileIntA("audio", "music", 100, path));
    s->vol_dialogue = clamp_vol((int)GetPrivateProfileIntA("audio", "dialogue", 100, path));
    s->vol_effects = clamp_vol((int)GetPrivateProfileIntA("audio", "effects", 100, path));
    s->vol_ambient = clamp_vol((int)GetPrivateProfileIntA("audio", "ambient", 100, path));
    s->mic_mode = (int)GetPrivateProfileIntA("audio", "mic_mode", 0, path);
    s->mic_volume = (int)GetPrivateProfileIntA("audio", "mic_volume", 100, path);
    s->mic_auto = (int)GetPrivateProfileIntA("audio", "mic_auto", 1, path);
    s->mic_noise = (int)GetPrivateProfileIntA("audio", "mic_noise", 2, path);
    mic_clamp(s);
    s->speakers = (int)GetPrivateProfileIntA("audio", "speakers", 0, path);
    if (s->speakers < 0 || s->speakers > 2) s->speakers = 0;
    s->reverb = (int)GetPrivateProfileIntA("audio", "reverb", 1, path) != 0;
    s->language = h2_lang_load(path, h2_voices_default_ini(path));
    s->bot_difficulty = (int)GetPrivateProfileIntA("gameplay", "bot_difficulty", 0, path);
    if (s->bot_difficulty < 0 || s->bot_difficulty > 6) s->bot_difficulty = 0;
    return 1;
}

static void cfg_put_in(const char *section, const char *key, int v, const char *path)
{
    char buf[16];
    snprintf(buf, sizeof buf, "%d", v);
    WritePrivateProfileStringA(section, key, buf, path);
}

static void cfg_put(const char *key, int v, const char *path) { cfg_put_in("display", key, v, path); }

int halo2_settings_save(const Halo2Settings *s)
{
    char path[MAX_PATH], dir[MAX_PATH], *slash;

    if (!s)
        return 0;
    halo2_settings_ini_path(path, sizeof path);
    if (!path[0])
        return 0;
    snprintf(dir, sizeof dir, "%s", path);
    slash = strrchr(dir, '\\');
    if (slash) {
        *slash = 0;
        CreateDirectoryA(dir, NULL);
    }
    cfg_put("resolution_scale", clamp_scale(s->resolution_scale), path);
    cfg_put("fullscreen", s->fullscreen ? 1 : 0, path);
    cfg_put("vsync", s->vsync ? 1 : 0, path);
    cfg_put("anisotropy", clamp_aniso(s->anisotropy), path);
    cfg_put("aa", s->aa ? 1 : 0, path);
    cfg_put("widescreen", s->widescreen >= 0 && s->widescreen <= 4 ? s->widescreen : 2, path);
    cfg_put("borders", s->borders ? 1 : 0, path);
    cfg_put("hires_textures", s->hires_textures ? 1 : 0, path);
    cfg_put("frame_rate", s->frame_rate >= 0 && s->frame_rate <= 2 ? s->frame_rate : 0, path);
    cfg_put("smooth_motion", s->smooth_motion ? 1 : 0, path);
    cfg_put("fov", clamp_fov(s->fov), path);
    cfg_put("center_crosshair", s->center_crosshair ? 1 : 0, path);
    cfg_put("button_prompts", s->button_prompts >= 0 && s->button_prompts <= 6 ? s->button_prompts : 0, path);
    cfg_put("draw_distance", clamp_draw(s->draw_distance), path);
    cfg_put("motion_blur", s->motion_blur ? 1 : 0, path);
    h2_lang_save(path, s->language);
    cfg_put_in("gameplay", "bot_difficulty", s->bot_difficulty >= 0 && s->bot_difficulty <= 6 ? s->bot_difficulty : 0, path);
    cfg_put_in("network", "syslink_consoles", s->syslink_consoles ? 1 : 0, path);
    cfg_put_in("network", "xlinkkai", s->xlinkkai ? 1 : 0, path);
    cfg_put_in("network", "public_server", s->public_server ? 1 : 0, path);
    cfg_put_in("input", "mouse_aim", s->mouse_aim ? 1 : 0, path);
    cfg_put_in("input", "mouse_sens", clamp_sens(s->mouse_sens), path);
    cfg_put_in("input", "mouse_invert", s->mouse_invert ? 1 : 0, path);
    cfg_put_in("input", "vibration", s->vibration ? 1 : 0, path);
    cfg_put_in("input", "gyro_aim", s->gyro_aim, path);
    cfg_put_in("input", "gyro_sens", clamp_sens(s->gyro_sens), path);
    cfg_put_in("input", "gyro_invert_x", s->gyro_invert_x ? 1 : 0, path);
    cfg_put_in("input", "gyro_invert_y", s->gyro_invert_y ? 1 : 0, path);
    { int i; for (i = 0; i < H2P_COUNT; i++) cfg_put_in("pad", PAD_KEY[i], s->pad[i], path); }
    cfg_put_in("input", "crouch_toggle", s->crouch_toggle ? 1 : 0, path);
    cfg_put_in("input", "zoom_hold", s->zoom_hold ? 1 : 0, path);
    cfg_put_in("audio", "master", clamp_vol(s->vol_master), path);
    cfg_put_in("audio", "music", clamp_vol(s->vol_music), path);
    cfg_put_in("audio", "dialogue", clamp_vol(s->vol_dialogue), path);
    cfg_put_in("audio", "effects", clamp_vol(s->vol_effects), path);
    cfg_put_in("audio", "ambient", clamp_vol(s->vol_ambient), path);
    cfg_put_in("audio", "mic_mode", s->mic_mode, path);
    cfg_put_in("audio", "mic_volume", s->mic_volume, path);
    cfg_put_in("audio", "mic_auto", s->mic_auto, path);
    cfg_put_in("audio", "mic_noise", s->mic_noise, path);
    cfg_put_in("audio", "speakers", s->speakers >= 0 && s->speakers <= 2 ? s->speakers : 0, path);
    cfg_put_in("audio", "reverb", s->reverb ? 1 : 0, path);
    return 1;
}

static void env_if_unset(const char *name, const char *value)
{
    if (!getenv(name))
        _putenv_s(name, value);
}

/* Widescreen, with nothing stretched. Halo 2's own Xbox widescreen mode is
 * anamorphic (the HUD and menus stretched across, split screen side by
 * side), so it stays off: the game runs in its 4:3 mode, and
 *   - every surface gets more pixels across (render_scale.c), the picture
 *     is shown at the wide shape (gpu_present.c);
 *   - the 3D camera sees wider: the projection's aspect (width / height,
 *     sub_0002FB50; analysis/apply-gen-patches.py patch 7) is multiplied by
 *     g_h2_wide_fov, so the vertical view stays and more shows at the sides;
 *   - the 2D layer (HUD, menus, text) is squeezed back into the middle 4:3
 *     at its own proportions (vsh_hlsl.c's geometry shader).
 * Wider monitors get 16:9 with bars at the sides. */
float g_h2_wide_fov = 1.0f;                  /* the 3D view's widening (1.333 for 16:9) */
float g_h2_ws_aspect_mul = 4.0f / 3.0f;      /* the game's own widescreen mode (unused) */
static float s_picture_aspect = 4.0f / 3.0f;
static float s_wide_fov_full = 1.0f;         /* g_h2_wide_fov outside Xbox Live */
static float s_squeeze_full = 1.0f;          /* the 2D squeeze outside Xbox Live */

/* Xbox Live and XLink Kai games keep the widescreen view (issue #48, 2026-12-20): the Xbox's own
 * widescreen mode widens the 3D view by the same 4/3 (sub_0002FB50, 0x46A514: 4:3 to 16:9) and only
 * squeezes the picture into 640x480 for the TV to stretch back, so a 16:9 Xbox player sees exactly
 * what our 16:9 shows. Nothing here goes wider than 16:9 (wider monitors get bars), and the field of
 * view setting, draw distance and mouse aim keep their online rules (h2_mouse.c, h2_interp.c). */
/* Cutscenes in widescreen (the user's choice, 2026-11-25): Halo 2 letterboxes its cutscenes
 * inside the 4:3 picture, two bars of 12.5% (retail 0x13ccf0), which leaves exactly 16:9 between
 * them. Widening the camera showed what the shots were never framed for -- a planet cut off at
 * the old 4:3 edge in The Heretic. So while the bars show, the camera keeps the game's 4:3 view
 * and the 2D layer is not squeezed (the 4:3 picture across the wide surface), and the presenter
 * zooms it vertically by the same widening: the picture keeps its shape, the bars fall outside
 * the window (16:10: most of them). RECOMP_HALO2_CUTSCENE_FILL=0 keeps the widened view (test). */
static float s_cut_amount;                   /* letterbox amount 0..1 (0 = none) */

static void widescreen_apply(void)
{
    /* The view follows the bars: as they slide in or out, the camera widens from 4:3 to the
     * full widening g and the zoom W/g keeps the picture's shape, so the crop eases back to the
     * widescreen view with the bars instead of waiting for them to be gone (user, 2026-11-25). */
    float a = s_cut_amount;
    float g = 1.0f + (s_wide_fov_full - 1.0f) * (1.0f - a);
    if (s_wide_fov_full <= 1.0f)
        return;                               /* playing at 4:3: nothing to change */
    g_h2_wide_fov = g;
    /* the 2D layer as the picture (no squeeze while cropped); the bars stay just outside the window */
    halo2_gpu_set_ui_squeeze(a > 0.0f ? 1.0f : s_squeeze_full);
    gpu_present_set_vzoom(s_wide_fov_full / g);
}

void halo2_cutscene_view(float amount)
{
    static int fill_rule = -1, was_on;
    int on;
    if (fill_rule < 0)
        fill_rule = !(getenv("RECOMP_HALO2_CUTSCENE_FILL") && getenv("RECOMP_HALO2_CUTSCENE_FILL")[0] == '0');
    if (!fill_rule || !(amount > 0.01f))
        amount = 0.0f;                        /* also NaN */
    if (amount > 1.0f)
        amount = 1.0f;
    if (amount == s_cut_amount)
        return;
    s_cut_amount = amount;
    widescreen_apply();
    on = amount > 0.0f;
    if (on == was_on)
        return;
    was_on = on;
    if (s_wide_fov_full > 1.0f)
        fprintf(stderr, "[SETTINGS] cutscene %s\n", on ? "letterbox: 4:3 view zoomed to the width" : "over: widescreen view");
}

int g_h2_in_live;   /* in Xbox Live (h2_mouse.c): the field of view is the game's own there (h2_interp.c) */

void halo2_widescreen_live(int live)
{
    static int cur = -1;
    live = live != 0;
    if (live == cur)
        return;
    cur = live;
    g_h2_in_live = live;
    if (g_h2_fov != 70)
        fprintf(stderr, "[SETTINGS] field of view: %s\n", live ? "70 in Xbox Live" : "back to the setting");
    if (s_picture_aspect > 16.0f / 9.0f + 0.01f) {   /* 21:9: the middle 16:9, bars at the sides */
        gpu_present_set_hcrop(live ? s_picture_aspect / (16.0f / 9.0f) : 1.0f);
        fprintf(stderr, "[SETTINGS] widescreen: %s\n", live ? "online with consoles: the middle 16:9 of the picture" : "the full 21:9 view");
    }
}

float halo2_picture_aspect(void) { return s_picture_aspect; }

static float monitor_aspect(void)
{
    int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    return w > 0 && h > 0 ? (float)w / (float)h : 4.0f / 3.0f;
}

float halo2_widescreen_aspect(int mode)
{
    float aspect = 4.0f / 3.0f;
    switch (mode) {
    case 2: aspect = 16.0f / 9.0f; break;
    case 3: aspect = 16.0f / 10.0f; break;
    case 4: aspect = 64.0f / 27.0f; break;                   /* 21:9 (2560x1080; 3440x1440 is near it) */
    case 1:
        aspect = monitor_aspect();
        if (aspect < 1.45f) aspect = 4.0f / 3.0f;            /* 4:3, 5:4: as the game was */
        else if (aspect < 1.70f) aspect = 16.0f / 10.0f;     /* 16:10 (and 3:2) */
        else if (aspect < 2.2f) aspect = 16.0f / 9.0f;       /* 16:9 */
        else aspect = 64.0f / 27.0f;                         /* 21:9 and wider (32:9: 21:9 with bars) */
        break;
    }
    return aspect;
}

static void widescreen_boot(int mode)
{
    float aspect = halo2_widescreen_aspect(mode);
    if (getenv("RECOMP_VIDEO_WIDESCREEN") && getenv("RECOMP_VIDEO_WIDESCREEN")[0] == '0')
        aspect = 4.0f / 3.0f;
    s_picture_aspect = aspect;
    if (aspect > 1.34f) {
        g_h2_wide_fov = aspect * 0.75f;                      /* 1.333 for 16:9, 1.2 for 16:10, 1.778 for 21:9 */
        halo2_gpu_set_ui_squeeze(4.0f / 3.0f / aspect);      /* 0.75 for 16:9 */
        s_wide_fov_full = g_h2_wide_fov;
        s_squeeze_full = 4.0f / 3.0f / aspect;
    }
    gpu_scale_set_widescreen(aspect);
    gpu_present_set_picture_aspect(aspect);
    fprintf(stderr, "[SETTINGS] widescreen %s: picture %.3f (%s)\n",
            mode == 0 ? "off" : mode == 1 ? "auto" : mode == 2 ? "16:9" : mode == 4 ? "21:9" : "16:10", aspect,
            aspect > 2.2f ? "21:9" : aspect > 1.7f ? "16:9" : aspect > 1.34f ? "16:10" : "4:3");
}

static void boot_env(const Halo2Settings *s)
{
    char buf[16];

    if (clamp_scale(s->resolution_scale) == 0)
        snprintf(buf, sizeof buf, "native");
    else
        snprintf(buf, sizeof buf, "%d", clamp_scale(s->resolution_scale));
    env_if_unset("RECOMP_GPU_SCALE", buf);
    env_if_unset("RECOMP_FULLSCREEN", s->fullscreen ? "1" : "0");
    env_if_unset("RECOMP_PRESENT_VSYNC", s->vsync ? "1" : "0");
    /* Frames reach the screen through the D3D11 presenter (gpu_present.c):
     * vsync-paced and, above 1x or with anti-aliasing, straight from the GPU. The GDI
     * window path showed about 40 of 60 frames a second on a 1080p laptop
     * (a 16 ms sleep after each 9 ms blit), which read as hitching. GDI stays
     * the fallback when the presenter cannot start; RECOMP_D3D_PRESENT=0
     * forces it (development builds). */
    env_if_unset("RECOMP_D3D_PRESENT", "1");
    /* Ini anisotropy=1 means off (same as NHL). Env 0 is off; 1 still means
     * legacy "on" (8x) for older launchers. */
    snprintf(buf, sizeof buf, "%d", clamp_aniso(s->anisotropy) == 1 ? 0 : clamp_aniso(s->anisotropy));
    env_if_unset("RECOMP_GPU_ANISO", buf);
    env_if_unset("RECOMP_GPU_SMAA", s->aa ? "1" : "0");
    /* System Link with Xbox consoles and xemu: the kernel then takes the LAN key from the verified
     * identity's title keys (kernel_bridge.c); without that file the key stays the shared one. */
    {   /* the dedicated server's [server] consoles= (server.ini beside settings.ini) turns it on there too */
        char ini[MAX_PATH], *sl, con[64] = "";
        halo2_settings_ini_path(ini, sizeof ini);
        if (ini[0] && (sl = strrchr(ini, '\\')) != NULL) {
            strcpy(sl + 1, "server.ini");
            GetPrivateProfileStringA("server", "consoles", "0", con, sizeof con, ini);
        }
        if (con[0] && strcmp(con, "0") != 0) {
            env_if_unset("RECOMP_XBOX_TITLE_LAN_KEY", "1");
            env_if_unset("RECOMP_NET_CONSOLES", con);
        }
    }
    env_if_unset("RECOMP_XBOX_TITLE_LAN_KEY", s->syslink_consoles ? "1" : "0");
    /* and consoles on the LAN speak raw Ethernet (issue #47): Windows reaches the LAN card through Npcap, the Linux
     * game through its helper h2_console_link (nvnet_link.c); xemu needs neither */
    env_if_unset("RECOMP_NET_CONSOLES", s->syslink_consoles ? "1" : "0");
    /* XLink Kai (the toolkit's DDS client): looked for on this PC while the setting is on; F1 switches it live
     * (nvlink_kai_enable). The app name and version show in XLink Kai's Metrics. */
    env_if_unset("RECOMP_NET_KAI", s->xlinkkai ? "1" : "0");
    /* System Link over a VPN without broadcast (2026-12-10): [network] peers= in settings.ini (and a server's
     * [server] peers= in server.ini, same folder): addresses or names of other players' PCs, comma-separated, sent
     * every frame directly (nvnet_link.c). Players who find this PC are answered without it. */
    {
        char ini[MAX_PATH], dir[MAX_PATH], a[1024] = "", b[1024] = "", both[2100], *sl;
        halo2_settings_ini_path(ini, sizeof ini);
        if (ini[0]) {
            GetPrivateProfileStringA("network", "peers", "", a, sizeof a, ini);
            snprintf(dir, sizeof dir, "%s", ini);
            if ((sl = strrchr(dir, '\\')) != NULL) {
                strcpy(sl + 1, "server.ini");
                GetPrivateProfileStringA("server", "peers", "", b, sizeof b, dir);
            }
            snprintf(both, sizeof both, "%s%s%s", a, a[0] && b[0] ? "," : "", b);
            if (both[0]) env_if_unset("RECOMP_NET_PEERS", both);
        }
    }
    env_if_unset("RECOMP_NET_KAI_APP", "Halo 2 Recomp;" H2N_VERSION);
    env_if_unset("RECOMP_GPU_FXAA", "0");       /* FXAA and MSAA: test switches only */
    env_if_unset("RECOMP_GPU_MSAA", "1");
    /* Aniso only works on mip chains. */
    if (clamp_aniso(s->anisotropy) >= 2)
        env_if_unset("RECOMP_GPU_MIPS", "1");
    /* Hi-res textures (the pack in <game folder>\textures): switchable while
     * the game runs (halo2_gpu_apply_live), so it is not an env setting. */
    texpack_set_active(s->hires_textures);
}

/* h2_bot.c: the bots' difficulty (the levels as bits; 0 auto), and the file the programs on this PC share it in */
extern volatile int g_h2_bot_difficulty;
int h2_bot_difficulty_follow(int now);
void h2_bot_difficulty_set(int mask);
int h2_bot_difficulty_of_choice(int v);
int h2_bot_difficulty_choice(int mask);

void halo2_settings_boot(void)
{
    pending_init();
    h2_voices_tidy();                           /* before the language's default is chosen */
    halo2_settings_load(&s_cur);
    s_file = s_cur;
    s_file_known = 1;
    boot_env(&s_cur);
    /* The game's language: Halo 2 reads the console's language setting at start (the toolkit answers it from
     * RECOMP_XC_LANGUAGE, the Xbox number: the index + 1). A developer's RECOMP_XC_LANGUAGE wins; a player
     * release has dropped every RECOMP_* (h2_release.c), so there the setting decides. */
    {
        char n[4];
        snprintf(n, sizeof n, "%d", s_cur.language + 1);
        env_if_unset("RECOMP_XC_LANGUAGE", n);
        h2_tr_set(s_cur.language);
        fprintf(stderr, "[SETTINGS] language %s (console language %s)\n", h2_lang_code[s_cur.language],
                getenv("RECOMP_XC_LANGUAGE"));
        h2_voices_boot(s_cur.language);         /* Voices\\<language>: the campaign's voices */
    }
    h2_interp_set_enabled(s_cur.smooth_motion);   /* RECOMP_HALO2_INTERP=0/1 overrides it (test builds) */
    view_settings(&s_cur);
    widescreen_boot(s_cur.widescreen);
    h2_borders_boot(NULL);                      /* the borders folder beside the game */
    gpu_present_set_border(h2_borders_pixels);
    public_servers_apply(s_cur.public_server);
    g_h2_bot_difficulty = h2_bot_difficulty_of_choice(s_cur.bot_difficulty);   /* then the shared file's, if any */
    h2_bot_difficulty_follow(1);
    s_cur.bot_difficulty = h2_bot_difficulty_choice(g_h2_bot_difficulty);
    s_loaded = 1;
    fprintf(stderr,
            "[SETTINGS] display scale=%s fullscreen=%d vsync=%d aniso=%d aa=%s hires_textures=%d"
            " frame_rate=%s smooth_motion=%d fov=%d center_crosshair=%d; mouse aim=%d sens=%d%% invert=%d; system link %s"
            " xlinkkai=%d motion_blur=%d\n",
            halo2_scale_name(s_cur.resolution_scale), s_cur.fullscreen, s_cur.vsync,
            s_cur.anisotropy, s_cur.aa ? "smaa" : "off", s_cur.hires_textures,
            s_cur.frame_rate == 1 ? "60" : s_cur.frame_rate == 2 ? "30" : "auto", s_cur.smooth_motion,
            s_cur.fov, s_cur.center_crosshair, s_cur.mouse_aim, s_cur.mouse_sens, s_cur.mouse_invert,
            s_cur.syslink_consoles ? "consoles" : "recomp", s_cur.xlinkkai, s_cur.motion_blur);
}

const Halo2Settings *halo2_settings_get(void)
{
    if (!s_loaded) {
        halo2_settings_defaults(&s_cur);
        s_loaded = 1;
    }
    return &s_cur;
}

void halo2_settings_copy(Halo2Settings *s)
{
    if (s)
        *s = *halo2_settings_get();
}

/* The F1 menu opens: the bots' difficulty as it is now, which the shared file may have changed (a server's web
 * page, the launcher) */
void halo2_settings_bot_difficulty_now(void)
{
    int v;
    h2_bot_difficulty_follow(1);
    v = h2_bot_difficulty_choice(g_h2_bot_difficulty);
    pending_init();
    EnterCriticalSection(&s_pending_lock);
    s_cur.bot_difficulty = v;
    s_pending.bot_difficulty = v;
    LeaveCriticalSection(&s_pending_lock);
}

void halo2_gpu_apply_live(const Halo2Settings *s)
{
    char buf[16];
    int scale, aniso;

    if (!s)
        return;
    scale = clamp_scale(s->resolution_scale);
    aniso = clamp_aniso(s->anisotropy);

    if (scale == 0) {
        _putenv_s("RECOMP_GPU_SCALE", "native");
        gpu_scale_set_native();
    } else {
        snprintf(buf, sizeof buf, "%d", scale);
        _putenv_s("RECOMP_GPU_SCALE", buf);
        gpu_scale_set_integer(scale);
    }

    _putenv_s("RECOMP_FULLSCREEN", s->fullscreen ? "1" : "0");
    xbox_FramebufferWindowSetFullscreen(s->fullscreen ? 1 : 0);

    _putenv_s("RECOMP_PRESENT_VSYNC", s->vsync ? "1" : "0");
    gpu_present_set_vsync(s->vsync ? 1 : 0);

    snprintf(buf, sizeof buf, "%d", aniso == 1 ? 0 : aniso);
    _putenv_s("RECOMP_GPU_ANISO", buf);
    if (aniso >= 2)
        _putenv_s("RECOMP_GPU_MIPS", "1");
    halo2_gpu_set_aniso(aniso);

    _putenv_s("RECOMP_GPU_SMAA", s->aa ? "1" : "0");
    halo2_gpu_set_smaa(s->aa ? 1 : 0);
    halo2_gpu_set_fxaa(0);
    halo2_gpu_set_msaa(1);

    halo2_gpu_set_hires(s->hires_textures);
}

int halo2_settings_apply(const Halo2Settings *s, int save)
{
    Halo2Settings t;
    int old_diff;

    if (!s)
        return 0;
    t = *s;
    t.resolution_scale = clamp_scale(t.resolution_scale);
    t.fullscreen = t.fullscreen ? 1 : 0;
    t.vsync = t.vsync ? 1 : 0;
    t.anisotropy = clamp_aniso(t.anisotropy);
    t.aa = t.aa ? 1 : 0;
    if (t.widescreen < 0 || t.widescreen > 4) t.widescreen = 2;
    t.borders = t.borders ? 1 : 0;
    t.hires_textures = t.hires_textures ? 1 : 0;
    t.mouse_aim = t.mouse_aim ? 1 : 0;
    t.mouse_sens = clamp_sens(t.mouse_sens);
    t.mouse_invert = t.mouse_invert ? 1 : 0;
    t.vibration = t.vibration ? 1 : 0;
    if (t.gyro_aim < 0 || t.gyro_aim > 2) t.gyro_aim = 0;
    t.gyro_sens = clamp_sens(t.gyro_sens);
    t.gyro_invert_x = t.gyro_invert_x ? 1 : 0;
    t.gyro_invert_y = t.gyro_invert_y ? 1 : 0;
    t.crouch_toggle = t.crouch_toggle ? 1 : 0;
    pad_clamp(&t);
    t.zoom_hold = t.zoom_hold ? 1 : 0;
    if (t.frame_rate < 0 || t.frame_rate > 2) t.frame_rate = 0;
    t.smooth_motion = t.smooth_motion ? 1 : 0;
    t.fov = clamp_fov(t.fov);
    t.center_crosshair = t.center_crosshair ? 1 : 0;
    if (t.button_prompts < 0 || t.button_prompts > 6) t.button_prompts = 0;
    t.draw_distance = clamp_draw(t.draw_distance);
    if (t.language < 0 || t.language >= H2_LANG_COUNT) t.language = H2_LANG_EN;
    if (t.bot_difficulty < 0 || t.bot_difficulty > 6) t.bot_difficulty = 0;
    t.xlinkkai = t.xlinkkai ? 1 : 0;
    t.public_server = t.public_server ? 1 : 0;
    t.motion_blur = t.motion_blur ? 1 : 0;
    t.vol_master = clamp_vol(t.vol_master); t.vol_music = clamp_vol(t.vol_music);
    t.vol_dialogue = clamp_vol(t.vol_dialogue); t.vol_effects = clamp_vol(t.vol_effects);
    t.vol_ambient = clamp_vol(t.vol_ambient);
    mic_clamp(&t);
    if (t.speakers < 0 || t.speakers > 2) t.speakers = 0;
    t.reverb = t.reverb ? 1 : 0;
    pending_init();
    EnterCriticalSection(&s_pending_lock);
    old_diff = s_cur.bot_difficulty;
    s_cur = t;
    s_pending = t;
    s_loaded = 1;
    InterlockedExchange(&s_pending_live, 1);
    LeaveCriticalSection(&s_pending_lock);
    if (t.bot_difficulty != old_diff)          /* only a change of this row: another row's leaves a level set elsewhere */
        h2_bot_difficulty_set(h2_bot_difficulty_of_choice(t.bot_difficulty));
    h2_mouse_apply();                    /* mouse settings take effect at once */
    h2_interp_set_enabled(t.smooth_motion);   /* smooth motion: from the next frame */
    view_settings(&t);                        /* field of view: from the next frame */
    nvlink_kai_enable(t.xlinkkai);            /* XLink Kai: connect or leave at once */
    public_servers_apply(t.public_server);    /* the public servers: listed or not from the next rescan */
    if (save) {
        int ok = halo2_settings_save(&s_cur);
        halo2_settings_load(&t);
        EnterCriticalSection(&s_pending_lock);
        s_file = t;
        LeaveCriticalSection(&s_pending_lock);
        h2_diag_video("changed in the F1 menu");
        return ok;
    }
    return 1;
}

/* The microphone key (h2_keys.c): only this setting changes and is saved; the picture is not touched. */
void halo2_settings_set_mic(int mode)
{
    char path[MAX_PATH];
    pending_init();
    EnterCriticalSection(&s_pending_lock);
    s_cur.mic_mode = mode;
    s_pending.mic_mode = mode;
    s_file.mic_mode = mode;
    LeaveCriticalSection(&s_pending_lock);
    xbox_mic_set(s_cur.mic_mode, s_cur.mic_volume, s_cur.mic_auto, s_cur.mic_noise, 1);
    halo2_settings_ini_path(path, sizeof path);
    if (path[0]) cfg_put_in("audio", "mic_mode", mode, path);
}

int h2_file_changed(const char *path, H2FileWatch *w)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    unsigned long long t;
    if (!path[0] || !GetFileAttributesExA(path, GetFileExInfoStandard, &a))
        return 0;
    t = ((unsigned long long)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
    if (t == w->seen)
        return 0;
    if (t != w->last) {                       /* still being written, perhaps (one key at a time) */
        w->last = t;
        return 0;
    }
    w->seen = t;
    return 1;
}

int halo2_settings_follow_file(Halo2Settings *edit)
{
    enum { N = sizeof(Halo2Settings) / sizeof(int) };         /* every field is an int */
    static H2FileWatch w;
    H2FileWatch before = w;
    WIN32_FILE_ATTRIBUTE_DATA a;
    char path[MAX_PATH];
    Halo2Settings now, t;
    int i, n = 0, lang;

    if (!s_file_known)
        return 0;
    halo2_settings_ini_path(path, sizeof path);
    if (!h2_file_changed(path, &w))
        return 0;
    halo2_settings_load(&now);
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &a) ||
        (((unsigned long long)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime) != w.seen) {
        w = before;                           /* written again meanwhile: the next calls read it */
        return 0;
    }
    pending_init();
    EnterCriticalSection(&s_pending_lock);
    t = s_cur;
    lang = t.language;
    for (i = 0; i < N; i++) {
        int v = ((const int *)&now)[i];
        if (v == ((const int *)&s_file)[i])
            continue;
        n += v != ((const int *)&t)[i];
        ((int *)&t)[i] = v;
        if (edit) ((int *)edit)[i] = v;
    }
    s_file = now;
    LeaveCriticalSection(&s_pending_lock);
    if (!n)
        return 0;
    fprintf(stderr, "[SETTINGS] %d setting%s changed outside the game: taken\n", n, n == 1 ? "" : "s");
    halo2_settings_apply(&t, 0);
    if (t.language != lang)
        h2_tr_set(t.language);                /* the F1 menu at once; the game's text at the next start */
    return n;
}

const char *halo2_settings_last_apply(void)
{
    return s_last_apply;
}

void halo2_settings_pump(void)
{
    Halo2Settings t;

    pending_init();
    if (!s_pending_live)
        return;
    EnterCriticalSection(&s_pending_lock);
    if (!s_pending_live) {
        LeaveCriticalSection(&s_pending_lock);
        return;
    }
    t = s_pending;
    InterlockedExchange(&s_pending_live, 0);
    LeaveCriticalSection(&s_pending_lock);

    snprintf(s_last_apply, sizeof s_last_apply,
             "scale=%s fullscreen=%d vsync=%d aniso=%d aa=%s hires=%d smooth_motion=%d",
             halo2_scale_name(t.resolution_scale), t.fullscreen, t.vsync,
             t.anisotropy, t.aa ? "smaa" : "off", t.hires_textures, t.smooth_motion);
    fprintf(stderr, "[SETTINGS] live apply %s\n", s_last_apply);
    fflush(stderr);
    halo2_gpu_apply_live(&t);
}
