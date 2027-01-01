/*
 * Audio settings (issue #37 follow-up, 2026-12-17): volume by category, the
 * speaker setup and the room reverb.
 *
 * Volume by category: a sound's gain in dB comes from sub_0021F780 and
 * sub_0021F7F0 (its sound class's gain bounds plus its scale's); the hook
 * there (analysis/apply-gen-patches.py 56) records the class byte in
 * g_h2_snd_cls and adds g_h2_class_db[class]. Halo 2's 54 sound classes
 * (sound\sound_classes, sncl) fall into four sliders here: music, dialogue,
 * ambient and effects (everything else). Master is the output stage's gain
 * (xboxrecomp-toolkit apu_out.c), so it also covers the menus' sounds.
 *
 * Speaker setup: stereo, headphones (the 5.1 bed placed around the head) or
 * 5.1 speakers (six channels to the device). For headphones and 5.1 the game
 * is told the console is set to Dolby Digital (XC_AUDIO 0x10002), so it pans
 * its 3D sounds front and back and puts dialogue in the center; the game reads
 * that once, at its start. Stereo keeps the console's stereo setting.
 */
#include <math.h>
#include <stdint.h>
#include <string.h>

#include <stddef.h>
#include "settings.h"

uint8_t g_h2_snd_cls;            /* the class of the sound whose gain is being worked out */
float   g_h2_class_db[64];       /* dB added to a class's gain: its category's slider */

/* xboxrecomp-toolkit */
extern volatile int   g_apu_out_mode;
extern volatile float g_apu_out_master;
extern volatile int   g_apu_out_reverb;
extern volatile unsigned long g_xbox_audio_flags;
void xa2_set_channels(int channels);

enum { CAT_EFFECTS, CAT_MUSIC, CAT_DIALOGUE, CAT_AMBIENT };

static int class_category(int c)
{
    switch (c) {
    case 32: case 38:                               /* music, cinematic_music */
        return CAT_MUSIC;
    case 19: case 45: case 46: case 47: case 48:    /* unit_dialog, cortana_mission, cortana_cinematic,
                                                     * mission_dialog, cinematic_dialog */
        return CAT_DIALOGUE;
    case 29: case 33: case 34: case 37:             /* device_stationary, ambient_nature, ambient_machinery,
                                                     * object_looping */
        return CAT_AMBIENT;
    default:
        return CAT_EFFECTS;
    }
}

/* A slider's percent as a gain: squared, so the middle of the slider sounds
 * like the middle (50% is -12 dB); 0 is silent. */
static float pct_gain(int pct)
{
    float g;
    if (pct <= 0) return 0.0f;
    if (pct > 100) pct = 100;
    g = pct / 100.0f;
    return g * g;
}

static float pct_db(int pct)
{
    float g = pct_gain(pct);
    return g > 0.0f ? 20.0f * log10f(g) : -200.0f;
}

/*
 * Room reverb: the game gives each place its own I3DL2 numbers (the sound environment tags) and keeps the two the
 * listener is between in its sound driver's globals, with how much of each is heard. Its effect image on the GP made
 * the echo; here apu_out.c does, from the same numbers. Read on the sound thread; a value caught half way through a
 * change is right 11 ms later.
 * The globals (pointer at 0x52D674): +0x2950 two reverbs of 0x48 bytes, +0x29E0 two scales, +0x29E8 two arcs of 0x10
 * bytes. 0x474D94: the global reverb gain (a script global).
 */
typedef struct {                    /* xboxrecomp-toolkit apu_out.h */
    float room_db, room_hf_db, early_db, early_delay, late_db, late_delay, decay, hf_ratio, diffusion, hf_hz, gain[4];
} ApuOutRoom;
extern void (*volatile g_apu_out_rooms)(ApuOutRoom room[2]);
extern volatile uint8_t g_apu_out_return[32];
ptrdiff_t xbox_GetMemoryOffset(void);

static float overlap(float lo, float hi, float a, float b)
{
    float u = hi < b ? hi : b, l = lo > a ? lo : a;
    return u > l ? u - l : 0.0f;
}

