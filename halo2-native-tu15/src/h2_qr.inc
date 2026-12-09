/* A small QR code encoder: byte mode, error correction level M, versions 1-6 (up to 106 bytes, plenty for a URL).
 * Included by h2_server_ui.inc for the tray menu's QR Code window. Follows ISO/IEC 18004: Reed-Solomon over
 * GF(256) (x^8+x^4+x^3+x^2+1), the eight masks scored by the four penalty rules, BCH-coded format bits. */
#define QR_MAX_VER  6
#define QR_MAX_SIZE (17 + 4 * QR_MAX_VER)

typedef struct { int size; uint8_t m[QR_MAX_SIZE][QR_MAX_SIZE]; } QrCode;   /* m[y][x]: 1 = dark */

static const struct { uint8_t blocks, data, ec; } s_qr_m[QR_MAX_VER + 1] = {
    {0, 0, 0}, {1, 16, 10}, {1, 28, 16}, {1, 44, 26}, {2, 32, 18}, {2, 43, 24}, {4, 27, 16},
};

static uint8_t qr_mul(uint8_t a, uint8_t b)
{
    int r = 0, i;
    for (i = 7; i >= 0; i--) {
        r = (r << 1) ^ ((r >> 7) * 0x11D);
        r ^= ((b >> i) & 1) * a;
    }
    return (uint8_t)r;
}
static void qr_rs(const uint8_t *data, int n, int deg, uint8_t *out)
{
    uint8_t div[32], root = 1;
    int i, j;
    memset(div, 0, sizeof div);
    div[deg - 1] = 1;
    for (i = 0; i < deg; i++) {
        for (j = 0; j < deg; j++) {
            div[j] = qr_mul(div[j], root);
            if (j + 1 < deg) div[j] ^= div[j + 1];
        }
        root = qr_mul(root, 2);
    }
    memset(out, 0, deg);
    for (i = 0; i < n; i++) {
        uint8_t f = data[i] ^ out[0];
        memmove(out, out + 1, deg - 1);
        out[deg - 1] = 0;
        for (j = 0; j < deg; j++) out[j] ^= qr_mul(div[j], f);
    }
}

static uint8_t s_qr_fn[QR_MAX_SIZE][QR_MAX_SIZE];   /* function modules (not data) */
static void qr_set(QrCode *q, int x, int y, int dark) { q->m[y][x] = (uint8_t)(dark != 0); s_qr_fn[y][x] = 1; }

static void qr_format(QrCode *q, int mask)
{
    int data = (0 << 3) | mask, rem = data, i, bits, n = q->size;   /* level M = 00 */
    for (i = 0; i < 10; i++) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    bits = ((data << 10) | rem) ^ 0x5412;
    for (i = 0; i <= 5; i++) qr_set(q, 8, i, (bits >> i) & 1);
    qr_set(q, 8, 7, (bits >> 6) & 1);
    qr_set(q, 8, 8, (bits >> 7) & 1);
    qr_set(q, 7, 8, (bits >> 8) & 1);
    for (i = 9; i < 15; i++) qr_set(q, 14 - i, 8, (bits >> i) & 1);
    for (i = 0; i < 8; i++) qr_set(q, n - 1 - i, 8, (bits >> i) & 1);
    for (i = 8; i < 15; i++) qr_set(q, 8, n - 15 + i, (bits >> i) & 1);
    qr_set(q, 8, n - 8, 1);                                         /* the dark module */
}
static void qr_finder(QrCode *q, int cx, int cy)
{
    int dx, dy;
    for (dy = -4; dy <= 4; dy++)
        for (dx = -4; dx <= 4; dx++) {
            int x = cx + dx, y = cy + dy, d = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
            if (x >= 0 && y >= 0 && x < q->size && y < q->size) qr_set(q, x, y, d != 2 && d != 4);
        }
}
static int qr_mask_bit(int mask, int x, int y)
{
    switch (mask) {
    case 0: return (x + y) % 2 == 0;
    case 1: return y % 2 == 0;
    case 2: return x % 3 == 0;
    case 3: return (x + y) % 3 == 0;
    case 4: return (x / 3 + y / 2) % 2 == 0;
    case 5: return x * y % 2 + x * y % 3 == 0;
    case 6: return (x * y % 2 + x * y % 3) % 2 == 0;
    default: return ((x + y) % 2 + x * y % 3) % 2 == 0;
    }
}
static void qr_apply_mask(QrCode *q, int mask)
{
    int x, y;
    for (y = 0; y < q->size; y++)
        for (x = 0; x < q->size; x++)
            if (!s_qr_fn[y][x] && qr_mask_bit(mask, x, y)) q->m[y][x] ^= 1;
}
static long qr_penalty(const QrCode *q)
{
    long p = 0;
    int n = q->size, x, y, dark = 0, k;
    static const uint8_t pat[2][11] = { {1,0,1,1,1,0,1,0,0,0,0}, {0,0,0,0,1,0,1,1,1,0,1} };
    for (y = 0; y < n; y++) {                                       /* rule 1, rows and columns */
        int rx = 1, ry = 1;
        for (x = 1; x < n; x++) {
            if (q->m[y][x] == q->m[y][x - 1]) { if (++rx == 5) p += 3; else if (rx > 5) p++; } else rx = 1;
            if (q->m[x][y] == q->m[x - 1][y]) { if (++ry == 5) p += 3; else if (ry > 5) p++; } else ry = 1;
        }
    }
    for (y = 0; y + 1 < n; y++)                                     /* rule 2 */
        for (x = 0; x + 1 < n; x++) {
            int c = q->m[y][x];
            if (c == q->m[y][x + 1] && c == q->m[y + 1][x] && c == q->m[y + 1][x + 1]) p += 3;
        }
    for (y = 0; y < n; y++)                                         /* rule 3 */
        for (x = 0; x + 11 <= n; x++)
            for (k = 0; k < 2; k++) {
                int i, h = 1, v = 1;
                for (i = 0; i < 11; i++) { if (q->m[y][x + i] != pat[k][i]) h = 0; if (q->m[x + i][y] != pat[k][i]) v = 0; }
                p += 40 * (h + v);
            }
    for (y = 0; y < n; y++) for (x = 0; x < n; x++) dark += q->m[y][x];   /* rule 4 */
    k = (abs(dark * 20 - n * n * 10) + n * n - 1) / (n * n) - 1;
    p += (long)k * 10;
    return p;
}

