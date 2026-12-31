/*
 * bugcapture_linux.c -- the Delete-key bug capture of the Linux game's test build (CMake -DH2_BUGCAPTURE=ON;
 * the Windows build's src/gpu/bugcapture.c, with the same zip: a player attaches it to a report).
 *
 * Delete in the game window (on a pad: BACK + right stick click, for the Steam Deck) saves
 * data/captures/cap-<date>-<time>.zip:
 *   before/        what was on screen in the 6 seconds before the press (every 2nd present), with before.csv;
 *   timeline.csv   the last 30 seconds, a line per frame: its time, and the pad, main keys and mouse buttons held;
 *   save/          the saves (data/UDATA) and both checkpoint slots, copied at the press; info.txt names the
 *                  nearest checkpoint (never data/Identity or DiskConfig.bin);
 *   presented/     the next 180 presents, with presented.csv;
 *   pack_on/       every render pass of the next frame, as JPEGs; pack_off/ the same with the hi-res pack off for
 *                  that moment (the player's setting is not changed);
 *   info.txt       the build, the settings, the level, player 1's camera, the GPU and driver, the system;
 *   game.log       the game's log, with the render log of those frames.
 * A beep when Delete is taken, two when the zip is ready. Nothing leaves the PC. No user name or folder path is
 * written by this code, and the copied game log has the home folder as "~".
 *
 * The pictures: vk_output.c keeps the history and the capture (gpu_present_* as on Windows); JPEGs and the zip are
 * written here (a baseline JPEG encoder and a stored zip: no library or tool is needed on the player's system).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include <SDL3/SDL.h>

#include "version.h"

#define CAP_PATH 1024

/* the game (h2_layout.h is Windows-flavoured: the two paths it gives are built here) */
extern void halo2_install_root(char *buf, size_t n);
extern int xbox_FramebufferKeyDown(int vk);
extern int texpack_enabled(void);
extern int hitz_PadPeek(unsigned port, uint16_t *buttons, uint8_t *lt, uint8_t *rt, int16_t *lx, int16_t *ly,
                        int16_t *rx, int16_t *ry);
extern int halo2_in_play(void);
extern int h2_mouse_live_rules(void);
extern ptrdiff_t g_xbox_mem_offset;
extern void halo2_rtlog_arm(const char *dump_dir);
extern void halo2_capstats(int on);
extern void h2cap_gpu_info(FILE *f);
extern int app_menu_value(const char *name);   /* android/app_menu.c: settings.txt, -1 for a name not kept */
extern void halo2_gpu_set_hires(int on);       /* the hi-res pack, live (render thread, as app_menu_flip) */
/* vk_output.c */
void gpu_present_capture_start(int frames, uint32_t max_w);
int  gpu_present_capture_count(void);
int  gpu_present_capture_frame(int i, const uint8_t **bgra, uint32_t *w, uint32_t *h, int *route,
                               uint64_t *frame_id, double *ms, uint32_t *src_w, uint32_t *src_h);
void gpu_present_capture_free(void);
void gpu_present_history_start(int frames, int every, uint32_t max_w);
void gpu_present_history_freeze(int frozen);
int  gpu_present_history_count(void);
int  gpu_present_history_frame(int i, const uint8_t **bgra, uint32_t *w, uint32_t *h, int *route,
                               uint64_t *frame_id, double *ms);

#define VK_DELETE 0x2E
#define VK_SPACE 0x20
#define VK_TAB 0x09
#define VK_LSHIFT 0xA0
#define VK_LCONTROL 0xA2
#define VK_LBUTTON 0x01
#define VK_RBUTTON 0x02
#define VK_MBUTTON 0x04
#define PAD_BACK 0x0020
#define PAD_RTHUMB 0x0080

/* <install>/data/<rel> with '/' (the install root comes back with '\' from the Windows shim) */
static void data_path(const char *rel, char *out, size_t n)
{
    char root[CAP_PATH];
    size_t i;
    halo2_install_root(root, sizeof root);
    snprintf(out, n, "%s/data/%s", root, rel);
    for (i = 0; out[i]; i++) if (out[i] == '\\') out[i] = '/';
}

/* ======================================================================== */
/* JPEG (baseline, 4:2:0, quality 90)                                       */
/* ======================================================================== */
static const uint8_t ZZ[64] = { 0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31,
    39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };
static const uint8_t QL[64] = { 16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57,
    69, 56, 14, 17, 22, 29, 51, 87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64,
    78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99 };
static const uint8_t QC[64] = { 17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
    99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99 };
