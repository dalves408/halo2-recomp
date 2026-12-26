/*
 * h2_buttons.c -- button prompts for the device in use (GitHub issue #29).
 *
 * The game draws its button icons ("Press <A> to ...") as characters of its own fonts, in the private-use
 * range; the strings' U+E44x tokens resolve to them through the control layout. Seen on a test PC 2026-12-14
 * (data\buttons.dump):
 *   U+E100 A, E101 B, E102 X, E103 Y (round, 16x18), E104 black, E105 white (16x18),
 *   E106 left trigger, E107 right trigger (45x19: a pair of triggers, one lit), E10C start, E10D back (16x18),
 *   E10E left stick, E10F right stick (38x19: a pair of sticks, one lit). E108-E10B are most likely the d-pad
 *   (not seen yet). E11x are weapon pictures and E008 a padlock: left alone.
 * A character's picture goes through the 256x256 glyph cache:
 *   sub_0001F470  draws one character (cdecl: arg1 = font index, arg2 = the character); on a cache miss it
 *                 calls sub_0001F5A0 with the glyph id;
 *   sub_0001F5A0  finds room in the cache, decodes the glyph (sub_00143460) into a 16-bit A4R4G4B4 buffer on
 *                 its stack (esp + 0x30, one row per glyph width, header at MEM32(esp + 0x14): width +4,
 *                 height +6) and copies it into the cache texture at loc_0001F926.
 * Hooks (analysis/apply-gen-patches.py, patch 54): h2_btn_char at sub_0001F470's entry records the character
 * and, when the style changed, empties the glyph cache so every icon is decoded again; h2_btn_glyph at
 * loc_0001F926 redraws the decoded buffer in the style in use before the copy.
 *
 * Styles: Xbox (the game's own icons), PlayStation (cross, circle, square, triangle; L1/R1, L2/R2, L3/R3,
 * Options, Create), Nintendo (by position: the bottom button is B, the right A, the left Y, the top X; L/R,
 * ZL/ZR, LS/RS, +, -) and keyboard (a key cap with the key bound to that control in the key map; a control
 * with no key keeps the game's icon). The setting button_prompts (settings.c): 0 follows the device player 1
 * used last (g_h2_input_kind, overrides/xinput_device.c and h2_mouse.c), 1-4 fixes one style.
 *
 * Icons are drawn at 4x in floating point (shapes as signed distances, letters from a 5x7 bitmap font) and
 * averaged down, so their edges are anti-aliased like the game's own.
 *
 * With data\buttons.dump present, every private-use glyph is also saved once as
 * data\btn_dump\<code>_f<font>_<w>x<h>.bmp (after any redraw) and logged.
 */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "gen/recomp_types.h"
#include "h2_layout.h"
#include "input/input_map.h"

void halo2_install_root(char *out, size_t n);
void xbox_InputKeyboardBindings(struct InputBindings *b);

extern volatile LONG g_h2_input_kind;   /* overrides/xinput_device.c */
int g_h2_button_prompts;                /* settings.c: 0 auto, 1 Xbox, 2 PlayStation, 3 Nintendo, 4 keyboard */

enum { ST_XBOX, ST_PS, ST_NIN, ST_KEY, ST_PS5, ST_JOY, ST_COUNT };   /* ST_PS5: PlayStation icons, DualSense picture;
                                                                        * ST_JOY: Nintendo icons, Joy-Con picture */

static volatile uint32_t s_char, s_font;
static int s_style_drawn = ST_XBOX;     /* the style the cached icons are in */

static int style_now(void)
{
    switch (g_h2_button_prompts) {
    case 1: return ST_XBOX;
    case 2: return ST_PS;
    case 3: return ST_NIN;
    case 4: return ST_KEY;
    case 5: return ST_PS5;
    case 6: return ST_JOY;
    default: break;
    }
    switch (g_h2_input_kind) {
    case 1: return ST_PS;
    case 2: return ST_NIN;
    case 3: return ST_KEY;
    case 4: return ST_PS5;
    case 5: return ST_JOY;
    default: return ST_XBOX;
    }
}

