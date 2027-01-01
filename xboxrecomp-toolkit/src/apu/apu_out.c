/*
 * APU output stage (see apu_out.h).
 *
 * The XDK DirectSound mixbin layout, as Halo 2 fills it (measured with
 * RECOMP_APU_BINSTATS on the Armory, 2026-12-17):
 *
 *   0 / 1   front left / right (2D voices: menus, music)
 *   2       center (dialogue)
 *   3       LFE
 *   4 / 5   back left / right
 *   6 / 7   front left / right of the 3D voices (the "crosstalk" bins)
 *   8 / 9   back left / right of the 3D voices
 *   10      the I3DL2 (room reverb) send, mono
 *   23 / 24 the player's own sounds (shots, footsteps, reloads): an effect gives them back on 6 / 7
 *   25      their reverb send: given back on 10
 *   31      a voice's multipass input, read back by the voice processor
 *   11..30  other effect sends
 *
 * The old passthrough summed even bins to the left and odd bins to the
 * right, so the center (dialogue), the LFE and the reverb send all played
 * in the left ear only, and the reverb send played dry.
 *
 * Here the bins become a 5.1 bed (FL FR C LFE BL BR); the reverb send goes
 * through the reverb of the room the listener is in (the title's own I3DL2
 * numbers, g_apu_out_rooms), whose output joins the four corner channels; then
 * the bed is played as stereo (an ITU downmix), as headphones (each speaker
 * placed around the head with a spherical-head model), or as six channels.
 */
#include "apu_out.h"
#include "apu_simd.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

#define FS      48000.0f
#define N       32

volatile int   g_apu_out_mode = APU_OUT_STEREO;
volatile float g_apu_out_master = 1.0f;
volatile int   g_apu_out_reverb = 1;
volatile uint8_t g_apu_out_return[32] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

enum { FL, FR, C, LFE, BL, BR, NCH };

/* ---- room reverb: two rooms, each the game's own I3DL2 numbers ---------- */

/* On the console the GP's effect image runs one reverb per listener environment. Here each is: the send through the
 * room's high-frequency level and four all-passes (so nothing comes back as a lone copy of a footstep or a shot), a
 * group of early reflections, and an 8-line feedback delay network as the late field. The late level names the
 * loudness of the whole tail whatever the decay time, so the network's gain is taken out. What the numbers mean was
 * checked against the notes of kirklandsig/halo2-decompiled (GPL-3.0), port/sound/README.md. */
#define RV_LINES 8
#define RV_MAXLEN 3000
#define RV_PRE 65536                /* 1.36 s: both delays together */
#define RV_AP 4
#define RV_EARLY 4
#define RV_MIN 1153                 /* the shortest line: the late field's own first delay */
static const int rv_len[RV_LINES] = { RV_MIN, 1327, 1559, 1801, 2053, 2311, 2633, 2971 };
static const int rv_ap_len[RV_AP] = { 37, 83, 157, 281 };
/* early reflections: places between the first one and the late field, and signs, for FL FR BL BR */
static const float rv_ep[4][RV_EARLY] = {
    { 0.00f, 0.27f, 0.52f, 0.81f }, { 0.00f, 0.34f, 0.61f, 0.76f },
    { 0.09f, 0.41f, 0.67f, 0.93f }, { 0.15f, 0.30f, 0.56f, 0.98f } };
static const float rv_es[RV_EARLY] = { 0.5f, 0.5f, -0.5f, 0.5f };
/* four outputs from four Hadamard rows: uncorrelated tails */
static const float rv_row[4][RV_LINES] = {
    { 1, -1, 1, -1, 1, -1, 1, -1 }, { 1, 1, -1, -1, 1, 1, -1, -1 },
    { 1, -1, -1, 1, 1, -1, -1, 1 }, { 1, 1, 1, 1, -1, -1, -1, -1 } };

typedef struct { float k, x1, y1; } RvLp;       /* one-pole low-pass, k < 0: open */