/* text -> q; 0 if it doesn't fit version 6 */
static int qr_encode(const char *text, QrCode *q)
{
    int len = (int)strlen(text), ver, i, j, bit = 0, x, y, right, vert, best = 0;
    uint8_t data[QR_MAX_VER * 40], all[200], ec[4][32];
    long best_p = -1;
    QrCode tmp;
    for (ver = 1; ver <= QR_MAX_VER; ver++)
        if ((s_qr_m[ver].blocks * s_qr_m[ver].data * 8 - 12) / 8 >= len) break;
    if (ver > QR_MAX_VER) return 0;
    {
        int cap = s_qr_m[ver].blocks * s_qr_m[ver].data;
        memset(data, 0, sizeof data);
#define PUT(v, nb) do { int _b; for (_b = (nb) - 1; _b >= 0; _b--, bit++) if (((v) >> _b) & 1) data[bit >> 3] |= (uint8_t)(0x80 >> (bit & 7)); } while (0)
        PUT(4, 4);
        PUT(len, 8);
        for (i = 0; i < len; i++) PUT((uint8_t)text[i], 8);
        bit += cap * 8 - bit < 4 ? cap * 8 - bit : 4;               /* terminator */
        bit = (bit + 7) & ~7;
        for (i = bit / 8, j = 0; i < cap; i++, j++) data[i] = (j & 1) ? 0x11 : 0xEC;
#undef PUT
        for (i = 0; i < s_qr_m[ver].blocks; i++) qr_rs(data + i * s_qr_m[ver].data, s_qr_m[ver].data, s_qr_m[ver].ec, ec[i]);
        for (j = 0, x = 0; j < s_qr_m[ver].data; j++)              /* interleave: data, then error correction */
            for (i = 0; i < s_qr_m[ver].blocks; i++) all[x++] = data[i * s_qr_m[ver].data + j];
        for (j = 0; j < s_qr_m[ver].ec; j++)
            for (i = 0; i < s_qr_m[ver].blocks; i++) all[x++] = ec[i][j];
        len = x;
    }
    memset(q, 0, sizeof *q);
    memset(s_qr_fn, 0, sizeof s_qr_fn);
    q->size = 17 + 4 * ver;
    for (i = 0; i < q->size; i++) { qr_set(q, 6, i, i % 2 == 0); qr_set(q, i, 6, i % 2 == 0); }
    qr_finder(q, 3, 3);
    qr_finder(q, q->size - 4, 3);
    qr_finder(q, 3, q->size - 4);
    if (ver >= 2) {
        int c = 4 * ver + 10, dx, dy;
        for (dy = -2; dy <= 2; dy++)
            for (dx = -2; dx <= 2; dx++) qr_set(q, c + dx, c + dy, (abs(dx) > abs(dy) ? abs(dx) : abs(dy)) != 1);
    }
    qr_format(q, 0);                                                 /* reserves the format areas */
    for (i = 0, right = q->size - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (vert = 0; vert < q->size; vert++)
            for (j = 0; j < 2; j++) {
                x = right - j;
                y = ((right + 1) & 2) == 0 ? q->size - 1 - vert : vert;
                if (!s_qr_fn[y][x] && i < len * 8) { q->m[y][x] = (all[i >> 3] >> (7 - (i & 7))) & 1; i++; }
            }
    }
    for (i = 0; i < 8; i++) {
        long p;
        tmp = *q;
        qr_apply_mask(&tmp, i);
        qr_format(&tmp, i);
        p = qr_penalty(&tmp);
        if (best_p < 0 || p < best_p) { best_p = p; best = i; }
    }
    qr_apply_mask(q, best);
    qr_format(q, best);
    return 1;
}
