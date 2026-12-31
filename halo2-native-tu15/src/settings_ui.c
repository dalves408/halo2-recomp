/* settings_ui.c -- see settings_ui.h. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

#include "h2_lang.h"
#include "h2_voices.h"
#include "settings.h"
#include "settings_ui.h"
#include "keybinds.h"        /* kb_voice_on */
#define SU_TABLE_DEFINE
#include "settings_table.h"

int su_tab_rows(int tab, int *ids, int max)
{
    int i, n = 0;
    for (i = 0; i < SU_COUNT && n < max; i++)
        if (su_rows[i].tab == tab && (i < SU_MIC_MODE || i > SU_MIC_NOISE || kb_voice_on())) ids[n++] = i;
    return n;
}

const char *su_text(int id, int ix)
{
    const SuRow *r = &su_rows[id];
    if (ix < 0) ix = 0;
    if (ix >= r->n) ix = r->n - 1;
    return r->txt ? r->txt[ix] : h2_lang_name[ix];
}

const char *su_help(int id, int ix, const char *root)
{
    static int have, last = -1;
    static DWORD at;
    DWORD now = GetTickCount();
    if (id != SU_LANGUAGE || ix < 0) return su_rows[id].help;
    if (ix != last || now - at > 2000) { last = ix; at = now; have = h2_voices_installed(root, ix, NULL, 0); }
    if (!ix && have) return su_rows[id].help;       /* English is the game's own */
    return have ? "The game's text, the campaign's voices and these menus: you have this language's voice pack. The menus change at once, the game at its next start."
                : "The game's text and these menus. The campaign's voices stay as on your disc: a voice pack for this language can be added in Config.exe (GAMEPLAY).";
}

const char *su_pad_note(int id, const int v[H2P_COUNT])
{
    static char out[160];
    int other = id >= SU_PAD_JUMP && id < SU_PAD_STICKS ? h2_padmap_shared(v, id - SU_PAD_JUMP) : -1;
    if (other < 0) return NULL;
    snprintf(out, sizeof out, T("This button also does: %s."), T(su_rows[SU_PAD_JUMP + other].label));
    return out;
}

int su_step(int id, int ix, int dir)
{
    const SuRow *r = &su_rows[id];
    ix += dir;
    if (r->wrap) return (ix % r->n + r->n) % r->n;
    return ix < 0 ? 0 : (ix >= r->n ? r->n - 1 : ix);
}

int su_index_of(int id, int value)
{
    const SuRow *r = &su_rows[id];
    int i, best = 0;
    if (!r->val) return value < 0 || value >= r->n ? 0 : value;
    for (i = 0; i < r->n; i++)
        if (abs(r->val[i] - value) < abs(r->val[best] - value)) best = i;
    return best;
}

void su_load_ini(const char *path, int ix[SU_COUNT], int defaults)
{
    int i;
    for (i = 0; i < SU_COUNT; i++) {
        const SuRow *r = &su_rows[i];
        if (!r->val) {                       /* the language: kept by RESET DEFAULTS (it is the player's) */
            if (!defaults) ix[i] = h2_lang_load(path, h2_voices_default_ini(path));
            continue;
        }
        ix[i] = defaults || !path || !path[0] ? r->def
              : su_index_of(i, (int)GetPrivateProfileIntA(r->section, r->key, r->val[r->def], path));
    }
}

void su_save_ini(const char *path, const int ix[SU_COUNT])
{
    int i;
    char buf[16];
    for (i = 0; i < SU_COUNT; i++) {
        const SuRow *r = &su_rows[i];
        if (!r->val) {
            h2_lang_save(path, ix[i]);
            continue;
        }
        snprintf(buf, sizeof buf, "%d", r->val[ix[i] < 0 || ix[i] >= r->n ? r->def : ix[i]]);
        WritePrivateProfileStringA(r->section, r->key, buf, path);
    }
}