typedef struct {
    ApuOutRoom p;                   /* what the title asked for */
    int have, awake, quiet;
    RvLp hf;
    float apc, ap[RV_AP][300];
    int   appos[RV_AP];
    float pre[RV_PRE];
    int   prepos;
    int   tap[4][RV_EARLY], late;   /* delays in use, and the next ones: changed while the taps are silent */
    int   ntap[4][RV_EARLY], nlate;
    float fade;
    float early, tail, tearly, ttail, out[4], tout[4];      /* gains, and what they glide to */
    float buf[RV_LINES][RV_MAXLEN];
    int   pos[RV_LINES];
    float g[RV_LINES];
    float lc[3][RV_LINES], lx[RV_LINES], ly[RV_LINES];      /* the lines' low-passes: y = c0 x + c1 x1 + c2 y1 */
} RvRoom;
static RvRoom rv_room[2];
static int rv_map[2] = { 0, 1 };    /* the title's environment -> the room that plays it */
static int rv_tick;

void (*volatile g_apu_out_rooms)(ApuOutRoom room[2]);

/* no title hook: one mid-sized room */
static const ApuOutRoom rv_default = { 0.0f, -2.0f, -4.4f, 0.007f, -3.2f, 0.022f, 1.4f, 0.5f, 1.0f, 5000.0f, { 1, 1, 1, 1 } };

static float rv_db(float db) { return db <= -63.9f ? 0.0f : powf(10.0f, db / 20.0f); }

/* the low-pass whose level at `hz` is g times that of the lows */
static float rv_lpk(float g, float hz)
{
    if (g > 0.999f) return -1.0f;
    if (g < 0.001f) g = 0.001f;
    return tanf(3.14159265f * hz / FS) * g / sqrtf(1.0f - g * g);
}

static float rv_lp(RvLp *l, float x)
{
    float y;
    if (l->k < 0.0f) { l->x1 = l->y1 = x; return x; }
    y = (l->k * (x + l->x1) + (1.0f - l->k) * l->y1) / (1.0f + l->k);
    if (fabsf(y) < 1e-15f) y = 0.0f;
    l->x1 = x; l->y1 = y;
    return y;
}

static float rv_clamp(float v, float lo, float hi) { return v >= lo ? (v <= hi ? v : hi) : lo; }   /* NaN: lo */

static void rv_set(RvRoom *r, const ApuOutRoom *in)
{
    ApuOutRoom p = *in;
    float room = rv_db(rv_clamp(p.room_db, -100.0f, 20.0f)), first, sum = 0.0f, hz, t60;
    int i, j, base, span;

    for (i = 0; i < 4; i++) r->tout[i] = rv_clamp(p.gain[i], 0.0f, 2.0f);
    memcpy(p.gain, r->p.gain, sizeof p.gain);           /* the four levels follow the listener: no new room */
    if (r->have && !memcmp(&p, &r->p, sizeof p)) return;
    r->p = p;
    hz = rv_clamp(p.hf_hz, 100.0f, 20000.0f);
    r->hf.k = rv_lpk(rv_db(rv_clamp(p.room_hf_db, -60.0f, 0.0f)), hz);
    r->apc = 0.7f * rv_clamp(p.diffusion, 0.0f, 1.0f);
    first = rv_clamp(p.early_delay, 0.0f, 0.6f);
    base = (int)(first * FS);
    span = (int)(rv_clamp(p.late_delay, 0.0f, 0.6f) * FS);
    for (i = 0; i < 4; i++)
        for (j = 0; j < RV_EARLY; j++)
            r->ntap[i][j] = base + (int)(rv_ep[i][j] * (span > 240 ? span : 240)) + 1;
    r->nlate = base + span > RV_MIN ? base + span - RV_MIN + 1 : 1;
    t60 = rv_clamp(p.decay, 0.05f, 30.0f);
    for (i = 0; i < RV_LINES; i++) {
        float hr = rv_clamp(p.hf_ratio, 0.05f, 1.0f);
        r->g[i] = powf(10.0f, -3.0f * rv_len[i] / (t60 * FS));
        float k = rv_lpk(powf(10.0f, -3.0f * rv_len[i] / (t60 * FS) * (1.0f / hr - 1.0f)), hz);
        r->lc[0][i] = k < 0.0f ? 1.0f : k / (1.0f + k);     /* as rv_lp; k < 0: open */
        r->lc[1][i] = k < 0.0f ? 0.0f : k / (1.0f + k);
        r->lc[2][i] = k < 0.0f ? 0.0f : (1.0f - k) / (1.0f + k);
        sum += r->g[i] * r->g[i] / RV_LINES;
    }
    r->tearly = room * rv_db(rv_clamp(p.early_db, -100.0f, 10.0f));
    r->ttail = room * rv_db(rv_clamp(p.late_db, -100.0f, 20.0f)) * sqrtf(1.0f - sum);
    if (!r->have || !r->awake) {                        /* the first room, or a silent one: at once */
        memcpy(r->tap, r->ntap, sizeof r->tap); r->late = r->nlate; r->fade = 1.0f;
        r->early = r->tearly; r->tail = r->ttail; memcpy(r->out, r->tout, sizeof r->out);
        r->have = 1;
    }
}