/* Every glyph out of the cache (sub_0001F5A0's own eviction: the slot's owner forgets it, the slot is freed), so
 * the icons are decoded again in the new style. Letters come back the same on their next draw. */
static void glyph_cache_flush(void)
{
    uint32_t table = MEM32(0x55C404u), chars, i;
    if (table < 0x10000u)
        return;
    chars = MEM32(table + 0x44u);
    if (chars < 0x10000u)
        return;
    for (i = 0; i < 0x200u; i++) {
        uint32_t id = MEM32(0x4C2AD0u + i * 8u);
        if (id == 0xFFFFFFFFu)
            continue;
        MEM32((id & 0xFFFFu) * 0x38u + chars + 0x34u) = 0xFFFFFFFFu;
        MEM32(0x4C2AD0u + i * 8u) = 0xFFFFFFFFu;
    }
}

void h2_btn_layout_tick(int st);   /* h2_button_layout.c */

/* the style the prompts and the Button Layout picture are in (d3d11_backend.c reads it for the picture) */
int h2_btn_style(void) { return s_style_drawn; }

/* sub_0001F470's entry: the character about to be drawn (and its font) */
void h2_btn_char(uint32_t ch, uint32_t font)
{
    static DWORD s_tick;
    int st = style_now();
    DWORD now = GetTickCount();
#ifndef H2_DOWNLOADER
    {   /* the keyboard prompts' keys follow the hand (h2_keys.c: the left trigger is the grenade or the left weapon) */
        extern long h2_keys_prompt_gen(void);
        static long gen = -1;
        long g = h2_keys_prompt_gen();
        if (g != gen) {
            gen = g;
            if (st == ST_KEY && st == s_style_drawn) glyph_cache_flush();
        }
    }
#endif
    if (st != s_style_drawn) {
        s_style_drawn = st;
        glyph_cache_flush();
        fprintf(stderr, "[BUTTONS] prompts now in the %s style\n",
                st == ST_PS ? "PlayStation" : st == ST_PS5 ? "PlayStation 5" : st == ST_JOY ? "Joy-Con" : st == ST_NIN ? "Nintendo" : st == ST_KEY ? "keyboard" : "Xbox");
    }
    if (now - s_tick >= 50) {          /* the Button Layout screen's labels, in whichever map is loaded */
        s_tick = now;
        h2_btn_layout_tick(st);
    }
    s_char = ch;
    s_font = font;
}

/* ---- drawing ------------------------------------------------------------------------------------------- */

#define SS 4                      /* supersampling */
#define MAXW 64
#define MAXH 32
typedef struct { float r, g, b, a; } px4;
static px4 s_cv[MAXH * SS][MAXW * SS];
static int s_w, s_h;              /* canvas size in glyph texels */

static void cv_clear(int w, int h)
{
    s_w = w; s_h = h;
    memset(s_cv, 0, sizeof s_cv);
}

/* paint colour (r,g,b) with coverage a over the canvas at a supersample */
static void blend(int x, int y, float r, float g, float b, float a)
{
    px4 *p;
    if (a <= 0 || x < 0 || y < 0 || x >= s_w * SS || y >= s_h * SS)
        return;
    if (a > 1) a = 1;
    p = &s_cv[y][x];
    p->r = r * a + p->r * (1 - a);
    p->g = g * a + p->g * (1 - a);
    p->b = b * a + p->b * (1 - a);
    p->a = a + p->a * (1 - a);
}

typedef float (*sdf_fn)(float x, float y, const float *k);

/* fill where sdf <= 0 (glyph-texel units, centre of each supersample), colour per call */
static void fill(sdf_fn f, const float *k, float r, float g, float b, float a)
{
    int x, y;
    for (y = 0; y < s_h * SS; y++)
        for (x = 0; x < s_w * SS; x++) {
            float gx = (x + 0.5f) / SS, gy = (y + 0.5f) / SS;
            if (f(gx, gy, k) <= 0)
                blend(x, y, r, g, b, a);
        }
}