static int *field(struct Halo2Settings *s, int id)
{
    switch (id) {
    case SU_SCALE: return &s->resolution_scale;
    case SU_FULLSCREEN: return &s->fullscreen;
    case SU_VSYNC: return &s->vsync;
    case SU_FRAME_RATE: return &s->frame_rate;
    case SU_WIDESCREEN: return &s->widescreen;
    case SU_BORDERS: return &s->borders;
    case SU_AA: return &s->aa;
    case SU_ANISOTROPY: return &s->anisotropy;
    case SU_HIRES: return &s->hires_textures;
    case SU_SMOOTH: return &s->smooth_motion;
    case SU_MOTION_BLUR: return &s->motion_blur;
    case SU_DRAW_DISTANCE: return &s->draw_distance;
    case SU_FOV: return &s->fov;
    case SU_CROSSHAIR: return &s->center_crosshair;
    case SU_BUTTON_PROMPTS: return &s->button_prompts;
    case SU_LANGUAGE: return &s->language;
    case SU_BOT_DIFFICULTY: return &s->bot_difficulty;
    case SU_XLINKKAI: return &s->xlinkkai;
    case SU_PUBLIC_SERVER: return &s->public_server;
    case SU_SYSLINK: return &s->syslink_consoles;
    case SU_MOUSE_AIM: return &s->mouse_aim;
    case SU_MOUSE_SENS: return &s->mouse_sens;
    case SU_MOUSE_INVERT: return &s->mouse_invert;
    case SU_CROUCH_TOGGLE: return &s->crouch_toggle;
    case SU_ZOOM_HOLD: return &s->zoom_hold;
    case SU_VIBRATION: return &s->vibration;
#define P(i) case SU_PAD_JUMP + (i):
    P(0) P(1) P(2) P(3) P(4) P(5) P(6) P(7) P(8) P(9) P(10) P(11) P(12) return &s->pad[id - SU_PAD_JUMP];
#undef P
    case SU_GYRO_AIM: return &s->gyro_aim;
    case SU_GYRO_SENS: return &s->gyro_sens;
    case SU_GYRO_INVERT_X: return &s->gyro_invert_x;
    case SU_GYRO_INVERT_Y: return &s->gyro_invert_y;
    case SU_SPEAKERS: return &s->speakers;
    case SU_REVERB: return &s->reverb;
    case SU_VOL_MASTER: return &s->vol_master;
    case SU_VOL_MUSIC: return &s->vol_music;
    case SU_VOL_DIALOGUE: return &s->vol_dialogue;
    case SU_VOL_EFFECTS: return &s->vol_effects;
    case SU_VOL_AMBIENT: return &s->vol_ambient;
    case SU_MIC_MODE: return &s->mic_mode;
    case SU_MIC_VOLUME: return &s->mic_volume;
    case SU_MIC_AUTO: return &s->mic_auto;
    case SU_MIC_NOISE: return &s->mic_noise;
    }
    return NULL;
}

int su_get(const struct Halo2Settings *s, int id)
{
    int *f = field((struct Halo2Settings *)s, id);
    if (!f) return 0;
    /* toggles: anything but 0 is On */
    if (su_rows[id].val && su_rows[id].n == 2 && su_rows[id].val[0] == 0 && su_rows[id].val[1] == 1)
        return *f != 0;
    return su_index_of(id, *f);
}

void su_set(struct Halo2Settings *s, int id, int ix)
{
    int *f = field(s, id);
    const SuRow *r = &su_rows[id];
    if (!f) return;
    if (ix < 0) ix = 0;
    if (ix >= r->n) ix = r->n - 1;
    *f = r->val ? r->val[ix] : ix;
}

const char *su_unavailable(int id, const SuState *st)
{
    switch (id) {
    case SU_FOV:
        return st->live_rules ? "Fixed at 70 in this game: Xbox Live and XLink Kai games use the game's own view." : NULL;
    case SU_DRAW_DISTANCE:
        return st->live_rules ? "Fixed in this game: Xbox Live and XLink Kai games use the game's own distance (100%)." : NULL;
    case SU_MOUSE_AIM:
        return st->live_rules ? "Off in this game: Xbox Live and XLink Kai games are controller only." : NULL;
    case SU_SYSLINK:
        return !st->identity ? "Needs your console's verified identity: config.exe, XBOX LIVE tab." : NULL;
    case SU_HIRES:
        return !st->hires_installed ? "The hi-res texture pack is not installed." : NULL;
    }
    return NULL;
}