static int rv_same(const ApuOutRoom *a, const ApuOutRoom *b)
{
    return !memcmp(a, b, offsetof(ApuOutRoom, gain));
}

/* Every 16 frames (11 ms): the title's two environments. When it moves a room from one place to the other, the reverb
 * that already plays it moves along, so its tail goes on. */
static void rv_update(void)
{
    ApuOutRoom n[2];
    void (*get)(ApuOutRoom room[2]) = g_apu_out_rooms;

    memset(n, 0, sizeof n);
    n[0] = n[1] = rv_default;
    memset(n[1].gain, 0, sizeof n[1].gain);
    if (get) get(n);
    if (rv_room[0].have && !rv_same(&n[0], &rv_room[rv_map[0]].p) && !rv_same(&n[1], &rv_room[rv_map[1]].p) &&
        (rv_same(&n[0], &rv_room[rv_map[1]].p) || rv_same(&n[1], &rv_room[rv_map[0]].p))) {
        rv_map[0] ^= 1; rv_map[1] ^= 1;
    }
    rv_set(&rv_room[rv_map[0]], &n[0]);
    rv_set(&rv_room[rv_map[1]], &n[1]);
}

/* in: the mono send; adds to out: FL FR BL BR */
static void rv_sample(RvRoom *r, float in, float out[4])
{
    const float glide = 0.002f;                         /* ~10 ms */
    float o[RV_LINES], v[RV_LINES], a, b, x, late;
    int i, k, h, moving;

    if (in == 0.0f && !r->awake) return;
    if (in != 0.0f) { r->awake = 1; r->quiet = 0; }
    r->early += glide * (r->tearly - r->early);
    r->tail  += glide * (r->ttail - r->tail);
    moving = r->late != r->nlate || memcmp(r->tap, r->ntap, sizeof r->tap);
    if (moving) {
        r->fade -= 1.0f / 256.0f;
        if (r->fade <= 0.0f) { r->fade = 0.0f; memcpy(r->tap, r->ntap, sizeof r->tap); r->late = r->nlate; }
    } else if (r->fade < 1.0f) {
        r->fade += 1.0f / 256.0f;
        if (r->fade > 1.0f) r->fade = 1.0f;
    }

    x = rv_lp(&r->hf, in);
    for (i = 0; i < RV_AP; i++) {
        float d = r->ap[i][r->appos[i]], w = x + r->apc * d;
        if (fabsf(w) < 1e-15f) w = 0.0f;
        r->ap[i][r->appos[i]] = w;
        if (++r->appos[i] >= rv_ap_len[i]) r->appos[i] = 0;
        x = d - r->apc * w;
    }
    r->pre[r->prepos] = x;
    late = r->pre[(r->prepos - r->late) & (RV_PRE - 1)] * r->fade;

    for (i = 0; i < RV_LINES; i++) o[i] = r->buf[i][r->pos[i]];
    for (i = 0; i < RV_LINES; i += 4) {
        ApuV4 x4 = v4_load(o + i), y4;
        y4 = v4_add(v4_add(v4_mul(v4_load(r->lc[0] + i), x4), v4_mul(v4_load(r->lc[1] + i), v4_load(r->lx + i))),
                    v4_mul(v4_load(r->lc[2] + i), v4_load(r->ly + i)));
        y4 = v4_flush(y4, 1e-15f);
        v4_store(r->lx + i, x4); v4_store(r->ly + i, y4);
        v4_store(v + i, v4_mul(v4_load(r->g + i), y4));
    }
    for (i = 0; i < 4; i++) {
        float e = 0.0f, t = 0.0f;
        r->out[i] += glide * (r->tout[i] - r->out[i]);
        for (k = 0; k < RV_EARLY; k++)
            e += rv_es[k] * r->pre[(r->prepos - r->tap[i][k]) & (RV_PRE - 1)];
        t = v4_sum(v4_add(v4_mul(v4_load(rv_row[i]), v4_load(o)), v4_mul(v4_load(rv_row[i] + 4), v4_load(o + 4))));
        out[i] += r->out[i] * (r->early * r->fade * e + r->tail * t);
    }
    /* Hadamard mix, in place (butterflies: the fours first), then 1/sqrt(8) */
    { ApuV4 p = v4_load(v), q = v4_load(v + 4); v4_store(v, v4_add(p, q)); v4_store(v + 4, v4_sub(p, q)); }
    for (h = 1; h < 4; h <<= 1)
        for (i = 0; i < RV_LINES; i += h << 1)
            for (k = i; k < i + h; k++) {
                a = v[k]; b = v[k + h];
                v[k] = a + b; v[k + h] = a - b;
            }
    b = 0.0f;
    for (i = 0; i < RV_LINES; i++) {
        float w = (late + v[i]) * 0.35355339f;
        if (fabsf(w) < 1e-15f) w = 0.0f;
        r->buf[i][r->pos[i]] = w;
        if (fabsf(w) > b) b = fabsf(w);
        if (++r->pos[i] >= rv_len[i]) r->pos[i] = 0;
    }
    r->prepos = (r->prepos + 1) & (RV_PRE - 1);
    /* asleep once nothing went in for as long as both delays and the network is below hearing */
    if (b > 1e-7f) r->quiet = 0;
    else if (++r->quiet > RV_PRE) {
        r->awake = 0;
        memset(r->buf, 0, sizeof r->buf);
    }
}