static const uint8_t DC_L_BITS[16] = { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t DC_C_BITS[16] = { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 };
static const uint8_t DC_VALS[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const uint8_t AC_L_BITS[16] = { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d };
static const uint8_t AC_L_VALS[162] = { 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13,
    0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34,
    0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57,
    0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
    0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3,
    0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4,
    0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4,
    0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa };
static const uint8_t AC_C_BITS[16] = { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 };
static const uint8_t AC_C_VALS[162] = { 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51,
    0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29,
    0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56,
    0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79,
    0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a,
    0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2,
    0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3,
    0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa };

typedef struct { uint16_t code[256]; uint8_t size[256]; } Huff;
typedef struct { FILE *f; uint32_t acc; int n; } BitW;
static Huff s_dcl, s_dcc, s_acl, s_acc;
static uint8_t s_ql[64], s_qc[64];
static float s_cos[8][8];
static pthread_once_t s_jpg_once = PTHREAD_ONCE_INIT;

static void huff_build(Huff *h, const uint8_t *bits, const uint8_t *vals)
{
    int len, i, k = 0;
    unsigned code = 0;
    memset(h, 0, sizeof *h);
    for (len = 1; len <= 16; len++) {
        for (i = 0; i < bits[len - 1]; i++, k++) { h->code[vals[k]] = (uint16_t)code++; h->size[vals[k]] = (uint8_t)len; }
        code <<= 1;
    }
}

static void jpg_init(void)
{
    int i, x, u;
    for (i = 0; i < 64; i++) {                      /* IJG quality 90: 200 - 2 * 90 = 20 % */
        int l = (QL[i] * 20 + 50) / 100, c = (QC[i] * 20 + 50) / 100;
        s_ql[i] = (uint8_t)(l < 1 ? 1 : l > 255 ? 255 : l);
        s_qc[i] = (uint8_t)(c < 1 ? 1 : c > 255 ? 255 : c);
    }
    for (x = 0; x < 8; x++)
        for (u = 0; u < 8; u++)
            s_cos[x][u] = (float)(cos((2 * x + 1) * u * M_PI / 16.0) * (u ? 0.5 : 0.5 / sqrt(2.0)));
    huff_build(&s_dcl, DC_L_BITS, DC_VALS);
    huff_build(&s_dcc, DC_C_BITS, DC_VALS);
    huff_build(&s_acl, AC_L_BITS, AC_L_VALS);
    huff_build(&s_acc, AC_C_BITS, AC_C_VALS);
}

static void bits_put(BitW *b, unsigned v, int n)
{
    b->acc = (b->acc << n) | (v & ((1u << n) - 1));
    b->n += n;
    while (b->n >= 8) {
        int c = (int)((b->acc >> (b->n - 8)) & 0xFF);
        fputc(c, b->f);
        if (c == 0xFF) fputc(0, b->f);              /* byte stuffing */
        b->n -= 8;
    }
}

static int bit_len(int v) { int n = 0; if (v < 0) v = -v; while (v) { n++; v >>= 1; } return n; }

/* one 8x8 block (level-shifted samples): DCT, quantise, code; returns the new DC */
static int jpg_block(BitW *b, const float *px, const uint8_t *q, const Huff *dc, const Huff *ac, int prev_dc)
{
    float tmp[64];
    int co[64], u, v, x, y, k, run, diff, s;
    for (y = 0; y < 8; y++)                         /* rows */
        for (u = 0; u < 8; u++) {
            float a = 0;
            for (x = 0; x < 8; x++) a += px[y * 8 + x] * s_cos[x][u];
            tmp[y * 8 + u] = a;
        }
    for (u = 0; u < 8; u++)                         /* columns */
        for (v = 0; v < 8; v++) {
            float a = 0;
            for (y = 0; y < 8; y++) a += tmp[y * 8 + u] * s_cos[y][v];
            co[v * 8 + u] = (int)lrintf(a / q[v * 8 + u]);
        }
    diff = co[0] - prev_dc;
    s = bit_len(diff);
    bits_put(b, dc->code[s], dc->size[s]);
    if (s) bits_put(b, (unsigned)(diff < 0 ? diff - 1 : diff), s);
    for (k = 1, run = 0; k < 64; k++) {
        int c = co[ZZ[k]];
        if (!c) { run++; continue; }
        while (run > 15) { bits_put(b, ac->code[0xF0], ac->size[0xF0]); run -= 16; }
        s = bit_len(c);
        bits_put(b, ac->code[(run << 4) | s], ac->size[(run << 4) | s]);
        bits_put(b, (unsigned)(c < 0 ? c - 1 : c), s);
        run = 0;
    }
    if (run) bits_put(b, ac->code[0], ac->size[0]);
    return co[0];
}

static void put16(FILE *f, unsigned v) { fputc((int)(v >> 8) & 0xFF, f); fputc((int)v & 0xFF, f); }
static void put_dht(FILE *f, int cls, const uint8_t *bits, const uint8_t *vals)
{
    int i, n = 0;
    for (i = 0; i < 16; i++) n += bits[i];
    fputc(cls, f);
    fwrite(bits, 1, 16, f);
    fwrite(vals, 1, (size_t)n, f);
}

static int jpg_encode(const char *path, const uint8_t *bgra, uint32_t w, uint32_t h, uint32_t pitch)
{
    FILE *f;
    BitW b;
    uint32_t mx, my;
    int i, dy = 0, dcb = 0, dcr = 0;
    pthread_once(&s_jpg_once, jpg_init);
    if (!(f = fopen(path, "wb"))) return 0;
    put16(f, 0xFFD8);
    put16(f, 0xFFE0); put16(f, 16); fwrite("JFIF\0\1\1\0\0\1\0\1\0\0", 1, 14, f);
    put16(f, 0xFFDB); put16(f, 132);
    fputc(0, f); for (i = 0; i < 64; i++) fputc(s_ql[ZZ[i]], f);
    fputc(1, f); for (i = 0; i < 64; i++) fputc(s_qc[ZZ[i]], f);
    put16(f, 0xFFC0); put16(f, 17); fputc(8, f); put16(f, h); put16(f, w); fputc(3, f);
    fputc(1, f); fputc(0x22, f); fputc(0, f);
    fputc(2, f); fputc(0x11, f); fputc(1, f);
    fputc(3, f); fputc(0x11, f); fputc(1, f);
    put16(f, 0xFFC4); put16(f, 2 + (1 + 16 + 12) * 2 + (1 + 16 + 162) * 2);
    put_dht(f, 0x00, DC_L_BITS, DC_VALS); put_dht(f, 0x10, AC_L_BITS, AC_L_VALS);
    put_dht(f, 0x01, DC_C_BITS, DC_VALS); put_dht(f, 0x11, AC_C_BITS, AC_C_VALS);
    put16(f, 0xFFDA); put16(f, 12); fputc(3, f);
    fputc(1, f); fputc(0x00, f); fputc(2, f); fputc(0x11, f); fputc(3, f); fputc(0x11, f);
    fputc(0, f); fputc(63, f); fputc(0, f);
    b.f = f; b.acc = 0; b.n = 0;
    for (my = 0; my < h; my += 16)
        for (mx = 0; mx < w; mx += 16) {
            float Y[256], cb[64], cr[64], blk[64];
            int x, y, k;
            for (y = 0; y < 16; y++)
                for (x = 0; x < 16; x++) {
                    uint32_t sx = mx + x < w ? mx + x : w - 1, sy = my + y < h ? my + y : h - 1;
                    const uint8_t *p = bgra + (size_t)sy * pitch + (size_t)sx * 4;
                    Y[y * 16 + x] = 0.299f * p[2] + 0.587f * p[1] + 0.114f * p[0] - 128.0f;
                }
            for (y = 0; y < 8; y++)                 /* chroma: each 2x2 averaged */
                for (x = 0; x < 8; x++) {
                    float r = 0, g = 0, bl = 0;
                    int a, c;
                    for (a = 0; a < 2; a++)
                        for (c = 0; c < 2; c++) {
                            uint32_t sx = mx + x * 2 + c, sy = my + y * 2 + a;
                            const uint8_t *p;
                            if (sx >= w) sx = w - 1;
                            if (sy >= h) sy = h - 1;
                            p = bgra + (size_t)sy * pitch + (size_t)sx * 4;
                            r += p[2]; g += p[1]; bl += p[0];
                        }
                    r *= 0.25f; g *= 0.25f; bl *= 0.25f;
                    cb[y * 8 + x] = -0.168736f * r - 0.331264f * g + 0.5f * bl;
                    cr[y * 8 + x] = 0.5f * r - 0.418688f * g - 0.081312f * bl;
                }
            for (k = 0; k < 4; k++) {               /* the four luma blocks: left, right, then the lower two */
                int ox = (k & 1) * 8, oy = (k >> 1) * 8;
                for (y = 0; y < 8; y++) for (x = 0; x < 8; x++) blk[y * 8 + x] = Y[(oy + y) * 16 + ox + x];
                dy = jpg_block(&b, blk, s_ql, &s_dcl, &s_acl, dy);
            }
            dcb = jpg_block(&b, cb, s_qc, &s_dcc, &s_acc, dcb);
            dcr = jpg_block(&b, cr, s_qc, &s_dcc, &s_acc, dcr);
        }
    if (b.n) bits_put(&b, 0x7F, 8 - b.n);           /* pad with ones */
    put16(f, 0xFFD9);
    if (fclose(f) != 0) { remove(path); return 0; }
    return 1;
}

int h2cap_write_jpg(const char *path, const uint8_t *bgra, uint32_t w, uint32_t h, uint32_t pitch, uint32_t max_w)
{
    char p[CAP_PATH];
    uint8_t *small;
    uint32_t f = 1, dw, dh, x, y, sx, sy;
    size_t i;
    int ok;
    if (!path || !bgra || !w || !h) return 0;
    snprintf(p, sizeof p, "%s", path);
    for (i = 0; p[i]; i++) if (p[i] == '\\') p[i] = '/';
    if (max_w && w > max_w) f = (w + max_w - 1) / max_w;
    if (f == 1) return jpg_encode(p, bgra, w, h, pitch);
    dw = w / f; dh = h / f;
    if (!(small = (uint8_t *)malloc((size_t)dw * dh * 4))) return 0;
    for (y = 0; y < dh; y++)
        for (x = 0; x < dw; x++) {
            uint32_t acc[3] = { 0, 0, 0 };
            for (sy = 0; sy < f; sy++) {
                const uint8_t *q = bgra + (size_t)(y * f + sy) * pitch + (size_t)x * f * 4;
                for (sx = 0; sx < f; sx++, q += 4) { acc[0] += q[0]; acc[1] += q[1]; acc[2] += q[2]; }
            }
            for (i = 0; i < 3; i++) small[((size_t)y * dw + x) * 4 + i] = (uint8_t)(acc[i] / (f * f));
            small[((size_t)y * dw + x) * 4 + 3] = 255;
        }
    ok = jpg_encode(p, small, dw, dh, dw * 4);
    free(small);
    return ok;
}

/* ======================================================================== */
/* the zip (stored: the JPEGs are compressed already)                       */
/* ======================================================================== */
static uint32_t s_crc_tab[256];
static uint32_t crc32_of(uint32_t c, const uint8_t *p, size_t n)
{
    if (!s_crc_tab[1]) {
        uint32_t i, k, v;
        for (i = 0; i < 256; i++) { for (v = i, k = 0; k < 8; k++) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1; s_crc_tab[i] = v; }
    }
    c = ~c;
    while (n--) c = s_crc_tab[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return ~c;
}
static void le16(FILE *f, unsigned v) { fputc((int)v & 0xFF, f); fputc((int)(v >> 8) & 0xFF, f); }
static void le32(FILE *f, uint32_t v) { le16(f, v & 0xFFFF); le16(f, v >> 16); }

typedef struct { char name[256]; uint32_t crc, size, off; } ZipEnt;
typedef struct { FILE *f; ZipEnt *e; int n, cap; unsigned dtime, ddate; } Zip;

static void zip_file(Zip *z, const char *path, const char *name)
{
    FILE *in = fopen(path, "rb");
    ZipEnt *e;
    long hdr;
    uint8_t buf[65536];
    size_t got;
    if (!in) return;
    if (z->n == z->cap) {
        int cap = z->cap ? z->cap * 2 : 256;
        ZipEnt *ne = (ZipEnt *)realloc(z->e, (size_t)cap * sizeof *ne);
        if (!ne) { fclose(in); return; }
        z->e = ne; z->cap = cap;
    }
    e = &z->e[z->n];
    snprintf(e->name, sizeof e->name, "%s", name);
    e->crc = 0; e->size = 0;
    hdr = ftell(z->f);
    e->off = (uint32_t)hdr;
    le32(z->f, 0x04034b50); le16(z->f, 20); le16(z->f, 0x0800); le16(z->f, 0); le16(z->f, z->dtime); le16(z->f, z->ddate);
    le32(z->f, 0); le32(z->f, 0); le32(z->f, 0); le16(z->f, (unsigned)strlen(e->name)); le16(z->f, 0);
    fwrite(e->name, 1, strlen(e->name), z->f);
    while ((got = fread(buf, 1, sizeof buf, in)) > 0) {
        e->crc = crc32_of(e->crc, buf, got);
        e->size += (uint32_t)got;
        fwrite(buf, 1, got, z->f);
    }
    fclose(in);
    fseek(z->f, hdr + 14, SEEK_SET);
    le32(z->f, e->crc); le32(z->f, e->size); le32(z->f, e->size);
    fseek(z->f, 0, SEEK_END);
    z->n++;
}

static void zip_dir(Zip *z, const char *dir, const char *prefix)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    if (!d) return;
    while ((de = readdir(d)) != NULL) {
        char path[CAP_PATH], name[512];
        struct stat st;
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        snprintf(name, sizeof name, "%s/%s", prefix, de->d_name);
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) zip_dir(z, path, name);
        else if (S_ISREG(st.st_mode)) zip_file(z, path, name);
    }
    closedir(d);
}

/* <captures>/<name>/ into <captures>/<name>.zip; 1 when written */
static int zip_folder(const char *captures, const char *name)
{
    char dir[CAP_PATH], zpath[CAP_PATH];
    Zip z;
    long cd, cd_size;
    int i, ok;
    time_t t = time(NULL);
    struct tm lt;
    localtime_r(&t, &lt);
    memset(&z, 0, sizeof z);
    z.dtime = (unsigned)(lt.tm_hour << 11 | lt.tm_min << 5 | lt.tm_sec / 2);
    z.ddate = (unsigned)((lt.tm_year - 80) << 9 | (lt.tm_mon + 1) << 5 | lt.tm_mday);
    snprintf(dir, sizeof dir, "%s/%s", captures, name);
    snprintf(zpath, sizeof zpath, "%s/%s.zip", captures, name);
    if (!(z.f = fopen(zpath, "w+b"))) return 0;
    zip_dir(&z, dir, name);
    cd = ftell(z.f);
    for (i = 0; i < z.n; i++) {
        ZipEnt *e = &z.e[i];
        le32(z.f, 0x02014b50); le16(z.f, 3 << 8 | 20); le16(z.f, 20); le16(z.f, 0x0800); le16(z.f, 0);
        le16(z.f, z.dtime); le16(z.f, z.ddate); le32(z.f, e->crc); le32(z.f, e->size); le32(z.f, e->size);
        le16(z.f, (unsigned)strlen(e->name)); le16(z.f, 0); le16(z.f, 0); le16(z.f, 0); le16(z.f, 0);
        le32(z.f, 0100644u << 16); le32(z.f, e->off);
        fwrite(e->name, 1, strlen(e->name), z.f);
    }
    cd_size = ftell(z.f) - cd;
    le32(z.f, 0x06054b50); le16(z.f, 0); le16(z.f, 0); le16(z.f, (unsigned)z.n); le16(z.f, (unsigned)z.n);
    le32(z.f, (uint32_t)cd_size); le32(z.f, (uint32_t)cd); le16(z.f, 0);
    ok = z.n > 0 && !ferror(z.f);
    if (fclose(z.f) != 0) ok = 0;
    free(z.e);
    if (!ok) remove(zpath);
    return ok;
}

static void remove_tree(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    if (d) {
        while ((de = readdir(d)) != NULL) {
            char path[CAP_PATH];
            struct stat st;
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
            if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) remove_tree(path);
            else remove(path);
        }
        closedir(d);
    }
    rmdir(dir);
}

