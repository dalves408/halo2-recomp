/* The campaign: flying a Banshee to a place a level's script waits at (The Arbiter's second arm). The way through the air is
 * looked for on a grid of points 5 units apart, each step tested with rays on the game's thread, a few hundred at a time. */
#define FLY_G 5.0f
#define FLY_MAX 60000
#define FLY_R (dist3d(a, s_fly_from) < 16.0f ? 2.2f : s_fly_r)       /* as wide as this must be free: 5 if there is such a way, else 3.5, else 2.2 */
static float s_fly_r = 5.0f;
static int s_fly_k0 = -1;      /* the same as s_fly_k, known to what stands above it */
static const struct { const char *map; int part; const char *from; V3 ledge, out, near_, end, foot, hold, b0, b1; DWORD hold_ms; } s_flights[] = {
    /* map, part of the level, the squads on the ledge, where the Banshees stand, the air in front of it, the air before the goal, the middle of the landing, where the script waits (on foot),
     * where to hold until the script is ready for it, the box that starts its clock, how long that takes at most */
    { "04a_gasgiant", 0, "ledge_banshees", { 115.0f, 0.0f, 26.5f }, { 104.0f, 0.0f, 29.5f }, { 0.0f, 147.0f, 59.0f }, { 0.0f, 137.0f, 55.6f }, { 1.5f, 134.5f, 53.9f },
      { 25.0f, 100.0f, 30.0f }, { -48.7f, 99.4f, 9.4f }, { 48.6f, 240.0f, 146.0f }, 330000 },
    { "04b_floodlab", 1, "dogfighters", { 6.3f, -24.2f, 15.6f }, { 8.0f, -32.0f, 20.0f }, { 90.0f, 0.0f, 29.0f }, { 111.0f, 0.0f, 29.0f }, { 0.0f, 0.0f, -900.0f },
      { 0.0f, 0.0f, -900.0f }, { 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f }, 0 },      /* back to the first arm: a scene takes over there; whoever gets out before is killed by the script */
    { "08b_deltacontrol", 0, "-", { 48.0f, -16.5f, 21.4f }, { 50.0f, -36.0f, 34.0f }, { 40.0f, 128.0f, 36.0f }, { 18.5f, 150.7f, 25.2f }, { 18.5f, 150.7f, 23.5f },
      { 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f }, 0 },      /* the last ride: along the Scarab's way, round and round outside until it has shot the door open, then the ledge before it */
};
static float door_at(V3 at);
/* The Great Journey: the way along the canyon and round to the control room, then a circle to wait in (all of it inside the place the
 * Scarab wants him in, none of it in the line of its gun) */
static const float s_sway[][3] = { { 48, -38, 44 }, { 92, -46, 45 }, { 172, -42, 40 }, { 168, -8, 40 }, { 118, 52, 41 }, { 84, 105, 43 }, { 64, 138, 43 }, { 38, 178, 40 }, { 52, 203, 44 }, { 62, 168, 42 } };
enum { JL_N = 10, JL_WAIT = 7 };
/* the Scarab: where it is; and has it come to a stand before the control room? Till then he keeps out of the last cove: Banshees and mortars
 * there bring him down in half a minute (2026-12-27) */