/* ---- headphones: five speakers around a spherical head ----------------- */

/* Each speaker reaches each ear through a delay (the interaural time
 * difference, Woodworth) and a one-pole/one-zero head-shadow filter (Brown
 * and Duda's spherical head): bright on the near side, dull on the far side.
 * The back speakers lose a little treble as the outer ear shades them. */
#define HP_SPK 5
#define HP_DMAX 64
static const float hp_az[HP_SPK] = { -30.0f, 30.0f, 0.0f, -110.0f, 110.0f };   /* FL FR C BL BR */
static const int   hp_ch[HP_SPK] = { FL, FR, C, BL, BR };
typedef struct { int delay; float b0, b1, a1, x1, y1; float back, lp; } HpPath;
static HpPath hp[HP_SPK][2];
static float hp_hist[HP_SPK][HP_DMAX];
static int   hp_pos;
static int   hp_ready;

static void hp_init(void)
{
    const float pi = 3.14159265f, a = 0.0875f, c = 343.0f;
    const float w0 = c / a;                 /* rad/s */
    const float T = 1.0f / FS;
    int s, e;
    for (s = 0; s < HP_SPK; s++)
        for (e = 0; e < 2; e++) {
            HpPath *p = &hp[s][e];
            float ear = e ? 90.0f : -90.0f;
            float th = fabsf(hp_az[s] - ear);   /* angle from the ear's axis, degrees */
            float alpha, k, itd;
            if (th > 180.0f) th = 360.0f - th;
            alpha = (1.0f + 0.1f / 2.0f) + (1.0f - 0.1f / 2.0f) * cosf(th / 150.0f * pi);
            /* H(s) = (alpha s + 2 w0) / (s + 2 w0), bilinear with k = 2/T */
            k = 2.0f / T;
            {
                float n0 = alpha * k + 2.0f * w0, n1 = -alpha * k + 2.0f * w0;
                float d0 = k + 2.0f * w0,          d1 = -k + 2.0f * w0;
                p->b0 = n0 / d0; p->b1 = n1 / d0; p->a1 = d1 / d0;
            }
            /* the far ear hears it later: (a/c)(theta + sin theta) for the
             * angle past the side, theta in radians */
            {
                float az = hp_az[s] * pi / 180.0f;
                float side = e ? -sinf(az) : sinf(az);     /* > 0: this is the far ear */
                float th2 = asinf(fabsf(sinf(az)));
                itd = side > 0.0f ? (a / c) * (th2 + sinf(th2)) : 0.0f;
            }
            p->delay = (int)(itd * FS + 0.5f);
            if (p->delay >= HP_DMAX) p->delay = HP_DMAX - 1;
            p->back = fabsf(hp_az[s]) > 90.0f ? 0.55f : 0.0f;   /* pinna shade: lowpass mix */
            p->x1 = p->y1 = p->lp = 0.0f;
        }
    hp_ready = 1;
}