/* ======================================================================== */
/* beeps (the game's own sound stays: a second SDL stream mixes with it)    */
/* ======================================================================== */
static SDL_AudioStream *s_beep;
static void beep(const int (*tones)[2], int n)      /* {Hz, ms}; Hz 0 is a pause */
{
    SDL_AudioSpec spec = { SDL_AUDIO_F32, 1, 48000 };
    float *pcm;
    int i, total = 0, at = 0;
    if (!s_beep) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return;
        s_beep = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
        if (!s_beep) return;
        SDL_ResumeAudioStreamDevice(s_beep);
    }
    for (i = 0; i < n; i++) total += tones[i][1] * 48;
    if (!(pcm = (float *)calloc((size_t)total, sizeof *pcm))) return;
    for (i = 0; i < n; i++) {
        int k, len = tones[i][1] * 48;
        for (k = 0; k < len && tones[i][0]; k++) {
            float env = k < 240 ? k / 240.0f : len - k < 240 ? (len - k) / 240.0f : 1.0f;
            pcm[at + k] = 0.25f * env * sinf(2.0f * (float)M_PI * tones[i][0] * k / 48000.0f);
        }
        at += len;
    }
    SDL_PutAudioStreamData(s_beep, pcm, total * (int)sizeof *pcm);
    free(pcm);
}
static const int BEEP_TAKEN[1][2] = { { 660, 150 } };
static const int BEEP_SAVED[3][2] = { { 880, 120 }, { 0, 80 }, { 1175, 160 } };
static const int BEEP_FAILED[1][2] = { { 440, 400 } };

