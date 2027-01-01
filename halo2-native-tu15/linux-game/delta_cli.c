/* delta_cli.c - halo2_delta <old file> <new file's .zsync> <out>: starts the new version of a file from the parts of
 * the old one that did not change, for the Linux game's own update (linux-game/appimage/setup.py, issue #98).
 *
 * A .zsync (released beside every AppImage) lists a rolling checksum and part of an MD4 for each block of the new
 * file. Every place of the old file is compared with them; blocks found are written where they belong in <out>, and
 * the rest is printed for setup.py to download:
 *   "NEED <first byte> <one past the last>" for each missing stretch, then "HAVE <bytes found> <bytes in all>".
 * A wrong match cannot do harm: setup.py checks the finished file's SHA-256 and downloads it whole when it differs.
 * Format: zsync 0.6 (http://zsync.moria.org.uk). Exit 0, or 1 with "ERROR <text>". */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))

static void md4_block(uint32_t s[4], const uint8_t *p)
{
    static const uint8_t k2[16] = { 0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15 };
    static const uint8_t k3[16] = { 0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15 };
    static const uint8_t r1[4] = { 3, 7, 11, 19 }, r2[4] = { 3, 5, 9, 13 }, r3[4] = { 3, 9, 11, 15 };
    uint32_t x[16], a = s[0], b = s[1], c = s[2], d = s[3], t;
    int i;
    for (i = 0; i < 16; i++)
        x[i] = p[i * 4] | (uint32_t)p[i * 4 + 1] << 8 | (uint32_t)p[i * 4 + 2] << 16 | (uint32_t)p[i * 4 + 3] << 24;
    for (i = 0; i < 48; i++) {
        if (i < 16) t = a + ((b & c) | (~b & d)) + x[i], t = ROL(t, r1[i & 3]);
        else if (i < 32) t = a + ((b & c) | (b & d) | (c & d)) + x[k2[i - 16]] + 0x5A827999u, t = ROL(t, r2[i & 3]);
        else t = a + (b ^ c ^ d) + x[k3[i - 32]] + 0x6ED9EBA1u, t = ROL(t, r3[i & 3]);
        a = d; d = c; c = b; b = t;
    }
    s[0] += a; s[1] += b; s[2] += c; s[3] += d;
}

static void md4(const uint8_t *p, size_t n, uint8_t out[16])
{
    uint32_t s[4] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u };
    uint8_t end[128] = { 0 };
    uint64_t bits = (uint64_t)n * 8;
    size_t left = n % 64, e = left < 56 ? 64 : 128, i;
    for (i = 0; i + 64 <= n; i += 64) md4_block(s, p + i);
    memcpy(end, p + i, left);
    end[left] = 0x80;
    for (i = 0; i < 8; i++) end[e - 8 + i] = (uint8_t)(bits >> (8 * i));
    for (i = 0; i < e; i += 64) md4_block(s, end + i);
    for (i = 0; i < 16; i++) out[i] = (uint8_t)(s[i / 4] >> (8 * (i % 4)));
}

static int fail(const char *why) { printf("ERROR %s\n", why); return 1; }

static uint8_t *load(const char *path, size_t *n, size_t pad)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b = NULL;
    long size;
    if (!f) return NULL;
    if (!fseek(f, 0, SEEK_END) && (size = ftell(f)) > 0 && !fseek(f, 0, SEEK_SET) &&
        (b = calloc((size_t)size + pad + 1, 1)) != NULL && fread(b, 1, (size_t)size, f) != (size_t)size) {
        free(b);
        b = NULL;
    }
    if (b) *n = (size_t)size;
    fclose(f);
    return b;
}

typedef struct { uint16_t a, b; } Weak;

static Weak weak_of(const uint8_t *p, size_t bs)
{
    Weak w = { 0, 0 };
    size_t i;
    for (i = 0; i < bs; i++) { w.a = (uint16_t)(w.a + p[i]); w.b = (uint16_t)(w.b + (bs - i) * p[i]); }
    return w;
}