static V3 s_scar_at; static DWORD s_scar_still, s_jl_t0; static int s_scar_there;
static V3 s_wz_at, s_dive_at; static int s_wz_n, s_dive_see; static float s_wz_hp; static DWORD s_dive_fire;      /* the Wraiths before the Scarab still alive: the one it dives at */
static float s_my_sh; static uint32_t s_fly_veh;
static void dive_ray(void) { V3 d = v3(s_dive_at.x - s_wz_at.x, s_dive_at.y - s_wz_at.y, s_dive_at.z - s_wz_at.z); float l = dist3d(s_dive_at, s_wz_at); s_dive_see = ray_test(s_my_index, s_fly_veh, s_dive_at, v3(s_wz_at.x + d.x / l * 3.5f, s_wz_at.y + d.y / l * 3.5f, s_wz_at.z + d.z / l * 3.5f), 0x0080000Du); }
static void scarab_look(DWORD now)
{
    static DWORD said; static V3 last;
    uint32_t size, hw, data, i;
    if (pool(0x4ECBD0, &size, &hw, &data)) for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, o; const char *n; V3 p;
        if (!MEM16(e) || MEM8(e + 3) != 7 || !(o = MEM32(e + 8)) || !(n = tag_name(MEM32(o))) || !strstr(n, "scarab") || strstr(n, "door") || strstr(n, "holo")) continue;
        p = v3_at(o + 0x64);
        if (dist3d(p, last) > 0.6f || !s_scar_still) { if (s_scar_still) s_jl_t0 = now; last = p; s_scar_still = now; }
        s_scar_at = p;
        if (now - said > 5000) { said = now; bot_log("[BOT] flight: the Scarab (%s) at %.1f %.1f %.1f, track %.2f, still for %u s\n", n, p.x, p.y, p.z, MEMF(o + 0x140), (now - s_scar_still) / 1000); }
        break;
    }
    s_wz_n = 0;
    if (pool(0x4ECBD0, &size, &hw, &data)) for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, o; const char *n; V3 p;
        if (!MEM16(e) || MEM8(e + 3) != 1 || !(o = MEM32(e + 8)) || !(n = tag_name(MEM32(o))) || !strstr(n, "wraith") || MEM32(o + 0x14) != NONE_IDX || MEMF(o + 0xEC) <= 0.0f) continue;
        p = v3_at(o + 0x64);
        if (p.x < 60.0f || p.y > -20.0f) continue;
        s_wz_n++; s_wz_at = v3(p.x, p.y, p.z + 0.6f); s_wz_hp = MEMF(o + 0xEC);
    }
    s_scar_there = s_scar_at.y > 5.0f && now - s_scar_still > 9000;
}
static int s_jl_i = -1, s_jl_open; static DWORD s_jl_life, s_jl_gone;
static int fly_journey(void) { return s_fly_k0 >= 0 && !strcmp(s_flights[s_fly_k0].map, "08b_deltacontrol"); }
static int s_fly_k = -1;                       /* the flight in reach here, or -1 */
static int fly_stay(void) { return s_fly_k >= 0 && s_flights[s_fly_k].foot.z < -800.0f; }      /* never out of this one */
static int s_fly_state;                        /* 0 none, 1 looking, 2 found, 3 no way */
static V3 s_fly_from, s_fly_to, s_fly_lo, s_fly_pt[64];
static int s_fly_nx, s_fly_ny, s_fly_nz, s_fly_n, s_fly_pos, s_fly_goal, s_fly_hn, s_fly_seen, s_fly_rays;
static float *s_fly_c; static int *s_fly_p, *s_fly_heap; static uint8_t *s_fly_shut;
static uint32_t s_fly_veh = NONE_IDX;
static int s_fly_mode;      /* 0 to the landing, 1 to the holding place */
static DWORD s_fly_clock;   /* since when the script's clock runs */
static float s_fly_wide;
static V3 s_fly_end, s_fly_best; static float s_fly_bestd;
static V3 fly_v(int i) { return v3(s_fly_lo.x + (i % s_fly_nx) * FLY_G, s_fly_lo.y + (i / s_fly_nx % s_fly_ny) * FLY_G, s_fly_lo.z + (i / (s_fly_nx * s_fly_ny)) * FLY_G); }
static int fly_i(V3 p)
{
    int x = (int)floorf((p.x - s_fly_lo.x) / FLY_G + 0.5f), y = (int)floorf((p.y - s_fly_lo.y) / FLY_G + 0.5f), z = (int)floorf((p.z - s_fly_lo.z) / FLY_G + 0.5f);
    return x < 0 || y < 0 || z < 0 || x >= s_fly_nx || y >= s_fly_ny || z >= s_fly_nz ? -1 : x + s_fly_nx * (y + s_fly_ny * z);
}
/* a tube from a to b free of everything? */
static int fly_tube(V3 a, V3 b, float r)
{
    float dx = b.x - a.x, dy = b.y - a.y, l = sqrtf(dx * dx + dy * dy), px = l > 0.1f ? -dy / l * r : r, py = l > 0.1f ? dx / l * r : 0;
    int k;
    for (k = 0; k < 5; k++) {
        V3 o = k == 0 ? v3(0, 0, 0) : k == 1 ? v3(px, py, 0) : k == 2 ? v3(-px, -py, 0) : k == 3 ? v3(l > 0.1f ? 0 : 0, l > 0.1f ? 0 : r, l > 0.1f ? r : 0) : v3(0, l > 0.1f ? 0 : -r, l > 0.1f ? -r * 0.7f : 0);
        s_fly_rays++;
        if (!ray_test(s_my_index, s_fly_veh, v3(a.x + o.x, a.y + o.y, a.z + o.z), v3(b.x + o.x, b.y + o.y, b.z + o.z), 0x0080000Du)) return 0;
    }
    return 1;
}
static float fly_f(int i) { return s_fly_c[i] + 1.25f * dist3d(fly_v(i), s_fly_to); }
static void fly_push(int i)
{
    int c = s_fly_hn;
    if (s_fly_hn >= FLY_MAX * 4) return;
    s_fly_heap[s_fly_hn++] = i;
    while (c > 0 && fly_f(s_fly_heap[(c - 1) / 2]) > fly_f(s_fly_heap[c])) { int q = (c - 1) / 2, t = s_fly_heap[q]; s_fly_heap[q] = s_fly_heap[c]; s_fly_heap[c] = t; c = q; }
}
static int fly_pop(void)
{
    int top = s_fly_heap[0], c = 0;
    s_fly_heap[0] = s_fly_heap[--s_fly_hn];
    for (;;) {
        int l = c * 2 + 1, r = l + 1, m = c, t;
        if (l < s_fly_hn && fly_f(s_fly_heap[l]) < fly_f(s_fly_heap[m])) m = l;
        if (r < s_fly_hn && fly_f(s_fly_heap[r]) < fly_f(s_fly_heap[m])) m = r;
        if (m == c) break;
        t = s_fly_heap[c]; s_fly_heap[c] = s_fly_heap[m]; s_fly_heap[m] = t; c = m;
    }
    return top;
}
/* a place on the landing with a clear line from a: its middle, or up to 9 to the sides of it */
static int fly_pad(V3 a)
{
    static const float o[][2] = { { 0, 0 }, { 5, 0 }, { -5, 0 }, { 9, 0 }, { -9, 0 }, { 0, 3 }, { 5, 3 }, { -5, 3 }, { 9, -3 }, { -9, -3 } };
    V3 m = s_flights[s_fly_k].end;
    int i;
    for (i = 0; i < (fly_journey() ? 1 : 10); i++) {
        V3 e = v3(m.x + o[i][0], m.y + o[i][1], m.z);
        if (fly_tube(a, e, 0.8f)) { s_fly_end = e; return 1; }
    }
    return 0;
}
static void fly_look(void)      /* on the game's thread: a bit of the search */
{
    int rays0 = s_fly_rays;
    if (s_fly_state != 1) return;
    while (s_fly_hn > 0 && s_fly_rays - rays0 < 900) {
        int cur = fly_pop(), dx, dy, dz, x, y, z;
        V3 a;
        if (s_fly_shut[cur]) continue;
        s_fly_shut[cur] = 1; s_fly_seen++;
        a = fly_v(cur);
        if (dist3d(a, s_fly_end) < s_fly_bestd) { s_fly_bestd = dist3d(a, s_fly_end); s_fly_best = a; }
        if (s_fly_mode ? dist3d(a, s_fly_to) < FLY_G * 1.8f && fly_tube(a, s_fly_to, 1.5f) : dist3d(a, s_fly_end) < 28.0f && a.z > s_flights[s_fly_k].end.z + (fly_stay() ? -5.0f : 4.0f) && a.z - s_fly_end.z < (fly_stay() ? 4.0f : 14.0f) && fly_pad(a)) {       /* there: the way back, shortened */
            static V3 w[2048];
            int n = 0, i, j;
            for (i = cur; i >= 0 && n < 2047; i = s_fly_p[i]) w[n++] = fly_v(i);
            w[n++] = s_fly_from;
            s_fly_n = 0;
            for (i = n - 1; i > 0 && s_fly_n < 63; i = j) {
                for (j = i - 1; j > 0; j--) if (i - j > 14 || !fly_tube(w[i], w[j - 1], dist3d(w[i], s_fly_from) < 16.0f ? 2.2f : s_fly_r)) break;
                s_fly_pt[s_fly_n++] = w[j];
                if (!j) break;
            }
            s_fly_pos = 0; s_fly_state = 2;
            return;
        }
        x = cur % s_fly_nx; y = cur / s_fly_nx % s_fly_ny; z = cur / (s_fly_nx * s_fly_ny);
        for (dz = -1; dz <= 1; dz++) for (dy = -1; dy <= 1; dy++) for (dx = -1; dx <= 1; dx++) {
            int nb; float c;
            if (!(dx | dy | dz) || (!dx && !dy) || x + dx < 0 || y + dy < 0 || z + dz < 0 || x + dx >= s_fly_nx || y + dy >= s_fly_ny || z + dz >= s_fly_nz) continue;
            nb = cur + dx + s_fly_nx * (dy + s_fly_ny * dz);
            if (s_fly_shut[nb]) continue;
            { V3 q = fly_v(nb), m = s_flights[s_fly_k].end;      /* near the landing: only from above, its edge catches the wings */
              if (!fly_stay() && !s_fly_mode && dist2d(q, m) < 34.0f && q.z < m.z + 5.0f && dist2d(s_fly_from, m) > 34.0f) continue; }
            c = s_fly_c[cur] + dist3d(a, fly_v(nb));
            if (c >= s_fly_c[nb] - 0.01f || !fly_tube(a, fly_v(nb), FLY_R)) continue;
            s_fly_c[nb] = c; s_fly_p[nb] = cur;
            fly_push(nb);
        }
    }
    if (s_fly_state == 1 && s_fly_hn <= 0) s_fly_state = 3;
}
static float s_fly_out;
static void fly_open(void)      /* on the game's thread: the side with the most room, for a Banshee that is caught */
{
    float best = -1;
    int i, j;
    for (i = 0; i < 16; i++) {
        float a = i * 0.3927f, d = 0;
        for (j = 1; j <= 6; j++) {
            if (!ray_test(s_my_index, s_fly_veh, s_fly_from, v3(s_fly_from.x + cosf(a) * j * 5, s_fly_from.y + sinf(a) * j * 5, s_fly_from.z + j * 2.5f), 0x0080000Du)) break;
            d = j;
        }
        d += 0.12f * dist2d(v3(s_fly_from.x + cosf(a) * 10, s_fly_from.y + sinf(a) * 10, 0), s_flights[s_fly_k].end);
        if (d > best || i == 0) { best = d; s_fly_out = wrap(a); }
    }
}
static void fly_begin(V3 from, V3 to)
{
    int i, n;
    float m = 45.0f;
    V3 hi;
    s_fly_lo = v3((from.x < to.x ? from.x : to.x) - m, (from.y < to.y ? from.y : to.y) - m, (from.z < to.z ? from.z : to.z) - 25.0f);
    hi = v3((from.x > to.x ? from.x : to.x) + m, (from.y > to.y ? from.y : to.y) + m, (from.z > to.z ? from.z : to.z) + 45.0f);
    s_fly_nx = (int)((hi.x - s_fly_lo.x) / FLY_G) + 1; s_fly_ny = (int)((hi.y - s_fly_lo.y) / FLY_G) + 1; s_fly_nz = (int)((hi.z - s_fly_lo.z) / FLY_G) + 1;
    n = s_fly_nx * s_fly_ny * s_fly_nz;
    if (n > FLY_MAX) { s_fly_nz = FLY_MAX / (s_fly_nx * s_fly_ny); n = s_fly_nx * s_fly_ny * s_fly_nz; }
    if (!s_fly_c) {
        s_fly_c = (float *)malloc(FLY_MAX * sizeof(float)); s_fly_p = (int *)malloc(FLY_MAX * sizeof(int));
        s_fly_heap = (int *)malloc(FLY_MAX * 4 * sizeof(int)); s_fly_shut = (uint8_t *)malloc(FLY_MAX);
    }
    if (n <= 0 || !s_fly_c || !s_fly_p || !s_fly_heap || !s_fly_shut) { s_fly_state = 3; return; }
    for (i = 0; i < n; i++) { s_fly_c[i] = 1e9f; s_fly_p[i] = -1; s_fly_shut[i] = 0; }
    s_fly_hn = s_fly_seen = s_fly_rays = 0; s_fly_from = from; s_fly_to = to; s_fly_bestd = 1e9f; s_fly_end = s_flights[s_fly_k].end;
    i = fly_i(from);
    if (i < 0) { s_fly_state = 3; return; }
    s_fly_c[i] = 0; fly_push(i);
    s_fly_state = 1;
}
/* a place out of sight of the Wraiths the Scarab has to deal with: while they see him they go for him, never to where it shells them, and it waits */
static V3 s_lurk_died[8] = { { 134.0f, -34.0f, 30.0f } }; static int s_lurk_dn = 1;      /* shot down there: over the Brutes' ledge (6 lives of 25 s, 2026-12-29) */
static V3 s_lurk, s_lurk_vp, s_lurk_bad[8]; static int s_lurk_ok, s_lurk_bn, s_lurk_n;
static void hide_look(void)
{
    static const float w[][3] = { { 112, -66, 14 }, { 119, -51, 14 }, { 105, -48, 14 }, { 118, -40, 14 }, { 107, -40, 14 }, { 90, -46, 14 } };
    float b = 1e9f; int x, y, z, i;
    s_lurk_ok = 0; s_lurk_n = 0;
    for (x = -35; x <= 35; x += 7) for (y = -35; y <= 35; y += 7) for (z = -14; z <= 14; z += 7) {
        V3 p = v3(s_lurk_vp.x + x, s_lurk_vp.y + y, s_lurk_vp.z + z); float d = dist3d(p, s_lurk_vp);
        if (p.z < 22.0f || p.z > 58.0f || p.y > p.x * 0.97f - 78.0f + (p.x < 90.0f ? 200.0f : 0.0f)) continue;      /* not out over the last cove */
        if (d >= b || dist2d(p, v3(51.8f, -40.0f, 0)) < 11.0f) continue;
        for (i = 0; i < s_lurk_bn && dist3d(p, s_lurk_bad[i]) > 4.0f; i++) ;
        if (i < s_lurk_bn) continue;
        for (i = 0; i < s_lurk_dn && dist3d(p, s_lurk_died[i]) > 18.0f; i++) ;
        if (i < s_lurk_dn) continue;
        for (i = 0; i < 6; i++) if (ray_test(s_my_index, s_fly_veh, v3(w[i][0], w[i][1], w[i][2]), p, 0x0080000Du)) break;
        if (i < 6) continue;
        for (i = 0; i < 12; i++) if (s_foe_seen[i].t && GetTickCount() - s_foe_seen[i].t < 60000 && dist3d(s_foe_seen[i].at, p) < 45.0f && ray_test(s_my_index, s_fly_veh, v3(s_foe_seen[i].at.x, s_foe_seen[i].at.y, s_foe_seen[i].at.z + 0.6f), p, 0x0080000Du)) break;
        if (i < 12) continue;
        s_lurk_n++;
        if (!fly_tube(p, v3(p.x + 6, p.y, p.z), 3.0f) || !fly_tube(p, v3(p.x - 6, p.y, p.z), 3.0f) || !fly_tube(p, v3(p.x, p.y + 6, p.z), 3.0f) || !fly_tube(p, v3(p.x, p.y - 6, p.z), 3.0f)) continue;
        b = d; s_lurk = p; s_lurk_ok = 1;
    }
}
/* every tick in the campaign: is there a flight here, and is its way known yet */
static void fly_watch(V3 me, DWORD now)
{
    static DWORD bad; static DWORD t0;
    int i;
    s_fly_k = -1;
    for (i = 0; i < (int)(sizeof s_flights / sizeof s_flights[0]); i++)
        if (strstr(s_mem_map, s_flights[i].map) && s_flights[i].part == g_h2_ng_bsp) s_fly_k = i;
    s_fly_k0 = s_fly_k;
    if (s_fly_k < 0) { s_fly_state = 0; return; }
    if (fly_journey() && !s_fly_state && dist3d(me, s_flights[s_fly_k].ledge) < 9.0f) { s_jl_i = 0; s_jl_open = 0; s_jl_life = s_life_t; s_fly_mode = 1; fly_begin(s_flights[s_fly_k].out, v3(s_sway[0][0], s_sway[0][1], s_sway[0][2])); t0 = now; }
    if (!s_fly_state && dist3d(me, s_flights[s_fly_k].ledge) < 9.0f) { s_fly_mode = 0; fly_begin(s_flights[s_fly_k].out, s_flights[s_fly_k].near_); t0 = now; }
    if (s_fly_state == 1) {
        gt_run(fly_look);
        if (s_fly_state == 2) {
            char ln[600]; int w = 0;
            for (i = 0; i < s_fly_n && w < 560; i++) w += snprintf(ln + w, sizeof ln - w, " %.0f,%.0f,%.0f", s_fly_pt[i].x, s_fly_pt[i].y, s_fly_pt[i].z);
            s_fly_wide = s_fly_r; s_fly_r = 5.0f;
            bot_log("[BOT] flight: a way (%.1f clear) of %d points found in %u ms (%d looked at, %d rays):%s\n", s_fly_wide, s_fly_n, now - t0, s_fly_seen, s_fly_rays, ln);
        } else if (s_fly_state == 3 && s_fly_r > 3.0f) { s_fly_r = s_fly_r > 4.0f ? 3.5f : 2.2f; fly_begin(s_fly_from, s_fly_to); }
        else if (s_fly_state == 3) { s_fly_r = 5.0f; bad = now; bot_log("[BOT] flight: no way found (%d looked at, %d rays), nearest %.0f %.0f %.0f, %.0f from the goal\n", s_fly_seen, s_fly_rays, s_fly_best.x, s_fly_best.y, s_fly_best.z, s_fly_bestd); }
    }
    if (s_fly_state == 3 && now - bad > 15000) s_fly_state = 0;
}
/* The Arbiter's second arm: ten on the landing, four of them at guns on its corners: whole shields gone in 3 s to whoever flies in
 * (2026-12-28, 8 deaths). So their number is brought down from the air first: up beside it, at a gunner from 60 to 26 away, off again,
 * and under the landing till the shields are back. Few left: the script sees it too, and its door opens sooner than by the clock. */