/* a disc with a top-lit gradient */
static float sd_circle(float x, float y, const float *k) { return hypotf(x - k[0], y - k[1]) - k[2]; }
static float sd_ring(float x, float y, const float *k) { return fabsf(hypotf(x - k[0], y - k[1]) - k[2]) - k[3]; }
static float sd_rrect(float x, float y, const float *k)      /* cx cy hw hh radius */
{
    float dx = fabsf(x - k[0]) - (k[2] - k[4]), dy = fabsf(y - k[1]) - (k[3] - k[4]);
    float ox = dx > 0 ? dx : 0, oy = dy > 0 ? dy : 0;
    return hypotf(ox, oy) + (dx > dy ? (dx < 0 ? dx : 0) : (dy < 0 ? dy : 0)) - k[4];
}
static float sd_seg(float x, float y, const float *k)       /* x0 y0 x1 y1 half-thickness */
{
    float px = x - k[0], py = y - k[1], bx = k[2] - k[0], by = k[3] - k[1];
    float t = (px * bx + py * by) / (bx * bx + by * by);
    if (t < 0) t = 0; else if (t > 1) t = 1;
    return hypotf(px - bx * t, py - by * t) - k[4];
}

static void disc(float cx, float cy, float rad, float r, float g, float b)
{
    int x, y;
    for (y = 0; y < s_h * SS; y++)
        for (x = 0; x < s_w * SS; x++) {
            float gx = (x + 0.5f) / SS, gy = (y + 0.5f) / SS;
            if (hypotf(gx - cx, gy - cy) <= rad) {
                float t = (gy - (cy - rad)) / (2 * rad);          /* 0 top .. 1 bottom */
                float l = 1.25f - 0.55f * t;
                blend(x, y, r * l > 1 ? 1 : r * l, g * l > 1 ? 1 : g * l, b * l > 1 ? 1 : b * l, 1);
            }
        }
}

/* 5x7 capitals, digits and a few signs */
static const struct { char c; uint8_t row[7]; } s_font5[] = {
    {'A',{14,17,17,31,17,17,17}},{'B',{30,17,17,30,17,17,30}},{'C',{14,17,16,16,16,17,14}},
    {'D',{30,17,17,17,17,17,30}},{'E',{31,16,16,30,16,16,31}},{'F',{31,16,16,30,16,16,16}},
    {'G',{14,17,16,23,17,17,15}},{'H',{17,17,17,31,17,17,17}},{'I',{14,4,4,4,4,4,14}},
    {'J',{7,2,2,2,2,18,12}},{'K',{17,18,20,24,20,18,17}},{'L',{16,16,16,16,16,16,31}},
    {'M',{17,27,21,21,17,17,17}},{'N',{17,25,21,19,17,17,17}},{'O',{14,17,17,17,17,17,14}},
    {'P',{30,17,17,30,16,16,16}},{'Q',{14,17,17,17,21,18,13}},{'R',{30,17,17,30,20,18,17}},
    {'S',{15,16,16,14,1,1,30}},{'T',{31,4,4,4,4,4,4}},{'U',{17,17,17,17,17,17,14}},
    {'V',{17,17,17,17,17,10,4}},{'W',{17,17,17,21,21,21,10}},{'X',{17,17,10,4,10,17,17}},
    {'Y',{17,17,10,4,4,4,4}},{'Z',{31,1,2,4,8,16,31}},
    {'0',{14,17,19,21,25,17,14}},{'1',{4,12,4,4,4,4,14}},{'2',{14,17,1,2,4,8,31}},
    {'3',{30,1,1,14,1,1,30}},{'4',{2,6,10,18,31,2,2}},{'5',{31,16,30,1,1,17,14}},
    {'6',{6,8,16,30,17,17,14}},{'7',{31,1,2,4,8,8,8}},{'8',{14,17,17,14,17,17,14}},
    {'9',{14,17,17,15,1,2,12}},{'+',{0,4,4,31,4,4,0}},{'-',{0,0,0,31,0,0,0}},
    {'.',{0,0,0,0,0,12,12}},{',',{0,0,0,0,12,4,8}},{'/',{1,1,2,4,8,16,16}},
    {';',{0,12,12,0,12,4,8}},{'\'',{4,4,8,0,0,0,0}},{'[',{14,8,8,8,8,8,14}},{']',{14,2,2,2,2,2,14}},
    {'=',{0,0,31,0,31,0,0}},{'`',{8,4,2,0,0,0,0}},{'\\',{16,16,8,4,2,1,1}},
};
static const uint8_t *glyph5(char c)
{
    size_t i;
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    for (i = 0; i < sizeof s_font5 / sizeof s_font5[0]; i++)
        if (s_font5[i].c == c) return s_font5[i].row;
    return NULL;
}

