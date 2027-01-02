/* h2_nav_grid.inc (in h2_bot.c, every pad): multiplayer maps scanned for floor when a match starts, and the bots' ways
 * planned on that (2026-12-24). Before, the ways came from where players and bots had been: a third of those links went
 * through the air (falls and jumps), and on 15 of 23 maps no bot ever brought a flag home. The scan starts at the spawn
 * points and the map's markers and spreads in half unit steps by the game's own collision rays: floor, headroom, body
 * width, slope, ledges it can jump (up to 0.62) and drops. ~110,000 rays and 2,600 points for a small map, under a second
 * spread over the game ticks. One scan for all bots of this PC. */
#define NG_MAX 500000
#define NG_G 0.5f
#define NG_H 65536
#define NG_OBJ 0x40      /* with t: an object stood in the way when it was scanned */
typedef struct { int16_t x, y; float z; int next, e[9]; uint8_t t[9]; } NgNode;   /* e: neighbours by direction, -1 none; t: 0 walk, 1 drop, 2 jump up;
                                                                                    * the 9th: 3 a teleporter, 4 a lift */
typedef struct { V3 a, b; int n; } NgDead;      /* multiplayer: hops and drops the map has and a bot could not do, all bots of this game, this map */
static const int s_ng_dx[8] = { 1, 1, 0, -1, -1, -1, 0, 1 }, s_ng_dy[8] = { 0, 1, 1, 1, 0, -1, -1, -1 };
#if BOT_PAD == 0
NgNode *g_h2_ng;
NgDead g_h2_ng_dead[24]; int g_h2_ng_dead_gen = -1;
int g_h2_ng_h[NG_H], g_h2_ng_n, g_h2_ng_bsp = -1, g_h2_ng_gen, g_h2_ng_full = -1;     /* full: the gen whose scan is finished */
volatile LONG g_h2_ng_ready, g_h2_ng_x;
char g_h2_ng_map[64];
/* a machine to walk on (Metropolis' Scarab, once it stands): scanned from these places on with rays that objects stop too */
V3 g_h2_ng_on[4], g_h2_ng_on_mid;
volatile LONG g_h2_ng_on_want;     /* 1: asked for, 2: being scanned, 3: done */
volatile LONG g_h2_ng_on_edge;     /* also from the floor there already on to it (a bridge that came out) */
#else
extern NgNode *g_h2_ng;
extern NgDead g_h2_ng_dead[24]; extern int g_h2_ng_dead_gen;
extern int g_h2_ng_h[NG_H], g_h2_ng_n, g_h2_ng_bsp, g_h2_ng_gen, g_h2_ng_full;
extern volatile LONG g_h2_ng_ready, g_h2_ng_x;       /* x: teleporters and lifts on this map */
extern char g_h2_ng_map[64];
extern V3 g_h2_ng_on[4], g_h2_ng_on_mid;
extern volatile LONG g_h2_ng_on_want, g_h2_ng_on_edge;
#endif
void h2_ng_scan(const char *map, DWORD now);
static V3 ng_v(int i) { return v3(g_h2_ng[i].x * NG_G, g_h2_ng[i].y * NG_G, g_h2_ng[i].z); }
static int ng_near(V3 p, float r, float dzmax);
/* multiplayer: jumps on to a ledge 0.9 to 1.28 up were remembered as lifts and drew every route into dead ends (Lockout's lower pocket, 28 times stuck in
 * 3 matches); the lowest real lift, Warlock's, goes up 1.4 */
#define NG_LIFT_UP 1.32f
static void ng_lift_file(char *out, size_t n) { char nm[96]; snprintf(nm, sizeof nm, "%s_lifts", g_h2_ng_map); mem_file(out, n, nm); }
static unsigned ng_key(int x, int y) { return ((unsigned)x * 73856093u ^ (unsigned)y * 19349663u) & (NG_H - 1); }

#if BOT_PAD == 0
static uint32_t ob_scnr(void);
static unsigned s_ng_rays;
static int ng_clear(float x0, float y0, float z0, float x1, float y1, float z1)
{
    s_ng_rays++;
    return ray_test(NONE_IDX, NONE_IDX, v3(x0, y0, z0), v3(x1, y1, z1), s_solo ? g_h2_ng_on_want == 2 ? 0x0080000Du : 0x00800005u : 0x0084000Du);     /* campaign: doors (objects) open later; without 0x40000 (what sight goes
                                                  * through): invisible walls stop a player (Outskirts' beach, 2026-12-25) */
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
    if (g_h2_ng_n >= NG_MAX - (g_h2_ng_on_want == 2 ? 0 : 12000)) return -1;      /* some kept for a bridge or a machine later */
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
static void ng_seed_at(V3 p)
{
    int x = (int)floorf(p.x / NG_G + 0.5f), y = (int)floorf(p.y / NG_G + 0.5f);
    float z;
    if (ng_floor(x * NG_G, y * NG_G, p.z + 0.5f, 2.0f, &z)) ng_node(x, y, z);
}
/* campaign: every squad's first starting location (block at scnr +0x160, 116 bytes each) */
static void ng_seed_squads(uint32_t d)
{
    uint32_t c = MEM32(d + 0x160), q = MEM32(d + 0x164), i;
    if (!q || c > 1000) return;
    for (i = 0; i < c; i++) {
        uint32_t n = MEM32(q + i * 116 + 0x48), l = MEM32(q + i * 116 + 0x4C);
        if (!n || n > 256 || !l || (int16_t)MEM16(l + 16) != -1) continue;      /* on a moving frame: not a place */
        ng_seed_at(v3_at(l + 4));
    }
}
/* campaign: doors that never open: placed shut, not automatic (flag 1), and without a name a script could open them by (the
 * ones with red lights). Scenario machines, block +0xA8, 72 bytes: name index +2, place +8, starts open +56, flags +60 */
static V3 s_ng_shut[64];
static int s_ng_shut_n;
static void ng_shut_doors(uint32_t d)
{
    uint32_t n = MEM32(d + 0xA8), q = MEM32(d + 0xAC), i, j;
    s_ng_shut_n = 0;
    for (i = 0; q && i < n && n < 2000 && s_ng_shut_n < 64; i++) {
        uint32_t e = q + i * 72;
        if ((int16_t)MEM16(e + 2) != -1 || (MEM32(e + 56) & 1) || !(MEM32(e + 60) & 1)) continue;
        for (j = 0; j < n; j++) {      /* a second door in the same frame that does open (one for each part of the level, Uprising) */
            uint32_t o = q + j * 72;
            if (!(MEM32(o + 60) & 1) && dist3d(v3_at(o + 8), v3_at(e + 8)) < 0.3f) break;
        }
        if (j < n) continue;
        s_ng_shut[s_ng_shut_n++] = v3_at(e + 8);
    }
    if (strstr(s_mem_map, "05b_deltatowers") && s_ng_shut_n < 64) s_ng_shut[s_ng_shut_n++] = v3(-8.9f, 152.0f, 19.6f);      /* temple_retreat_exit: opens only when the Prophet is dead (three minutes against it, 2026-12-29) */
    bot_log("[BOT] floor map: %d doors that never open\n", s_ng_shut_n);
}
static float g_h2_ng_on_r = 14.0f;      /* how far from its middle a machine's floor is scanned */
static int ng_shut(float x, float y, float z)
{
    int i;
    for (i = 0; i < s_ng_shut_n; i++) {
        float dx = s_ng_shut[i].x - x, dy = s_ng_shut[i].y - y;
        if (dx * dx + dy * dy < 0.9f * 0.9f && fabsf(s_ng_shut[i].z - z) < 1.0f) return 1;
    }
    return 0;
}
static void ng_spread(int a)
{
    float ax = g_h2_ng[a].x * NG_G, ay = g_h2_ng[a].y * NG_G, az = g_h2_ng[a].z;
    int k, w, b;
    for (k = 0; k < 8; k++) {
        int qx = g_h2_ng[a].x + s_ng_dx[k], qy = g_h2_ng[a].y + s_ng_dy[k], ty = 0;
        float l = s_ng_dx[k] && s_ng_dy[k] ? 0.7071f : 1.0f, ox = -s_ng_dy[k] * l * 0.17f, oy = s_ng_dx[k] * l * 0.17f;
        float bx = qx * NG_G, by = qy * NG_G, bz, mz, dz, lo, hi;
        if (g_h2_ng_on_want == 2 && (fabsf(bx - g_h2_ng_on_mid.x) > g_h2_ng_on_r || fabsf(by - g_h2_ng_on_mid.y) > g_h2_ng_on_r || az < g_h2_ng_on_mid.z - 1.0f)) continue;
        if (!ng_floor(bx, by, az + 0.68f, 5.0f, &bz)) continue;
        dz = bz - az;
        if (dz > 0.62f || (s_solo && ng_shut(bx, by, bz))) continue;
        if (fabsf(dz) > 0.25f) {        /* a slope (the floor halfway is halfway up), or a ledge */
            if (!ng_floor((ax + bx) * 0.5f, (ay + by) * 0.5f, (az > bz ? az : bz) + 0.3f, 1.6f, &mz) || fabsf(mz - (az + bz) * 0.5f) >= 0.13f) ty = dz > 0 ? 2 : 1;
        }
        if (ty == 2 && !ng_clear(ax, ay, az + 0.1f, ax, ay, az + 1.25f)) continue;
        lo = ty == 2 ? bz : az; hi = ty == 1 ? az : bz;
        for (w = -1; w <= 1; w++)
            if (!ng_clear(ax + ox * w, ay + oy * w, lo + 0.34f, bx + ox * w, by + oy * w, hi + 0.34f)) break;
        if (w <= 1 || !ng_clear(ax, ay, lo + 0.62f, bx, by, hi + 0.62f) || !ng_clear(bx, by, bz + 0.1f, bx, by, bz + 0.7f)) continue;
        if ((b = ng_node(qx, qy, bz)) < 0) continue;
        /* campaign: an object in the way (a crate, a door): dearer, so round a crate, but through a door */
        if (s_solo && !(ray_test(NONE_IDX, NONE_IDX, v3(ax, ay, lo + 0.34f), v3(bx, by, hi + 0.34f), 0x0080000Du) &&
                        ray_test(NONE_IDX, NONE_IDX, v3(ax, ay, lo + 0.62f), v3(bx, by, hi + 0.62f), 0x0080000Du))) ty |= NG_OBJ;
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
            /* Gravemind's prison, ring to ring */
            { "07a_highcharity", { -184.95f, -142.65f, -88.8f, -184.7f, -141.3f, -85.8f } }, { "07a_highcharity", { -185.85f, -144.2f, -85.8f, -185.5f, -143.4f, -82.8f } },
            { "07a_highcharity", { 91.25f, -160.0f, -17.1f, 93.0f, -160.0f, -15.1f } },      /* the middle tower: up onto its bridge */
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
            if (sscanf(line, "lift %f %f %f %f %f %f", &a.x, &a.y, &a.z, &b.x, &b.y, &b.z) == 6 && (s_solo || b.z - a.z > NG_LIFT_UP)) { ng_extra(a, b, 4); li++; }
        }
        fclose(f);
    }
    if (tp || li) bot_log("[BOT] floor map: %d teleporters, %d known lifts\n", tp, li);
}
/* campaign: a finished scan is kept in a file, one for each part of a level: the same rays give the same floor (Uprising's
 * canyons: 270,000 points, minutes of standing at every way from one part to the next) */
