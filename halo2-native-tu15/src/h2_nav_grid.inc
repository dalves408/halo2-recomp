/* h2_nav_grid.inc (in h2_bot.c, every pad): multiplayer maps scanned for floor when a match starts, and the bots' ways
 * planned on that (2026-12-24). Before, the ways came from where players and bots had been: a third of those links went
 * through the air (falls and jumps), and on 15 of 23 maps no bot ever brought a flag home. The scan starts at the spawn
 * points and the map's markers and spreads in half unit steps by the game's own collision rays: floor, headroom, body
 * width, slope, ledges it can jump (up to 0.62) and drops. ~110,000 rays and 2,600 points for a small map, under a second
 * spread over the game ticks. One scan for all bots of this PC. */
#define NG_MAX 140000
#define NG_G 0.5f
#define NG_H 65536
typedef struct { int16_t x, y; float z; int next, e[9]; uint8_t t[9]; } NgNode;   /* e: neighbours by direction, -1 none; t: 0 walk, 1 drop, 2 jump up;
                                                                                    * the 9th: 3 a teleporter, 4 a lift */
static const int s_ng_dx[8] = { 1, 1, 0, -1, -1, -1, 0, 1 }, s_ng_dy[8] = { 0, 1, 1, 1, 0, -1, -1, -1 };
#if BOT_PAD == 0
NgNode *g_h2_ng;
int g_h2_ng_h[NG_H], g_h2_ng_n;
volatile LONG g_h2_ng_ready, g_h2_ng_x;
char g_h2_ng_map[64];
#else
extern NgNode *g_h2_ng;
extern int g_h2_ng_h[NG_H], g_h2_ng_n;
extern volatile LONG g_h2_ng_ready, g_h2_ng_x;       /* x: teleporters and lifts on this map */
extern char g_h2_ng_map[64];
#endif
void h2_ng_scan(const char *map, DWORD now);
static V3 ng_v(int i) { return v3(g_h2_ng[i].x * NG_G, g_h2_ng[i].y * NG_G, g_h2_ng[i].z); }
static int ng_near(V3 p, float r, float dzmax);
static void ng_lift_file(char *out, size_t n) { char nm[96]; snprintf(nm, sizeof nm, "%s_lifts", g_h2_ng_map); mem_file(out, n, nm); }
static unsigned ng_key(int x, int y) { return ((unsigned)x * 73856093u ^ (unsigned)y * 19349663u) & (NG_H - 1); }