/* text centred on (cx, cy), each font dot `dot` glyph texels square, 1 dot between letters */
static void text(const char *s, float cx, float cy, float dot, float r, float g, float b)
{
    int n = (int)strlen(s), i, row, col, x, y;
    float tw = (n * 6 - 1) * dot, x0 = cx - tw / 2, y0 = cy - 3.5f * dot;
    for (i = 0; i < n; i++) {
        const uint8_t *gl = glyph5(s[i]);
        if (!gl) continue;
        for (row = 0; row < 7; row++)
            for (col = 0; col < 5; col++) {
                float fx0, fy0;
                if (!(gl[row] & (16 >> col))) continue;
                fx0 = x0 + (i * 6 + col) * dot;
                fy0 = y0 + row * dot;
                for (y = (int)floorf(fy0 * SS); y < (int)ceilf((fy0 + dot) * SS); y++)
                    for (x = (int)floorf(fx0 * SS); x < (int)ceilf((fx0 + dot) * SS); x++) {
                        /* partial coverage at the dot's edges */
                        float sx = x / (float)SS, sy = y / (float)SS, ex = sx + 1.0f / SS, ey = sy + 1.0f / SS;
                        float ox = (ex < fx0 + dot ? ex : fx0 + dot) - (sx > fx0 ? sx : fx0);
                        float oy = (ey < fy0 + dot ? ey : fy0 + dot) - (sy > fy0 ? sy : fy0);
                        if (ox > 0 && oy > 0) blend(x, y, r, g, b, ox * oy * SS * SS);
                    }
            }
    }
}

/* the canvas into the game's A4R4G4B4 buffer */
static void cv_out(uint16_t *px)
{
    int x, y, i, j;
    for (y = 0; y < s_h; y++)
        for (x = 0; x < s_w; x++) {
            float r = 0, g = 0, b = 0, a = 0;
            for (j = 0; j < SS; j++)
                for (i = 0; i < SS; i++) {
                    const px4 *p = &s_cv[y * SS + j][x * SS + i];
                    r += p->r * p->a; g += p->g * p->a; b += p->b * p->a; a += p->a;
                }
            if (a > 0) { r /= a; g /= a; b /= a; }
            a /= SS * SS;
            px[y * s_w + x] = (uint16_t)(((int)(a * 15 + 0.5f) << 12) | ((int)(r * 15 + 0.5f) << 8) |
                                         ((int)(g * 15 + 0.5f) << 4) | (int)(b * 15 + 0.5f));
        }
}

/* ---- the icons -------------------------------------------------------------------------------------------- */

static const float DARK[3] = { 0.16f, 0.17f, 0.19f };