#define NG_FILE_VER 2
static DWORD s_ng_hurry;      /* the leader stands and waits for it */
static void ng_keep_path(char *path, size_t n, const char *map)
{
    char nm[96];
    snprintf(nm, sizeof nm, "bot_memory\\_scan_%s_%d.bin", map, (int)(int16_t)MEM16(0x474C24));
    bot_path(path, n, nm);
}
static int ng_keep_read(const char *map)
{
    char path[MAX_PATH]; FILE *f; int h[5], ok = 0;
    ng_keep_path(path, sizeof path, map);
    if (!(f = fopen(path, "rb"))) return 0;
    if (fread(h, sizeof h, 1, f) == 1 && h[0] == NG_FILE_VER && h[1] == (int)sizeof(NgNode) && h[2] > 0 && h[2] <= NG_MAX && h[4] == s_ng_shut_n &&
        fread(g_h2_ng_h, sizeof g_h2_ng_h, 1, f) == 1 && fread(g_h2_ng, sizeof *g_h2_ng, h[2], f) == (size_t)h[2]) { g_h2_ng_n = h[2]; g_h2_ng_x = h[3]; ok = 1; }
    fclose(f);
    if (!ok) { memset(g_h2_ng_h, 0xFF, sizeof g_h2_ng_h); g_h2_ng_n = 0; }
    return ok;
}
static void ng_keep_write(const char *map)
{
    char path[MAX_PATH]; FILE *f; int h[5] = { NG_FILE_VER, (int)sizeof(NgNode), g_h2_ng_n, (int)g_h2_ng_x, s_ng_shut_n };
    ng_keep_path(path, sizeof path, map);
    if (!(f = fopen(path, "wb"))) return;
    fwrite(h, sizeof h, 1, f); fwrite(g_h2_ng_h, sizeof g_h2_ng_h, 1, f); fwrite(g_h2_ng, sizeof *g_h2_ng, g_h2_ng_n, f);
    fclose(f);
}
/* game thread, once a tick for each bot: starts over when every bot here has been on another map for half a second */
void h2_ng_scan(const char *map, DWORD now)
{
    static char cand[64];
    static DWORD cand_t, t0;
    static int at, state;       /* state: 1 scanning, 2 done */
    unsigned stop;
    if (!map[0]) return;
    if (strcmp(map, g_h2_ng_map) || (s_solo && (int16_t)MEM16(0x474C24) != g_h2_ng_bsp)) {   /* campaign: each part of a level (bsp) is loaded on its own */
        uint32_t d;
        if (s_solo && (int16_t)MEM16(0x474C24) < 0) return;
        if (strcmp(map, cand)) { snprintf(cand, sizeof cand, "%s", map); cand_t = now; return; }
        if (now - cand_t < 500) return;
        cand_t = now;
        if (!(d = ob_scnr()) || (!g_h2_ng && !(g_h2_ng = (NgNode *)calloc(NG_MAX, sizeof *g_h2_ng)))) return;
        InterlockedExchange(&g_h2_ng_ready, 0);
        memset(g_h2_ng_h, 0xFF, sizeof g_h2_ng_h);
        g_h2_ng_n = at = 0; s_ng_rays = 0; t0 = now;
        g_h2_ng_gen++;
        if (s_solo && strstr(map, "04b_floodlab") && s_solo_me.z > 89.0f && s_solo_me.z < 101.0f && fabsf(s_solo_me.x) < 20.0f && fabsf(s_solo_me.y) < 20.0f) {      /* the cable room: all of its floor is a machine */
            static const V3 in[4] = { { 0.0f, 0.6f, 93.0f }, { 10.4f, 6.0f, 95.0f }, { -10.4f, 6.0f, 95.0f }, { 0.0f, -12.0f, 95.0f } };
            int i;
            g_h2_ng_on_r = 20.0f;
            g_h2_ng_on_mid = v3(0.0f, 0.0f, 87.5f); InterlockedExchange(&g_h2_ng_on_want, 2);
            for (i = 0; i < 4; i++) ng_seed_at(in[i]);
        }
        else g_h2_ng_on_r = 14.0f;
        if (s_solo && g_h2_ng_on_want != 2) {
            ng_shut_doors(d);
            if (ng_keep_read(map)) {
                g_h2_ng_bsp = (int16_t)MEM16(0x474C24); snprintf(g_h2_ng_map, sizeof g_h2_ng_map, "%s", map);
                at = g_h2_ng_n; state = 2; g_h2_ng_full = g_h2_ng_gen;
                InterlockedExchange(&g_h2_ng_ready, 1);
                bot_log("[BOT] floor map: part %d of the level: %d points, from the file\n", g_h2_ng_bsp, g_h2_ng_n);
                return;
            }
        }
        if (s_solo) { ng_shut_doors(d); ng_seed_at(s_solo_me); ng_seed_squads(d); g_h2_ng_bsp = (int16_t)MEM16(0x474C24); }
        ng_seed(d + 0x100, 0x34);        /* player starting locations */
        ng_seed(d + 0x118, 32);          /* flags, bombs, hills, territories */
        if (!g_h2_ng_n) { g_h2_ng_bsp = -1; return; }
        snprintf(g_h2_ng_map, sizeof g_h2_ng_map, "%s", map);
        state = 1;
        return;
    }
    cand[0] = 0;
    if (state == 2 && s_solo && now - cand_t > 1500) {       /* it stands on floor the scan never reached (a lift, a door with a gap): from here too */
        cand_t = now;
        if (g_h2_ng_n < NG_MAX && ng_near(s_solo_me, 1.5f, 1.0f) < 0) {
            int was = g_h2_ng_n;
            ng_seed_at(s_solo_me);
            if (g_h2_ng_n > was) { state = 1; t0 = now; }
        }
    }
    if (state == 2 && s_solo && g_h2_ng_on_want == 1) {
        int i, was = g_h2_ng_n;
        InterlockedExchange(&g_h2_ng_on_want, 2);
        for (i = 0; i < 4; i++) ng_seed_at(g_h2_ng_on[i]);
        bot_log("[BOT] floor map: on the machine at %.1f %.1f %.1f: %d places to start from\n", g_h2_ng_on_mid.x, g_h2_ng_on_mid.y, g_h2_ng_on_mid.z, g_h2_ng_n - was);
        state = 1; t0 = now;
        if (g_h2_ng_on_edge) {
            int k, n = 0;
            for (i = 0; i < was; i++) {
                V3 q = ng_v(i);
                if (fabsf(q.x - g_h2_ng_on_mid.x) > g_h2_ng_on_r || fabsf(q.y - g_h2_ng_on_mid.y) > (strstr(map, "05b_") ? 14.0f : 8.0f) || q.z < g_h2_ng_on_mid.z - 1.0f || q.z > g_h2_ng_on_mid.z + 5.0f) continue;
                for (k = 0; k < 8 && g_h2_ng[i].e[k] >= 0 && !g_h2_ng[i].t[k]; k++) ;
                if (k < 8 && n < 600) { ng_spread(i); n++; }
            }
            bot_log("[BOT] floor map: the bridge: %d edges of the floor before it looked at again, %d places on it\n", n, g_h2_ng_n - was);
        }
    }
    if (state != 1) return;
    stop = s_ng_rays + 1500;
    while (at < g_h2_ng_n && s_ng_rays < stop) ng_spread(at++);
    if (s_solo) {       /* a level is much bigger than a multiplayer map: up to 5 ms a tick, and used from 4 s on */
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
        do { int k; for (k = 0; k < 8 && at < g_h2_ng_n; k++) ng_spread(at++); QueryPerformanceCounter(&b); }
        while (at < g_h2_ng_n && (b.QuadPart - a.QuadPart) * 1000 < (now - s_ng_hurry < 500 ? 16 : 5) * f.QuadPart);
        if (at < g_h2_ng_n && now - t0 > 4000) InterlockedExchange(&g_h2_ng_ready, 1);
    }
    if (at < g_h2_ng_n) return;
    state = 2;
    if (g_h2_ng_on_want == 2) InterlockedExchange(&g_h2_ng_on_want, 3);
    { uint32_t d = ob_scnr(); if (d) ng_extras(d); }
    InterlockedExchange(&g_h2_ng_ready, 1);
    g_h2_ng_full = g_h2_ng_gen;
    if (s_solo && g_h2_ng_on_want != 3 && !strstr(map, "04b_")) ng_keep_write(map);
    if (s_solo && g_h2_ng_on_want != 3 && strstr(map, "04b_")) ng_keep_write("look04b");      /* only to look at (tools\\gmap.py): this level's floors move, never read back */
    if (s_solo) bot_log("[BOT] floor map: part %d of the level\n", g_h2_ng_bsp);
    bot_log("[BOT] floor map: %s: %d points, %u rays, %lu ms%s\n", map, g_h2_ng_n, s_ng_rays, (unsigned long)(now - t0),
            g_h2_ng_n >= NG_MAX ? " (FULL: the map is bigger)" : "");
}
#endif