/* ======================================================================== */
/* the moments before the press                                             */
/* ======================================================================== */
#define HIST_FRAMES 180                   /* 6 s at 60 presents a second, every 2nd */
#define HIST_EVERY 2
#define HIST_W 960u
#define TL_N 1800                         /* 30 s at 60 frames a second */
typedef struct { double ms; uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; uint16_t keys; } TlEntry;
static TlEntry s_tl[TL_N], s_tl_saved[TL_N];
static int s_tl_pos, s_tl_count, s_tl_saved_n;
static double s_press_ms;
static int s_hist_started;
static const int TL_VK[16] = { 'W', 'A', 'S', 'D', VK_SPACE, VK_LCONTROL, VK_LSHIFT, 'E', 'R', 'Q', 'F', 'G', VK_TAB,
                               VK_LBUTTON, VK_RBUTTON, VK_MBUTTON };
static const char *const TL_KEY_NAME = "W A S D Space LCtrl LShift E R Q F G Tab Mouse1 Mouse2 Mouse3";

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

static void timeline_tick(void)
{
    TlEntry *e = &s_tl[s_tl_pos];
    int i;
    memset(e, 0, sizeof *e);
    e->ms = now_ms();
    if (!hitz_PadPeek(0, &e->buttons, &e->lt, &e->rt, &e->lx, &e->ly, &e->rx, &e->ry)) e->buttons = 0xFFFF;
    for (i = 0; i < 16; i++) if (xbox_FramebufferKeyDown(TL_VK[i])) e->keys |= (uint16_t)(1u << i);
    s_tl_pos = (s_tl_pos + 1) % TL_N;
    if (s_tl_count < TL_N) s_tl_count++;
}

static void timeline_save(void)
{
    int i, start = (s_tl_pos - s_tl_count + TL_N) % TL_N;
    for (i = 0; i < s_tl_count; i++) s_tl_saved[i] = s_tl[(start + i) % TL_N];
    s_tl_saved_n = s_tl_count;
}

#define CAP_PRESENTS 180
#define CAP_PRESENT_W 960u

enum { PH_IDLE, PH_PACK_ON, PH_PACK_OFF_WAIT, PH_PACK_OFF, PH_PRESENTS, PH_WRITING };
static int s_phase = PH_IDLE, s_wait, s_del_was, s_pack_toggled;
static volatile int s_writing;
static char s_dir[CAP_PATH], s_captures[CAP_PATH], s_name[64];
static struct tm s_started;
static pthread_t s_save_thread;
static int s_save_thread_on;

/* ---- the checkpoint nearest the press (see bugcapture.c) ---- */
#define CP_START_S 60.0
static time_t s_press_t;
static double s_proc_t;                   /* when the game started (seconds since 1970) */
static time_t s_cp_t[2];
static int s_cp_have[2];

static double process_start(void)
{
    char buf[1024], *p;
    unsigned long long start = 0, btime = 0;
    FILE *f = fopen("/proc/self/stat", "rb");
    int field;
    size_t n;
    if (!f) return 0;
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    if (!(p = strrchr(buf, ')'))) return 0;         /* the name may hold spaces */
    for (field = 2; field < 22 && p; field++) p = strchr(p + 1, ' ');
    if (!p || sscanf(p + 1, "%llu", &start) != 1) return 0;
    if (!(f = fopen("/proc/stat", "rb"))) return 0;
    while (fgets(buf, sizeof buf, f)) if (sscanf(buf, "btime %llu", &btime) == 1) break;
    fclose(f);
    return btime ? (double)btime + (double)start / (double)sysconf(_SC_CLK_TCK) : 0;
}