static float pin(float v, float lo, float hi) { return v >= lo ? (v <= hi ? v : hi) : lo; }

static void rooms(ApuOutRoom room[2])
{
    /* the half circle each speaker stands for (front left, front right, back left, back right), as the game cuts the
     * -2 pi .. 2 pi of an arc: its sub_00225890 */
    static const float Q = 0.785398185f;
    static const float side[4][6] = {
        { -1, 3, 7, 8, -8, -5 }, { -3, 1, 5, 8, -8, -7 }, { 1, 5, -7, -3, 0, 0 }, { 3, 7, -5, -1, 0, 0 } };
    const uint8_t *m = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t g;
    float v[12], arc[4], scale, all;
    int i, c;

    memcpy(&g, m + 0x52D674, 4);
    memcpy(&all, m + 0x474D94, 4);
    all = all > 0.0f ? pin(20.0f * log10f(all), -64.0f, 0.0f) : -64.0f;
    for (i = 0; i < 2; i++) {
        ApuOutRoom *r = &room[i];
        if (g < 0x10000u || g > 0x07FFFFFFu - 0x3000u) { r->room_db = -100.0f; continue; }   /* no sound driver yet */
        memcpy(v, m + g + 0x2950 + i * 0x48 + 8, sizeof v);
        memcpy(&scale, m + g + 0x29E0 + i * 4, 4);
        memcpy(arc, m + g + 0x29E8 + i * 0x10, sizeof arc);
        /* v: room, room HF, rolloff, decay, decay HF ratio, reflections, their delay, reverb, its delay, diffusion,
         * density, HF reference. The game's own limits (sub_002256F0). */
        r->room_db     = pin(all + v[0], -64.0f, 0.0f);
        r->room_hf_db  = pin(all + v[1], -64.0f, 0.0f);
        r->decay       = v[3];
        r->hf_ratio    = v[4];
        r->early_db    = pin(all + v[5], -64.0f, 10.0f);
        r->early_delay = v[6];
        r->late_db     = pin(all + v[7], -64.0f, 20.0f);
        r->late_delay  = v[8];
        r->diffusion   = v[9];
        r->hf_hz       = v[11];
        for (c = 0; c < 4; c++) {
            const float *s = side[c];
            float f = (overlap(arc[0], arc[1], s[0] * Q, s[1] * Q) + overlap(arc[0], arc[1], s[2] * Q, s[3] * Q) +
                       overlap(arc[0], arc[1], s[4] * Q, s[5] * Q)) * 0.318309873f;
            r->gain[c] = pin(((f - arc[3]) * arc[2] + arc[3]) * scale, 0.0f, 1.0f);
        }
    }
}

void h2_audio_apply(const Halo2Settings *s, int at_start)
{
    float db[4];
    int c, sp = s->speakers;
    if (sp < 0 || sp > 2) sp = 0;
    db[CAT_EFFECTS]  = pct_db(s->vol_effects);
    db[CAT_MUSIC]    = pct_db(s->vol_music);
    db[CAT_DIALOGUE] = pct_db(s->vol_dialogue);
    db[CAT_AMBIENT]  = pct_db(s->vol_ambient);
    for (c = 0; c < 64; c++)
        g_h2_class_db[c] = db[class_category(c)];
    g_apu_out_master = pct_gain(s->vol_master);
    g_apu_out_reverb = s->reverb ? 1 : 0;
    g_apu_out_mode = sp;
    g_apu_out_rooms = rooms;
    /* the returns of the game's effect buffers: the player's own sounds left and right, and their reverb send (before,
     * left and right were swapped and the reverb send played dry in the right ear) */
    g_apu_out_return[23] = 6;
    g_apu_out_return[24] = 7;
    g_apu_out_return[25] = 10;
    g_apu_out_return[13] = 12;      /* speech by radio (APU_OUT_RADIO) */
    g_apu_out_return[14] = 11;      /* what the game plays into itself (APU_OUT_BOTH) */
    xa2_set_channels(sp == 2 ? 6 : 2);
    if (at_start)                                   /* the game reads it once */
        g_xbox_audio_flags = sp ? 0x10002ul : 0ul;
}