/* a round face button in the PlayStation style: dark button, coloured symbol */
static void ps_face(int which)
{
    float cx = s_w / 2.0f, cy = s_h / 2.0f, rad = (s_w < s_h ? s_w : s_h) / 2.0f - 0.4f, k[5];
    float s = rad * 0.52f, t = rad * 0.13f;
    disc(cx, cy, rad, DARK[0], DARK[1], DARK[2]);
    switch (which) {
    case 0: {                                                  /* cross, blue */
        k[0] = cx - s; k[1] = cy - s; k[2] = cx + s; k[3] = cy + s; k[4] = t; fill(sd_seg, k, 0.49f, 0.68f, 0.95f, 1);
        k[0] = cx + s; k[2] = cx - s; fill(sd_seg, k, 0.49f, 0.68f, 0.95f, 1);
        break; }
    case 1:                                                    /* circle, red */
        k[0] = cx; k[1] = cy; k[2] = s; k[3] = t; fill(sd_ring, k, 1.0f, 0.42f, 0.45f, 1);
        break;
    case 2:                                                    /* square, pink */
        k[0] = cx; k[1] = cy; k[2] = s * 0.9f + t; k[3] = s * 0.9f + t; k[4] = t * 0.5f;
        fill(sd_rrect, k, 0.94f, 0.55f, 0.85f, 1);
        k[2] = s * 0.9f - t; k[3] = s * 0.9f - t; k[4] = 0;
        fill(sd_rrect, k, DARK[0], DARK[1], DARK[2], 1);
        break;
    case 3: {                                                  /* triangle, green */
        float ty = cy - s * 1.0f, by = cy + s * 0.75f, hx = s * 1.0f;
        k[4] = t;
        k[0] = cx; k[1] = ty; k[2] = cx - hx; k[3] = by; fill(sd_seg, k, 0.25f, 0.85f, 0.66f, 1);
        k[2] = cx + hx; fill(sd_seg, k, 0.25f, 0.85f, 0.66f, 1);
        k[0] = cx - hx; k[1] = by; k[2] = cx + hx; k[3] = by; fill(sd_seg, k, 0.25f, 0.85f, 0.66f, 1);
        break; }
    }
}

/* the largest font dot that fits n letters in w x h glyph texels */
static float fit_dot(int n, float w, float h)
{
    float a = w / (float)(n * 6 - 1), b = h / 7.0f;
    if (n < 1) return 1;
    return a < b ? a : b;
}

/* a dark round button with a white label (Nintendo face buttons, small labels) */
static void round_label(const char *label)
{
    float cx = s_w / 2.0f, cy = s_h / 2.0f, rad = (s_w < s_h ? s_w : s_h) / 2.0f - 0.4f;
    int n = (int)strlen(label);
    /* the label inside a square inscribed in the disc: 1.3 rad across, 1.1 rad tall */
    float dot = fit_dot(n, rad * 1.3f, rad * 1.1f);
    disc(cx, cy, rad, DARK[0], DARK[1], DARK[2]);
    text(label, cx, cy + 0.2f, dot, 1, 1, 1);
}

/* a dark pill with a white label (shoulders, triggers, stick clicks) */
static void pill_label(const char *label)
{
    float k[5], cx = s_w / 2.0f, cy = s_h / 2.0f, hh = s_h / 2.0f - 1.5f, hw, dot;
    int n = (int)strlen(label);
    dot = fit_dot(n, s_w - hh * 1.6f - 1.0f, hh * 2 - 3);
    if (dot > 1.6f) dot = 1.6f;
    hw = ((n * 6 - 1) * dot) / 2 + hh * 0.8f;
    if (hw > s_w / 2.0f - 0.5f) hw = s_w / 2.0f - 0.5f;
    k[0] = cx; k[1] = cy; k[2] = hw; k[3] = hh; k[4] = hh * 0.7f;
    fill(sd_rrect, k, DARK[0], DARK[1], DARK[2], 1);
    text(label, cx, cy + 0.2f, dot, 1, 1, 1);
}

