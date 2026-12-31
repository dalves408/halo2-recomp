/*
 * Borders in place of the black bars (issue #94, 2026-12-30): shown when the game's picture has another shape than the
 * screen (Widescreen set to 4:3 or 16:9 on a wider screen, and so on). Every platform's presenter asks for them
 * (gpu_present.c through a callback, vk_output.c) and draws the game's picture on top.
 *
 *   - The player's own: <install>/borders/4x3.png, 16x9.png, 16x10.png or 21x9.png for a picture of that shape, else
 *     border.png for any. A picture of the whole screen; the game covers its middle.
 *   - Else the built-in one, drawn here: layered metal plates, light lines and a ring, in the style of the game's
 *     menus. No picture of the game is used.
 *
 * PNG only, read here (no library is the same on all platforms).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define make_dir(p) _mkdir(p)
#else
#include <sys/stat.h>
#define make_dir(p) mkdir(p, 0775)
#endif
#include "h2_borders.h"

#define BORDER_LOG(...) fprintf(stderr, "[BORDER] " __VA_ARGS__)
#define MIN_BAR 6               /* thinner bars than this many pixels (a 1366x768 screen's) stay black */
#define MAX_SIDE 8192

static char s_dir[1040] = "borders";
static volatile int s_on = 1;
static volatile unsigned s_asked = 1;   /* counts h2_borders_set: another picture may be in the folder */

static const char README[] =
    "HALO 2 RECOMP - YOUR OWN BORDERS\r\n"
    "================================\r\n"
    "\r\n"
    "When the game's picture has another shape than your screen (Widescreen set to\r\n"
    "Off (4:3) or 16:9 on a wider screen, for example), a border fills the space that\r\n"
    "would be black. Put your own picture in this folder to use it instead.\r\n"
    "\r\n"
    "HOW TO\r\n"
    "  1. Make a picture the size of your whole screen, for example 1920 x 1080.\r\n"
    "  2. Save it as PNG, with one of these names:\r\n"
    "\r\n"
    "       4x3.png      used while the game's picture is 4:3 (Widescreen: Off)\r\n"
    "       16x9.png     used while it is 16:9\r\n"
    "       16x10.png    used while it is 16:10\r\n"
    "       21x9.png     used while it is 21:9\r\n"
    "       border.png   used for every shape that has no picture of its own\r\n"
    "\r\n"
    "  3. Put it in this folder.\r\n"
    "  4. In the game's settings, on the Display page, turn Borders off and on again\r\n"
    "     (or restart the game).\r\n"
    "\r\n"
    "WHERE THE GAME IS\r\n"
    "  The game is drawn over the middle of your picture, so you do not have to cut a\r\n"
    "  hole. Only what lies outside it shows:\r\n"
    "\r\n"
    "       Screen         Game picture    Space to draw in\r\n"
    "       1920 x 1080    4:3             240 pixels on the left and on the right\r\n"
    "       2560 x 1440    4:3             320 pixels on the left and on the right\r\n"
    "       3840 x 2160    4:3             480 pixels on the left and on the right\r\n"
    "       2560 x 1080    16:9            320 pixels on the left and on the right\r\n"
    "       3440 x 1440    16:9            440 pixels on the left and on the right\r\n"
    "       1920 x 1200    16:9             60 pixels at the top and at the bottom\r\n"
    "       1280 x 800     16:9             40 pixels at the top and at the bottom\r\n"
    "\r\n"
    "  Other screens: space on each side = (screen width - screen height x shape) / 2,\r\n"
    "  where shape is 1.333 for 4:3, 1.778 for 16:9, 1.6 for 16:10, 2.37 for 21:9.\r\n"
    "\r\n"
    "GOOD TO KNOW\r\n"
    "  - A picture of another size is scaled to fill the screen and keeps its shape;\r\n"
    "    what does not fit is cut off evenly at the edges.\r\n"
    "  - See-through parts show black.\r\n"
    "  - PNG only, up to 8192 x 8192, saved without \"interlaced\". A JPG has to be saved\r\n"
    "    as PNG first; renaming it is not enough.\r\n"
    "  - Dark pictures are easier on the eyes, and safer for OLED screens.\r\n"
    "  - If a picture cannot be read, the built-in border shows, and the game's log says\r\n"
    "    why (look for [BORDER]).\r\n"
    "  - To go back to the built-in border, take your picture out of this folder.\r\n"
    "    To have plain black, turn Borders off.\r\n";