static void checkpoint_times(void)
{
    char p[CAP_PATH];
    struct stat st;
    int i;
    s_press_t = time(NULL);
    s_proc_t = process_start();
    for (i = 0; i < 2; i++) {
        data_path(i ? "Cache/savegame1.bin" : "Cache/savegame0.bin", p, sizeof p);
        s_cp_have[i] = stat(p, &st) == 0;
        if (s_cp_have[i]) s_cp_t[i] = st.st_mtime;
    }
}

static void slot_level(int slot, char *out, size_t n)
{
    char path[CAP_PATH];
    static char buf[1 << 20];
    size_t got, i, k;
    FILE *f;
    snprintf(out, n, "?");
    snprintf(path, sizeof path, "%s/save/Cache/savegame%d.bin", s_dir, slot);
    if (!(f = fopen(path, "rb"))) return;
    while ((got = fread(buf, 1, sizeof buf - 64, f)) > 0) {
        for (i = 0; i + 16 < got; i++)
            if (buf[i] == 's' && (!strncmp(buf + i, "scenarios\\solo\\", 15) || !strncmp(buf + i, "scenarios\\multi\\", 16))) {
                const char *s = buf + i + (buf[i + 10] == 's' ? 15 : 16);
                for (k = 0; k + 1 < n && s + k < buf + got &&
                            ((s[k] >= 'a' && s[k] <= 'z') || (s[k] >= '0' && s[k] <= '9') || s[k] == '_'); k++)
                    out[k] = s[k];
                if (k) { out[k] = 0; fclose(f); return; }
            }
        if (got < sizeof buf - 64) break;
        fseek(f, -32, SEEK_CUR);
    }
    fclose(f);
}

static void write_checkpoints(void)
{
    char path[CAP_PATH], level[2][64];
    double age[2], up = s_proc_t ? (double)s_press_t - s_proc_t : 0;
    int i, nb = -1, fresh[2];
    FILE *f;
    snprintf(path, sizeof path, "%s/info.txt", s_dir);
    if (!(f = fopen(path, "ab"))) return;
    fprintf(f, "\r\n[checkpoints] (save/Cache: both slots, copied at Delete; the game started %.0f s before Delete)\r\n", up);
    for (i = 0; i < 2; i++) {
        fresh[i] = 0;
        if (!s_cp_have[i]) { fprintf(f, "slot %d (savegame%d.bin): none\r\n", i, i); continue; }
        slot_level(i, level[i], sizeof level[i]);
        age[i] = difftime(s_press_t, s_cp_t[i]);
        fresh[i] = s_proc_t && age[i] < up - CP_START_S;
        fprintf(f, "slot %d (savegame%d.bin): level %s, written %.0f s before Delete%s\r\n", i, i, level[i], age[i],
                fresh[i] ? "" : " (when the game started: a checkpoint from an earlier session)");
        if (fresh[i] && (nb < 0 || age[i] < age[nb])) nb = i;
    }
    if (nb >= 0)
        fprintf(f, "nearest checkpoint before Delete: slot %d (savegame%d.bin), level %s, %.0f s before\r\n", nb, nb,
                level[nb], age[nb]);
    else
        fprintf(f, "nearest checkpoint before Delete: none in this session (no checkpoint since the game started)\r\n");
    fclose(f);
}

/* ---- info.txt ---- */

/* guest memory without a fault on an unmapped page: /proc/self/mem answers EIO there */
static int s_mem_fd = -1;
static int guest_read(uint32_t va, void *out, size_t n)
{
    if (!g_xbox_mem_offset) return 0;
    if (s_mem_fd < 0 && (s_mem_fd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC)) < 0) return 0;
    return pread(s_mem_fd, out, n, (off_t)(uintptr_t)((const uint8_t *)g_xbox_mem_offset + va)) == (ssize_t)n;
}

static void os_line(FILE *f)
{
    struct utsname u;
    char line[256], name[160] = "";
    FILE *o = fopen("/etc/os-release", "rb");
    if (o) {
        while (fgets(line, sizeof line, o))
            if (!strncmp(line, "PRETTY_NAME=", 12)) {
                char *s = line + 12, *e;
                if (*s == '"') s++;
                if ((e = strpbrk(s, "\"\r\n")) != NULL) *e = 0;
                snprintf(name, sizeof name, "%s", s);
            }
        fclose(o);
    }
    if (uname(&u) == 0)                             /* the kernel only: never the machine's name */
        fprintf(f, "system: %s, Linux %s %s%s\r\n", name[0] ? name : "Linux", u.release, u.machine,
                getenv("SteamDeck") || getenv("SteamOS") ? ", Steam" : "");
    {
        const char *sess = getenv("XDG_SESSION_TYPE"), *desk = getenv("XDG_CURRENT_DESKTOP");
        fprintf(f, "session: %s, desktop %s, SDL video %s\r\n", sess ? sess : "?", desk ? desk : "?",
                SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "?");
    }
}