/* a light key cap with a dark label */
static void key_cap(const char *label)
{
    float k[5], cx = s_w / 2.0f, cy = s_h / 2.0f, hh = s_h / 2.0f - 1.0f, hw, dot;
    int n = (int)strlen(label);
    dot = fit_dot(n, s_w - 4.0f, hh * 2 - 5);
    if (dot > 1.5f) dot = 1.5f;
    hw = ((n * 6 - 1) * dot) / 2 + 2.0f;
    if (hw < hh) hw = hh;
    if (hw > s_w / 2.0f - 0.5f) hw = s_w / 2.0f - 0.5f;
    k[0] = cx; k[1] = cy; k[2] = hw; k[3] = hh; k[4] = 2.0f;
    fill(sd_rrect, k, 0.35f, 0.36f, 0.38f, 1);                /* rim */
    k[1] = cy - 0.6f; k[2] = hw - 1.0f; k[3] = hh - 1.4f; k[4] = 1.5f;
    fill(sd_rrect, k, 0.90f, 0.91f, 0.92f, 1);                /* top */
    text(label, cx, cy - 0.6f, dot, 0.08f, 0.08f, 0.10f);
}

/* PlayStation Options (three lines) and Create (an arrow up from a line) */
static void ps_menu(int create)
{
    float cx = s_w / 2.0f, cy = s_h / 2.0f, rad = (s_w < s_h ? s_w : s_h) / 2.0f - 0.4f, k[5];
    float w = rad * 0.5f, t = rad * 0.09f;
    int i;
    disc(cx, cy, rad, DARK[0], DARK[1], DARK[2]);
    k[4] = t;
    if (!create) {
        for (i = -1; i <= 1; i++) {
            k[0] = cx - w; k[2] = cx + w; k[1] = k[3] = cy + i * rad * 0.32f;
            fill(sd_seg, k, 1, 1, 1, 1);
        }
    } else {
        k[0] = cx; k[1] = cy + rad * 0.45f; k[2] = cx; k[3] = cy - rad * 0.45f; fill(sd_seg, k, 1, 1, 1, 1);
        k[0] = cx - rad * 0.32f; k[1] = cy - rad * 0.13f; k[2] = cx; k[3] = cy - rad * 0.45f; fill(sd_seg, k, 1, 1, 1, 1);
        k[0] = cx + rad * 0.32f; fill(sd_seg, k, 1, 1, 1, 1);
    }
}

/* ---- keyboard labels ------------------------------------------------------------------------------------- */

/* the private-use code -> InputControl, or -1 */
static int code_control(uint32_t ch)
{
    switch (ch) {
    case 0xE100: return INPUT_A;
    case 0xE101: return INPUT_B;
    case 0xE102: return INPUT_X;
    case 0xE103: return INPUT_Y;
    case 0xE104: return INPUT_BLACK;
    case 0xE105: return INPUT_WHITE;
    case 0xE106: return INPUT_LEFT_TRIGGER;
    case 0xE107: return INPUT_RIGHT_TRIGGER;
    case 0xE10C: return INPUT_START;
    case 0xE10D: return INPUT_BACK;
    case 0xE10E: return INPUT_LEFT_THUMB;
    case 0xE10F: return INPUT_RIGHT_THUMB;
    default: return -1;
    }
}