int main(int argc, char **argv)
{
    size_t zn, on, bs = 0, nb, i, p, end, rec, have = 0;
    unsigned long long len = 0;
    int seq = 0, rb = 0, cb = 0;
    uint8_t *z, *old, *data, *got;
    char *head, *line;
    int32_t *first, *next, run = -1;
    uint32_t mask;
    uint32_t *weak;
    Weak w = { 0, 0 }, w2 = { 0, 0 };
    int fresh = 1;
    FILE *out;

    if (argc != 4) return fail("usage: halo2_delta <old file> <zsync file> <out>");
    if (!(z = load(argv[2], &zn, 0))) return fail("cannot read the block list");
    head = (char *)z;
    if (memcmp(head, "zsync: ", zn < 7 ? zn : 7) || !(line = strstr(head, "\n\n"))) return fail("not a zsync file");
    data = (uint8_t *)line + 2;
    line[1] = 0;
    for (line = head; line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
        unsigned long long v;
        if (sscanf(line, "Blocksize: %llu", &v) == 1) bs = (size_t)v;
        else if (sscanf(line, "Length: %llu", &v) == 1) len = v;
        else if (!strncmp(line, "Hash-Lengths: ", 14)) sscanf(line + 14, "%d,%d,%d", &seq, &rb, &cb);
        else if (!strncmp(line, "Z-Map2:", 7) || !strncmp(line, "Z-URL:", 6)) return fail("a compressed zsync file");
    }
    if (bs < 256 || bs > 1 << 20 || (bs & (bs - 1)) || !len || len > 1ull << 32 || rb < 2 || rb > 4 || cb < 3 || cb > 16)
        return fail("unknown zsync settings");
    nb = (size_t)((len + bs - 1) / bs);
    rec = (size_t)(rb + cb);
    if ((size_t)(z + zn - data) < nb * rec) return fail("the zsync file is cut off");
    if (!(old = load(argv[1], &on, 3 * bs))) return fail("cannot read the old file");

    first = malloc(65536 * sizeof *first);
    next = malloc(nb * sizeof *next);
    weak = calloc(nb + 1, sizeof *weak);
    got = calloc(nb, 1);
    if (!first || !next || !weak || !got) return fail("out of memory");
    memset(first, 0xFF, 65536 * sizeof *first);
    mask = rb == 2 ? 0xFFFFu : rb == 3 ? 0xFFFFFFu : 0xFFFFFFFFu;
    for (i = nb; i-- > 0; ) {
        const uint8_t *r = data + i * rec;
        int k;
        for (k = 0; k < rb; k++) weak[i] = weak[i] << 8 | r[k];     /* a (what is kept of it) << 16 | b */
        next[i] = first[weak[i] & 0xFFFF];
        first[weak[i] & 0xFFFF] = (int32_t)i;
    }
    if (!(out = fopen(argv[3], "wb"))) return fail("cannot write the new file");

    end = on;                                   /* the file is followed by zeros: its last block counts as padded */
    for (p = 0; p < end; ) {
        uint8_t h[16];
        int hashed = 0, hit = -1;
        int32_t k;
        if (run >= 0) {                         /* after a block that matched: the next one, most likely */
            md4(old + p, bs, h);
            hashed = 1;
            if (!memcmp(h, data + (size_t)run * rec + rb, (size_t)cb)) hit = run;
        }
        if (hit < 0) {
            uint32_t v, v2;
            if (fresh) { w = weak_of(old + p, bs); w2 = weak_of(old + p + bs, bs); fresh = 0; }
            v = ((uint32_t)w.a << 16 | w.b) & mask;
            v2 = ((uint32_t)w2.a << 16 | w2.b) & mask;
            for (k = first[v & 0xFFFF]; k >= 0; k = next[k]) {
                if (got[k] || weak[k] != v || ((size_t)k + 1 < nb && weak[k + 1] != v2)) continue;
                if (!hashed) { md4(old + p, bs, h); hashed = 1; }
                if (!memcmp(h, data + (size_t)k * rec + rb, (size_t)cb)) { hit = k; break; }
            }
        }
        if (hit < 0) {                          /* one byte on */
            uint8_t o = old[p], m = old[p + bs], n = old[p + 2 * bs];
            w.a = (uint16_t)(w.a + m - o);
            w.b = (uint16_t)(w.b + w.a - (uint32_t)o * bs);
            w2.a = (uint16_t)(w2.a + n - m);
            w2.b = (uint16_t)(w2.b + w2.a - (uint32_t)m * bs);
            run = -1;
            p++;
            continue;
        }
        if (!got[hit]) {
            size_t n = (size_t)hit + 1 == nb ? (size_t)(len - (unsigned long long)hit * bs) : bs;
            if (fseek(out, (long)((size_t)hit * bs), SEEK_SET) || fwrite(old + p, 1, n, out) != n)
                return fail("cannot write the new file");
            got[hit] = 1;
            have += n;
        }
        run = (size_t)hit + 1 < nb ? hit + 1 : -1;
        p += bs;
        fresh = 1;
    }
    if (fclose(out)) return fail("cannot write the new file");
    for (i = 0; i < nb; ) {
        size_t j = i;
        unsigned long long to;
        if (got[i]) { i++; continue; }
        while (j < nb && !got[j]) j++;
        to = (unsigned long long)j * bs;
        printf("NEED %llu %llu\n", (unsigned long long)i * bs, to < len ? to : len);
        i = j;
    }
    printf("HAVE %llu %llu\n", (unsigned long long)have, len);
    return 0;
}