/* ---- a bot's way over it ---- */
#define NG_ROUTE 4096
#define NG_HEAP 900000
static int s_ngr[NG_ROUTE], s_ngr_n, s_ngr_pos;
static V3 s_ngr_goal;
static DWORD s_ngr_t;
#define NG_FELT 1600
static DWORD *s_ng_fshut; static int s_ng_shut_gen = -1;      /* campaign: when each floor point was last found shut: what was felt from the last place still counts (Gravemind's garden B: to and fro between two rows of shields for good) */
static int s_ng_felt[NG_FELT], s_ng_felt_n, s_ng_felt_gen; static DWORD s_ng_felt_t;     /* floor points beside something that came to stand there */
static struct { V3 at; DWORD until; } s_ng_block[12];      /* where it got stuck: round it for a while */
static float *s_ng_g, *s_ng_key, *s_ng_pen;
static float ng_dead_cost(int from, int to);
static int *s_ng_from, *s_ng_heap;
static uint8_t *s_ng_closed;
#ifndef NAVMAP
#define NAVMAP 0      /* 1: this map's ways come from a file */
#endif
static int ng_on(void) { return DMK && !NAVMAP && g_h2_ng_ready && g_h2_ng && !strcmp(g_h2_ng_map, s_mem_map); }
static int ng_near(V3 p, float r, float dzmax)
{
    int cx = (int)floorf(p.x / NG_G + 0.5f), cy = (int)floorf(p.y / NG_G + 0.5f), m = (int)(r / NG_G) + 1, x, y, i, k, best = -1;
    float bd = 1e9f;
    if (!g_h2_ng || !g_h2_ng_n) return -1;      /* asked before the first scan */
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
static DWORD s_leap_t;      /* going off an edge on purpose */
/* ways over a moving machine, which the scan can't see. Cairo's big gun: a ramp hinged at the deck (0, -30) swings up and down
 * between it and the gun's platform, 18 s a round, up for 8 of them; it rises along the platform's right side and is level with
 * the platform only at its far end (2026-12-25) */
/* before: not a way on the floor map but a place of the story, ahead of the group of that name: the elevator down to the bomb,
 * whose door the level's script opens for a player within 4 of it and which goes down with the player in it */
static const struct { const char *map; int part; V3 from, via, to; const char *before, *nm; } s_ng_cross[] = {
    { "01b_spacestation", 3, { 1.5f, -28.5f, -6.2f }, { 3.2f, -24.5f, -6.5f }, { 3.2f, -7.0f, -5.0f }, NULL, NULL },
    { "01b_spacestation", 3, { 0.0f, -52.5f, -5.5f }, { 0.0f, -47.0f, -6.0f }, { -3.0f, -39.0f, -6.0f }, NULL, NULL },      /* over the big lift when it is down */
    { "01b_spacestation", 3, { -6.6f, -3.5f, -5.0f }, { -7.0f, -3.5f, -5.0f }, { -9.5f, -3.5f, -5.0f }, "gun", "gun_elevator" },
};
static DWORD s_cross_0, s_cross_t;     /* on such a way since; last step of it */
static int s_cross_k;
/* hops the floor map found that go wrong (a hole beside a kerb): taken out, the walk round stays */
static const struct { const char *map; int part; V3 lo, hi; } s_ng_nohop[] = {
    { "04b_floodlab", 0, { -4.6f, 4.4f, 28.9f }, { -1.9f, 7.1f, 30.4f } },      /* the control room's ramp, at the bend */
};
/* small rooms whose door shuts for good behind whoever goes in: never */
static const struct { const char *map; int part; V3 lo, hi; } s_ng_trap[] = {
    { "04b_floodlab", 1, { -5.0f, -15.5f, 24.0f }, { 5.0f, -10.2f, 28.0f } },      /* the control room's way in, after the cables */
    /* Quarantine Zone's valley: the rim of the crevice by the goo. Over it is a ledge 2.5 down with no way back, and the game saves there (2026-12-26) */
    { "06b_floodzone", 1, { 97.0f, -40.4f, -201.2f }, { 108.2f, -38.2f, -197.0f } }, { "06b_floodzone", 1, { 107.0f, -39.4f, -201.2f }, { 109.6f, -36.0f, -197.0f } },
    { "06b_floodzone", 1, { -27.7f, -41.2f, -193.4f }, { -26.3f, -25.6f, -188.0f } }, { "06b_floodzone", 1, { -32.7f, -41.2f, -193.4f }, { -31.3f, -27.5f, -188.0f } },      /* the curbs of the hall's ramp */
    { "07b_forerunnership", 0, { 542.5f, -168.6f, -30.0f }, { 560.5f, -151.2f, -23.4f } }, { "07b_forerunnership", 0, { 542.5f, -192.8f, -30.0f }, { 560.5f, -175.4f, -23.4f } },      /* High Charity: the pits under the first hall's ramps, no way up */
    { "06b_floodzone", 1, { 108.4f, -37.0f, -201.2f }, { 110.9f, -33.4f, -197.0f } }, { "06b_floodzone", 1, { 109.4f, -34.0f, -201.2f }, { 111.2f, -30.0f, -197.0f } },
};
static int ng_trap(const char *map, V3 q)
{
    int k;
    for (k = 0; k < (int)(sizeof s_ng_trap / sizeof *s_ng_trap); k++)
        if (s_ng_trap[k].part == g_h2_ng_bsp && q.x > s_ng_trap[k].lo.x && q.x < s_ng_trap[k].hi.x && q.y > s_ng_trap[k].lo.y && q.y < s_ng_trap[k].hi.y &&
            q.z > s_ng_trap[k].lo.z && q.z < s_ng_trap[k].hi.z && strstr(map, s_ng_trap[k].map)) return 1;
    return 0;
}
static void ng_cross_links(const char *map)
{
    static int gen = -1;
    int k;
    if (gen == g_h2_ng_gen || g_h2_ng_full != g_h2_ng_gen) return;
    gen = g_h2_ng_gen;
    for (k = 0; k < (int)(sizeof s_ng_nohop / sizeof *s_ng_nohop); k++) {
        int i, j, n = 0;
        if (s_ng_nohop[k].part != g_h2_ng_bsp || !strstr(map, s_ng_nohop[k].map)) continue;
        for (i = 0; i < g_h2_ng_n; i++) {
            V3 q = ng_v(i);
            if (q.x < s_ng_nohop[k].lo.x || q.x > s_ng_nohop[k].hi.x || q.y < s_ng_nohop[k].lo.y || q.y > s_ng_nohop[k].hi.y || q.z < s_ng_nohop[k].lo.z || q.z > s_ng_nohop[k].hi.z) continue;
            for (j = 0; j < 9; j++) if (g_h2_ng[i].e[j] >= 0 && g_h2_ng[i].t[j] == 2) { g_h2_ng[i].e[j] = -1; n++; }
        }
        bot_log("[BOT] floor map: %d hops beside a hole taken out\n", n);
    }
    {
        int i, j, n = 0;
        for (i = 0; i < g_h2_ng_n; i++) {
            if (ng_trap(map, ng_v(i))) continue;
            for (j = 0; j < 9; j++) if (g_h2_ng[i].e[j] >= 0 && ng_trap(map, ng_v(g_h2_ng[i].e[j]))) { g_h2_ng[i].e[j] = -1; n++; }
        }
        if (n) bot_log("[BOT] floor map: a room that locks behind me: %d ways in taken out\n", n);
    }
    for (k = 0; k < (int)(sizeof s_ng_cross / sizeof *s_ng_cross); k++) {
        int a, b;
        if (s_ng_cross[k].before || s_ng_cross[k].part != g_h2_ng_bsp || !strstr(map, s_ng_cross[k].map)) continue;
        a = ng_near(s_ng_cross[k].from, 1.5f, 1.0f); b = ng_near(s_ng_cross[k].to, 1.5f, 1.0f);
        bot_log("[BOT] floor map: a way over a moving machine, %d to %d\n", a, b);
        if (a >= 0 && b >= 0) { g_h2_ng[a].e[8] = b; g_h2_ng[a].t[8] = 6; g_h2_ng_x++; }
    }
}
static int ng_cross(V3 me, DWORD now, V3 *wp)
{
    static V3 last;
    static DWORD last_t, jt;
    V3 v = s_ng_cross[s_cross_k].via, to = s_ng_cross[s_cross_k].to, f = s_ng_cross[s_cross_k].from;
    float dx = to.x - v.x, dy = to.y - v.y, l = sqrtf(dx * dx + dy * dy), u, lat;
    if (!s_cross_0) return 0;
    u = ((me.x - v.x) * dx + (me.y - v.y) * dy) / l; lat = fabsf((me.x - v.x) * dy - (me.y - v.y) * dx) / l;
    if (u > l - 0.6f && me.z > to.z - 0.5f) { s_cross_0 = 0; bot_log("[BOT] floor map: over the machine, at %.1f %.1f %.1f\n", me.x, me.y, me.z); return 0; }
    if (now - s_cross_0 > 90000 || now - s_cross_t > 20000 || lat > 4.0f || u < -8.0f || me.z < (f.z < to.z ? f.z : to.z) - 5.5f) {
        s_cross_0 = 0; bot_log("[BOT] floor map: off the machine at %.1f %.1f %.1f\n", me.x, me.y, me.z); return 0;
    }
    if (u < -0.5f) *wp = v;
    else { float g = u + 3.0f; *wp = v3(v.x + dx / l * g, v.y + dy / l * g, me.z); }
    if (now - last_t > 400) {
        if (dist2d(me, last) < 0.2f && now - s_cross_t < 300 && now - jt > 900) { jt = now; s_jump_until = now + 250; }
        last = me; last_t = now;
    }
    s_cross_t = s_leap_t = s_ng_follow_t = s_ng_drop_t = now; s_route_a = s_route_b = 0;
    return 1;
}
static DWORD s_slow_t;      /* at a hop down: half speed, or it sails over the ledge below */
/* solo, falling with no floor right below: the nearest floor under it, to steer for whatever else it is doing */
static int ng_air(V3 me, V3 vel, DWORD now, V3 *to)
{
    static float z0; static DWORD t0, down_t;
    int cx = (int)floorf(me.x / NG_G + 0.5f), cy = (int)floorf(me.y / NG_G + 0.5f), x, y, i, best = -1;
    float bd = 5.0f;
    if (now - t0 >= 30) { if (now - t0 < 200 && z0 - me.z > 0.03f) down_t = now; z0 = me.z; t0 = now; }
    if (now - down_t > 100 || now - s_leap_t < 2500) return 0;
    if (s_solo && vel.x * vel.x + vel.y * vel.y > 0.0009f) {      /* floor all along where it is flying: let it (a hop over the sill of Regret's tunnel door was steered back on to the sill every time, 2026-12-30) */
        int k; for (k = 1; k <= 3; k++) if (ng_near(v3(me.x + vel.x * 9.0f * k, me.y + vel.y * 9.0f * k, me.z - 1.3f), 0.6f, 1.6f) < 0) break;
        if (k > 3) return 0;
    }
    for (x = -10; x <= 10; x++) for (y = -10; y <= 10; y++)
        for (i = g_h2_ng_h[ng_key(cx + x, cy + y)]; i >= 0; i = g_h2_ng[i].next) {
            V3 q; float d;
            if (g_h2_ng[i].x != cx + x || g_h2_ng[i].y != cy + y) continue;
            q = ng_v(i);
            if (q.z > me.z + 0.2f || q.z < me.z - 8.0f) continue;
            d = dist2d(q, me) + 0.05f * (me.z - q.z);
            if (d < bd) { bd = d; best = i; }
        }
    if (best < 0) return 0;
    *to = ng_v(best);       /* and against its own speed: 60 ticks a second, half a second ahead */
    to->x -= vel.x * 30.0f; to->y -= vel.y * 30.0f;
    return dist2d(*to, me) > 0.25f;
}
/* how far each floor point is from the nearest wall, wreck or edge, in points (0..6): a vehicle needs the room (Metropolis'
 * bridge: a Warthog led along a way for someone on foot hit every wreck, 9 times in 2 minutes) */
static uint8_t *s_ng_clr;
static int ng_wide_line(V3 a, V3 b, int need);
static int ng_rim_line(V3 a, V3 b);
static int s_ng_rim;      /* keep off the rims: over them is no floor */
static int s_ng_wide;       /* the way asked for is a vehicle's */
static void ng_clearance(DWORD now)
{
    static int gen = -1, cnt; static DWORD t0; static int *q;
    int i, k, h = 0, n = 0;
    if (gen == g_h2_ng_gen && (cnt == g_h2_ng_n || now - t0 < 5000)) return;
    if (!s_ng_clr) { s_ng_clr = (uint8_t *)calloc(NG_MAX, 1); q = (int *)malloc(NG_MAX * sizeof(int)); }
    if (!s_ng_clr || !q) return;
    gen = g_h2_ng_gen; cnt = g_h2_ng_n; t0 = now;
    for (i = 0; i < cnt; i++) {
        int open = 0;
        for (k = 0; k < 8; k++) open += g_h2_ng[i].e[k] >= 0 && !g_h2_ng[i].t[k];
        if (open < 8) { s_ng_clr[i] = 0; q[n++] = i; } else s_ng_clr[i] = 6;
    }
    while (h < n) {
        int a = q[h++];
        if (s_ng_clr[a] >= 5) continue;
        for (k = 0; k < 8; k++) {
            int b = g_h2_ng[a].e[k];
            if (b >= 0 && b < cnt && s_ng_clr[b] > s_ng_clr[a] + 1 && n < NG_MAX) { s_ng_clr[b] = s_ng_clr[a] + 1; q[n++] = b; }
        }
    }
}
/* campaign (2026-12-28, Cairo's first room: the Marines' barricades with a gap between read as one wall, both ends of every shut
 * step counted as wall): the steps that something stands in, by direction; the ones low enough to hop over apart */
static DWORD s_aboard_t;
static uint8_t *s_ng_fmask, *s_ng_fhop;
static int ng_step_shut(int i, int k, DWORD now)      /* 0 open, 1 shut, 2 a hop over it */
{
    if (s_aboard_t && now - s_aboard_t < 2500) return 0;
    if (!s_solo || k > 7 || !s_ng_fmask || !s_ng_fshut || s_ng_shut_gen != g_h2_ng_gen || !s_ng_fshut[i] || now - s_ng_fshut[i] > 60000) return 0;
    return !(s_ng_fmask[i] >> k & 1) ? 0 : (s_ng_fhop[i] >> k & 1) ? 2 : 1;
}
/* campaign, driving on: what stands in the road (parked vehicles, wrecks, big crates) is closed ground for the planner and is not cut through.
 * Outskirts' last tunnel (2026-12-28): a Shadow that cannot be pushed, crates to the wall on its right, 2.5 free on its left between it and a gun */
static struct { V3 at; float r; } s_ng_obs[48];
static int s_ng_obs_n; static DWORD s_ng_obs_t;
static void ng_obs_look(V3 me)
{
    uint32_t size, hw, data, i;
    s_ng_obs_n = 0; s_ng_obs_t = GetTickCount();
    if (!pool(0x4ECBD0, &size, &hw, &data)) return;
    for (i = 0; i < hw && s_ng_obs_n < 48; i++) {
        uint32_t e = data + i * size, o; int t; V3 c, v; float rr;
        if (!MEM16(e) || ((t = MEM8(e + 3)) != 1 && t != 6 && t != 11) || !(o = MEM32(e + 8)) || MEM32(o + 0x14) != NONE_IDX) continue;
        c = v3_at(o + 0x30); rr = MEMF(o + 0x3C);
        if (!(rr > 0.3f && rr < 6.0f) || dist2d(c, me) > 60.0f || fabsf(c.z - me.z) > 12.0f) continue;
        v = v3_at(o + 0x88);
        if (t == 1) { if (dist2d(c, me) < 1.6f || v.x * v.x + v.y * v.y > 1.0f) continue; rr *= 0.65f; }
        else if (t == 11) { if (rr < 0.6f) continue; }
        else if (rr > 2.0f) rr *= 0.35f;
        s_ng_obs[s_ng_obs_n].at = c; s_ng_obs[s_ng_obs_n++].r = rr + 0.7f;
    }
}
static int ng_obs_has(V3 c) { int k; if (GetTickCount() - s_ng_obs_t > 8000) return 0; for (k = 0; k < s_ng_obs_n; k++) if (dist2d(c, s_ng_obs[k].at) < 0.7f) return 1; return 0; }
static int ng_obs_line(V3 a, V3 b)      /* 1: nothing of that on the straight line */
{
    float dx = b.x - a.x, dy = b.y - a.y, l2 = dx * dx + dy * dy; int k;
    if (!drive_on() || l2 < 0.01f || GetTickCount() - s_ng_obs_t > 8000) return 1;
    for (k = 0; k < s_ng_obs_n; k++) {
        V3 c = s_ng_obs[k].at; float u = ((c.x - a.x) * dx + (c.y - a.y) * dy) / l2, qx, qy, rr = s_ng_obs[k].r - 0.15f;
        if (u <= 0 || c.z - a.z > 2.2f || c.z - a.z < -1.5f) continue;
        if (u > 1) u = 1;
        qx = a.x + dx * u - c.x; qy = a.y + dy * u - c.y;
        if (qx * qx + qy * qy < rr * rr) return 0;
    }
    return 1;
}
static int ng_plan(int a, int b)
{
    DWORD now_ = GetTickCount();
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
    for (k = 0; k < 12 + ((s_nav_carry && s_obl_route) || s_solo ? s_spot_n : 0); k++) {   /* stuck there lately; carrying: where it dies */
        V3 p; float r, add; int cx, cy, x, y, m;
        if (k < 12) { if (!s_ng_block[k].until || (int)(s_ng_block[k].until - now) < 0) continue; p = s_ng_block[k].at; r = s_solo ? 1.1f : 0.8f; add = s_solo ? 150.0f : 12.0f; }     /* campaign: a locked door: any other way first */
        else {
            const Spot *sp = &s_spots[k - 12];
            if (sp->kind != (s_solo ? SPOT_FALL : SPOT_DEATH)) continue;
            p = v3(sp->x, sp->y, sp->z);
            if (s_solo) { r = 0.6f; add = 12.0f; }       /* it fell off there */
            else { r = 3.0f; add = 0.8f * sp->count * s_obl_route; }
        }
        cx = (int)floorf(p.x / NG_G + 0.5f); cy = (int)floorf(p.y / NG_G + 0.5f); m = (int)(r / NG_G);
        for (x = -m; x <= m; x++) for (y = -m; y <= m; y++) {
            if (x * x + y * y > m * m + 1) continue;
            for (i = g_h2_ng_h[ng_key(cx + x, cy + y)]; i >= 0; i = g_h2_ng[i].next)
                if (g_h2_ng[i].x == cx + x && g_h2_ng[i].y == cy + y && fabsf(g_h2_ng[i].z - p.z) < 2.0f)
                    s_ng_pen[i] = add > 100.0f || s_ng_pen[i] > 100.0f ? 150.0f : s_ng_pen[i] + add < 12.0f ? s_ng_pen[i] + add : 12.0f;
        }
    }
    { V3 pa = ng_v(a); s_ng_rim = s_solo && !s_ng_wide && ((pa.z < -60.0f && pa.z > -100.0f) || pa.x > -132.0f) && strstr(s_mem_map, "07a_highcharity") != NULL; }
    if (s_solo && !s_ng_wide && (g_h2_ng_bsp == 0 || g_h2_ng_bsp == 2) && strstr(s_mem_map, "04b_floodlab")) { V3 pa = ng_v(a); if (((pa.z > 24.0f && pa.z < 34.0f) || (pa.z > 88.0f && pa.z < 99.0f)) && pa.x * pa.x + pa.y * pa.y < 400.0f) s_ng_rim = 1; }      /* Oracle's control room: ramps and rings round a pit; he cut the corner at -1.2 6.7 30.1 every time and fell back to the bottom (2026-12-28) */      /* Gravemind's prison: rings round a bottomless middle; its gardens hang in the air too (13 falls off one bend) */
    if (s_ng_wide || s_ng_rim) ng_clearance(now);
    if (s_ng_wide && s_ng_felt_n && s_ng_felt_gen == g_h2_ng_gen && now - s_ng_felt_t < 60000)
        for (k = 0; k < s_ng_felt_n; k++) for (i = 0; i < 8 && s_ng_felt[k] < n; i++) {
            int x = g_h2_ng[s_ng_felt[k]].e[i];
            if (x >= 0 && x < n && s_ng_pen[x] < 25.0f) s_ng_pen[x] = 25.0f;
        }
    if (s_solo && s_ng_fshut && s_ng_shut_gen == g_h2_ng_gen)
        for (i = 0; i < n; i++) if (s_ng_fshut[i] && now - s_ng_fshut[i] < 60000 && s_ng_pen[i] < 60.0f) s_ng_pen[i] = s_ng_wide || !s_ng_fmask || !s_solo ? 60.0f : s_ng_pen[i] + 0.7f;
    if (s_ng_felt_n && s_ng_felt_gen == g_h2_ng_gen && now - s_ng_felt_t < 60000 && (s_ng_wide || !s_ng_fmask || !s_solo))
        for (k = 0; k < s_ng_felt_n; k++) if (s_ng_felt[k] < n && s_ng_pen[s_ng_felt[k]] < 60.0f) s_ng_pen[s_ng_felt[k]] = 60.0f;
    if (s_solo && g_h2_ng_bsp == 1 && strstr(s_mem_map, "08a_deltacliffs"))       /* Uprising: the ramp up from the first floor, from its foot and not over its side */
        for (i = 0; i < n; i++) if (i != a && g_h2_ng[i].x >= 241 && g_h2_ng[i].x <= 247 && (g_h2_ng[i].y == 276 || g_h2_ng[i].y == 277) && g_h2_ng[i].z < 65.5f) s_ng_pen[i] = 90.0f;
    if (s_solo && g_h2_ng_bsp == 0 && s_ng_clr && strstr(s_mem_map, "08a_deltacliffs"))       /* its last yard: the ramp up between two rocks, a Ghost only fits on the left of the first */
        for (i = 0; i < n; i++) if (i != a && g_h2_ng[i].z > 11.0f && g_h2_ng[i].z < 13.5f &&
            ((g_h2_ng[i].x >= 411 && g_h2_ng[i].x <= 417 && g_h2_ng[i].y >= 118 && g_h2_ng[i].y <= 122) || (g_h2_ng[i].x >= 409 && g_h2_ng[i].x <= 412 && (g_h2_ng[i].y == 114 || g_h2_ng[i].y == 115)))) s_ng_pen[i] = 90.0f;
    if (s_ng_wide && drive_on()) {
        ng_obs_look(ng_v(a));
        for (k = 0; k < s_ng_obs_n; k++) {
            V3 p = s_ng_obs[k].at; int cx = (int)floorf(p.x / NG_G + 0.5f), cy = (int)floorf(p.y / NG_G + 0.5f), m = (int)(s_ng_obs[k].r / NG_G) + 1, x, y;
            for (x = -m; x <= m; x++) for (y = -m; y <= m; y++) for (i = g_h2_ng_h[ng_key(cx + x, cy + y)]; i >= 0; i = g_h2_ng[i].next)
                if (g_h2_ng[i].x == cx + x && g_h2_ng[i].y == cy + y && p.z - g_h2_ng[i].z < 2.2f && p.z - g_h2_ng[i].z > -1.0f && dist2d(ng_v(i), p) < s_ng_obs[k].r) s_ng_pen[i] = 90.0f;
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
            int nb = g_h2_ng[cur].e[k], c2, ob = g_h2_ng[cur].t[k] & NG_OBJ, ty = g_h2_ng[cur].t[k] & ~NG_OBJ;
            if (k == 8 && g_h2_ng[cur].t[8] == 3 && s_ob_carry) continue;      /* nobody teleports with the flag in hand (2026-12-28 Beaver Creek: three carriers stood on the pad till they lost it) */
            if (k == 8 && g_h2_ng[cur].t[8] == 6 && now_ - s_visible_t < 4000) continue;      /* not over a swinging machine under fire */
            float cost;
            if (nb < 0 || nb >= n || s_ng_closed[nb]) continue;
            /* along walls and edges a little dearer; a jump takes a while and may miss */
            cost = (ty == 1 || ty == 2 ? ng_dead_cost(cur, nb) : 0.0f) + s_ng_g[cur] + (ty >= 3 ? 2.0f : dist3d(pc, ng_v(nb)) + (ty == 2 ? 2.0f : ty ? 0.3f : 0.0f)) + (8 - open) * (s_solo ? 0.25f : 0.04f) + s_ng_pen[nb] + (ob ? 5.0f : 0.0f);
            if (!s_ng_wide && k < 8) { int sh = ng_step_shut(cur, k, now); if (sh) cost += sh == 2 ? 5.0f : 60.0f; }
            if (s_ng_rim && pc.z < -60.0f && ty && ty < 3 && pc.z - ng_v(nb).z > 1.2f && dist2d(pc, v3(-184.6f, -143.9f, 0)) > 2.8f) cost += 400.0f;      /* ring to ring: only down the shafts, a miss is the pit */
            if (s_ng_rim && pc.z < -60.0f && ty && ty < 3 && pc.z - ng_v(nb).z > 1.2f && dist2d(ng_v(nb), pc.z > -84.0f ? v3(-185.85f, -144.1f, 0) : v3(-184.95f, -142.65f, 0)) < 1.3f) cost += 200.0f;      /* not down against the stream of the shaft that lifts: he hung there for minutes (2026-12-29); beside it */
            if (s_ng_rim && s_ng_clr) cost += s_ng_clr[nb] == 0 ? 6.0f : s_ng_clr[nb] == 1 ? 2.0f : 0.0f;
            if (s_ng_wide && s_ng_clr) {
                static const float dear[2][7] = { { 7.0f, 4.0f, 2.0f, 0.8f, 0.3f, 0.0f, 0.0f }, { 16.0f, 12.0f, 8.0f, 5.0f, 2.5f, 1.0f, 0.0f } };     /* a tank: twice as wide */
                cost += dear[s_ng_wide > 1][s_ng_clr[nb] > 6 ? 6 : s_ng_clr[nb]] + (ty == 1 ? 6.0f : ty == 2 ? 25.0f : ty ? 200.0f : 0.0f) + (s_solo && ty && pc.z - ng_v(nb).z > 1.2f ? 80.0f : 0.0f);      /* a drop has a curb or a wreck at its foot: the ramp, even the long way round (Quarantine Zone's hall) */
            }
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
        if (s_solo && ng_step_shut(cur, k, GetTickCount())) return 0;
        cur = g_h2_ng[cur].e[k];
        if (s_solo && s_ng_pen && (s_ng_felt_n || s_ng_pen[cur] == 90.0f) && s_ng_pen[cur] >= 60.0f) return 0;      /* something stands there */
    }
    return cur == b;
}
/* the object (a door, a crate) it is about to walk into: ng_stuck blocks the point behind it */
static int ng_obj_ahead(void)
{
    int i, k;
    for (i = s_ngr_pos; i + 1 < s_ngr_n && i < s_ngr_pos + 4; i++)
        if ((k = ng_dir(s_ngr[i], s_ngr[i + 1])) >= 0 && (g_h2_ng[s_ngr[i]].t[k] & NG_OBJ)) { s_ngr_pos = i; return 1; }
    return 0;
}
/* campaign: something stands here that was not there when the floor was scanned (Outskirts' tunnel: a wrecked Shadow across
 * half the road, a minute of jumping at it): feel out all of it, 5 units round, so that the next way goes round the lot */
static V3 s_ng_feel_at, s_ng_crate[24]; static int s_ng_crate_n;      /* loose cover blocks near: only the floor round these is felt out */
static uint8_t s_ng_felt_low[NG_FELT / 2 + 1];
static V3 s_ng_doors[16]; static int s_ng_door_n;      /* doors near: they open when he comes up to them, no wall; a locked one is found out by standing at it (ng_stuck) */
static void ng_doors(V3 me)
{
    uint32_t size, hw, data, i;
    s_ng_door_n = 0;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return;
    for (i = 0; i < hw && s_ng_door_n < 16; i++) {
        uint32_t e = data + i * size, o; const char *n;
        if (MEM16(e) && MEM8(e + 3) == 7 && (o = MEM32(e + 8)) && dist3d(v3_at(o + 0x30), me) < 12.0f && (n = tag_name(MEM32(o))) && strstr(n, "door")) s_ng_doors[s_ng_door_n++] = v3_at(o + 0x30);
    }
}
static int ng_dir(int a, int b);
static void ng_feel(void)
{
    int cx = (int)floorf(s_ng_feel_at.x / NG_G + 0.5f), cy = (int)floorf(s_ng_feel_at.y / NG_G + 0.5f), x, y, i, k, h, n = 0;
    int R = s_ng_crate_n ? 16 : 10;
    if (!ng_on()) return;      /* not loaded yet: two crashes right after a start with loose blocks near him (2026-12-29) */
    for (x = -R; x <= R; x++) for (y = -R; y <= R; y++) {
        if (x * x + y * y > R * R + 10) continue;
        if (s_ng_crate_n) { V3 w = v3((cx + x) * NG_G, (cy + y) * NG_G, 0); for (h = 0; h < s_ng_crate_n && dist2d(w, s_ng_crate[h]) > 2.2f; h++); if (h == s_ng_crate_n) continue; }
        for (i = g_h2_ng_h[ng_key(cx + x, cy + y)]; i >= 0; i = g_h2_ng[i].next) {
            V3 a, b;
            if (g_h2_ng[i].x != cx + x || g_h2_ng[i].y != cy + y || fabsf(g_h2_ng[i].z - s_ng_feel_at.z) > 1.5f) continue;
            a = ng_v(i);
            for (k = 0; k < 8 && n < NG_FELT - 1; k++) {
                int nb = g_h2_ng[i].e[k];
                if (nb <= i) continue;
                b = ng_v(nb);
                for (h = 0; h < s_ng_door_n && dist2d(v3((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f, 0), s_ng_doors[h]) > 1.0f; h++);
                if (h < s_ng_door_n) continue;
                float ln = dist2d(a, b), ox = ln > 0.01f ? -(b.y - a.y) / ln * 0.27f : 0, oy = ln > 0.01f ? (b.x - a.x) / ln * 0.27f : 0;
                for (h = 0; h < (s_ng_crate_n ? 6 : 2); h++) {      /* round a loose block: as wide as it is itself */
                    float w = h < 2 ? 0.0f : h < 4 ? 1.0f : -1.0f, up = h & 1 ? 0.55f : 0.25f;
                    if (!ray_test(s_my_index, NONE_IDX, v3(a.x + ox * w, a.y + oy * w, a.z + up), v3(b.x + ox * w, b.y + oy * w, b.z + up), 0x8u)) {
                        int w2, low = b.z - a.z < 0.3f && a.z - b.z < 0.3f;      /* under 0.62: a jump goes over it */
                        for (w2 = -1; w2 <= 1 && low; w2++) if (!ray_test(s_my_index, NONE_IDX, v3(a.x + ox * w2, a.y + oy * w2, a.z + 0.68f), v3(b.x + ox * w2, b.y + oy * w2, b.z + 0.68f), 0x8u) ||
                                                                      !ray_test(s_my_index, NONE_IDX, v3(a.x + ox * w2, a.y + oy * w2, a.z + 1.1f), v3(b.x + ox * w2, b.y + oy * w2, b.z + 1.1f), 0x8u)) low = 0;
                        s_ng_felt_low[n / 2] = (uint8_t)low;
                        s_ng_felt[n++] = i; s_ng_felt[n++] = nb; break;
                    }
                }
            }
        }
    }
    s_ng_felt_n = n; s_ng_felt_gen = g_h2_ng_gen; s_ng_felt_t = GetTickCount();
    if (s_solo && (s_ng_fshut || (s_ng_fshut = (DWORD *)calloc(NG_MAX, sizeof *s_ng_fshut)))) {
        if (s_ng_shut_gen != g_h2_ng_gen) { memset(s_ng_fshut, 0, NG_MAX * sizeof *s_ng_fshut); s_ng_shut_gen = g_h2_ng_gen; }
        for (i = 0; i < g_h2_ng_n; i++) if (s_ng_fshut[i] && dist3d(ng_v(i), s_ng_feel_at) < R * NG_G - 1.0f) s_ng_fshut[i] = 0;
        if (!s_ng_fmask) { uint8_t *m = (uint8_t *)calloc(NG_MAX, 2); if (m) { s_ng_fhop = m + NG_MAX; s_ng_fmask = m; } }
        if (s_ng_fmask) {
            for (i = 0; i < g_h2_ng_n; i++) if (!s_ng_fshut[i]) s_ng_fmask[i] = s_ng_fhop[i] = 0;
            for (i = 0; i + 1 < n; i += 2) for (h = 0; h < 2; h++) {
                int p = s_ng_felt[i + h], d = ng_dir(p, s_ng_felt[i + 1 - h]);
                if (d < 0 || d > 7) continue;
                s_ng_fmask[p] |= (uint8_t)(1 << d);
                if (s_ng_felt_low[i / 2]) s_ng_fhop[p] |= (uint8_t)(1 << d); else s_ng_fhop[p] &= (uint8_t)~(1 << d);
            }
        }
        for (i = 0; i < n; i++) s_ng_fshut[s_ng_felt[i]] = s_ng_felt_t;
    }
}
static DWORD s_ng_exact_t;      /* campaign: just stuck: from floor point to floor point for a while, no corner cut (The Arbiter's stairs: half a step off the line, into the rail) */
/* it doesn't get on here: another way for 45 s */
/* a hop or drop it stood stuck at (Zanzibar's wall by the wheel has a rail the rays miss: 21 to 28 times a match, 2026-12-30): from the second
 * time on every bot takes another way, for the whole map; plain floor is left alone */
static void ng_dead_add(void)
{
    int i, k, d;
    if (!s_mp) return;
    if (g_h2_ng_dead_gen != g_h2_ng_gen) { memset(g_h2_ng_dead, 0, sizeof g_h2_ng_dead); g_h2_ng_dead_gen = g_h2_ng_gen; }
    for (i = s_ngr_pos; i < s_ngr_pos + 3 && i + 1 < s_ngr_n; i++) {
        V3 a, b;
        d = ng_dir(s_ngr[i], s_ngr[i + 1]);
        if (d < 0 || d > 7 || !(g_h2_ng[s_ngr[i]].t[d] & ~NG_OBJ)) continue;
        a = ng_v(s_ngr[i]); b = ng_v(s_ngr[i + 1]);
        for (k = 0; k < 24 && g_h2_ng_dead[k].n && !(dist3d(g_h2_ng_dead[k].a, a) < 1.3f && dist3d(g_h2_ng_dead[k].b, b) < 1.3f); k++) ;
        if (k == 24) return;
        if (!g_h2_ng_dead[k].n) { g_h2_ng_dead[k].a = a; g_h2_ng_dead[k].b = b; }
        if (++g_h2_ng_dead[k].n == 2) bot_log("[BOT] floor map: no way over at %.1f %.1f %.1f to %.1f %.1f %.1f: not used any more on this map\n", a.x, a.y, a.z, b.x, b.y, b.z);
        return;
    }
}
static float ng_dead_cost(int from, int to)
{
    int k;
    if (!s_mp || g_h2_ng_dead_gen != g_h2_ng_gen) return 0;
    for (k = 0; k < 24 && g_h2_ng_dead[k].n; k++)
        if (g_h2_ng_dead[k].n >= 2 && dist3d(g_h2_ng_dead[k].a, ng_v(from)) < 1.3f && dist3d(g_h2_ng_dead[k].b, ng_v(to)) < 1.3f) return 60.0f;
    return 0;
}
static void ng_stuck(DWORD now)
{
    int k, old = 0, i = s_ngr_pos + 1 < s_ngr_n ? s_ngr_pos + 1 : s_ngr_n - 1;
    if (s_ngr_n < 2 || i < 0) return;
    ng_dead_add();
    for (k = 0; k < 12; k++) if (!s_ng_block[k].until || (int)(s_ng_block[k].until - s_ng_block[old].until) < 0) old = k;
    s_ng_block[old].at = ng_v(s_ngr[i]); s_ng_block[old].until = now + (s_solo ? 60000 : 45000);
    bot_log("[BOT] floor map: stuck at %.1f %.1f %.1f: another way for a while\n", s_ng_block[old].at.x, s_ng_block[old].at.y, s_ng_block[old].at.z);
    if (s_solo && !(s_aboard_t && now - s_aboard_t < 2500) && (now - s_ng_felt_t > 8000 || !s_ng_felt_n || dist3d(s_solo_me, s_ng_feel_at) > 4.0f)) {
        s_ng_feel_at = s_solo_me; s_ng_felt_n = 0; s_ng_crate_n = 0; ng_doors(s_solo_me);
        gt_run(ng_feel);
        if (s_ng_felt_n) bot_log("[BOT] floor map: something stands here: %d steps round it shut\n", s_ng_felt_n / 2);
    }
    s_ngr_n = 0;
    if (s_solo) s_ng_exact_t = now;
}
/* campaign: loose cover blocks (Sacred Icon's halls): felt out before it runs into them, again every few steps */
static void ng_crates(V3 me, DWORD now)
{
    static DWORD look_t; uint32_t size, hw, data, i;
    if (now - look_t < 700) return;
    look_t = now;
    if (s_aboard_t && now - s_aboard_t < 2500) { if (s_ng_felt_n) { s_ng_felt_n = 0; s_ngr_n = 0; } return; }      /* on the Scarab: its own hull read as loose blocks and shut the steps down into it (2026-12-28) */
    if (dist3d(me, s_ng_feel_at) < 4.0f && now - s_ng_felt_t < 12000) return;
    s_ng_crate_n = 0;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return;
    for (i = 0; i < hw && s_ng_crate_n < 24; i++) {
        uint32_t e = data + i * size, o;
        if (MEM16(e) && MEM8(e + 3) == 6 && (o = MEM32(e + 8)) && MEM32(o + 0x14) == NONE_IDX && dist3d(v3_at(o + 0x30), me) < 9.0f) s_ng_crate[s_ng_crate_n++] = v3_at(o + 0x30);
    }
    if (!s_ng_crate_n) return;
    { int was = s_ng_felt_n; static DWORD said;
      s_ng_feel_at = me; s_ng_felt_n = 0; if (s_solo) ng_doors(me); else s_ng_door_n = 0; gt_run(ng_feel);
      if (s_ng_felt_n || was) s_ngr_n = 0;
      if (now - said > 5000) { said = now; bot_log("[BOT] floor map: %d loose blocks near: %d steps round them shut\n", s_ng_crate_n, s_ng_felt_n / 2); } }
}
/* floor on all sides of a point, 1.5 out: a hop over a wall or a drop to it can't end in a pit (Zanzibar's low wall; not Lockout's narrow floor) */
static int ng_floor_round(int i)
{
    V3 c = ng_v(i); int a, r;
    for (a = 0; a < 8; a++) for (r = 1; r <= 2; r++)
        if (ng_near(v3(c.x + 0.75f * r * cosf(a * 0.785398f), c.y + 0.75f * r * sinf(a * 0.785398f), c.z - 1.5f), 0.45f, 3.0f) < 0) return 0;
    return 1;
}
/* the next point to walk to; 0: there, or straight on from here; -1: not on the scanned floor, use the learned ways */
static V3 s_ng_own; static DWORD s_ng_own_t;      /* one goal has the planner to itself: two in turn cancel each other out */
static int ng_next(V3 me, V3 goal, DWORD now, V3 *wp)
{
    if (s_ng_own_t && now - s_ng_own_t < 300 && dist3d(goal, s_ng_own) > 0.5f) return 0;
    static DWORD jump_t, ride_t;
    static V3 ride_to;
    int i, j, k, best = -1, hi;
    float bd = 1.6f, moved = dist3d(goal, s_ngr_goal);
    if (ng_cross(me, now, wp)) return 1;
    if (s_solo) ng_crates(me, now);
    if (ride_t && now - ride_t < 3000) {      /* going up on a lift: towards where it lands */
        if (fabsf(me.z - ride_to.z) < 0.25f || dist2d(me, ride_to) < 0.4f) ride_t = 0;
        else { *wp = ride_to; s_ng_follow_t = s_ng_drop_t = now; s_route_a = s_route_b = 0; return 1; }
    }
    for (i = s_ngr_pos > 3 ? s_ngr_pos - 3 : 0; i < s_ngr_n && i < s_ngr_pos + 16; i++) {
        V3 q = ng_v(s_ngr[i]);
        float d = dist2d(q, me) + 1.2f * fabsf(q.z - me.z);
        if (d < bd) { bd = d; best = i; }
    }
    if (s_solo && s_ngr_n && s_ngr_pos < s_ngr_n && now - s_ng_follow_t < 2500 && ng_near(me, 0.7f, 0.35f) < 0) {
        /* in the air (a hop down on its way): steer for where it lands, not for the far end (Cairo's airlock ledge, 2026-12-25:
         * lost the way in mid-air, turned for the goal and fell into space) */
        int land = -1;
        float ld = 5.0f;
        for (i = s_ngr_pos; i < s_ngr_n && i < s_ngr_pos + 6; i++) {
            V3 q = ng_v(s_ngr[i]);
            if (q.z < me.z + 0.2f && q.z > me.z - 10.0f && dist2d(q, me) < ld) { ld = dist2d(q, me); land = i; }
        }
        if (land >= 0) { static DWORD air_t, air_last; if (now - air_last > 300) air_t = now; air_last = now;
            if (now - air_t < 2500) { *wp = ng_v(s_ngr[land]); s_route_a = s_route_b = 0; return 1; } }
    }
    if (best < 0 || moved > 6.0f || (moved > 1.0f && now - s_ngr_t > 700) || now - s_ngr_t > 5000) {
        int a, b;
        static DWORD said;
        if (best < 0 && s_ngr_n && now - s_ngr_t < 300) return 0;        /* in the air: not every tick */
        a = ng_near(me, 1.5f, 0.7f); b = ng_goal_node(goal);
        if (a < 0) a = ng_near(me, 2.0f, 2.5f);
        s_ngr_n = s_ngr_pos = 0;
        if (a >= 0 && b >= 0) { s_ngr_goal = goal; s_ngr_t = now; }
        if (a >= 0 && a == b) return 0;
        if (s_solo && a >= 0 && b >= 0 && !(s_ngr_n = ng_plan(a, b))) {     /* the nearest point can be a loose bit of floor beside the
             * ramp it stands on (Cairo's deck under the gun): the other points round it */
            static DWORD alt_t;
            if (now - alt_t > 700) {
                int cx = (int)floorf(me.x / NG_G + 0.5f), cy = (int)floorf(me.y / NG_G + 0.5f), x, y, n2 = 0;
                alt_t = now;
                for (x = -2; x <= 2 && !s_ngr_n; x++) for (y = -2; y <= 2 && !s_ngr_n; y++)
                    for (i = g_h2_ng_h[ng_key(cx + x, cy + y)]; i >= 0 && !s_ngr_n; i = g_h2_ng[i].next) {
                        int o = 0;
                        if (i == a || g_h2_ng[i].x != cx + x || g_h2_ng[i].y != cy + y || fabsf(g_h2_ng[i].z - me.z) > 0.8f) continue;
                        for (k = 0; k < 8; k++) o += g_h2_ng[i].e[k] >= 0;
                        if (o < 3 || n2++ > 5) continue;
                        if ((s_ngr_n = ng_plan(i, b))) a = i;
                    }
            }
        } else if (a < 0 || b < 0 || s_solo) ;
        else s_ngr_n = ng_plan(a, b);
        if (!s_ngr_n) {
            static DWORD bad;
            if (s_solo && now - bad > 5000) { bad = now; bot_log("[BOT] floor map: no way from %.1f %.1f %.1f (%d) to %.1f %.1f %.1f (%d)\n", me.x, me.y, me.z, a, goal.x, goal.y, goal.z, b); }
            return -1;
        }
        s_run_routes++;
        if (now - said > 5000) { V3 q = ng_v(b); said = now; bot_log("[BOT] floor map: %d steps to %.1f %.1f %.1f\n", s_ngr_n, q.x, q.y, q.z); }
        best = 0;
    }
    /* campaign: as good as on the next point already: from there on. A way that ended at a point 0.22 off read as "there": he stood
     * at Cairo's first ledge for good (2026-12-28) */
    while (s_solo && best >= 0 && best + 2 < s_ngr_n && dist2d(me, ng_v(s_ngr[best + 1])) < 0.3f && fabsf(ng_v(s_ngr[best + 1]).z - me.z) < 0.35f &&
           (k = ng_dir(s_ngr[best], s_ngr[best + 1])) >= 0 && k < 8 && !(g_h2_ng[s_ngr[best]].t[k] & ~NG_OBJ)) best++;
    s_ngr_pos = best;
    if (best >= s_ngr_n - 1) return 0;
    s_ng_follow_t = now;
    s_route_a = s_route_b = 0;       /* on a way (nav_edge_fail and the stuck code: ng_stuck) */
    k = ng_dir(s_ngr[best], s_ngr[best + 1]);
    if (k == 8 || (s_mp && k >= 0 && k < 8 && (g_h2_ng[s_ngr[best]].t[k] & ~NG_OBJ) && ng_floor_round(s_ngr[best + 1]))) s_ng_drop_t = now;
    else if (s_mp && best + 2 < s_ngr_n) {      /* or the step after it: the look ahead reaches that far */
        int k2 = ng_dir(s_ngr[best + 1], s_ngr[best + 2]);
        if (k2 >= 0 && k2 < 8 && (g_h2_ng[s_ngr[best + 1]].t[k2] & ~NG_OBJ) && ng_floor_round(s_ngr[best + 2])) s_ng_drop_t = now;
    }
    if (k == 8) {       /* a teleporter or a lift: onto it */
        V3 from = ng_v(s_ngr[best]), to = ng_v(s_ngr[best + 1]);
        if (g_h2_ng[s_ngr[best]].t[k] == 6) {
            if (dist2d(me, from) > 1.0f) { *wp = from; return 1; }
            for (s_cross_k = 0; s_cross_k + 1 < (int)(sizeof s_ng_cross / sizeof *s_ng_cross) && (s_ng_cross[s_cross_k].before || dist2d(s_ng_cross[s_cross_k].from, from) > 2.0f); s_cross_k++);
            s_cross_0 = s_cross_t = now; s_ngr_n = 0;
            bot_log("[BOT] floor map: onto the machine at %.1f %.1f %.1f\n", me.x, me.y, me.z);
            return ng_cross(me, now, wp) ? 1 : 0;
        }
        if (g_h2_ng[s_ngr[best]].t[k] == 5) {       /* a leap: off this edge to floor lower down or across (story_leap) */
            float h = dist2d(from, to);
            if (dist2d(me, from) > 0.45f && dist2d(me, to) > h + 0.1f) { *wp = from; return 1; }
            *wp = to; s_leap_t = now;
            if ((h > 1.3f || to.z > from.z + 0.3f) && now - jump_t > 1500) { jump_t = now; s_jump_until = now + 250; }
            return 1;
        }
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
        if (s_solo && wp->z < me.z - 0.8f) s_slow_t = now;
        if ((g_h2_ng[s_ngr[best]].t[k] & ~NG_OBJ) == 2 && me.z < wp->z - 0.2f && dist2d(me, *wp) < 0.9f && now - jump_t > 900) { jump_t = now; s_jump_until = now + 250; }
        /* over the edge, not onto it */
        if ((g_h2_ng[s_ngr[best]].t[k] & ~NG_OBJ) == 1) { V3 u = ng_v(s_ngr[best]); wp->x += (wp->x - u.x) * 0.6f; wp->y += (wp->y - u.y) * 0.6f; }
        return 1;
    }
    if (k >= 0 && k < 8 && ng_step_shut(s_ngr[best], k, now) == 2) {      /* a barricade in the way, low enough: over it */
        V3 u = ng_v(s_ngr[best]), v = ng_v(s_ngr[best + 1]);
        *wp = v3(v.x + (v.x - u.x) * 0.8f, v.y + (v.y - u.y) * 0.8f, v.z);
        if (dist2d(me, u) > 0.35f && dist2d(me, v) > 0.6f) *wp = u;
        else if (now - jump_t > 1100) { jump_t = now; s_jump_until = now + 250; }
        return 1;
    }
    if (s_solo && s_ng_exact_t && now - s_ng_exact_t < 7000) {
        static int touched = -1;
        if (dist2d(me, ng_v(s_ngr[best])) < 0.22f) touched = s_ngr[best];
        *wp = ng_v(s_ngr[touched == s_ngr[best] ? best + 1 : best]);
        return 1;
    }
    /* the farthest point it can walk straight to, up to 5 units on and not past a ledge */
    hi = best + 1;
    for (j = best + 1; j < s_ngr_n && j <= best + 12; j++) {
        if ((k = ng_dir(s_ngr[j - 1], s_ngr[j])) < 0 || g_h2_ng[s_ngr[j - 1]].t[k]) break;
        if (j > best + 1 && !ng_line(s_ngr[best], s_ngr[j])) break;
        if (j > best + 1 && s_ng_rim && s_solo && (j > best + 6 || !ng_rim_line(me, ng_v(s_ngr[j])))) break;      /* no corner cut over the rim of a pit */
        hi = j;
    }
    *wp = ng_v(s_ngr[hi]);
    if (s_solo && hi + 1 < s_ngr_n && dist2d(me, *wp) < 1.0f && ng_v(s_ngr[hi + 1]).z < wp->z - 0.8f) s_slow_t = now;
    return 1;
}
/* the floor round him as text in the log: @ him, * his way, . floor, # a step of it shut, h to be hopped over, X given up for a while, D a drop or a ledge */
static void ng_draw(V3 me, DWORD now)
{
    static DWORD said; int cx = (int)floorf(me.x / NG_G + 0.5f), cy = (int)floorf(me.y / NG_G + 0.5f), x, y, i, k; char ln[64];
    if (!ng_on() || (said && now - said < 25000)) return;
    said = now;
    bot_log("[BOT] map: middle %.1f %.1f %.1f, half a unit a letter, up = +y, his way of %d points\n", cx * NG_G, cy * NG_G, me.z, s_ngr_n);
    for (y = 11; y >= -11; y--) {
        for (x = -22; x <= 22; x++) {
            char c = ' ';
            for (i = g_h2_ng_h[ng_key(cx + x, cy + y)]; i >= 0; i = g_h2_ng[i].next) {
                if (g_h2_ng[i].x != cx + x || g_h2_ng[i].y != cy + y || fabsf(g_h2_ng[i].z - me.z) > 1.4f) continue;
                c = '.';
                for (k = 0; k < 8; k++) if (g_h2_ng[i].e[k] >= 0 && (g_h2_ng[i].t[k] & ~NG_OBJ)) c = 'D';
                for (k = 0; k < 8; k++) { int sh = ng_step_shut(i, k, now); if (sh == 1) c = '#'; else if (sh == 2 && c != '#') c = 'h'; }
                for (k = 0; k < 12; k++) if (s_ng_block[k].until && (int)(s_ng_block[k].until - now) > 0 && dist2d(s_ng_block[k].at, ng_v(i)) < 0.8f) c = 'X';
                for (k = s_ngr_pos; k < s_ngr_n; k++) if (s_ngr[k] == i) { c = c == '#' ? '%' : c == 'h' ? 'H' : '*'; break; }
                break;
            }
            ln[x + 22] = !x && !y ? '@' : c;
        }
        ln[45] = 0;
        bot_log("[BOT] map |%s|\n", ln);
    }
}
/* the same way for a vehicle: as far on along it as is straight and free of ledges up, up to 12 units */
static DWORD s_ng_wide_last;
static int s_ng_tank;       /* in a tank */
/* room for a vehicle on the straight line there */
static int ng_wide_line(V3 a, V3 b, int need)
{
    float l = dist2d(a, b), u;
    if (!s_ng_clr) return 1;
    for (u = 1.0f; u < l; u += 0.7f) {
        int i = ng_near(v3(a.x + (b.x - a.x) * u / l, a.y + (b.y - a.y) * u / l, a.z + (b.z - a.z) * u / l), 0.6f, 0.8f);
        if (i < 0 || (s_ng_clr[i] < need && !(s_solo && !s_ng_tank && u < 1.8f))) return 0;      /* a Ghost at the wall already: from 1.5 on */
    }
    return 1;
}
/* on foot beside a pit: floor under the whole straight line, and off the rim from 0.6 on. ng_wide_line lets the first 1.8 pass (a Ghost
 * at a wall): he cut the ring's bend at -6.8 1.2 29.9 in Oracle's control room four times (2026-12-28) */
static int ng_rim_line(V3 a, V3 b)
{
    float l = dist2d(a, b), u;
    for (u = 0.3f; u < l; u += 0.3f) {
        int i = ng_near(v3(a.x + (b.x - a.x) * u / l, a.y + (b.y - a.y) * u / l, a.z + (b.z - a.z) * u / l), 0.4f, 0.8f);
        if (i < 0 || (s_ng_clr && u > 0.6f && s_ng_clr[i] < 1)) return 0;
    }
    return 1;
}
static int ng_drive(V3 vp, V3 goal, DWORD now, V3 *wp)
{
    int j, k, hi, r, need = s_ng_tank ? 4 : 2;
    if (!s_ng_wide_last || now - s_ng_wide_last > 1000) s_ngr_n = 0;      /* just got in: a way of its own */
    s_ng_wide_last = now; s_ng_wide = s_ng_tank ? 2 : 1; r = ng_next(vp, goal, now, wp); s_ng_wide = 0;
    if (r != 1 && s_solo && !s_ng_tank) {      /* parked against a wall (Uprising's first Ghosts): the way a walker takes is better than straight at the goal */
        static DWORD said;
        int w = ng_next(vp, goal, now, wp);
        if (now - said > 5000) { said = now; bot_log("[BOT] driving: no wide way from %.1f %.1f %.1f to %.1f %.1f %.1f (%d); on foot's way: %d\n", vp.x, vp.y, vp.z, goal.x, goal.y, goal.z, r, w); }
        if (w == 1) return 1;
    }
    if (r != 1) return 0;
    hi = s_ngr_pos;
    for (j = s_ngr_pos + 1; j < s_ngr_n && j <= s_ngr_pos + 24; j++) {
        if ((k = ng_dir(s_ngr[j - 1], s_ngr[j])) < 0 || k > 7 || (g_h2_ng[s_ngr[j - 1]].t[k] & ~NG_OBJ) > 1) break;
        if (!ng_line(s_ngr[s_ngr_pos], s_ngr[j])) break;
        if (s_ng_clr && s_ng_clr[s_ngr[j]] < need) need = s_ng_clr[s_ngr[j]];
        if (j > s_ngr_pos + 3 && !ng_wide_line(vp, ng_v(s_ngr[j]), need)) break;
        if (j > s_ngr_pos + 2 && !ng_obs_line(vp, ng_v(s_ngr[j]))) break;
        hi = j;
    }
    if (s_solo && !s_ng_tank && hi < s_ngr_pos + 4) {      /* never a point under its nose: the heading would jump about (Uprising: 3 s lost at every bend) */
        for (j = s_ngr_pos + 1; j < s_ngr_n && j <= s_ngr_pos + 4; j++) {
            if ((k = ng_dir(s_ngr[j - 1], s_ngr[j])) < 0 || k > 7 || (g_h2_ng[s_ngr[j - 1]].t[k] & ~NG_OBJ) > 1) break;
            hi = j;
        }
        if (hi > s_ngr_pos + 1) *wp = ng_v(s_ngr[hi]);
    } else if (hi > s_ngr_pos + 3) *wp = ng_v(s_ngr[hi]);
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
    if (have && now - air_t > 350 && now - air_t < 5000 && me.z - from.z > (s_solo ? 0.9f : NG_LIFT_UP) && dist2d(me, from) < 20.0f && ng_near(from, 1.0f, 0.5f) >= 0) {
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