static float hp_path(HpPath *p, float x)
{
    float y = p->b0 * x + p->b1 * p->x1 - p->a1 * p->y1;
    p->x1 = x; p->y1 = y;
    if (p->back > 0.0f) {
        p->lp += 0.45f * (y - p->lp);          /* ~4 kHz one-pole */
        y = y * (1.0f - p->back) + p->lp * p->back;
    }
    return y;
}

/* ---- speech by radio --------------------------------------------------- */

/* The console ran a small program on one bin: an equalizer, a distortion, a second equalizer, a level. Halo 2 asks for
 * 30 dB less around 120 Hz before it, 30 dB less around 80 Hz after it and a level of 0.25, and plays the result from
 * all six speakers; it takes the highs away itself (1.2 kHz). The bend of the distortion is not known: this one is
 * ours, a soft clip that gives a voice its overtones back and lets the noise in a pause stay low. */
typedef struct { float b0, b1, b2, a1, a2, x1, x2, y1, y2; } RadioEq;
static RadioEq radio_eq[2];
static int radio_ready, radio_tail;
#define RADIO_LEVEL 0.25f
#define RADIO_TOP   0.35f     /* where the clip flattens out */
#define RADIO_GAIN  10.0f     /* of quiet speech, which keeps a line about as loud as without the radio */

static void radio_eq_set(RadioEq *e, float hz, float db, float q)
{
    float w = 6.2831853f * hz / FS, h = powf(10.0f, db / 40.0f);
    float a = sinf(w) * sinhf(0.5f / q), n = 1.0f + a / h;
    memset(e, 0, sizeof(*e));
    e->b0 = (1.0f + a * h) / n; e->b1 = e->a1 = -2.0f * cosf(w) / n;
    e->b2 = (1.0f - a * h) / n; e->a2 = (1.0f - a / h) / n;
}

static float radio_eq_step(RadioEq *e, float x)
{
    float y = e->b0 * x + e->b1 * e->x1 + e->b2 * e->x2 - e->a1 * e->y1 - e->a2 * e->y2;
    e->x2 = e->x1; e->x1 = x;
    e->y2 = e->y1; e->y1 = fabsf(y) < 1e-9f ? 0.0f : y;
    return e->y1;
}

/* in: the speech, out: the same for every speaker. 0: silent, out not written. */
static int radio_frame(const float *in, float *out)
{
    int i, any = 0;
    for (i = 0; i < N; i++) any |= in[i] != 0.0f;
    if (any) radio_tail = 300;                  /* 0.2 s for the equalizers to ring out */
    if (!radio_tail) return 0;
    if (!radio_ready) {
        radio_eq_set(&radio_eq[0], 120.0f, -30.0f, 0.5f);
        radio_eq_set(&radio_eq[1], 80.0f, -30.0f, 0.5f);
        radio_ready = 1;
    }
    radio_tail--;
    for (i = 0; i < N; i++)
        out[i] = RADIO_LEVEL * radio_eq_step(&radio_eq[1], RADIO_TOP * tanhf(RADIO_GAIN / RADIO_TOP * radio_eq_step(&radio_eq[0], in[i])));
    return 1;
}

/* ---- the frame --------------------------------------------------------- */

static int16_t to16(float v)
{
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    return (int16_t)(v * 32767.0f);
}