void h2_borders_boot(const char *root)
{
    char p[1100];
    FILE *f;
    if (root && *root) snprintf(s_dir, sizeof s_dir, "%s/borders", root);
    make_dir(s_dir);
    snprintf(p, sizeof p, "%s/README.txt", s_dir);
    if ((f = fopen(p, "rb")) != NULL) { fclose(f); return; }
    if (!(f = fopen(p, "wb"))) return;              /* a folder that cannot be written to: only no README */
    fwrite(README, 1, sizeof README - 1, f);
    fclose(f);
}

void h2_borders_set(int on)
{
    on = on != 0;
    if (on == s_on) return;
    s_on = on;
    s_asked++;
}

/* ======================================================================== */
/* PNG                                                                      */
/* ======================================================================== */
typedef struct { const uint8_t *in, *end; uint32_t bits, nbits; uint8_t *out; size_t n, cap; int bad; } Inf;
typedef struct { uint16_t count[16], sym[288]; } Huff;

static uint32_t inf_bits(Inf *z, uint32_t n)
{
    uint32_t v;
    while (z->nbits < n) {
        if (z->in >= z->end) { z->bad = 1; return 0; }
        z->bits |= (uint32_t)*z->in++ << z->nbits;
        z->nbits += 8;
    }
    v = z->bits & ((1u << n) - 1);
    z->bits >>= n;
    z->nbits -= n;
    return v;
}

static int huff_make(Huff *h, const uint8_t *len, int n)
{
    uint16_t at[16];
    int i, left = 1;
    memset(h->count, 0, sizeof h->count);
    for (i = 0; i < n; i++) h->count[len[i]]++;
    h->count[0] = 0;
    for (i = 1; i < 16; i++) if ((left = left * 2 - h->count[i]) < 0) return 0;
    for (at[1] = 0, i = 1; i < 15; i++) at[i + 1] = (uint16_t)(at[i] + h->count[i]);
    for (i = 0; i < n; i++) if (len[i]) h->sym[at[len[i]]++] = (uint16_t)i;
    return 1;
}

static int huff_get(Inf *z, const Huff *h)
{
    int code = 0, first = 0, index = 0, i;
    for (i = 1; i < 16; i++) {
        code |= (int)inf_bits(z, 1);
        if (z->bad) return -1;
        if (code - h->count[i] < first) return h->sym[index + (code - first)];
        index += h->count[i];
        first = (first + h->count[i]) << 1;
        code <<= 1;
    }
    z->bad = 1;
    return -1;
}