#if BOT_PAD == 0
static uint32_t ob_scnr(void);
static unsigned s_ng_rays;
static int ng_clear(float x0, float y0, float z0, float x1, float y1, float z1)
{
    s_ng_rays++;
    return ray_test(NONE_IDX, NONE_IDX, v3(x0, y0, z0), v3(x1, y1, z1), 0x0084000Du);
}
/* the floor under (x, y, top), at most `down` below; not walls or steep slopes */
static int ng_floor(float x, float y, float top, float down, float *z)
{
    if (ng_clear(x, y, top, x, y, top - down) || s_ray_t <= 0.0005f || s_ray_nz < 0.62f) return 0;
    *z = top - down * s_ray_t;
    return 1;
}
static int ng_node(int x, int y, float z)
{
    unsigned h = ng_key(x, y);
    int i, k;
    for (i = g_h2_ng_h[h]; i >= 0; i = g_h2_ng[i].next)
        if (g_h2_ng[i].x == x && g_h2_ng[i].y == y && fabsf(g_h2_ng[i].z - z) < 0.3f) return i;
    if (g_h2_ng_n >= NG_MAX) return -1;
    i = g_h2_ng_n++;
    g_h2_ng[i].x = (int16_t)x; g_h2_ng[i].y = (int16_t)y; g_h2_ng[i].z = z;
    for (k = 0; k < 9; k++) { g_h2_ng[i].e[k] = -1; g_h2_ng[i].t[k] = 0; }
    g_h2_ng[i].next = g_h2_ng_h[h]; g_h2_ng_h[h] = i;
    return i;
}
static void ng_seed(uint32_t block, uint32_t esize)
{
    uint32_t n = MEM32(block), q = MEM32(block + 4), i;
    if (!n || n > 1000 || !q) return;
    for (i = 0; i < n; i++) {
        uint32_t e = q + i * esize;
        int x = (int)floorf(MEMF(e) / NG_G + 0.5f), y = (int)floorf(MEMF(e + 4) / NG_G + 0.5f);
        float z;
        if (ng_floor(x * NG_G, y * NG_G, MEMF(e + 8) + 0.5f, 2.0f, &z)) ng_node(x, y, z);
    }
}
static void ng_spread(int a)
{
    float ax = g_h2_ng[a].x * NG_G, ay = g_h2_ng[a].y * NG_G, az = g_h2_ng[a].z;
    int k, w, b;
    for (k = 0; k < 8; k++) {
        int qx = g_h2_ng[a].x + s_ng_dx[k], qy = g_h2_ng[a].y + s_ng_dy[k], ty = 0;
        float l = s_ng_dx[k] && s_ng_dy[k] ? 0.7071f : 1.0f, ox = -s_ng_dy[k] * l * 0.17f, oy = s_ng_dx[k] * l * 0.17f;
        float bx = qx * NG_G, by = qy * NG_G, bz, mz, dz, lo, hi;
        if (!ng_floor(bx, by, az + 0.68f, 5.0f, &bz)) continue;
        dz = bz - az;
        if (dz > 0.62f) continue;
        if (fabsf(dz) > 0.25f) {        /* a slope (the floor halfway is halfway up), or a ledge */
            if (!ng_floor((ax + bx) * 0.5f, (ay + by) * 0.5f, (az > bz ? az : bz) + 0.3f, 1.6f, &mz) || fabsf(mz - (az + bz) * 0.5f) >= 0.13f) ty = dz > 0 ? 2 : 1;
        }
        if (ty == 2 && !ng_clear(ax, ay, az + 0.1f, ax, ay, az + 1.25f)) continue;
        lo = ty == 2 ? bz : az; hi = ty == 1 ? az : bz;
        for (w = -1; w <= 1; w++)
            if (!ng_clear(ax + ox * w, ay + oy * w, lo + 0.34f, bx + ox * w, by + oy * w, hi + 0.34f)) break;
        if (w <= 1 || !ng_clear(ax, ay, lo + 0.62f, bx, by, hi + 0.62f) || !ng_clear(bx, by, bz + 0.1f, bx, by, bz + 0.7f)) continue;
        if ((b = ng_node(qx, qy, bz)) < 0) continue;
        g_h2_ng[a].e[k] = b; g_h2_ng[a].t[k] = (uint8_t)ty;
    }
}
static void ng_extra(V3 from, V3 to, int type)
{
    int a = ng_near(from, 1.5f, 1.0f), b = ng_near(to, 1.5f, 1.0f);
    if (a < 0 || b < 0 || a == b) return;
    g_h2_ng[a].e[8] = b; g_h2_ng[a].t[8] = (uint8_t)type; g_h2_ng_x++;
}
/* the markers type 7 (in) and 8 (out) with the same id: a teleporter; and the lifts bots rode here before */
static void ng_extras(uint32_t d)
{
    uint32_t n = MEM32(d + 0x118), q = MEM32(d + 0x11C), i, j;
    char path[MAX_PATH], line[160];
    FILE *f;
    int tp = 0, li = 0;
    g_h2_ng_x = 0;
    for (i = 0; q && i < n && n < 1000; i++) {
        uint32_t e = q + i * 32, o;
        if (MEM16(e + 16) != 7) continue;
        for (j = 0; j < n; j++) {
            o = q + j * 32;
            if (MEM16(o + 16) == 8 && MEM16(o + 20) == MEM16(e + 20)) { ng_extra(v3(MEMF(e), MEMF(e + 4), MEMF(e + 8)), v3(MEMF(o), MEMF(o + 4), MEMF(o + 8)), 3); tp++; break; }
        }
    }
    {   /* the only way up to Warlock's bases (every flag taken there on 2026-12-22 and 23 was reached by these) */
        static const struct { const char *map; float v[6]; } known[] = {
            { "warlock", { 10.2f, -3.4f, -4.5f, 11.0f, -3.5f, -2.8f } }, { "warlock", { -10.2f, 3.4f, -4.5f, -11.0f, 3.5f, -2.8f } },
        };
        for (i = 0; i < sizeof known / sizeof *known; i++)
            if (!strcmp(known[i].map, g_h2_ng_map)) { const float *v = known[i].v; ng_extra(v3(v[0], v[1], v[2]), v3(v[3], v[4], v[5]), 4); li++; }
    }
    for (i = 0; i < 2; i++) {       /* the ones that came with the game, then this PC's own */
        char nm[96];
        snprintf(nm, sizeof nm, "%s_lifts.txt", g_h2_ng_map);
        if (i) ng_lift_file(path, sizeof path); else if (!starter_file(path, sizeof path, nm)) continue;
        if (!(f = fopen(path, "r"))) continue;
        while (fgets(line, sizeof line, f)) {
            V3 a, b;
            if (sscanf(line, "lift %f %f %f %f %f %f", &a.x, &a.y, &a.z, &b.x, &b.y, &b.z) == 6) { ng_extra(a, b, 4); li++; }
        }
        fclose(f);
    }
    if (tp || li) bot_log("[BOT] floor map: %d teleporters, %d known lifts\n", tp, li);
}
/* game thread, once a tick for each bot: starts over when every bot here has been on another map for half a second */
void h2_ng_scan(const char *map, DWORD now)
{
    static char cand[64];
    static DWORD cand_t, t0;
    static int at, state;       /* state: 1 scanning, 2 done */
    unsigned stop;
    if (!map[0]) return;
    if (strcmp(map, g_h2_ng_map)) {
        uint32_t d;
        if (strcmp(map, cand)) { snprintf(cand, sizeof cand, "%s", map); cand_t = now; return; }
        if (now - cand_t < 500) return;
        cand_t = now;
        if (!(d = ob_scnr()) || (!g_h2_ng && !(g_h2_ng = (NgNode *)calloc(NG_MAX, sizeof *g_h2_ng)))) return;
        InterlockedExchange(&g_h2_ng_ready, 0);
        memset(g_h2_ng_h, 0xFF, sizeof g_h2_ng_h);
        g_h2_ng_n = at = 0; s_ng_rays = 0; t0 = now;
        ng_seed(d + 0x100, 0x34);        /* player starting locations */
        ng_seed(d + 0x118, 32);          /* flags, bombs, hills, territories */
        if (!g_h2_ng_n) return;
        snprintf(g_h2_ng_map, sizeof g_h2_ng_map, "%s", map);
        state = 1;
        return;
    }
    cand[0] = 0;
    if (state != 1) return;
    stop = s_ng_rays + 1500;
    while (at < g_h2_ng_n && s_ng_rays < stop) ng_spread(at++);
    if (at < g_h2_ng_n) return;
    state = 2;
    { uint32_t d = ob_scnr(); if (d) ng_extras(d); }
    InterlockedExchange(&g_h2_ng_ready, 1);
    bot_log("[BOT] floor map: %s: %d points, %u rays, %lu ms%s\n", map, g_h2_ng_n, s_ng_rays, (unsigned long)(now - t0),
            g_h2_ng_n >= NG_MAX ? " (FULL: the map is bigger)" : "");
}
#endif