static void write_info(const char *when)
{
    char path[CAP_PATH];
    static const char *const names[] = { "resolution", "frame_rate", "show_fps", "hires_textures", "fov",
        "center_crosshair", "motion_blur", "smooth_motion", "anisotropy", "draw_distance", "cutscene_fill", "mouse_aim",
        "mouse_sens", "mouse_invert", "button_prompts", "vibration", "language", "public_server", "speakers", "reverb",
        "vol_master", "touch_gear", "widescreen", "borders" };
    FILE *f;
    size_t i;
    snprintf(path, sizeof path, "%s/info.txt", s_dir);
    if (!(f = fopen(path, "ab"))) return;
    if (!strcmp(when, "start")) {
        fprintf(f, "Halo 2 Recomp %s bug capture build (Delete), Linux\r\n", H2N_VERSION);
        fprintf(f, "taken %04d-%02d-%02d %02d:%02d:%02d (local time)\r\n", s_started.tm_year + 1900, s_started.tm_mon + 1,
                s_started.tm_mday, s_started.tm_hour, s_started.tm_min, s_started.tm_sec);
        fprintf(f, "settings (settings.txt):");
        for (i = 0; i < sizeof names / sizeof names[0]; i++)
            fprintf(f, "%s %s %d", i && i % 8 == 0 ? "\r\n         " : i ? "," : "", names[i], app_menu_value(names[i]));
        fprintf(f, "\r\n");
        fprintf(f, "state: %s, %s, hi-res pack %s\r\n", halo2_in_play() ? "in play" : "not in play (menu, cutscene, pause)",
                h2_mouse_live_rules() ? "Xbox Live rules (Live or an XLink Kai game)" : "no Xbox Live rules",
                texpack_enabled() ? "in use" : "not in use");
        {   /* player 1's camera (h2_interp.c: 0x48BA34 position, forward, up; +0x28 vertical field of view) */
            float c[11];
            if (guest_read(0x48BA34u, c, sizeof c))
                fprintf(f, "camera (player 1): position %.3f %.3f %.3f, forward %.3f %.3f %.3f, up %.3f %.3f %.3f,"
                           " vertical fov %.4f rad\r\n", c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[10]);
            else
                fprintf(f, "camera (player 1): unreadable\r\n");
        }
        {   /* the level: the loaded map's cache header ("head" ... "foot", 0x800 bytes) names its scenario */
            static uint8_t chunk[0x10000 + 0x800];
            char found[8][96];
            int nf = 0, i;
            uint32_t va, k;
            for (va = 0x10000; va < 0x4000000u && nf < 8; va += 0x10000) {
                size_t want = va + sizeof chunk <= 0x4000000u ? sizeof chunk : 0x10000;
                if (!guest_read(va, chunk, want)) continue;
                for (k = 0; k < 0x10000 && nf < 8; k += 4) {
                    const uint8_t *h = chunk + k;
                    uint32_t head, foot;
                    if (k + 0x800 > want) break;
                    memcpy(&head, h, 4);
                    memcpy(&foot, h + 0x7FC, 4);
                    if (head != 0x68656164u || foot != 0x666F6F74u) continue;
                    for (i = 0; i < 0x7F0; i++)
                        if (h[i] == 's' && !memcmp(h + i, "scenarios\\", 10)) {
                            int n = 0, d, dup = 0;
                            while (n < 95 && h[i + n] >= 32 && h[i + n] < 127) { found[nf][n] = (char)h[i + n]; n++; }
                            found[nf][n] = 0;
                            for (d = 0; d < nf; d++) dup |= !strcmp(found[d], found[nf]);
                            if (!dup) nf++;
                            break;
                        }
                }
            }
            fprintf(f, "maps loaded (the level is the solo or multi one, first):");
            for (i = 0; i < nf; i++) fprintf(f, " %s", found[i]);
            fprintf(f, nf ? "\r\n" : " none found\r\n");
        }
        fprintf(f, "before/: %d frames, timeline.csv: %d frames (%.1f s)\r\n", gpu_present_history_count(),
                s_tl_saved_n, (s_tl_saved_n ? s_tl_saved[s_tl_saved_n - 1].ms - s_tl_saved[0].ms : 0.0) / 1000.0);
        {
            const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay());
            if (dm) fprintf(f, "display: %dx%d at %.0f Hz\r\n", dm->w, dm->h, dm->refresh_rate);
        }
        {
            char line[128];
            unsigned long long total = 0, avail = 0;
            FILE *m = fopen("/proc/meminfo", "rb");
            if (m) {
                while (fgets(line, sizeof line, m)) {
                    sscanf(line, "MemTotal: %llu", &total);
                    sscanf(line, "MemAvailable: %llu", &avail);
                }
                fclose(m);
                fprintf(f, "system memory: %.1f GB, %.1f GB free\r\n", total / 1048576.0, avail / 1048576.0);
            }
        }
        os_line(f);
    }
    fprintf(f, "\r\n[%s]\r\n", when);
    h2cap_gpu_info(f);
    fclose(f);
}

/* ---- files ---- */

static void copy_file(const char *from, const char *to)
{
    FILE *in = fopen(from, "rb"), *out;
    char buf[65536];
    size_t n;
    if (!in) return;
    if ((out = fopen(to, "wb")) != NULL) {
        while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
        fclose(out);
    }
    fclose(in);
}