/* zlib data into out, which is as large as the picture needs: 1 when exactly that came out */
static int inflate_all(const uint8_t *in, size_t n, uint8_t *out, size_t cap)
{
    static const uint16_t LB[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
    static const uint8_t LX[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
    static const uint16_t DB[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,
                                     6145,8193,12289,16385,24577 };
    static const uint8_t DX[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
    static const uint8_t ORDER[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
    Inf z;
    Huff hl, hd;
    uint8_t len[320];
    int last, i;
    if (n < 6 || (in[0] & 15) != 8 || ((in[0] << 8) + in[1]) % 31 || (in[1] & 32)) return 0;
    memset(&z, 0, sizeof z);
    z.in = in + 2; z.end = in + n; z.out = out; z.cap = cap;
    do {
        uint32_t type;
        last = (int)inf_bits(&z, 1);
        type = inf_bits(&z, 2);
        if (z.bad || type == 3) return 0;
        if (type == 0) {
            uint32_t k;
            z.bits = z.nbits = 0;
            if (z.end - z.in < 4) return 0;
            k = (uint32_t)(z.in[0] | z.in[1] << 8);
            if ((k ^ 0xFFFF) != (uint32_t)(z.in[2] | z.in[3] << 8)) return 0;
            z.in += 4;
            if ((size_t)(z.end - z.in) < k || z.cap - z.n < k) return 0;
            memcpy(z.out + z.n, z.in, k);
            z.in += k; z.n += k;
            continue;
        }
        if (type == 1) {
            for (i = 0; i < 288; i++) len[i] = (uint8_t)(i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8);
            huff_make(&hl, len, 288);
            for (i = 0; i < 30; i++) len[i] = 5;
            huff_make(&hd, len, 30);
        } else {
            int nl = (int)inf_bits(&z, 5) + 257, nd = (int)inf_bits(&z, 5) + 1, nc = (int)inf_bits(&z, 4) + 4;
            if (z.bad || nl > 286 || nd > 30) return 0;
            memset(len, 0, sizeof len);
            for (i = 0; i < nc; i++) len[ORDER[i]] = (uint8_t)inf_bits(&z, 3);
            if (z.bad || !huff_make(&hl, len, 19)) return 0;
            for (i = 0; i < nl + nd; ) {
                int s = huff_get(&z, &hl), rep, v = 0;
                if (s < 0) return 0;
                if (s < 16) { len[i++] = (uint8_t)s; continue; }
                if (s == 16) { if (!i) return 0; v = len[i - 1]; rep = 3 + (int)inf_bits(&z, 2); }
                else if (s == 17) rep = 3 + (int)inf_bits(&z, 3);
                else rep = 11 + (int)inf_bits(&z, 7);
                if (z.bad || i + rep > nl + nd) return 0;
                while (rep--) len[i++] = (uint8_t)v;
            }
            if (!huff_make(&hd, len + nl, nd) || !huff_make(&hl, len, nl)) return 0;
        }
        for (;;) {
            int s = huff_get(&z, &hl);
            uint32_t l, d;
            if (s < 0) return 0;
            if (s < 256) { if (z.n >= z.cap) return 0; z.out[z.n++] = (uint8_t)s; continue; }
            if (s == 256) break;
            if ((s -= 257) >= 29) return 0;
            l = LB[s] + inf_bits(&z, LX[s]);
            if ((s = huff_get(&z, &hd)) < 0 || s >= 30) return 0;
            d = DB[s] + inf_bits(&z, DX[s]);
            if (z.bad || d > z.n || l > z.cap - z.n) return 0;
            while (l--) { z.out[z.n] = z.out[z.n - d]; z.n++; }
        }
    } while (!last);
    return z.n == z.cap;
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* a PNG as RGB on black (malloc'd), or NULL with the reason; *there = the file exists */
static uint8_t *png_load(const char *path, uint32_t *pw, uint32_t *ph, const char **why, int *there)
{
    FILE *f = fopen(path, "rb");
    uint8_t *d = NULL, *z = NULL, *raw = NULL, *out = NULL, pal[256][4];
    size_t n = 0, zn = 0, at, stride, bpp;
    uint32_t w = 0, h = 0, x, y, depth = 0, type = 0, ch, npal = 0;
    int trans = 0;
    uint16_t key[3] = { 0, 0, 0 };
    long size;
    *there = f != NULL;
    *why = "it cannot be read";
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) || (size = ftell(f)) < 33 || size > 256L * 1024 * 1024 || fseek(f, 0, SEEK_SET)) goto out;
    n = (size_t)size;
    if (!(d = (uint8_t *)malloc(n)) || !(z = (uint8_t *)malloc(n)) || fread(d, 1, n, f) != n) goto out;
    *why = "it is not a PNG";
    if (memcmp(d, "\x89PNG\r\n\x1a\n", 8) || memcmp(d + 12, "IHDR", 4) || be32(d + 8) != 13) goto out;
    w = be32(d + 16); h = be32(d + 20); depth = d[24]; type = d[25];
    *why = "it is larger than 8192 x 8192";
    if (!w || !h || w > MAX_SIDE || h > MAX_SIDE) goto out;
    *why = "it is saved interlaced: save it without that";
    if (d[28]) goto out;
    *why = "the file is damaged";
    if (type > 6 || type == 1 || type == 5 || (depth != 8 && depth != 16 && !(depth <= 4 && depth && !(depth & (depth - 1)) &&
        (type == 0 || type == 3))) || (type == 3 && depth == 16)) goto out;
    memset(pal, 255, sizeof pal);
    for (at = 8; at + 12 <= n; ) {
        uint32_t k = be32(d + at), i;
        const uint8_t *c = d + at + 8;
        if (k > n - at - 12) break;
        if (!memcmp(d + at + 4, "PLTE", 4)) {
            for (npal = k / 3 > 256 ? 256 : k / 3, i = 0; i < npal; i++) memcpy(pal[i], c + i * 3, 3);
        } else if (!memcmp(d + at + 4, "tRNS", 4)) {
            if (type == 3) for (i = 0; i < k && i < 256; i++) pal[i][3] = c[i];
            else if (k >= (type == 2 ? 6u : 2u) && (type == 0 || type == 2)) {
                trans = 1;
                for (i = 0; i < (type == 2 ? 3u : 1u); i++) key[i] = (uint16_t)(c[i * 2] << 8 | c[i * 2 + 1]);
            }
        } else if (!memcmp(d + at + 4, "IDAT", 4)) { memcpy(z + zn, c, k); zn += k; }
        else if (!memcmp(d + at + 4, "IEND", 4)) break;
        at += 12 + (size_t)k;
    }
    ch = type == 2 ? 3 : type == 4 ? 2 : type == 6 ? 4 : 1;
    stride = ((size_t)w * ch * depth + 7) / 8;
    bpp = (size_t)ch * depth / 8;
    if (!bpp) bpp = 1;
    if (!(raw = (uint8_t *)malloc((stride + 1) * h)) || !inflate_all(z, zn, raw, (stride + 1) * h)) goto out;
    if (!(out = (uint8_t *)malloc((size_t)w * h * 3))) goto out;
    for (y = 0; y < h; y++) {
        uint8_t *r = raw + (stride + 1) * y + 1, *o = out + (size_t)w * y * 3;
        const uint8_t *up = y ? r - stride - 1 : NULL;
        size_t i;
        int filter = r[-1];
        if (filter > 4) { free(out); out = NULL; goto out; }
        for (i = 0; i < stride; i++) {
            int a = i >= bpp ? r[i - bpp] : 0, b = up ? up[i] : 0, c = up && i >= bpp ? up[i - bpp] : 0, p, pa, pb, pc;
            switch (filter) {
            case 1: r[i] = (uint8_t)(r[i] + a); break;
            case 2: r[i] = (uint8_t)(r[i] + b); break;
            case 3: r[i] = (uint8_t)(r[i] + (a + b) / 2); break;
            case 4:
                p = a + b - c; pa = abs(p - a); pb = abs(p - b); pc = abs(p - c);
                r[i] = (uint8_t)(r[i] + (pa <= pb && pa <= pc ? a : pb <= pc ? b : c));
            }
        }
        for (x = 0; x < w; x++, o += 3) {
            uint32_t v[4] = { 0, 0, 0, 255 }, a = 255, k;
            if (depth < 8) {
                v[0] = (r[x * depth / 8] >> (8 - depth - (x * depth) % 8)) & ((1u << depth) - 1);
                if (type == 0) { if (trans && v[0] == key[0]) a = 0; v[0] = v[1] = v[2] = v[0] * 255 / ((1u << depth) - 1); }
            } else {
                int same = trans;
                for (k = 0; k < ch; k++) {
                    const uint8_t *q = r + ((size_t)x * ch + k) * (depth / 8);
                    v[k] = q[0];
                    if (trans && k < 3 && (depth == 16 ? (uint32_t)(q[0] << 8 | q[1]) : q[0]) != key[k]) same = 0;
                }
                if (type == 0) v[1] = v[2] = v[0];
                else if (type == 4) { a = v[1]; v[1] = v[2] = v[0]; }
                else if (type == 6) a = v[3];
                if (same) a = 0;
            }
            if (type == 3) { const uint8_t *q = pal[v[0]]; a = q[3]; v[0] = q[0]; v[1] = q[1]; v[2] = q[2]; }
            for (k = 0; k < 3; k++) o[k] = (uint8_t)((v[k] * a + 127) / 255);
        }
    }
    *pw = w; *ph = h;
out:
    fclose(f);
    free(d); free(z); free(raw);
    return out;
}

/* ======================================================================== */
/* the player's picture                                                     */
/* ======================================================================== */
static uint8_t *own_load(float shape, uint32_t *w, uint32_t *h)
{
    static const struct { const char *name; float shape; } P[] = {
        { "4x3.png", 4.0f / 3 }, { "16x9.png", 16.0f / 9 }, { "16x10.png", 1.6f }, { "21x9.png", 64.0f / 27 }, { "border.png", 0 } };
    int i;
    for (i = 0; i < 5; i++) {
        char p[1100];
        const char *why;
        uint8_t *d;
        int there;
        if (P[i].shape > 0 && fabsf(P[i].shape - shape) > 0.04f) continue;
        snprintf(p, sizeof p, "%s/%s", s_dir, P[i].name);
        d = png_load(p, w, h, &why, &there);
        if (d) { BORDER_LOG("the player's %s (%ux%u)\n", P[i].name, *w, *h); return d; }
        if (there) BORDER_LOG("%s is not used: %s\n", P[i].name, why);
    }
    return NULL;
}

/* the picture over the whole window, its shape kept; each pixel the mean of what it covers, or between four */
static void own_draw(uint8_t *out, uint32_t w, uint32_t h, const uint8_t *in, uint32_t iw, uint32_t ih, int px, int py, int pw, int ph)
{
    double sx = (double)iw / w, sy = (double)ih / h, s = sx < sy ? sx : sy;
    double ox = (iw - w * s) * 0.5, oy = (ih - h * s) * 0.5;
    uint32_t x, y;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            double r[3] = { 0, 0, 0 }, t = 0, u0, v0, u1, v1;
            int i, j, k;
            uint8_t *o = out + ((size_t)y * w + x) * 4;
            if ((int)y >= py && (int)y < py + ph && (int)x == px) x += (uint32_t)pw;      /* under the game */
            if (x >= w) break;
            o = out + ((size_t)y * w + x) * 4;
            u0 = ox + x * s; v0 = oy + y * s; u1 = u0 + s; v1 = v0 + s;
            if (s < 1.0) { u0 = u0 + s * 0.5 - 0.5; v0 = v0 + s * 0.5 - 0.5; u1 = u0 + 1.0; v1 = v0 + 1.0; }
            for (j = (int)floor(v0); j < v1; j++)
                for (i = (int)floor(u0); i < u1; i++) {
                    double a = (i + 1 < u1 ? i + 1 : u1) - (i > u0 ? i : u0), b = (j + 1 < v1 ? j + 1 : v1) - (j > v0 ? j : v0);
                    const uint8_t *q = in + ((size_t)(j < 0 ? 0 : j >= (int)ih ? (int)ih - 1 : j) * iw +
                                             (size_t)(i < 0 ? 0 : i >= (int)iw ? (int)iw - 1 : i)) * 3;
                    if (a <= 0 || b <= 0) continue;
                    for (k = 0; k < 3; k++) r[k] += q[k] * a * b;
                    t += a * b;
                }
            for (k = 0; k < 3; k++) o[k] = (uint8_t)(t > 0 ? r[k] / t + 0.5 : 0);
        }
}

/* ======================================================================== */
/* the built-in border                                                      */
/* ======================================================================== */
static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
/* a line of half width r at distance d, its edge a pixel (e units) soft */
static float line(float d, float r, float e) { return clamp01((r - fabsf(d)) / e + 0.5f); }
static float inside(float d, float e) { return clamp01(0.5f - d / e); }
/* a plate's edge along the bar: levels joined by 45 degree cuts. *k: 1 on a level, 0.7 on a cut (the true distance) */
static float profile(const float (*p)[2], int n, float t, float *k)
{
    int i;
    *k = 1.0f;
    for (i = 0; i + 1 < n; i++) {
        float a = p[i][0], b = p[i + 1][0];
        if (t < a) return p[i][1];
        if (t < b) {
            float s = (p[i + 1][1] - p[i][1]) / (b - a);
            *k = 1.0f / sqrtf(1.0f + s * s);
            return p[i][1] + s * (t - a);
        }
    }
    return p[n - 1][1];
}
static void mix(float *c, float r, float g, float b, float a)
{
    c[0] += (r - c[0]) * a; c[1] += (g - c[1]) * a; c[2] += (b - c[2]) * a;
}
static void glow(float *c, float a) { c[0] += 0.16f * a; c[1] += 0.62f * a; c[2] += 0.95f * a; }

/* One bar: d units from the game's picture, t units from the bar's middle (both sides alike), B wide, L long to its
 * end; e is a pixel in these units, 1080 of which are the screen's height (bars at the sides). */
static void shade(float d, float t, float B, float L, float e, float *c)
{
    float k, f, x, wide = clamp01((B - 90.0f) / 60.0f);
    float light = 1.0f - 0.55f * clamp01(t / L);
    float W = B < 300.0f ? B : 300.0f;                      /* on a very wide bar the plates keep their size */
    float outer[8][2] = { { 0, W * 0.80f }, { 150, W * 0.80f }, { 150 + W * 0.26f, W * 0.54f }, { 330, W * 0.54f },
                          { 330 + W * 0.30f, W * 0.84f }, { L * 0.93f, W * 0.84f }, { L * 0.93f + W * 0.3f, W * 0.54f }, { L * 2, W * 0.54f } };
    float inner[6][2] = { { 0, W * 0.16f }, { 104, W * 0.16f }, { 104 + W * 0.10f, W * 0.26f }, { 392, W * 0.26f },
                          { 392 + W * 0.12f, W * 0.14f }, { L * 2, W * 0.14f } };
    /* the back plate, darker outwards */
    x = clamp01(d / (B + 1.0f));
    c[0] = 0.040f - 0.022f * x; c[1] = 0.062f - 0.034f * x; c[2] = 0.092f - 0.048f * x;
    /* fine vertical grooves in it */
    f = fmodf(d, 9.0f) - 4.5f;
    mix(c, 0.012f, 0.020f, 0.032f, line(f, 0.8f, e) * 0.55f * wide);
    if (wide > 0.0f) {
        /* the raised plate up to the outer edge */
        float g = (d - (x = profile(outer, 8, t, &k))) * k;
        float a = inside(g, e) * wide, r;
        mix(c, 0.095f * light, 0.140f * light, 0.190f * light, a);
        mix(c, 0.004f, 0.008f, 0.014f, inside(-g, e) * clamp01(1.0f - g / 16.0f) * 0.65f * wide);     /* its shadow */
        mix(c, 0.36f, 0.50f, 0.62f, line(g + 1.6f, 1.1f, e) * 0.60f * light * wide);                    /* its lit edge */
        mix(c, 0.030f, 0.048f, 0.070f, line(g + 9.0f, 0.9f, e) * 0.9f * wide);                         /* a groove along it */
        /* the light line in that groove, broken into lengths */
        r = fmodf(t, 172.0f);
        glow(c, (line(g + 9.0f, 0.8f, e) * 0.55f + clamp01(1.0f - fabsf(g + 9.0f) / 9.0f) * 0.07f) * clamp01((r - 26.0f) / 4.0f) *
                    clamp01((150.0f - r) / 4.0f) * wide);
        /* the plate next to the picture, on top */
        g = (d - (x = profile(inner, 6, t, &k))) * k;
        a = inside(g, e) * wide;
        mix(c, 0.004f, 0.008f, 0.014f, inside(-g, e) * clamp01(1.0f - g / 11.0f) * 0.55f * wide);
        mix(c, 0.135f * light, 0.190f * light, 0.245f * light, a);
        mix(c, 0.46f, 0.62f, 0.74f, line(g + 1.4f, 0.9f, e) * 0.55f * light * wide);
        /* cross seams in the plates */
        for (r = 118.0f; r < L; r += 137.0f) {
            float s = t - r - d * (r > 330.0f ? 0.35f : 0.0f);
            if (d < x || d < W * 0.5f) {
                mix(c, 0.010f, 0.018f, 0.028f, line(s, 1.2f, e) * 0.8f * wide);
                mix(c, 0.30f, 0.42f, 0.52f, line(s - 2.2f, 0.7f, e) * 0.22f * light * wide);
            }
        }
        /* light slots: three short bars at the plate's narrow part */
        for (r = 0; r < 3; r++) {
            float sx = fabsf(d - W * 0.40f) - W * 0.055f, sy = fabsf(t - 246.0f - r * 17.0f) - 2.6f;
            float s = (sx > sy ? sx : sy);
            glow(c, (inside(s, e) * 0.55f + clamp01(1.0f - s / 12.0f) * 0.05f) * (1.0f - r * 0.28f) * wide);
        }
        /* the ring in the middle, half in light */
        {
            float R = W * 0.245f, cx = W * 0.47f, rr = sqrtf((d - cx) * (d - cx) + t * t), an = atan2f(t, d - cx);
            float seg = fabsf(fmodf(an * 57.29578f + 360.0f, 30.0f) - 15.0f);
            mix(c, 0.022f, 0.036f, 0.054f, inside(rr - R - 9.0f, e) * wide);
            mix(c, 0.38f, 0.52f, 0.64f, line(rr - R - 9.0f, 1.0f, e) * 0.55f * wide);
            mix(c, 0.170f, 0.235f, 0.300f, line(rr - R, 5.2f, e) * wide);
            mix(c, 0.020f, 0.034f, 0.050f, line(rr - R, 5.2f, e) * clamp01((seg - 13.6f) / 0.8f) * wide);
            glow(c, (line(rr - R + 11.0f, 1.3f, e) * 0.75f + clamp01(1.0f - fabsf(rr - R + 11.0f) / 15.0f) * 0.12f) * wide);
            glow(c, line(rr - R * 0.42f, 1.0f, e) * 0.40f * clamp01((an - 0.50f) * 40.0f) * clamp01((2.64f - an) * 40.0f) * wide);
            glow(c, (inside(rr - R * 0.10f, e) * 0.55f + clamp01(1.0f - rr / (R * 0.5f)) * 0.10f) * wide);
        }
        /* the end of the bar: the light falls off */
        x = clamp01((t - L * 0.80f) / (L * 0.24f));
        c[0] *= 1 - 0.55f * x; c[1] *= 1 - 0.55f * x; c[2] *= 1 - 0.55f * x;
        if (B > 300.0f) { x = clamp01((d - 300.0f) / 260.0f); c[0] *= 1 - 0.6f * x; c[1] *= 1 - 0.6f * x; c[2] *= 1 - 0.6f * x; }
    }
    if (wide < 1.0f) {      /* a thin bar: one plate with marks */
        float n = 1.0f - wide, m = fmodf(t + 60.0f, 120.0f) - 60.0f;
        mix(c, 0.085f * light, 0.125f * light, 0.170f * light, inside(d - B * 0.62f - (t < 210.0f ? B * 0.16f : t < 210.0f + B * 0.16f ? 210.0f + B * 0.16f - t : 0.0f), e) * n);
        mix(c, 0.36f, 0.50f, 0.62f, line(d - B * 0.62f - (t < 210.0f ? B * 0.16f : t < 210.0f + B * 0.16f ? 210.0f + B * 0.16f - t : 0.0f), 1.0f, e) * 0.5f * light * n);
        glow(c, line(d - B * 0.40f, 1.1f, e) * inside(fabsf(m) - (t < 200.0f ? 40.0f : 14.0f), e) * 0.45f * light * n);
    }
    /* the frame round the picture: a dark gap, then a line of light */
    mix(c, 0.0f, 0.004f, 0.010f, inside(d - 5.0f, e));
    f = 0.45f + 0.35f * clamp01(1.0f - t / 420.0f);
    glow(c, line(d - 8.0f, 1.5f, e) * f + clamp01(1.0f - fabsf(d - 8.0f) / 22.0f) * 0.10f);
}

static void built_in(uint8_t *out, uint32_t w, uint32_t h, int px, int py, int pw, int ph)
{
    int side = px >= MIN_BAR || (int)w - px - pw >= MIN_BAR;
    float unit = side ? 1080.0f / h : 1920.0f / w, L = side ? 540.0f : 960.0f;
    float B = (float)(side ? (px > (int)w - px - pw ? px : (int)w - px - pw) : (py > (int)h - py - ph ? py : (int)h - py - ph)) * unit;
    float half = (side ? h : w) * 0.5f, mid = (side ? (float)px + pw * 0.5f : (float)py + ph * 0.5f), keep = (side ? pw : ph) * 0.5f;
    int nd = (int)(B / unit + 0.999f), nt = (int)half + 1, i, j;
    uint8_t *q = (uint8_t *)malloc((size_t)nd * nt * 3);
    uint32_t x, y;
    if (!q) return;
    /* a quarter is drawn, the rest are its mirrors */
    for (j = 0; j < nt; j++)
        for (i = 0; i < nd; i++) {
            float c[3];
            int k, n = (i * 7919 + j * 104729) & 255;
            uint8_t *o = q + ((size_t)j * nd + i) * 3;
            shade((i + 0.5f) * unit, (j + 0.5f) * unit, B, L, unit, c);
            for (k = 0; k < 3; k++) o[k] = (uint8_t)(powf(clamp01(c[k]), 0.80f) * 255.0f + n / 256.0f);   /* dithered: no bands */
        }
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            float a = side ? x + 0.5f : y + 0.5f, b = side ? y + 0.5f : x + 0.5f;
            int d = (int)floorf(fabsf(a - mid) - keep), t = (int)fabsf(b - half);
            uint8_t *o = out + ((size_t)y * w + x) * 4;
            if (d < 0) { x += side ? (uint32_t)(pw - 1) : 0; continue; }
            memcpy(o, q + ((size_t)(t >= nt ? nt - 1 : t) * nd + (d >= nd ? nd - 1 : d)) * 3, 3);
        }
    free(q);
}

const uint8_t *h2_borders_pixels(uint32_t w, uint32_t h, int px, int py, int pw, int ph, uint32_t *version)
{
    static uint8_t *s_px;
    static uint32_t s_w, s_h, s_version;
    static int s_at[4];
    static unsigned s_had;
    unsigned asked = s_asked;
    int right = (int)w - px - pw, below = (int)h - py - ph;
    if (!s_on || pw <= 0 || ph <= 0 || px < 0 || py < 0 || right < 0 || below < 0 || w > 16384 || h > 16384) return NULL;
    if (px < MIN_BAR && py < MIN_BAR && right < MIN_BAR && below < MIN_BAR) return NULL;
    if (!s_px || s_w != w || s_h != h || s_at[0] != px || s_at[1] != py || s_at[2] != pw || s_at[3] != ph || s_had != asked) {
        uint8_t *own, *p = (uint8_t *)calloc((size_t)w * h, 4);
        uint32_t iw, ih;
        size_t i;
        if (!p) return NULL;
        if ((own = own_load((float)pw / ph, &iw, &ih)) != NULL) {
            own_draw(p, w, h, own, iw, ih, px, py, pw, ph);
            free(own);
        } else built_in(p, w, h, px, py, pw, ph);
        for (i = 0; i < (size_t)w * h; i++) p[i * 4 + 3] = 255;
        free(s_px);
        s_px = p; s_w = w; s_h = h; s_at[0] = px; s_at[1] = py; s_at[2] = pw; s_at[3] = ph; s_had = asked;
        s_version++;
        BORDER_LOG("%ux%u window, the game at %d,%d %dx%d\n", w, h, px, py, pw, ph);
    }
    *version = s_version;
    return s_px;
}