/* a short label for the first key bound to `control`, or 0 when none */
int h2_btn_key_label(int control, char *out, size_t n)
{
    static const struct { const char *name, *label; } shorts[] = {
        { "space", "SPC" }, { "return", "ENT" }, { "enter", "ENT" }, { "escape", "ESC" }, { "esc", "ESC" },
        { "tab", "TAB" }, { "backspace", "BKS" }, { "lshift", "SHF" }, { "rshift", "SHF" }, { "shift", "SHF" },
        { "lcontrol", "CTL" }, { "rcontrol", "CTL" }, { "control", "CTL" }, { "lctrl", "CTL" }, { "rctrl", "CTL" },
        { "lalt", "ALT" }, { "ralt", "ALT" }, { "alt", "ALT" }, { "mouse1", "M1" }, { "mouse2", "M2" },
        { "mouse3", "M3" }, { "mouse4", "M4" }, { "mouse5", "M5" }, { "wheelup", "WHU" }, { "wheeldown", "WHD" },
        { "mwheelup", "WHU" }, { "mwheeldown", "WHD" },
        { "capslock", "CAP" }, { "insert", "INS" }, { "delete", "DEL" }, { "home", "HOM" }, { "end", "END" },
        { "pageup", "PGU" }, { "pagedown", "PGD" }, { "up", "UP" }, { "down", "DN" }, { "left", "LT" },
        { "right", "RT" },
    };
    InputBindings b;
    const char *name;
    size_t i;
    if (control < 0)
        return 0;
    name = NULL;
#ifndef H2_DOWNLOADER
    {   /* X, Y and the left trigger: the keys that do their job on the keyboard (h2_keys.c, MCC's layout) */
        extern const char *h2_keys_prompt_key(int which);
        name = h2_keys_prompt_key(control == INPUT_X ? 0 : control == INPUT_Y ? 1 : control == INPUT_LEFT_TRIGGER ? 2 : -1);
    }
#endif
    if (!name) {
        memset(&b, 0, sizeof b);
        xbox_InputKeyboardBindings(&b);
        if (!b.count[control])
            return 0;
        name = xbox_InputMap_KeyName(b.key[control][0]);
    }
    if (!name || !*name)
        return 0;
    for (i = 0; i < sizeof shorts / sizeof shorts[0]; i++)
        if (!_stricmp(name, shorts[i].name)) { snprintf(out, n, "%s", shorts[i].label); return 1; }
    if (!_strnicmp(name, "numpad", 6) && name[6]) { snprintf(out, n, "N%c", name[6]); return 1; }
    if ((name[0] == 'f' || name[0] == 'F') && name[1] >= '1' && name[1] <= '9') { snprintf(out, n, "F%s", name + 1); return 1; }
    snprintf(out, n, "%.3s", name);
    for (i = 0; out[i]; i++) if (out[i] >= 'a' && out[i] <= 'z') out[i] = (char)(out[i] - 32);
    return 1;
}

/* Redraw the icon for `ch` in style `st` on a w x h canvas. 0 = leave the game's picture. */
static int draw_icon(uint32_t ch, int st, int w, int h)
{
    static const char *nin_face[4] = { "B", "A", "Y", "X" };   /* by position: south, east, west, north */
    char lab[8];
    int c = code_control(ch);
    if (st == ST_PS5)
        st = ST_PS;                       /* the same icons as the DualShock 4 */
    if (st == ST_JOY)
        st = ST_NIN;                      /* the same icons as the Pro Controller */
    if (c < 0 || w > MAXW || h > MAXH)
        return 0;
    cv_clear(w, h);
    if (st == ST_KEY) {
        if (!h2_btn_key_label(c, lab, sizeof lab))
            return 0;
        key_cap(lab);
        return 1;
    }
    switch (ch) {
    case 0xE100: case 0xE101: case 0xE102: case 0xE103:
        if (st == ST_PS) ps_face((int)(ch - 0xE100)); else round_label(nin_face[ch - 0xE100]);
        return 1;
    case 0xE104: round_label(st == ST_PS ? "L1" : "L"); return 1;
    case 0xE105: round_label(st == ST_PS ? "R1" : "R"); return 1;
    case 0xE106: pill_label(st == ST_PS ? "L2" : "ZL"); return 1;
    case 0xE107: pill_label(st == ST_PS ? "R2" : "ZR"); return 1;
    case 0xE10C: if (st == ST_PS) ps_menu(0); else round_label("+"); return 1;
    case 0xE10D: if (st == ST_PS) ps_menu(1); else round_label("-"); return 1;
    case 0xE10E: pill_label(st == ST_PS ? "L3" : "LS"); return 1;
    case 0xE10F: pill_label(st == ST_PS ? "R3" : "RS"); return 1;
    }
    return 0;
}

/* ---- dump ------------------------------------------------------------------------------------------------ */

static int dump_on(void)
{
    static int v = -1;
    if (v < 0) {
        char root[MAX_PATH], p[MAX_PATH];
        halo2_install_root(root, sizeof root);
        h2_data_path(root, "buttons.dump", p, sizeof p);
        v = GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES;
        if (v) {
            h2_data_path(root, "btn_dump", p, sizeof p);
            CreateDirectoryA(p, NULL);
            fprintf(stderr, "[BUTTONS] dumping private-use glyphs to %s\n", p);
        }
    }
    return v;
}

