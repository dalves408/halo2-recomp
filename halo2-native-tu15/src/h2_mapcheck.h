/* h2_mapcheck.h: is a map file one a server may send to players (h2_maps.c)?
 *
 * Only maps the community made: Microsoft's own (the discs', the Map Packs', Uplift and District) are never sent and
 * never taken, by whatever name. They are known by their scenario's name and by their levels' geometry (ms_maps.h,
 * scripts/gen_ms_maps.py): a level that holds a quarter of the sampled vertices of one of theirs is theirs. The file
 * can come from another machine, so every offset is checked. */
#ifndef H2_MAPCHECK_H
#define H2_MAPCHECK_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ms_maps.h"

#define H2_MAP_MAX 77425152u            /* the largest map file the game loads */

typedef struct { const uint8_t *d; uint32_t n; int bad; } MapFile;
static uint32_t mf_w(MapFile *m, uint32_t o)
{
    uint32_t v;
    if (o > m->n - 4) { m->bad = 1; return 0; }
    memcpy(&v, m->d + o, 4);
    return v;
}
static uint32_t mf_hash(const uint8_t *p)
{
    uint32_t h = 2166136261u;
    int i;
    for (i = 0; i < 12; i++) h = (h ^ p[i]) * 16777619u;
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12;
    return h;
}
static int mf_cmp(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

/* 0: a community map; 1: one of Microsoft's (which: its file name); -1: not a Halo 2 (Xbox) multiplayer map. */
static int h2_map_check(const uint8_t *d, size_t n, char *which, size_t wn)
{
    MapFile m;
    char leaf[36];
    uint32_t io, isz, base, tt, nt, scn, first = 0, sc = 0, cnt, ptr, i, k, v, *h = NULL, hn = 0, cap = 0, have = 0;
    int r = 0, q;
    which[0] = 0;
    m.d = d; m.n = (uint32_t)n; m.bad = 0;
    if (n < 0x1000 || n > H2_MAP_MAX || memcmp(d, "daeh", 4) || mf_w(&m, 4) != 8 || memcmp(d + 0x7FC, "toof", 4)) return -1;
    for (i = 0; i < 32 && d[0x198 + i]; i++) leaf[i] = (char)(d[0x198 + i] | (d[0x198 + i] >= 'A' && d[0x198 + i] <= 'Z' ? 32 : 0));
    leaf[i] = 0;
    for (k = 0; k < sizeof MS_MAPS / sizeof *MS_MAPS; k++)
        if (!strcmp(leaf, MS_MAPS[k].name)) { snprintf(which, wn, "%s", leaf); return 1; }
    io = mf_w(&m, 0x10); isz = mf_w(&m, 0x14);
    base = mf_w(&m, io) - 0x20 - io;
    tt = mf_w(&m, io + 8) - base; nt = mf_w(&m, io + 0x18); scn = mf_w(&m, io + 12);
    if (m.bad || nt == 0 || nt > 20000 || tt > m.n || nt * 16 > m.n - tt) return -1;
    for (i = 0; i < nt; i++) {
        if (!first && mf_w(&m, tt + 16 * i + 12)) first = mf_w(&m, tt + 16 * i + 8);
        if (mf_w(&m, tt + 16 * i + 4) == scn) sc = mf_w(&m, tt + 16 * i + 8);
    }
    if (!first || !sc) return -1;
    sc = sc - first + io + isz;
    cnt = mf_w(&m, sc + 0x210); ptr = mf_w(&m, sc + 0x214) - first + io + isz;
    if (m.bad || cnt == 0 || cnt > 32) return -1;
    for (i = 0; i < cnt && !m.bad; i++) {
        uint32_t off = mf_w(&m, ptr + 0x44 * i) & 0x3FFFFFFFu, addr = mf_w(&m, ptr + 0x44 * i + 8);
        uint32_t sb = mf_w(&m, off + 4) - addr + off, nb = mf_w(&m, sb + 0x14), bp = mf_w(&m, sb + 0x18) - addr + off;
        if (nb > 64) { m.bad = 1; break; }
        for (k = 0; k < nb && !m.bad; k++) {
            uint32_t vn = mf_w(&m, bp + 0x40 * k + 0x38), vp = mf_w(&m, bp + 0x40 * k + 0x3C) - addr + off;
            if (m.bad || vn > 200000 || vp > m.n || vn * 16 > m.n - vp) { m.bad = 1; break; }
            if (hn + vn > cap) {
                uint32_t *g = (uint32_t *)realloc(h, (size_t)(cap = hn + vn) * 4);
                if (!g) { m.bad = 1; break; }
                h = g;
            }
            for (v = 0; v < vn; v++) h[hn++] = mf_hash(d + vp + 16 * v);
        }
    }
    if (m.bad || hn < 8) { free(h); return -1; }
    qsort(h, hn, 4, mf_cmp);
    for (k = 0; k < sizeof MS_MAPS / sizeof *MS_MAPS && !r; k++) {
        for (q = 0, have = 0; q < MS_SKETCH; q++) have += bsearch(&MS_MAPS[k].h[q], h, hn, 4, mf_cmp) != NULL;
        if (have * 4 >= MS_SKETCH) { snprintf(which, wn, "%s", MS_MAPS[k].name); r = 1; }
    }
    free(h);
    return r;
}
#endif