void apu_out_frame(const float mixbins[][32], int nbins, int16_t st[][2], int16_t six[][6])
{
    const int mode = g_apu_out_mode, reverb = g_apu_out_reverb;
    const float master = g_apu_out_master;
    const float k707 = 0.70710678f;
    /* On headphones the placed sounds (bins 6 to 9) go straight to the ears: the voices' own ear filters have put them
     * in place already, and the made-up speakers would do it twice. */
    const int ears = mode == APU_OUT_HEADPHONES && !six;
    float speech[N];
    int i, b, radio = 0;

    if (reverb && (rv_tick++ & 15) == 0) rv_update();
    if (!hp_ready) hp_init();

    for (b = 11; b < nbins; b++)
        if (g_apu_out_return[b & 31] == APU_OUT_RADIO) { radio = radio_frame(mixbins[b], speech); break; }

    for (i = 0; i < N; i++) {
        float ch[NCH], send = 0.0f, rv[4];
        float el = nbins > 6 ? mixbins[6][i] : 0.0f, er = nbins > 7 ? mixbins[7][i] : 0.0f;
        float rl = nbins > 8 ? mixbins[8][i] : 0.0f, rr = nbins > 9 ? mixbins[9][i] : 0.0f;
        if (ears) { el = (el + k707 * rl) * master; er = (er + k707 * rr) * master; }
        ch[FL]  = mixbins[0][i] + (ears ? 0.0f : el);
        ch[FR]  = mixbins[1][i] + (ears ? 0.0f : er);
        ch[C]   = nbins > 2 ? mixbins[2][i] : 0.0f;
        ch[LFE] = nbins > 3 ? mixbins[3][i] : 0.0f;
        ch[BL]  = (nbins > 4 ? mixbins[4][i] : 0.0f) + (ears ? 0.0f : rl);
        ch[BR]  = (nbins > 5 ? mixbins[5][i] : 0.0f) + (ears ? 0.0f : rr);
        if (nbins > 10) send = mixbins[10][i];
        for (b = 11; b < nbins; b++) {          /* effect sends */
            static const uint8_t to[10] = { FL, FR, C, LFE, BL, BR, FL, FR, BL, BR };
            uint8_t r = g_apu_out_return[b & 31];
            if (r == 10)     send += mixbins[b][i];
            else if (r < 10) ch[to[r]] += mixbins[b][i];
            else if (r == APU_OUT_RADIO) continue;
            else if (r == APU_OUT_BOTH) { ch[FL] += 0.5f * mixbins[b][i]; ch[FR] += 0.5f * mixbins[b][i]; }
            else if (b & 1)  ch[FR] += mixbins[b][i];
            else             ch[FL] += mixbins[b][i];
        }
        if (reverb) {
            rv[0] = rv[1] = rv[2] = rv[3] = 0.0f;
            rv_sample(&rv_room[0], send, rv);
            rv_sample(&rv_room[1], send, rv);
            ch[FL] += rv[0]; ch[FR] += rv[1]; ch[BL] += rv[2]; ch[BR] += rv[3];
        } else {                                /* dry, centred: no longer left only */
            ch[FL] += send * k707; ch[FR] += send * k707;
        }
        if (radio) for (b = 0; b < NCH; b++) ch[b] += speech[i];
        for (b = 0; b < NCH; b++) ch[b] *= master;

        if (six) {
            for (b = 0; b < NCH; b++) six[i][b] = to16(ch[b]);
        }
        if (st) {
            float l, r;
            if (mode == APU_OUT_HEADPHONES) {
                int s, j;
                l = r = 0.0f;
                for (s = 0; s < HP_SPK; s++) hp_hist[s][hp_pos] = ch[hp_ch[s]];
                for (s = 0; s < HP_SPK; s++)
                    for (j = 0; j < 2; j++) {
                        int p = hp_pos - hp[s][j].delay;
                        float y;
                        if (p < 0) p += HP_DMAX;
                        y = hp_path(&hp[s][j], hp_hist[s][p]);
                        if (j) r += y; else l += y;
                    }
                hp_pos = (hp_pos + 1) % HP_DMAX;
                l = l * 0.75f + (ears ? el : 0.0f) + ch[LFE] * 0.5f;
                r = r * 0.75f + (ears ? er : 0.0f) + ch[LFE] * 0.5f;
            } else {                            /* ITU stereo downmix */
                l = ch[FL] + k707 * ch[C] + k707 * ch[BL] + 0.5f * ch[LFE];
                r = ch[FR] + k707 * ch[C] + k707 * ch[BR] + 0.5f * ch[LFE];
            }
            st[i][0] = to16(l);
            st[i][1] = to16(r);
        }
    }
}