/* One glyph as a 32-bit BMP, 4x enlarged, over mid grey. Once per code, font and style. */
static void dump_glyph(uint32_t ch, uint32_t font, int st, const uint16_t *px, int w, int h)
{
    static uint8_t seen[0x200][8][ST_COUNT];           /* U+E000..U+E1FF, fonts 0-7, styles */
    char root[MAX_PATH], rel[96], p[MAX_PATH];
    static const char *sn[ST_COUNT] = { "xbox", "ps", "nin", "key", "ps5", "joy" };
    unsigned f = font > 7 ? 7 : font;
    const int S = 4;
    int W = w * S, H = h * S, x, y;
    FILE *fp;
    if (ch < 0xE000 || ch > 0xE1FF || seen[ch - 0xE000][f][st])
        return;
    seen[ch - 0xE000][f][st] = 1;
    halo2_install_root(root, sizeof root);
    snprintf(rel, sizeof rel, "btn_dump\\%04X_f%u_%dx%d_%s.bmp", (unsigned)ch, (unsigned)font, w, h, sn[st]);
    h2_data_path(root, rel, p, sizeof p);
    fprintf(stderr, "[BUTTONS] glyph U+%04X font %u %dx%d (%s)\n", (unsigned)ch, (unsigned)font, w, h, sn[st]);
    fp = fopen(p, "wb");
    if (!fp)
        return;
    {
        uint32_t size = 54 + (uint32_t)W * H * 4;
        uint8_t hd[54] = { 'B', 'M' };
        memcpy(hd + 2, &size, 4);
        hd[10] = 54; hd[14] = 40;
        memcpy(hd + 18, &W, 4);
        { int32_t nh = -H; memcpy(hd + 22, &nh, 4); }
        hd[26] = 1; hd[28] = 32;
        fwrite(hd, 1, 54, fp);
    }
    for (y = 0; y < H; y++)
        for (x = 0; x < W; x++) {
            uint16_t v = px[(y / S) * w + x / S];
            uint8_t a = (uint8_t)(((v >> 12) & 15) * 17), r = (uint8_t)(((v >> 8) & 15) * 17),
                    g = (uint8_t)(((v >> 4) & 15) * 17), b = (uint8_t)((v & 15) * 17);
            uint8_t o[4] = { (uint8_t)((b * a + 96 * (255 - a)) / 255), (uint8_t)((g * a + 96 * (255 - a)) / 255),
                             (uint8_t)((r * a + 96 * (255 - a)) / 255), 255 };
            fwrite(o, 1, 4, fp);
        }
    fclose(fp);
}

/* Counts up right before and right after sub_0001F5A0 writes a letter into the glyph cache (gen patch 64, sub_0001F470):
 * the renderer compares that texture again only once this moved (get_texture, vk/port/part4.c). */
volatile LONG g_h2_glyph_writes;
void h2_glyph_written(void) { InterlockedIncrement(&g_h2_glyph_writes); }

/* loc_0001F926 in sub_0001F5A0: buf = the decoded glyph (guest address), hdr = its header */
void h2_btn_glyph(uint32_t buf, uint32_t hdr)
{
    uint32_t ch = s_char;
    uint16_t *px;
    int w, h, st = s_style_drawn;
    if (ch < 0xE000 || ch > 0xF8FF)
        return;
    w = (int16_t)MEM16(hdr + 4);
    h = (int16_t)MEM16(hdr + 6);
    if (w <= 0 || h <= 0 || w * h * 2 > 0x2000)
        return;
    px = (uint16_t *)XBOX_PTR(buf);
    if (st != ST_XBOX && draw_icon(ch, st, w, h))
        cv_out(px);
    else
        st = ST_XBOX;
    if (dump_on())
        dump_glyph(ch, s_font, st, px, w, h);
}