static V3 s_lz_at, s_lz_men[16], s_lz_post[24], s_lz_hid[96], s_lz_from; static int s_lz_n, s_lz_ours, s_lz_sees[24], s_lz_posts, s_lz_hids, s_lz_i, s_lz_seen;
static void lz_look(void)      /* the living ones on it */
{
    uint32_t size, hw, data, i; int n = 0, ours = 0;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return;
    for (i = 0; i < hw && n < 16; i++) {
        uint32_t e = data + i * size, o; V3 p;
        if (!MEM16(e) || MEM8(e + 3) != 0 || !(o = MEM32(e + 8)) || MEMF(o + 0xEC) <= 0.0f || o == s_mine_obj) continue;
        p = v3_at(o + 0x64);
        if (fabsf(p.x) > 18.0f || p.y < 118.0f || p.y > 150.0f || p.z < 51.0f || p.z > 59.0f) continue;
        if (!teams_enemy((int16_t)MEM16(s_mine_obj + 0x138), (int16_t)MEM16(o + 0x138))) { ours++; continue; }
        s_lz_men[n++] = v3(p.x, p.y, p.z + 0.2f);
    }
    s_lz_n = n; s_lz_ours = ours;
}
static int lz_sees(V3 a, int k)
{
    V3 m = s_lz_men[k], d = v3(m.x - a.x, m.y - a.y, m.z - a.z); float l = dist3d(a, m);
    return l > 4.0f && ray_test(s_my_index, s_fly_veh, a, v3(m.x - d.x / l * 0.8f, m.y - d.y / l * 0.8f, m.z - d.z / l * 0.8f), 0x0080000Du);
}
static void lz_scan(void)      /* game thread, a slice of the air round the landing each time: from where are some of them seen, from where none */
{
    int c = 0, k;
    for (; s_lz_i < 19 * 20 * 4 && c < 36; s_lz_i++) {
        V3 p = v3(-54.0f + s_lz_i % 19 * 6.0f, 92.0f + s_lz_i / 19 % 20 * 6.0f, 52.0f + s_lz_i / 380 * 7.0f); float near_ = 1e9f; int n = 0;
        for (k = 0; k < s_lz_n; k++) { float d = dist3d(p, s_lz_men[k]); if (d < near_) near_ = d; }
        if (near_ < 34.0f || near_ > 50.0f) continue;
        if (!fly_tube(v3(p.x - 4, p.y, p.z), v3(p.x + 4, p.y, p.z), 3.0f) || !fly_tube(v3(p.x, p.y - 4, p.z), v3(p.x, p.y + 4, p.z), 3.0f)) continue;
        c++;
        for (k = 0; k < s_lz_n; k++) n += lz_sees(p, k);
        if (!n) { if (s_lz_hids < 96) s_lz_hid[s_lz_hids++] = p; }
        else if (s_lz_posts < 24) { s_lz_sees[s_lz_posts] = n; s_lz_post[s_lz_posts++] = p; }
        else { int w = 0; for (k = 1; k < 24; k++) if (s_lz_sees[k] > s_lz_sees[w]) w = k; if (n < s_lz_sees[w]) { s_lz_sees[w] = n; s_lz_post[w] = p; } }
    }
}
static void lz_pick(void)      /* game thread: the one to shoot at from here: seen, a gunner on a corner before the others, then the nearest */
{
    float b = 1e9f; int k;
    s_lz_seen = 0;
    for (k = 0; k < s_lz_n; k++) if (lz_sees(s_lz_from, k)) {
        float d = dist3d(s_lz_from, s_lz_men[k]) + (fabsf(s_lz_men[k].x) > 8.0f ? 0.0f : 12.0f);
        s_lz_seen++; if (d < b) { b = d; s_lz_at = s_lz_men[k]; }
    }
}
static int downs; static DWORD s_fly_rush; static V3 s_lz_to; static int s_lz_clear; static float s_lz_r = 2.6f;
static void lz_line(void) { s_lz_clear = fly_tube(s_lz_from, s_lz_to, s_lz_r); }      /* game thread: straight there? */
/* 0: nothing to do here; else as fly_way, with -1 for 0 and 9 for "along the way found" */
static int lz_siege(V3 vp, DWORD now, V3 *g)
{
    static V3 last, a; static DWORD look, t0, dive_t, said, pick_t; static DWORD scan_t, few_t, have_t; static V3 no[12]; static int no_n; static V3 shut[24]; static int shut_n; static int rest, dive, side, done, runs, have, bad, scan_n;
    int k;
    if (strcmp(s_flights[s_fly_k].map, "04a_gasgiant") || vp.y < 60.0f) return 0;
    if (dist3d(vp, last) > 15.0f) { t0 = 0; rest = dive = done = have = bad = no_n = 0; s_fly_state = 0; look = 0; }      /* put back */
    last = vp;
    if (now - look > 200 || !look) { look = now; lz_look(); }
    if (!t0 && s_lz_ours >= 2 && !s_lz_n) { t0 = now; done = 1; s_fly_state = 0; s_fly_clock = now - s_flights[s_fly_k].hold_ms; bot_log("[BOT] flight: %d of ours on the landing already: down to it\n", s_lz_ours); }      /* their Phantom comes last of all */
    if (!t0) { if (s_lz_n < 4) return 0; t0 = now; s_lz_i = s_lz_posts = s_lz_hids = 0; scan_t = now; scan_n = s_lz_n; bot_log("[BOT] flight: %d on the landing: at them from the air first\n", s_lz_n); }
    if (s_lz_n > 0) few_t = now;      /* thinned out, the script sends four more: none for 3 s, then down */
    if (done == 1 && s_lz_n >= 3 && dist2d(vp, s_flights[s_fly_k].end) > 12.0f) { done = 0; t0 = now - 60000; have = bad = 0; scan_t = 0; bot_log("[BOT] flight: landing: %d of them again: not down yet\n", s_lz_n); }
    if (done) return 0;
    if (!dive && !rest && !have && s_lz_n && now - scan_t > 5000 && (s_lz_n != scan_n || bad >= 3)) { s_lz_i = s_lz_posts = s_lz_hids = 0; scan_t = now; scan_n = s_lz_n; }      /* the places were for those who stood there then */
    if (s_lz_i < 19 * 20 * 4) {
        gt_run(lz_scan); if (s_lz_i < 19 * 20 * 4) { *g = vp; return 3; }
        bot_log("[BOT] flight: landing: %d places to shoot from, %d out of sight, %u ms\n", s_lz_posts, s_lz_hids, now - scan_t);
        for (k = 0; k < s_lz_posts; k += 6) bot_log("[BOT] flight: landing: place %.0f %.0f %.0f sees %d\n", s_lz_post[k].x, s_lz_post[k].y, s_lz_post[k].z, s_lz_sees[k]);
    }
    if (now - few_t > 3000 || (s_lz_n <= 2 && (!s_lz_posts || bad > 11)) || now - t0 > 420000 || bad > 30) { done = now - t0 > 420000 || bad > 30 ? 2 : 1; s_fly_state = 0; s_fly_clock = now - s_flights[s_fly_k].hold_ms; bot_log("[BOT] flight: %d left on the landing after %u s and %d dives: down to it\n", s_lz_n, (now - t0) / 1000, runs); return 0; }
    if (now - said > 5000) { said = now; bot_log("[BOT] flight: landing: %d left, %s, at %.0f %.0f %.0f for %.0f %.0f %.0f, shields %.2f\n", s_lz_n, rest ? "out of sight" : dive ? "at them" : "going round", vp.x, vp.y, vp.z, dive ? s_lz_at.x : a.x, dive ? s_lz_at.y : a.y, dive ? s_lz_at.z : a.z, s_my_sh); }
    if (rest && s_my_sh > 0.95f) { rest = have = 0; }
    if (!s_lz_n && !rest) { *g = vp; return 3; }
    if (!rest && s_my_sh < 0.55f) { rest = 1; dive = have = 0; }
    if (!dive && !rest && now - pick_t > 400) {      /* whoever is seen on the way will do */
        pick_t = now; s_lz_from = vp; s_lz_seen = 0; gt_run(lz_pick);
        if (s_lz_seen && dist3d(vp, s_lz_at) < 56.0f && dist3d(vp, s_lz_at) > 30.0f) { dive = 1; dive_t = now; runs++; bad = 0; bot_log("[BOT] flight: landing: dive %d at %.0f %.0f %.0f from %.0f %.0f %.0f, %d in sight\n", runs, s_lz_at.x, s_lz_at.y, s_lz_at.z, vp.x, vp.y, vp.z, s_lz_seen); }
    }
    if (dive) {
        if (now - pick_t > 400) { pick_t = now; s_lz_from = vp; gt_run(lz_pick); }
        if (!s_lz_seen || dist3d(vp, s_lz_at) < 24.0f || now - dive_t > 10000) { dive = have = 0; s_fly_state = 0; return -1; }
        *g = s_lz_at; s_dive_fire = now; s_fly_end = v3(0, 0, -999.0f);
        return 1;
    }
    if (!have) {      /* the next place: the nearest hidden one, or one to shoot from, another side each time */
        float b = 1e9f, d;
        a = s_flights[s_fly_k].hold;
        if (rest) { for (k = 0; k < s_lz_hids; k++) if ((d = dist3d(vp, s_lz_hid[k])) < b) { b = d; a = s_lz_hid[k]; } }
        else { side++; for (k = 0; k < s_lz_posts; k++) { d = dist3d(vp, s_lz_post[k]) + 8.0f * s_lz_sees[k] + ((k + side) % 3 ? 0.0f : 40.0f); { int m; for (m = 0; m < no_n && m < 12; m++) if (dist3d(no[m], s_lz_post[k]) < 8.0f) d += 300.0f; for (m = 0; m < shut_n && m < 24; m++) if (dist3d(shut[m], s_lz_post[k]) < 8.0f) d += 600.0f; } if (d < b && dist3d(vp, s_lz_post[k]) > 12.0f) { b = d; a = s_lz_post[k]; } } }
        have = 1; have_t = now; s_fly_state = 0;
    }
    if (!rest && now - have_t > 6000 + (DWORD)(dist3d(s_lz_from, a) * 250.0f)) { bot_log("[BOT] flight: landing: %.0f %.0f %.0f not reached, another place\n", a.x, a.y, a.z); no[no_n++ % 12] = a; have = 0; bad++; s_fly_state = 0; return -1; }
    if (dist3d(vp, a) < 7.0f) { if (rest) { *g = a; return 3; } have = 0; bad++; return -1; }
    {
        static DWORD line_t;
        if (now - line_t > 500) { line_t = now; s_lz_from = vp; s_lz_to = a; s_lz_clear = 0; gt_run(lz_line); }
        if (s_lz_clear && dist3d(s_lz_to, a) < 0.1f) { s_fly_state = 0; *g = a; return 1; }
        if (s_fly_state == 2 && s_fly_pos >= s_fly_n - 1 && s_fly_n > 0 && dist3d(vp, s_fly_pt[s_fly_n - 1]) < 7.0f) { *g = a; return 1; }      /* the last point: on to the place itself */
    }
    if (s_fly_state == 3) {
        if (rest) { *g = a; return 3; }
        shut[shut_n++ % 24] = a;      /* no way to it: kept for good, the nearest one was picked again each time (2026-12-29: 3 min in circles before 12 104 52, then down among ten) */
        bot_log("[BOT] flight: landing: no way to %.0f %.0f %.0f, not that one again\n", a.x, a.y, a.z);
        have = 0; bad++; s_fly_state = 0; return -1;
    }
    if (!s_fly_state || dist3d(s_fly_to, a) > 1.0f) { fly_begin(vp, a); return -1; }
    return 9;
}
/* the next point of the flight; 0: none to be had yet (hover) */
static int fly_way(V3 vp, DWORD now, V3 *g)
{
    static DWORD prog_t; static float prog_d; static int prog_pos;
    V3 q;
    int hold, mode;
    if (s_fly_k < 0) return 0;
    if (fly_journey()) {
        static DWORD look_t, said; V3 h;
        if (s_jl_i < 0 || s_jl_life != s_life_t) {      /* put back somewhere: on from the leg it is on */
            float b = 1e9f; int i;
            for (i = 0; i < JL_N; i++) { float d = dist3d(vp, v3(s_sway[i][0], s_sway[i][1], s_sway[i][2])); if (d < b) { b = d; s_jl_i = i; } }
            if (s_jl_i < JL_WAIT) { V3 a = v3(s_sway[s_jl_i][0], s_sway[s_jl_i][1], 0), c = v3(s_sway[s_jl_i + 1][0], s_sway[s_jl_i + 1][1], 0); if ((vp.x - a.x) * (c.x - a.x) + (vp.y - a.y) * (c.y - a.y) > 0) s_jl_i++; }
            if (dist2d(vp, s_flights[s_fly_k].ledge) < 25.0f) s_jl_i = 0;
            s_jl_t0 = now; s_scar_there = 0; s_scar_still = 0; s_scar_at = v3(0, 0, 0);
            s_jl_life = s_life_t; s_jl_open = 0; s_jl_gone = 0; s_fly_state = 0;
            bot_log("[BOT] flight: along the Scarab's way, from leg %d of %d\n", s_jl_i + 1, (int)JL_N);
        }
        if (now - look_t > 1000) {
            look_t = now; scarab_look(now);
            if (door_at(v3(14.1f, 153.8f, 24.6f)) >= 0) s_jl_gone = 0; else if (!s_jl_gone) { s_jl_gone = now; bot_log("[BOT] flight: the control room's door is gone\n"); }
        }
        if (!s_jl_open && s_jl_gone && now - s_jl_gone > 30000 && s_jl_i >= JL_WAIT) { s_jl_open = 1; s_fly_state = 0; bot_log("[BOT] flight: the Scarab has done with the door: down to the ledge\n"); }
        mode = !s_jl_open; hold = mode;
        if (mode != s_fly_mode) { s_fly_mode = mode; s_fly_state = 0; }
        static int dive, side, runs; static DWORD dive_t, rest_t;
        static const float st[4][3] = { { 80, -40, 38 }, { 86, -45, 34 }, { 92, -42, 40 }, { 98, -36, 34 } };      /* never from over the Brutes' ledge (130, -36) */
        if (rest_t && s_my_sh > 0.95f) rest_t = 0;
        if (hold && s_wz_n && s_scar_at.y < 0.0f && (now - s_jl_t0 > 25000 || (s_wz_n == 1 && s_wz_hp < 0.4f)) && !rest_t) {      /* the Scarab shoots past the last of them for ever: down on it, over it and away, and from the other side again */
            if (s_my_sh < 0.35f) { rest_t = now; dive = 0; s_fly_state = 0; s_lurk_ok = 0; bot_log("[BOT] flight: hurt: out of their sight for a while\n"); }
            else if (!dive) {
                V3 a = v3(st[side][0], st[side][1], st[side][2]);
                if (dist3d(vp, a) < 9.0f || s_fly_state == 3) {
                    s_dive_at = vp; s_dive_see = 0; gt_run(dive_ray);
                    if (s_dive_see && dist3d(vp, s_wz_at) < 60.0f) { dive = 1; dive_t = now; runs++; bot_log("[BOT] flight: dive %d at the Wraith at %.0f %.0f %.0f (body %.2f, %d left) from %.0f %.0f %.0f, shields %.2f\n", runs, s_wz_at.x, s_wz_at.y, s_wz_at.z, s_wz_hp, s_wz_n, vp.x, vp.y, vp.z, s_my_sh); }
                    else side = (side + 1) & 3;
                    s_fly_state = 0;
                } else {
                    if (!s_fly_state || dist3d(s_fly_to, a) > 1.0f) { fly_begin(vp, a); prog_t = 0; return 0; }
                    goto on;
                }
            }
            if (dive) {
                if (dist3d(vp, s_wz_at) < 15.0f || vp.z < s_wz_at.z + 6.0f || now - dive_t > 14000) { dive = 0; side = side < 2 ? side ^ 1 : side == 2 ? 1 : 0; s_fly_state = 0; return 0; }
                *g = s_wz_at; s_dive_fire = now; s_fly_end = v3(0, 0, -999.0f);
                return 1;
            }
            return 0;
        } else dive = 0;
        if (hold && !s_scar_there && !s_jl_gone && s_jl_i < JL_WAIT - 2 && now - s_jl_t0 < 420000) {      /* out of sight till the Scarab stands before the door */
            static DWORD tried, life; static int lurk_near;
            static int nw; if (life != s_jl_life && life && s_lurk_ok && s_lurk_dn < 8 && lurk_near) { s_lurk_died[s_lurk_dn++] = s_lurk; bot_log("[BOT] flight: shot down at the hiding place %.0f %.0f %.0f: another from now on\n", s_lurk.x, s_lurk.y, s_lurk.z); }
            lurk_near = 0;
            if (life != s_jl_life || nw != !s_wz_n) { life = s_jl_life; nw = !s_wz_n; s_lurk_ok = 0; s_lurk_bn = 0; tried = 0; }
            if (!s_lurk_ok && now - tried > 4000) {
                tried = now; s_lurk_vp = vp; if (!s_wz_n && s_scar_at.y < 5.0f && s_lurk_bn == 0) { s_lurk = v3(86.0f, -45.0f, 42.0f); s_lurk_ok = 1; } else if (s_lurk_bn == 0) { s_lurk = v3(s_sway[0][0], s_sway[0][1], s_sway[0][2]); s_lurk_ok = 1; }      /* far back over where the Scarab starts: the hidden places near the Wraiths are over the Brutes' ledge or shut in by rock (20 lives, 2026-12-29) */
                else gt_run(hide_look);
                bot_log("[BOT] flight: a place out of the Wraiths' sight: %s %.0f %.0f %.0f (of %d hidden ones)\n", s_lurk_ok ? "at" : "none", s_lurk.x, s_lurk.y, s_lurk.z, s_lurk_n);
                s_fly_state = 0;
            }
            if (s_lurk_ok) {
                lurk_near = dist3d(vp, s_lurk) < 14.0f;
                if (dist3d(vp, s_lurk) < 7.0f) { *g = s_lurk; return 3; }
                if (s_fly_state == 3) { bot_log("[BOT] flight: no way to that place\n"); if (s_lurk_bn < 8) s_lurk_bad[s_lurk_bn++] = s_lurk; s_lurk_ok = 0; s_fly_state = 0; tried = 0; return 0; }
                if (!s_fly_state || dist3d(s_fly_to, s_lurk) > 1.0f) { fly_begin(vp, s_lurk); prog_t = 0; return 0; }
                goto on;
            }
        }
        if (hold) {
            h = v3(s_sway[s_jl_i][0], s_sway[s_jl_i][1], s_sway[s_jl_i][2]);
            if (dist3d(vp, h) < 13.0f || s_fly_state == 3) {
                if (s_fly_state == 3) bot_log("[BOT] flight: no way to leg %d: on to the next\n", s_jl_i + 1);
                {
                    int go = s_scar_there || s_jl_gone || now - s_jl_t0 > 420000 || s_jl_i >= JL_WAIT;
                    static int was_go; if (go != was_go) { was_go = go; bot_log("[BOT] flight: %s\n", go ? "the Scarab stands before the door: round to it" : "waiting at the quiet end till the Scarab is there"); }
                    if (go) s_jl_i = s_jl_i + 1 < JL_N ? s_jl_i + 1 : JL_WAIT;
                    else s_jl_i = s_jl_i > 0 ? s_jl_i - 1 : 1;
                }
                s_fly_state = 0;
                h = v3(s_sway[s_jl_i][0], s_sway[s_jl_i][1], s_sway[s_jl_i][2]);
            }
            if (now - said > 5000) { said = now; bot_log("[BOT] flight: leg %d of %d at %.0f %.0f %.0f, %.0f away, door %s\n", s_jl_i + 1, (int)JL_N, h.x, h.y, h.z, dist3d(vp, h), s_jl_gone ? "gone" : "there"); }
            if (!s_fly_state) { fly_begin(vp, h); prog_t = 0; return 0; }
            goto on;
        }
    } else {
        V3 b0 = s_flights[s_fly_k].b0, b1 = s_flights[s_fly_k].b1;
        /* SCRIPT (arm_02_entry_win): the level is won as soon as he is in vol_04a_game_won (x -2.9..2.8, y 124.8..136.7, z 53.9..57.5); nobody on the landing has to die, nothing has to open. No free line into it for a Banshee (576 tried, 22:28:02), so: down beside it at once and the last 6 on foot. With the crew alive three landings; after that the siege from the air as before */
        static DWORD dlife = 1; static int was_near;
        if (!strcmp(s_flights[s_fly_k].map, "04a_gasgiant")) {
            int nr = dist2d(vp, s_flights[s_fly_k].end) < 40.0f;
            if (dlife != s_life_t || (was_near && dist2d(vp, s_flights[s_fly_k].end) > 90.0f)) { if (was_near) { downs++; bot_log("[BOT] flight: landing among them failed (%d)\n", downs); } dlife = s_life_t; was_near = 0; }
            if (nr) was_near = 1;
            if (downs < 5) s_fly_clock = now -  s_flights[s_fly_k].hold_ms - 1;
        }
        int lz = !strcmp(s_flights[s_fly_k].map, "04a_gasgiant") && downs < 5 ? 0 : lz_siege(vp, now, g);
        if (lz) { if (s_fly_mode != 2) { s_fly_mode = 2; prog_t = 0; } if (lz < 0) { prog_t = 0; return 0; } if (lz == 9) goto on; return lz; }
        int atonce = !strcmp(s_flights[s_fly_k].map, "04a_gasgiant") && downs < 5;      /* the clock set back above was thrown away in a life younger than 330 s: to and fro below the landing (03:00:23-03:01:24) */
        if (s_fly_clock && s_life_t > s_fly_clock && !atonce) s_fly_clock = 0;
        if (!s_fly_clock && vp.x > b0.x && vp.x < b1.x && vp.y > b0.y && vp.y < b1.y && vp.z > b0.z && vp.z < b1.z) {
            s_fly_clock = now;
            bot_log("[BOT] flight: the way in opens %u s from now at the latest: holding till then\n", s_flights[s_fly_k].hold_ms / 1000);
        }
        hold = !atonce && s_fly_clock && now - s_fly_clock < s_flights[s_fly_k].hold_ms; mode = hold;
        if (mode != s_fly_mode) { s_fly_mode = mode; s_fly_state = 0; }
        if (hold && dist3d(vp, s_flights[s_fly_k].hold) < 9.0f) { *g = s_flights[s_fly_k].hold; return 3; }
        if (hold) {
            if (!s_fly_state) { fly_begin(vp, s_flights[s_fly_k].hold); prog_t = 0; return 0; }
            goto on;
        }
    }
    if (s_fly_k >= 0 && !strcmp(s_flights[s_fly_k].map, "04a_gasgiant") && dist2d(vp, s_flights[s_fly_k].end) < 58.0f && vp.z > 50.0f) {
        /* the allies' Phantom stands over the middle once the crew is dead: in from the side, onto the outer half, from 28 out so that it is not too steep */
        static int in; static DWORD in_t, line_t; float sg = vp.x >= 0 ? 1.0f : -1.0f;
        V3 e = s_flights[s_fly_k].end, l = v3(8.0f * sg, e.y, e.z), st = v3((downs < 5 ? 43.0f : 28.0f) * sg, e.y, e.z + (downs < 5 ? 9.5f : 6.5f));      /* past a living crew: turned in far out, then boosting (22:36:23, 22:37:17: shot down at 17 and 19 away, slow) */
        if (in && (now - in_t > 9000 || dist2d(vp, l) > 46.0f)) in = 0;
        if (!in && dist3d(vp, st) < 6.0f) { in = 1; in_t = now; bot_log("[BOT] flight: in from the side, from %.0f %.0f %.0f\n", vp.x, vp.y, vp.z); }
        if (in) { s_fly_end = l; *g = l; s_fly_rush = downs < 5 ? now : 0; return 2; }
        if (now - line_t > 500) { line_t = now; s_lz_from = vp; s_lz_to = st; s_lz_clear = 0; gt_run(lz_line); }
        if (s_lz_clear && dist3d(s_lz_to, st) < 0.1f) { s_fly_end = l; s_fly_state = 0; *g = st; return 1; }
    }
    if ((s_fly_state == 2 && dist3d(vp, s_fly_end) < 9.0f && vp.z > s_fly_end.z - 1.0f) || (s_fly_state == 2 && s_fly_pos == s_fly_n - 1 && dist3d(vp, s_fly_pt[s_fly_n - 1]) < 6.0f)) { *g = s_fly_end; return 2; }
    if (!fly_stay() && dist2d(vp, s_flights[s_fly_k].end) < 15.0f && vp.z > s_flights[s_fly_k].end.z - 2.8f) {      /* over the landing: down to it */
        s_fly_end = s_flights[s_fly_k].end;
        if (!fly_journey() && fabsf(vp.x - s_fly_end.x) < 9.0f) s_fly_end.x = vp.x;
        *g = s_fly_end; return 2;
    }
    if (fly_stay()) {      /* the marker in front: the path is done, straight through it, no turning back for a point it passed */
        static DWORD in_t; V3 e = s_flights[s_fly_k].end;
        if (vp.x > e.x - 45.0f && vp.x < e.x + 10.0f && fabsf(vp.y - e.y) < 26.0f && fabsf(vp.z - e.z) < 16.0f) {
            if (now - in_t > 5000) bot_log("[BOT] flight: the marker is ahead: straight through it, from %.1f %.1f %.1f\n", vp.x, vp.y, vp.z);
            in_t = now;
            s_fly_end = e;
            *g = v3(e.x + 7.0f, e.y + (vp.y - e.y) * 0.3f, e.z);
            if (vp.x > e.x - 22.0f && (vp.z > e.z + 5.0f || vp.z < e.z - 5.0f)) *g = v3(e.x - 32.0f, e.y, e.z);      /* above or below the opening: back out and at it again */
            return 2;
        }
    }
    if (!s_fly_state) { fly_begin(vp, s_flights[s_fly_k].near_); prog_t = 0; return 0; }
on:
    if (s_fly_state != 2) return 0;
    while (s_fly_pos < s_fly_n - 1 && dist3d(vp, s_fly_pt[s_fly_pos]) < 7.0f) s_fly_pos++;
    if (s_fly_pos + 1 < s_fly_n) {      /* past it already */
        V3 a = s_fly_pt[s_fly_pos], b = s_fly_pt[s_fly_pos + 1];
        if (dist3d(vp, b) < dist3d(a, b) && dist3d(vp, a) < 14.0f) s_fly_pos++;
    }
    q = s_fly_pt[s_fly_pos];
    if (!prog_t || prog_pos != s_fly_pos || dist3d(vp, q) < prog_d - 2.0f) { prog_t = now; prog_pos = s_fly_pos; prog_d = dist3d(vp, q); }
    else if (now - prog_t > 9000) { bot_log("[BOT] flight: no nearer to point %d in 9 s: a new way from here\n", s_fly_pos); s_fly_state = 0; prog_t = 0; return 0; }
    if (dist3d(vp, q) > 14.0f) {      /* along the line between the points, not just toward the next one */
        V3 a = s_fly_pos ? s_fly_pt[s_fly_pos - 1] : s_fly_from, d = v3(q.x - a.x, q.y - a.y, q.z - a.z);
        float l2 = d.x * d.x + d.y * d.y + d.z * d.z, u = l2 > 1 ? ((vp.x - a.x) * d.x + (vp.y - a.y) * d.y + (vp.z - a.z) * d.z) / l2 + (fly_journey() ? 18.0f : 12.0f) / sqrtf(l2) : 1.0f;
        if (u < 0) u = 0; if (u > 1) u = 1;
        q = v3(a.x + d.x * u, a.y + d.y * u, a.z + d.z * u);
    }
    *g = q;
    return 1;
}