/* ---- a bot's way over it ---- */
#define NG_ROUTE 4096
#define NG_HEAP 300000
static int s_ngr[NG_ROUTE], s_ngr_n, s_ngr_pos;
static V3 s_ngr_goal;
static DWORD s_ngr_t;
static struct { V3 at; DWORD until; } s_ng_block[12];      /* where it got stuck: round it for a while */
static float *s_ng_g, *s_ng_key, *s_ng_pen;
static int *s_ng_from, *s_ng_heap;
static uint8_t *s_ng_closed;
#ifndef NAVMAP
#define NAVMAP 0      /* 1: this map's ways come from a file */
#endif
static int ng_on(void) { return s_mp && !NAVMAP && g_h2_ng_ready && g_h2_ng && !strcmp(g_h2_ng_map, s_mem_map); }
static int ng_near(V3 p, float r, float dzmax)
{
    int cx = (int)floorf(p.x / NG_G + 0.5f), cy = (int)floorf(p.y / NG_G + 0.5f), m = (int)(r / NG_G) + 1, x, y, i, k, best = -1;
    float bd = 1e9f;
    for (x = -m; x <= m; x++) for (y = -m; y <= m; y++)
        for (i = g_h2_ng_h[ng_key(cx + x, cy + y)]; i >= 0; i = g_h2_ng[i].next) {
            float dz = fabsf(g_h2_ng[i].z - p.z), d;
            int out = 0;
            if (g_h2_ng[i].x != cx + x || g_h2_ng[i].y != cy + y || dz > dzmax) continue;
            for (k = 0; k < 8; k++) out += g_h2_ng[i].e[k] >= 0;
            d = dist2d(ng_v(i), p) + 1.5f * dz + (out < 3 ? 1.0f : 0.0f);
            if (dist2d(ng_v(i), p) <= r && d < bd) { bd = d; best = i; }
        }
    return best;
}
static int ng_goal_node(V3 p)
{
    int b = ng_near(p, 1.5f, 0.8f);
    if (b < 0) b = ng_near(p, 3.0f, 1.5f);
    return b >= 0 ? b : ng_near(p, 5.0f, 3.0f);
}
static int ng_plan(int a, int b)
{
    int hn = 0, i, n = g_h2_ng_n, cur = -1, k;
    V3 goal = ng_v(b);
    DWORD now = GetTickCount();
    int far_ok = !g_h2_ng_x;     /* a teleporter or lift may make the far way the short one: no straight-line guess then */
    if (!s_ng_g) {
        s_ng_g = (float *)malloc(NG_MAX * sizeof(float)); s_ng_pen = (float *)malloc(NG_MAX * sizeof(float));
        s_ng_from = (int *)malloc(NG_MAX * sizeof(int)); s_ng_closed = (uint8_t *)malloc(NG_MAX);
        s_ng_heap = (int *)malloc(NG_HEAP * sizeof(int)); s_ng_key = (float *)malloc(NG_HEAP * sizeof(float));
    }
    if (!s_ng_g || !s_ng_pen || !s_ng_from || !s_ng_closed || !s_ng_heap || !s_ng_key) return 0;
    for (i = 0; i < n; i++) { s_ng_g[i] = 1e30f; s_ng_from[i] = -1; }
    memset(s_ng_closed, 0, (size_t)n); memset(s_ng_pen, 0, (size_t)n * sizeof(float));
    for (k = 0; k < 12 + (s_nav_carry && s_obl_route ? s_spot_n : 0); k++) {   /* stuck there lately; carrying: where it dies */
        V3 p; float r, add; int cx, cy, x, y, m;
        if (k < 12) { if (!s_ng_block[k].until || (int)(s_ng_block[k].until - now) < 0) continue; p = s_ng_block[k].at; r = 0.8f; add = 12.0f; }
        else {
            const Spot *sp = &s_spots[k - 12];
            if (sp->kind != SPOT_DEATH) continue;
            p = v3(sp->x, sp->y, sp->z); r = 3.0f; add = 0.8f * sp->count * s_obl_route;
        }
        cx = (int)floorf(p.x / NG_G + 0.5f); cy = (int)floorf(p.y / NG_G + 0.5f); m = (int)(r / NG_G);
        for (x = -m; x <= m; x++) for (y = -m; y <= m; y++) {
            if (x * x + y * y > m * m + 1) continue;
            for (i = g_h2_ng_h[ng_key(cx + x, cy + y)]; i >= 0; i = g_h2_ng[i].next)
                if (g_h2_ng[i].x == cx + x && g_h2_ng[i].y == cy + y && fabsf(g_h2_ng[i].z - p.z) < 2.0f)
                    s_ng_pen[i] = s_ng_pen[i] + add < 12.0f ? s_ng_pen[i] + add : 12.0f;
        }
    }
    s_ng_g[a] = 0; s_ng_heap[hn] = a; s_ng_key[hn++] = 0;
    while (hn > 0) {
        int c = 0, open = 0;
        V3 pc;
        cur = s_ng_heap[0]; hn--;
        s_ng_heap[0] = s_ng_heap[hn]; s_ng_key[0] = s_ng_key[hn];
        for (;;) {
            int l = c * 2 + 1, rr = l + 1, m = c, th; float tk;
            if (l < hn && s_ng_key[l] < s_ng_key[m]) m = l;
            if (rr < hn && s_ng_key[rr] < s_ng_key[m]) m = rr;
            if (m == c) break;
            th = s_ng_heap[c]; tk = s_ng_key[c]; s_ng_heap[c] = s_ng_heap[m]; s_ng_key[c] = s_ng_key[m]; s_ng_heap[m] = th; s_ng_key[m] = tk;
            c = m;
        }
        if (s_ng_closed[cur]) continue;
        s_ng_closed[cur] = 1;
        if (cur == b) break;
        pc = ng_v(cur);
        for (k = 0; k < 8; k++) open += g_h2_ng[cur].e[k] >= 0 && !g_h2_ng[cur].t[k];
        for (k = 0; k < 9; k++) {
            int nb = g_h2_ng[cur].e[k], c2, ty = g_h2_ng[cur].t[k];
            float cost;
            if (nb < 0 || nb >= n || s_ng_closed[nb]) continue;
            /* along walls and edges a little dearer; a jump takes a while and may miss */
            cost = s_ng_g[cur] + (ty >= 3 ? 2.0f : dist3d(pc, ng_v(nb)) + (ty == 2 ? 2.0f : ty ? 0.3f : 0.0f)) + (8 - open) * 0.04f + s_ng_pen[nb];
            if (cost >= s_ng_g[nb] || hn >= NG_HEAP) continue;
            s_ng_g[nb] = cost; s_ng_from[nb] = cur;
            c2 = hn; s_ng_heap[hn] = nb; s_ng_key[hn++] = cost + (far_ok ? dist3d(ng_v(nb), goal) : 0.0f);
            while (c2 > 0 && s_ng_key[(c2 - 1) / 2] > s_ng_key[c2]) {
                int pp = (c2 - 1) / 2, th = s_ng_heap[c2]; float tk = s_ng_key[c2];
                s_ng_heap[c2] = s_ng_heap[pp]; s_ng_key[c2] = s_ng_key[pp]; s_ng_heap[pp] = th; s_ng_key[pp] = tk; c2 = pp;
            }
        }
    }
    if (!s_ng_closed[b]) return 0;
    for (n = 0, i = b; i >= 0; i = s_ng_from[i]) if (++n > NG_ROUTE) return 0;
    for (k = n - 1, i = b; i >= 0; i = s_ng_from[i]) s_ngr[k--] = i;
    return n;
}
static int ng_dir(int a, int b) { int k; for (k = 0; k < 9; k++) if (g_h2_ng[a].e[k] == b) return k; return -1; }
/* can it walk straight from a to b? */
static int ng_line(int a, int b)
{
    int dx = g_h2_ng[b].x - g_h2_ng[a].x, dy = g_h2_ng[b].y - g_h2_ng[a].y, n = abs(dx) > abs(dy) ? abs(dx) : abs(dy), i, k, cur = a;
    for (i = 1; i <= n; i++) {
        int tx = g_h2_ng[a].x + (int)floorf((float)dx * i / n + 0.5f), ty = g_h2_ng[a].y + (int)floorf((float)dy * i / n + 0.5f);
        for (k = 0; k < 8; k++) if (g_h2_ng[cur].x + s_ng_dx[k] == tx && g_h2_ng[cur].y + s_ng_dy[k] == ty) break;
        if (k == 8 || g_h2_ng[cur].e[k] < 0 || g_h2_ng[cur].t[k]) return 0;
        cur = g_h2_ng[cur].e[k];
    }
    return cur == b;
}
/* it doesn't get on here: another way for 45 s */
static void ng_stuck(DWORD now)
{
    int k, old = 0, i = s_ngr_pos + 1 < s_ngr_n ? s_ngr_pos + 1 : s_ngr_n - 1;
    if (s_ngr_n < 2 || i < 0) return;
    for (k = 0; k < 12; k++) if (!s_ng_block[k].until || (int)(s_ng_block[k].until - s_ng_block[old].until) < 0) old = k;
    s_ng_block[old].at = ng_v(s_ngr[i]); s_ng_block[old].until = now + 45000;
    bot_log("[BOT] floor map: stuck at %.1f %.1f %.1f: another way for a while\n", s_ng_block[old].at.x, s_ng_block[old].at.y, s_ng_block[old].at.z);
    s_ngr_n = 0;
}
/* the next point to walk to; 0: there, or straight on from here; -1: not on the scanned floor, use the learned ways */
static int ng_next(V3 me, V3 goal, DWORD now, V3 *wp)
{
    static DWORD jump_t, ride_t;
    static V3 ride_to;
    int i, j, k, best = -1, hi;
    float bd = 1.6f, moved = dist3d(goal, s_ngr_goal);
    if (ride_t && now - ride_t < 3000) {      /* going up on a lift: towards where it lands */
        if (fabsf(me.z - ride_to.z) < 0.25f || dist2d(me, ride_to) < 0.4f) ride_t = 0;
        else { *wp = ride_to; s_ng_follow_t = now; s_route_a = s_route_b = 0; return 1; }
    }
    for (i = s_ngr_pos > 3 ? s_ngr_pos - 3 : 0; i < s_ngr_n && i < s_ngr_pos + 16; i++) {
        V3 q = ng_v(s_ngr[i]);
        float d = dist2d(q, me) + 1.2f * fabsf(q.z - me.z);
        if (d < bd) { bd = d; best = i; }
    }
    if (best < 0 || moved > 6.0f || (moved > 1.0f && now - s_ngr_t > 700) || now - s_ngr_t > 5000) {
        int a, b;
        static DWORD said;
        if (best < 0 && s_ngr_n && now - s_ngr_t < 300) return 0;        /* in the air: not every tick */
        a = ng_near(me, 1.5f, 0.7f); b = ng_goal_node(goal);
        if (a < 0) a = ng_near(me, 2.0f, 2.5f);
        s_ngr_n = s_ngr_pos = 0;
        if (a < 0 || b < 0) return -1;
        s_ngr_goal = goal; s_ngr_t = now;
        if (a == b) return 0;
        if (!(s_ngr_n = ng_plan(a, b))) return -1;
        s_run_routes++;
        if (now - said > 5000) { V3 q = ng_v(b); said = now; bot_log("[BOT] floor map: %d steps to %.1f %.1f %.1f\n", s_ngr_n, q.x, q.y, q.z); }
        best = 0;
    }
    s_ngr_pos = best;
    if (best >= s_ngr_n - 1) return 0;
    s_ng_follow_t = now;
    s_route_a = s_route_b = 0;       /* on a way (nav_edge_fail and the stuck code: ng_stuck) */
    k = ng_dir(s_ngr[best], s_ngr[best + 1]);
    if (k == 8) {       /* a teleporter or a lift: onto it */
        V3 from = ng_v(s_ngr[best]), to = ng_v(s_ngr[best + 1]);
        if (g_h2_ng[s_ngr[best]].t[k] == 4 && me.z > from.z + 0.35f) { ride_t = now; ride_to = to; *wp = to; return 1; }
        *wp = from;
        if (dist2d(me, from) < 0.35f) {       /* on the spot: the lift's push, or the teleporter's middle, is just ahead */
            static const float r[4][2] = { { 0.5f, 0 }, { 0, 0.5f }, { -0.5f, 0 }, { 0, -0.5f } };
            if (g_h2_ng[s_ngr[best]].t[k] == 4) *wp = to; else { wp->x += r[(now / 700) & 3][0]; wp->y += r[(now / 700) & 3][1]; }
        }
        return 1;
    }
    if (k >= 0 && g_h2_ng[s_ngr[best]].t[k]) {       /* a ledge up or down right here */
        *wp = ng_v(s_ngr[best + 1]);
        if (g_h2_ng[s_ngr[best]].t[k] == 2 && me.z < wp->z - 0.2f && dist2d(me, *wp) < 0.9f && now - jump_t > 900) { jump_t = now; s_jump_until = now + 250; }
        /* over the edge, not onto it */
        if (g_h2_ng[s_ngr[best]].t[k] == 1) { V3 u = ng_v(s_ngr[best]); wp->x += (wp->x - u.x) * 0.6f; wp->y += (wp->y - u.y) * 0.6f; }
        return 1;
    }
    /* the farthest point it can walk straight to, up to 5 units on and not past a ledge */
    hi = best + 1;
    for (j = best + 1; j < s_ngr_n && j <= best + 12; j++) {
        if ((k = ng_dir(s_ngr[j - 1], s_ngr[j])) < 0 || g_h2_ng[s_ngr[j - 1]].t[k]) break;
        if (j > best + 1 && !ng_line(s_ngr[best], s_ngr[j])) break;
        hi = j;
    }
    *wp = ng_v(s_ngr[hi]);
    return 1;
}
/* every tick on foot: left the floor and came down over 0.9 higher, more than any jump: a lift. Remembered for the map */
static void ng_lift_watch(V3 me, DWORD now)
{
    static V3 last, from; static DWORD air_t, last_t; static int have;
    int g;
    if (!ng_on()) { have = 0; return; }
    if (now - last_t > 400 || dist3d(me, last) > 2.5f) have = 0;      /* a respawn, a teleporter, a vehicle */
    last = me; last_t = now;
    g = ng_near(me, 0.6f, 0.15f);
    if (g < 0) return;
    if (have && now - air_t > 350 && now - air_t < 5000 && me.z - from.z > 0.9f && dist2d(me, from) < 20.0f && ng_near(from, 1.0f, 0.5f) >= 0) {
        int a = ng_near(from, 1.0f, 0.5f);
        if (a >= 0 && a != g && g_h2_ng[a].e[8] < 0) {
            char path[MAX_PATH]; FILE *f; V3 q = ng_v(g);
            g_h2_ng[a].t[8] = 4; g_h2_ng[a].e[8] = g; g_h2_ng_x++;
            ng_lift_file(path, sizeof path);
            if ((f = fopen(path, "a")) != NULL) { fprintf(f, "lift %.2f %.2f %.2f %.2f %.2f %.2f\n", from.x, from.y, from.z, q.x, q.y, q.z); fclose(f); }
            bot_log("[BOT] floor map: a lift from %.1f %.1f %.1f up to %.1f %.1f %.1f: remembered\n", from.x, from.y, from.z, q.x, q.y, q.z);
        }
    }
    from = me; air_t = now; have = 1;
}