static void copy_tree(const char *from, const char *to)
{
    DIR *d = opendir(from);
    struct dirent *de;
    if (!d) return;
    mkdir(to, 0755);
    while ((de = readdir(d)) != NULL) {
        char a[CAP_PATH], b[CAP_PATH];
        struct stat st;
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        snprintf(a, sizeof a, "%s/%s", from, de->d_name);
        snprintf(b, sizeof b, "%s/%s", to, de->d_name);
        if (stat(a, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) copy_tree(a, b);
        else if (S_ISREG(st.st_mode)) copy_file(a, b);
    }
    closedir(d);
}

/* The log with the player's home folder as "~" (the install folder's path names the user: /home/<name>/Games/...);
 * also /home/<name> and /var/home/<name> when HOME is elsewhere. */
static void copy_log_private(const char *from, const char *to)
{
    const char *home = getenv("HOME"), *user = getenv("USER");
    char alt[2][256];
    const char *pat[3];
    int np = 0, i;
    FILE *in = fopen(from, "rb"), *out;
    char *buf = NULL, *p;
    long n;
    if (!in) return;
    fseek(in, 0, SEEK_END);
    n = ftell(in);
    fseek(in, 0, SEEK_SET);
    if (n < 0 || !(buf = (char *)malloc((size_t)n + 1)) || fread(buf, 1, (size_t)n, in) != (size_t)n) {
        fclose(in); free(buf); copy_file(from, to); return;
    }
    fclose(in);
    buf[n] = 0;
    if (home && strlen(home) > 1) pat[np++] = home;
    if (user && *user && !strchr(user, '/')) {
        snprintf(alt[0], sizeof alt[0], "/var/home/%s", user);
        snprintf(alt[1], sizeof alt[1], "/home/%s", user);
        pat[np++] = alt[0];
        pat[np++] = alt[1];
    }
    if (!(out = fopen(to, "wb"))) { free(buf); return; }
    for (p = buf; p < buf + n; ) {
        int hit = -1;
        for (i = 0; i < np && hit < 0; i++) {
            size_t l = strlen(pat[i]);
            if ((size_t)(buf + n - p) >= l && !memcmp(p, pat[i], l) && (p[l] == '/' || p[l] <= ' ' || !p[l])) hit = i;
        }
        if (hit >= 0) { fputc('~', out); p += strlen(pat[hit]); }
        else fputc(*p++, out);
    }
    fclose(out);
    free(buf);
}

/* the newest game log (data/logs/halo2-*.log) */
static void copy_game_log(void)
{
    char dir[CAP_PATH], best[512] = "", from[CAP_PATH], to[CAP_PATH];
    time_t newest = 0;
    DIR *d;
    struct dirent *de;
    fflush(stderr);
    usleep(1500 * 1000);                            /* the pipe drains into the log */
    data_path("logs", dir, sizeof dir);
    if (!(d = opendir(dir))) return;
    while ((de = readdir(d)) != NULL) {
        struct stat st;
        size_t n = strlen(de->d_name);
        if (strncmp(de->d_name, "halo2-", 6) || n < 4 || strcmp(de->d_name + n - 4, ".log")) continue;
        snprintf(from, sizeof from, "%s/%s", dir, de->d_name);
        if (stat(from, &st) == 0 && st.st_mtime >= newest) { newest = st.st_mtime; snprintf(best, sizeof best, "%s", de->d_name); }
    }
    closedir(d);
    if (!best[0]) return;
    snprintf(from, sizeof from, "%s/%s", dir, best);
    snprintf(to, sizeof to, "%s/game.log", s_dir);
    copy_log_private(from, to);
}

static void write_presents(void)
{
    char path[CAP_PATH], sub[CAP_PATH];
    FILE *csv;
    int i, n = gpu_present_capture_count();
    double t0 = 0;
    snprintf(sub, sizeof sub, "%s/presented", s_dir);
    mkdir(sub, 0755);
    snprintf(path, sizeof path, "%s/presented.csv", sub);
    if ((csv = fopen(path, "wb")) != NULL) fprintf(csv, "index,ms,route,frame_id,source_w,source_h\r\n");
    for (i = 0; i < n; i++) {
        const uint8_t *bgra;
        uint32_t w, h, sw, sh;
        int r;
        uint64_t id;
        double ms;
        if (!gpu_present_capture_frame(i, &bgra, &w, &h, &r, &id, &ms, &sw, &sh)) continue;
        if (!i) t0 = ms;
        snprintf(path, sizeof path, "%s/p%03d.jpg", sub, i);
        h2cap_write_jpg(path, bgra, w, h, w * 4, 0);
        if (csv) fprintf(csv, "%d,%.1f,new GPU frame,%llu,%u,%u\r\n", i, ms - t0, (unsigned long long)id, sw, sh);
    }
    if (csv) fclose(csv);
    gpu_present_capture_free();
}

static void write_before(void)
{
    char path[CAP_PATH], sub[CAP_PATH];
    FILE *csv;
    int i, n = gpu_present_history_count();
    snprintf(sub, sizeof sub, "%s/before", s_dir);
    mkdir(sub, 0755);
    snprintf(path, sizeof path, "%s/before.csv", sub);
    if ((csv = fopen(path, "wb")) != NULL) fprintf(csv, "index,ms_before_delete,route,frame_id\r\n");
    for (i = 0; i < n; i++) {
        const uint8_t *bgra;
        uint32_t w, h;
        int r;
        uint64_t id;
        double ms;
        if (!gpu_present_history_frame(i, &bgra, &w, &h, &r, &id, &ms)) continue;
        snprintf(path, sizeof path, "%s/b%03d.jpg", sub, i);
        h2cap_write_jpg(path, bgra, w, h, w * 4, 0);
        if (csv) fprintf(csv, "%d,%.1f,new GPU frame,%llu\r\n", i, ms - s_press_ms, (unsigned long long)id);
    }
    if (csv) fclose(csv);
    gpu_present_history_freeze(0);                  /* back to recording */
}

static void write_timeline(void)
{
    char path[CAP_PATH];
    FILE *f;
    int i;
    snprintf(path, sizeof path, "%s/timeline.csv", s_dir);
    if (!(f = fopen(path, "wb"))) return;
    fprintf(f, "# one line per frame, the last 1800 frames before Delete (about 30 s). buttons: XInput bits (FFFF: no controller; 1000 A, 2000 B,"
               " 4000 X, 8000 Y, 0100 black/LB, 0200 white/RB, 0010 Start, 0020 Back, 0001-0008 D-pad); keys bits: %s\r\n",
            TL_KEY_NAME);
    fprintf(f, "ms_before_delete,frame_ms,buttons,lt,rt,lx,ly,rx,ry,keys\r\n");
    for (i = 0; i < s_tl_saved_n; i++) {
        const TlEntry *e = &s_tl_saved[i];
        fprintf(f, "%.1f,%.2f,%04X,%u,%u,%d,%d,%d,%d,%04X\r\n", e->ms - s_press_ms,
                i ? e->ms - s_tl_saved[i - 1].ms : 0.0, e->buttons, e->lt, e->rt, e->lx, e->ly, e->rx, e->ry, e->keys);
    }
    fclose(f);
}

/* data/UDATA (the saves) into save/, and the checkpoint files -- never Identity or DiskConfig.bin */
static void copy_saves(void)
{
    static const char *const cp[] = { "Cache/savegame0.bin", "Cache/savegame1.bin", "CacheHeader4.bin",
                                       "CacheHeader5.bin", "CacheDB.bin" };
    char from[CAP_PATH], to[CAP_PATH];
    size_t i;
    snprintf(to, sizeof to, "%s/save", s_dir);
    mkdir(to, 0755);
    data_path("UDATA", from, sizeof from);
    snprintf(to, sizeof to, "%s/save/UDATA", s_dir);
    copy_tree(from, to);
    snprintf(to, sizeof to, "%s/save/Cache", s_dir);
    mkdir(to, 0755);
    for (i = 0; i < sizeof cp / sizeof cp[0]; i++) {
        data_path(cp[i], from, sizeof from);
        snprintf(to, sizeof to, "%s/save/%s", s_dir, cp[i]);
        copy_file(from, to);
    }
}

static void *save_thread(void *unused) { (void)unused; copy_saves(); return NULL; }

static void write_level(void)
{
    char path[CAP_PATH], line[1024], level[128] = "", *p, *e;
    FILE *f;
    snprintf(path, sizeof path, "%s/game.log", s_dir);
    if (!(f = fopen(path, "rb"))) return;
    while (fgets(line, sizeof line, f))
        if ((p = strstr(line, "[FILE] d:\\maps\\")) != NULL && (e = strstr(p, ".map")) != NULL) {
            p += 15;
            if (e - p > 0 && e - p < (int)sizeof level && strncmp(p, "shared", 6) && strncmp(p, "single_player_shared", 20)
                && !strchr(p, '\\')) {
                memcpy(level, p, (size_t)(e - p));
                level[e - p] = 0;
            }
        }
    fclose(f);
    snprintf(path, sizeof path, "%s/info.txt", s_dir);
    if ((f = fopen(path, "ab")) != NULL) {
        fprintf(f, "\r\nfirst maps in the log (it records only the first files opened): last %s\r\n", level[0] ? level : "?");
        fclose(f);
    }
}

static void *writer_thread(void *unused)
{
    char from[CAP_PATH], to[CAP_PATH];
    (void)unused;
    write_before();
    write_timeline();
    write_presents();
    if (s_save_thread_on) { pthread_join(s_save_thread, NULL); s_save_thread_on = 0; }
    else copy_saves();
    write_checkpoints();
    {   /* settings.txt (the install folder) and data/server.ini (a game that is also a server: #38) */
        size_t k;
        halo2_install_root(from, sizeof from);
        for (k = 0; from[k]; k++) if (from[k] == '\\') from[k] = '/';
        strncat(from, "/settings.txt", sizeof from - strlen(from) - 1);
        snprintf(to, sizeof to, "%s/settings.txt", s_dir);
        copy_file(from, to);
        data_path("server.ini", from, sizeof from);
        snprintf(to, sizeof to, "%s/server.ini", s_dir);
        copy_file(from, to);
    }
    copy_game_log();
    write_level();
    if (zip_folder(s_captures, s_name)) {
        remove_tree(s_dir);
        fprintf(stderr, "[CAPTURE] saved data/captures/%s.zip\n", s_name);
        beep(BEEP_SAVED, 3);
    } else {
        fprintf(stderr, "[CAPTURE] saved the folder data/captures/%s (the zip failed)\n", s_name);
        beep(BEEP_FAILED, 1);
    }
    fflush(stderr);
    __atomic_store_n(&s_writing, 0, __ATOMIC_RELEASE);
    return NULL;
}

/* ---- the steps ---- */

static void set_pack(int on)
{
    halo2_gpu_set_hires(on);                        /* live, not saved: settings.txt keeps the player's value */
}

static void start_capture(void)
{
    time_t t = time(NULL);
    localtime_r(&t, &s_started);
    snprintf(s_name, sizeof s_name, "cap-%04d%02d%02d-%02d%02d%02d", s_started.tm_year + 1900, s_started.tm_mon + 1,
             s_started.tm_mday, s_started.tm_hour, s_started.tm_min, s_started.tm_sec);
    data_path("captures", s_captures, sizeof s_captures);
    mkdir(s_captures, 0755);
    snprintf(s_dir, sizeof s_dir, "%s/%s", s_captures, s_name);
    if (mkdir(s_dir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "[CAPTURE] could not create the capture folder\n");
        return;
    }
    s_press_ms = now_ms();
    gpu_present_history_freeze(1);
    timeline_save();
    checkpoint_times();
    s_save_thread_on = pthread_create(&s_save_thread, NULL, save_thread, NULL) == 0;
    fprintf(stderr, "[CAPTURE] started %s\n", s_name);
    fflush(stderr);
    beep(BEEP_TAKEN, 1);
    write_info("start");
    gpu_present_capture_start(CAP_PRESENTS, CAP_PRESENT_W);
    halo2_capstats(1);
    s_pack_toggled = 0;
    s_phase = PH_PRESENTS;
    s_wait = 0;
}

/* app_linux.c: Delete went down (from the event, so a tap between two frames is not missed) */
static volatile int s_key_tapped;
void h2cap_key_pressed(void) { __atomic_store_n(&s_key_tapped, 1, __ATOMIC_RELEASE); }

void h2cap_frame(void)
{
    uint16_t pad = 0;
    uint8_t lt, rt;
    int16_t lx, ly, rx, ry;
    int down, pressed;
    char sub[CAP_PATH];
    if (!hitz_PadPeek(0, &pad, &lt, &rt, &lx, &ly, &rx, &ry)) pad = 0;
    down = xbox_FramebufferKeyDown(VK_DELETE) != 0 || (pad & (PAD_BACK | PAD_RTHUMB)) == (PAD_BACK | PAD_RTHUMB);
    pressed = (down && !s_del_was) || __atomic_exchange_n(&s_key_tapped, 0, __ATOMIC_ACQ_REL);
    s_del_was = down;
    s_wait++;
    if (!s_hist_started) {
        s_hist_started = 1;
        gpu_present_history_start(HIST_FRAMES, HIST_EVERY, HIST_W);
        fprintf(stderr, "[CAPTURE] ready: Delete (or BACK + right stick click) saves a capture, with the 6 s before it,"
                        " in data/captures\n");
    }
    if (s_phase == PH_IDLE) timeline_tick();
    switch (s_phase) {
    case PH_IDLE:
        if (pressed && !__atomic_load_n(&s_writing, __ATOMIC_ACQUIRE)) start_capture();
        break;
    case PH_PRESENTS:
        if (gpu_present_capture_count() < CAP_PRESENTS && s_wait < 900) break;
        halo2_capstats(0);
        snprintf(sub, sizeof sub, "%s/pack_on", s_dir);
        mkdir(sub, 0755);
        halo2_rtlog_arm(sub);
        s_phase = PH_PACK_ON;
        s_wait = 0;
        break;
    case PH_PACK_ON:
        if (s_wait < 8) break;
        if (app_menu_value("hires_textures") == 1 && texpack_enabled()) {
            set_pack(0);
            s_pack_toggled = 1;
            fprintf(stderr, "[CAPTURE] hi-res pack off for the comparison\n");
            s_phase = PH_PACK_OFF_WAIT;
        } else {
            fprintf(stderr, "[CAPTURE] hi-res pack not in use: no on/off comparison\n");
            s_phase = PH_WRITING;
        }
        s_wait = 0;
        break;
    case PH_PACK_OFF_WAIT:
        if (s_wait < 45) break;
        snprintf(sub, sizeof sub, "%s/pack_off", s_dir);
        mkdir(sub, 0755);
        halo2_rtlog_arm(sub);
        s_phase = PH_PACK_OFF;
        s_wait = 0;
        break;
    case PH_PACK_OFF:
        if (s_wait < 8) break;
        write_info("hi-res pack off");
        if (s_pack_toggled) { set_pack(1); fprintf(stderr, "[CAPTURE] hi-res pack back on\n"); }
        s_phase = PH_WRITING;
        s_wait = 0;
        break;
    case PH_WRITING:
        if (s_wait < 30) break;
        halo2_rtlog_arm(NULL);
        write_info("end");
        {
            pthread_t th;
            __atomic_store_n(&s_writing, 1, __ATOMIC_RELEASE);
            if (pthread_create(&th, NULL, writer_thread, NULL) == 0) pthread_detach(th);
            else __atomic_store_n(&s_writing, 0, __ATOMIC_RELEASE);
        }
        s_phase = PH_IDLE;
        s_wait = 0;
        break;
    }
}
