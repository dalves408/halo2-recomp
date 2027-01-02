/* h2_story.inc (in h2_bot.c): the way through a campaign level for a bot alone in it (2026-12-25). A level's squads are
 * listed in the order of its story (1st_, atr2_, bay1_ ... on Cairo Station, e1_ ... e13_ on Outskirts), and each has the
 * place it starts at: those places, group by group, are the way. Walked on the floor map; a place it can't get to yet
 * (a shut door, the next part of the level) is approached as near as the floor goes, and then the floor it has not
 * seen yet is walked, nearest to that place first, which finds the doors, lifts and triggers. */
#define STORY_MAX 400
typedef struct { V3 at; int g, part; uint8_t done, fails, cross; DWORD retry; char nm[28]; } Story;    /* retry: not before then (a shut door on the way) */
static Story s_st[STORY_MAX];
static int s_st_n, s_st_groups, s_st_g;

/* the boxes that load the next part of the level (scenario +0x130, 14 bytes: trigger volume, part from, part to; the volumes
 * +0x108, 68 bytes: forward +12, corner +36, size +48): when the places left can't be reached, on to a part it has not been in */
static struct { V3 at; int from, to; DWORD retry; } s_sw[16];
static int s_sw_n;
static uint32_t s_sw_been;      /* the parts it has been in, one bit each */
static void story_switches(uint32_t d)
{
    uint32_t n = MEM32(d + 0x130), q = MEM32(d + 0x134), vn = MEM32(d + 0x108), v = MEM32(d + 0x10C), i;
    s_sw_n = 0;
    for (i = 0; q && v && i < n && i < 64 && s_sw_n < 16; i++) {
        int tv = (int16_t)MEM16(q + i * 14);
        uint32_t e = v + tv * 68;
        float fx, fy, hx, hy;
        if (tv < 0 || (uint32_t)tv >= vn) continue;
        fx = MEMF(e + 12); fy = MEMF(e + 16); hx = MEMF(e + 48) * 0.5f; hy = MEMF(e + 52) * 0.5f;
        s_sw[s_sw_n].at = v3(MEMF(e + 36) + fx * hx - fy * hy, MEMF(e + 40) + fy * hx + fx * hy, MEMF(e + 44) + 0.1f);
        s_sw[s_sw_n].from = (int16_t)MEM16(q + i * 14 + 2); s_sw[s_sw_n].to = (int16_t)MEM16(q + i * 14 + 4); s_sw[s_sw_n].retry = 0;
        bot_log("[BOT] story: part %d to part %d of the level at %.1f %.1f %.1f\n", s_sw[s_sw_n].from, s_sw[s_sw_n].to, s_sw[s_sw_n].at.x, s_sw[s_sw_n].at.y, s_sw[s_sw_n].at.z);
        s_sw_n++;
    }
}

/* the part of the level (bsp) a squad is in: its zone's (squad +0x38 -> scenario +0x168, 56 bytes, bsp +36), or that of the
 * zone named like its group (e12_... -> e12_tunnel). Without it he went looking for the tunnel's squads over the sea bed */
static int story_part(uint32_t d, uint32_t e, const char *pre)
{
    uint32_t n = MEM32(d + 0x168), q = MEM32(d + 0x16C), i, l = (uint32_t)strlen(pre), k;
    int z = (int16_t)MEM16(e + 0x38);
    if (!q || n > 200) return -1;
    if (z < 0 || (uint32_t)z >= n)
        for (z = -1, i = 0; i < n && z < 0; i++) {
            for (k = 0; k < l && (char)MEM8(q + i * 56 + k) == pre[k]; k++);
            if (k == l && ((char)MEM8(q + i * 56 + k) == '_' || !MEM8(q + i * 56 + k))) z = (int)i;
        }
    if (z < 0 || !(MEM32(q + z * 56 + 32) & 1)) return -1;
    z = (int16_t)MEM16(q + z * 56 + 36);
    return z >= 0 && z < 32 ? z : -1;
}
/* Uprising's building (part 1) from its far end on: the way back out at the start is not a way forward */
static int cliffs_in(void) { return g_h2_ng_bsp == 1 && strstr(s_mem_map, "08a_deltacliffs") != NULL; }
static int st_here(int k)
{
    if (s_st[k].part < 0 || g_h2_ng_bsp < 0 || s_st[k].part == g_h2_ng_bsp) return 1;
    return cliffs_in() && s_st[k].at.x > 120.0f && ng_near(s_st[k].at, 1.0f, 0.8f) >= 0;      /* its squad belongs outside, but it stands in here */
}
/* the way out of this part towards the one that place is in: -1 none known */
static int st_door(int k)
{
    int s;
    for (s = 0; s < s_sw_n; s++) if (s_sw[s].from == g_h2_ng_bsp && s_sw[s].to == s_st[k].part && !(cliffs_in() && s_sw[s].at.x < 120.0f)) return s;
    return -1;
}

static uint8_t *s_st_seen, *s_st_reach;     /* by floor point: been near it; can be walked to from here */
static int *s_st_q;

/* the group it got to, kept in bot_memory\_story.txt: a game loaded from a checkpoint goes on from there. A level started
 * from the beginning (near the first point walked) starts at group 1 */
static void story_file(char *out, size_t n)
{
    char dir[MAX_PATH];
    bot_path(dir, sizeof dir, "bot_memory");
    CreateDirectoryA(dir, NULL);
    snprintf(out, n, "%s\\_story.txt", dir);
}
static void story_keep(V3 me)       /* on every step: written when the group changes */
{
    static char map[64];
    static int g = -1;
    static uint32_t been;
    char path[MAX_PATH];
    FILE *f;
    if (g_h2_ng_bsp >= 0 && g_h2_ng_bsp < 32) s_sw_been |= 1u << g_h2_ng_bsp;
    if (!s_st_n || (g == s_st_g && been == s_sw_been && !strcmp(map, s_mem_map))) return;
    g = s_st_g; been = s_sw_been; snprintf(map, sizeof map, "%s", s_mem_map);
    story_file(path, sizeof path);
    if ((f = fopen(path, "w"))) { fprintf(f, "%s %d %.1f %.1f %.1f %u\n", map, g, me.x, me.y, me.z, been); fclose(f); }
}
static DWORD s_ckp_back;      /* h2_ckpt.inc */
static int s_res_g = -1; static uint32_t s_res_been;      /* the group the story file named at the load */
static void story_resume(V3 me)
{
    char path[MAX_PATH], m[64];
    int g = 0;
    unsigned been = 0;
    float x, y, z;
    FILE *f;
    s_sw_been = 0; s_res_g = -1;
    story_file(path, sizeof path);
    if (!(f = fopen(path, "r"))) return;
    if (fscanf(f, "%63s %d %f %f %f %u", m, &g, &x, &y, &z, &been) >= 2 && !strcmp(m, s_mem_map) && g > 0 && g < s_st_groups && s_prog_n > 0 && dist3d(me, prog_v(0)) > 12.0f) {
        if (flood_drive() && g_h2_ng_bsp >= 0 && g_h2_ng_bsp < 8) {      /* started over: this level's parts come in order, so no stage of a later part than this one */
            int k, was = g;
            for (; g > 0; g--) {
                int part = 0;
                for (k = 0; k < s_st_n; k++) if (s_st[k].g <= g && s_st[k].g > 0 && s_st[k].part >= 0 && s_st[k].part > part && s_st[k].part < 3) part = s_st[k].part;
                if (part <= g_h2_ng_bsp) break;
            }
            if (g != was) { been = (2u << g_h2_ng_bsp) - 1; bot_log("[BOT] story: the level was started over: not group %d\n", was + 1); }
        }
        s_st_g = g; s_sw_been = been; s_res_g = g; s_res_been = been;
        s_solo_load_t = GetTickCount();
        bot_log("[BOT] story: a game loaded in the middle: on from group %d of %d\n", g + 1, s_st_groups);
    }
    fclose(f);
}
/* ---- the game's own save places (2026-12-25): the boxes its scripts wait for ahead of a game_save, by number (scenario +0x108), in
 * the order they come. Metropolis' park: 14 deaths, one of them after six good minutes 10 units short of the next save. So when a
 * fight gets nowhere (a minute round one place; 25 s where it died before) and its shields are full, it runs for the next one,
 * shooting on the way; not there when the shields are gone: back to fighting from cover, and again later. ---- */
/* stage of the level (its squads' e-number, 0: not numbered) * 100000 + save (one save can have several boxes) * 1000 + box */
static const struct { const char *map; int v[48]; } s_save_tab[] = {
    { "01b_spacestation", { 1047, -1 } },
    { "03a_oldmombasa", { 101091, 202067, 202068, 303015, 303016, 404018, 505116, 506022, 507023, 507130, 608031, 609028, 609029, 609030, 710037, 811041, 912047, 1013131, 1013050, 1114051, 1215056, 1216096, 1217058, 1218098, 1219053, 1320084, -1 } },
    { "03b_newmombasa", { 1501009, 1602013, 1603015, 1704017, 1705073, 1706069, 1807020, 1908021, 1908090, 2009024, 2110025, 2311061, 2312089, -1 } },
    { "04a_gasgiant", { 1009, 2010, 3011, 4014, 5024, 5025, 5027, 5026, 6037, 7048, 8056, 9054, 10058, 11065, 12066, 13069, -1 } },
    { "04b_floodlab", { 1016, 2019, 3020, 4021, 5022, 6029, 7027, 8024, 9032, 10121, 11048, 12050, 13057, 14066, 15068, 15070, 16067, 17076, 18079, 18078, 18081, 18080, 18073, 19074, 20083, -1 } },
    { "05a_deltaapproach", { 1009, 2008, 3014, 4015, 5016, 6023, 7041, 8043, 9047, 10048, 11049, 12050, 13051, 14052, 15053, 16083, 17075, 17076, 18068, 19089, 20093, 21095, 22099, 23106, -1 } },
    { "05b_deltatowers", { 1013, 1014, 1015, 1016, 2017, 2019, 3018, 4020, 4022, 5023, 6027, 7032, 8037, 9038, 10058, 11059, 12060, 13062, 14068, 15069, 16070, 17071, 18073, 19080, 20081, 21082, -1 } },
    { "06a_sentinelwalls", { 1002, 2003, 3023, 4004, 5005, 6033, 7034, 8035, 9007, 10036, 11037, 12038, 13039, 14040, 15008, 16041, 17043, 18044, 19045, 20009, 21051, 22052, 23053, 24054, 25055, 26010, 27011, 28057, 29012, 30058, 31059, 32013, -1 } },
    { "06b_floodzone", { 1031, 2032, 3066, 4034, 5036, 6016, 7008, 8009, 9010, 10011, 11012, 12038, 13039, 14037, 15040, 16073, 17075, 18042, 19045, 20043, 21044, 22046, 23017, 2624026, -1 } },
    { "07a_highcharity", { 1080, 2042, 3011, 4044, 5046, 6089, 7095, 8097, 9000, 9126, 10112, 11113, 12014, 13116, 14117, 15118, 16108, 17109, 18077, 19076, 20074, 21075, 22047, -1 } },
    { "07b_forerunnership", { 101005, 502019, 603027, 704036, 905043, 906037, 1007051, 1008050, 1009046, 1210054, -1 } },
    { "08a_deltacliffs", { 201051, 302013, 403017, 404066, 505020, 606022, 707025, 707050, 808026, 909064, 910042, 911027, 1012069, 1013034, 1013048, 1014033, -1 } },
    { "08b_deltacontrol", { 201048, 302019, 403020, 504027, 605033, 706037, 907058, 1108045, -1 } },
};
static DWORD s_st_riding;      /* in a vehicle: driving past a place counts (2026-12-25: back 95 for one passed 5 away) */
static short s_sv[48], s_sv_g[48], s_sv_e[48];
static int s_sv_n, s_sv_hi = -1;      /* how far it has got in that list */
static DWORD s_siege_t;    /* the stage's vehicles are still about: its doors stay shut, no run past them */
static int s_push_hard;    /* this run isn't broken off for lost shields: stopping there is worse */
static float s_push_d;     /* how far it was at the start */
static int s_st_skip;      /* the story moved on: pick the next place afresh */
static float s_my_sh, s_my_body;      /* its shields and body, set on every step */
static float s_box_m;      /* this far inside, not on its edge */
static int box_in(int tv, V3 p)
{
    uint32_t d = ob_scnr(), e;
    V3 r, f, u, l, x;
    float a, b, c;
    if (!d || tv < 0 || (uint32_t)tv >= MEM32(d + 0x108) || !MEM32(d + 0x10C)) return 0;
    e = MEM32(d + 0x10C) + tv * 68;
    f = v3_at(e + 12); u = v3_at(e + 24); r = v3_at(e + 36); x = v3_at(e + 48);
    l = v3(u.y * f.z - u.z * f.y, u.z * f.x - u.x * f.z, u.x * f.y - u.y * f.x);
    p.x -= r.x; p.y -= r.y; p.z -= r.z;
    a = p.x * f.x + p.y * f.y + p.z * f.z; b = p.x * l.x + p.y * l.y + p.z * l.z; c = p.x * u.x + p.y * u.y + p.z * u.z;
    if (s_box_m > 0.0f && ((x.x > 2.6f * s_box_m && (a < s_box_m || a > x.x - s_box_m)) || (x.y > 2.6f * s_box_m && (b < s_box_m || b > x.y - s_box_m)))) return 0;
    return a >= 0 && a <= x.x && b >= 0 && b <= x.y && c >= 0 && c <= x.z;
}
static void save_load(void)
{
    int i;
    s_sv_n = 0; s_sv_hi = -1; s_push_t = 0;
    for (i = 0; i < (int)(sizeof s_save_tab / sizeof *s_save_tab); i++)
        if (strstr(s_mem_map, s_save_tab[i].map)) while (s_sv_n < 48 && s_save_tab[i].v[s_sv_n] >= 0) { int v = s_save_tab[i].v[s_sv_n]; s_sv[s_sv_n] = (short)(v % 1000); s_sv_g[s_sv_n] = (short)(v / 1000 % 100); s_sv_e[s_sv_n] = (short)(v / 100000); s_sv_n++; }
}
static int story_flood(int a);
static int now_riding(void) { return GetTickCount() - s_st_riding < 500; }
/* the nearest floor in one of the next three save boxes, 120 or less away and walkable */
static DWORD s_sv_ran_t;
static int s_sv_ran, s_sv_ran_hi = -1, s_sv_last = -1;      /* ran to this one and it did not save (they are too near): the one after it */
static float door_open(V3 at);
static int yard_brutes(void); static int s_walk_out;
static DWORD s_hh_t;
/* The Arbiter's hangar: the way on is a door under the lift, shut until its waves are beaten (2026-12-28: 6 deaths against it) */
static int hangar_shut(V3 me)
{
    static DWORD t; static int v; DWORD now = GetTickCount();
    if (!s_solo || g_h2_ng_bsp != 3 || me.z < 39.0f || me.z > 62.0f || !strstr(s_mem_map, "04a_gasgiant")) return 0;
    if (now - t > 500) {      /* it opens by itself when he comes near, once the waves are beaten: shut before the big door's panel, or when he stood at it and it stayed shut */
        static DWORD at_t, shut_t; float o = door_open(v3(125.4f, 0.0f, 40.8f)), big = door_open(v3(150.2f, 0.0f, 43.8f));
        t = now;
        if (dist2d(me, v3(125.6f, 0.0f, 0.0f)) > 1.3f || me.z > 41.5f || o >= 0.3f) at_t = now;
        if (o >= 0.3f) shut_t = 0; else if (now - at_t > 2500) shut_t = now;
        v = o >= 0.0f && o < 0.3f && ((big >= 0.0f && big < 0.3f) || (shut_t && now - shut_t < 45000));
        { static int was = -1; if (v != was) { was = v; bot_log("[BOT] story: the hangar's way out: %s (door %.2f, big door %.2f)\n", v ? "shut" : "open or not tried", o, big); } }
    }
    return v;
}
/* back in it with the big door open: at once, unseen and with whole shields, out by the door under the lift and down round two corners
 * (2026-12-28: every 20 s a death among six of them, 8 from the door) */
static int s_hl_n; static DWORD s_hl_t;      /* how many stand in that doorway and behind it */
static int hangar_lane(DWORD now) { return now - s_hl_t < 1500 ? s_hl_n : 0; }
/* living enemies in a ball, by the objects: foes_at's list leaves out those not awake yet */
static int foes_obj(V3 mid, float rad)
{
    uint32_t size, hw, data, i; int n = 0;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return 0;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj;
        if (!MEM16(e) || MEM8(e + 3) != 0 || !(obj = MEM32(e + 8)) || (MEMF(obj + 0xEC) <= 0.0f && MEMF(obj + 0xF0) <= 0.0f)) continue;
        if (dist3d(v3_at(obj + 0x30), mid) < rad && teams_enemy((int16_t)MEM16(s_mine_obj + 0x138), (int16_t)MEM16(obj + 0x138))) n++;
    }
    return n;
}
/* on its lower deck with both doors open (2026-12-28: three or four in the doorway, six on the deck above who jump down after 8 s) */
static int hangar_done(V3 me, DWORD now)
{
    static DWORD look; static int was = -1;
    if (!s_solo || g_h2_ng_bsp != 3 || me.z < 39.0f || me.z > 44.0f || me.x < 126.0f || !strstr(s_mem_map, "04a_gasgiant")) return 0;
    if (hangar_shut(me) || door_open(v3(150.2f, 0.0f, 43.8f)) < 0.3f) return 0;
    if (now - look > 300) {
        look = s_hl_t = now; s_hl_n = foes_obj(v3(123.0f, 0.0f, 39.6f), 6.5f);
        if (s_hl_n != was) { was = s_hl_n; bot_log("[BOT] story: the hangar: %d in the way out\n", s_hl_n); }
    }
    return 1;
}
static int hangar_rods(DWORD now)      /* still at it from there: rods left, or time for the first gun */
{
    int rods = kind_has(s_mine_obj, "flak_cannon") && now - s_rods_t < 2500 && foes_obj(v3_at(s_mine_obj + 0x30), 16.0f) > 0;
    return now - s_life_t < 45000 && (rods || (s_hl_n > 1 && now - s_life_t < 9000));
}
static int hangar_out(V3 me, DWORD now)
{
    static DWORD went; int a;
    if (!hangar_done(me, now) || hangar_rods(now) || s_my_sh < 0.6f || (went && now - went < 15000 && went > s_life_t) || (a = ng_near(v3(126.5f, -8.5f, 35.5f), 1.5f, 1.0f)) < 0) return 0;
    went = now; s_push_at = ng_v(a);
    return 1;
}
/* its fight: from the corridor behind the lift, a wall between him and the hangar, two openings at its ends (2026-12-28: 15 deaths in the
 * open at the lift's foot, 15 s each; Sentinels and Heretics shoot each other meanwhile). Out again once few are left or after a while */
static int hangar_hold(V3 me, DWORD now, V3 *g)
{
    static const V3 spot = { 119.5f, 0.0f, 42.3f }; static DWORD life, in_t, off_t, said; int a, foes = s_visible_t && now - s_visible_t < (s_near_n >= 3 ? 20000u : 6000u);      /* behind the wall he sees nobody: that is no reason to walk out into five of them (2026-12-29: 3 deaths, 7 to 20 from the corridor) */
    if (hangar_done(me, now) && hangar_rods(now)) {      /* the rod gun by his feet, and rods into the doorway from there */
        s_hh_t = now; s_push_t = 0; s_dash = 0; *g = me;
        return 1;
    }
    if (!hangar_shut(me) || me.z > 46.0f) return 0;
    if (life != s_life_t) { life = s_life_t; in_t = 0; off_t = 0; }
    if (in_t && all_empty(s_mine_obj)) { in_t = 0; off_t = now; bot_log("[BOT] story: the hangar: nothing left to shoot with: out for a gun\n"); return 0; }
    if (all_empty(s_mine_obj)) return 0;
    if (off_t && now - off_t < 20000 && s_my_sh > 0.4f) return 0;
    if (dist2d(me, spot) > 14.0f && s_my_sh > 0.4f) return 0;
    if (!(foes && (s_near_n >= 3 || s_my_sh < 0.5f)) && s_my_sh > 0.9f) { if (in_t) { in_t = 0; off_t = now; } return 0; }
    if (!in_t) { in_t = now; bot_log("[BOT] story: the hangar: fighting from the corridor behind the lift (%d near)\n", s_near_n); }
    if (now - in_t > 90000 && s_my_sh > 0.9f) { in_t = 0; off_t = now; bot_log("[BOT] story: the hangar: out of the corridor again\n"); return 0; }
    if ((a = ng_near(spot, 1.5f, 1.0f)) < 0) return 0;
    s_hh_t = now; s_push_t = 0; s_dash = 0;
    *g = dist2d(me, spot) < 0.9f ? me : ng_v(a);
    if (now - said > 15000) { said = now; bot_log("[BOT] story: the hangar: %.1f from the corridor, %d near\n", dist2d(me, spot), s_near_n); }
    return 1;
}
/* under the hangar the game saved in the middle of twelve of them: back round the corner to the corridor he came by, where they come
 * a few at a time (2026-12-28: 20 deaths in there, 12 s each; the life fought from that corridor went on for five minutes) */
static int under_hold(V3 me, DWORD now, V3 *g)
{
    static DWORD life = 1, on, at_t, look, off_t; static int left;
    int a;
    if (!s_solo || !strstr(s_mem_map, "04a_gasgiant") || me.x < 116.0f || me.x > 149.0f || fabsf(me.y) > 12.0f || me.z < 34.5f || me.z > 38.4f || now - s_gate_run < 1500 /* on the run through: it turned him round 20 from the end (21:29:27, 21:30:24, 2026-12-31) */) { on = 0; return 0; }
    if (now - look > 300 || !look) { look = now; left = foes_obj(v3(141.0f, 0.0f, 35.8f), 14.0f); }
    if (life != s_life_t) { life = s_life_t; on = 0; off_t = 0; }
    if (!on) {
        if (left < 5 || me.x < 126.0f || solo_lessons(me) < 3 || all_empty(s_mine_obj) || (off_t && now - off_t < 45000)) return 0;
        on = now; at_t = 0; bot_log("[BOT] story: %d of them in this room: back to the corridor, fighting from there\n", left);
    }
    if (left <= 3 || all_empty(s_mine_obj) || now - on > 240000 || (at_t && now - at_t > 12000 && now - s_visible_t > 12000 && s_my_sh > 0.95f)) { on = 0; off_t = now; bot_log("[BOT] story: out of the corridor again, %d left\n", left); return 0; }
    if ((a = ng_near(v3(120.3f, -9.9f, 37.0f), 1.5f, 1.0f)) < 0) return 0;
    *g = ng_v(a); s_hh_t = now; s_push_t = 0; s_push_hard = 0; s_dash = 0;
    if (dist2d(me, *g) < 1.8f && !at_t) { at_t = now; bot_log("[BOT] story: in the corridor after %.0f s, shields %.2f\n", (now - on) / 1000.0f, s_my_sh); }
    return dist2d(me, *g) > (at_t ? 3.5f : 1.8f);
}
static void hangar_stage(V3 me, DWORD now)
{
    static DWORD t; int i, a = -1, b = -1;
    if (now - t < 5000 || !hangar_shut(me)) return;
    t = now;
    for (i = 0; i < s_st_n; i++) { if (a < 0 && !strncmp(s_st[i].nm, "hangar_her", 10)) a = s_st[i].g; if (b < 0 && !strncmp(s_st[i].nm, "first_hall", 10)) b = s_st[i].g; }
    for (i = 0; i < s_st_n; i++) if (!s_st[i].done && s_st[i].at.z < 39.5f && s_st[i].at.z > 34.0f && a >= 0 && s_st[i].g == a) { s_st[i].done = 1; s_st_skip = 1; }      /* behind that door */
    if (a < 0 || b < 0 || s_st_g < b) return;
    for (i = 0; i < s_st_n; i++) if (s_st[i].g >= a) s_st[i].done = 0;
    s_st_g = a; s_st_skip = 1;
    bot_log("[BOT] story: the hangar's door is still shut: back to group %d\n", a + 1);
}
static int save_find(V3 me, V3 *out)
{
    int a = ng_near(me, 1.5f, 0.9f), i, j, hit = -1;
    float best = 120.0f;
    if (s_sv_ran_hi != s_sv_hi || s_life_t > s_sv_ran_t) s_sv_ran = 0;
    if (s_hood_off) return 0;      /* on its way into a tank it won */
    if (cliffs_out() && s_sv_hi >= 0 && s_sv_hi < 11 && s_sv_n > 15 && me.x > 236.0f && me.x < 262.0f && me.y > 34.0f && me.y < 60.0f && me.z < 30.0f) { s_sv_hi = 11; bot_log("[BOT] story: through the tunnel: its save place is behind him\n"); }      /* loaded at (255,51.5): back up for it (22:35:17, 2027-01-01) */
    if (cliffs_out() && s_sv_hi >= 0 && s_sv_hi < 15 && s_sv_n > 15 && me.x > 170.0f && me.x < 236.0f && me.y > 0.0f && me.y < 62.0f && me.z < 17.0f) { s_sv_hi = 15; bot_log("[BOT] story: Uprising's last yard: no save place left, only the way out\n"); }
    if (a < 0 || s_sv_hi < 0 || story_flood(a) < 200) return 0;
    int shut = hangar_shut(me);
    if (GetTickCount() - s_hh_t < 1500) return 0;      /* holding the corridor */
    if (strstr(s_mem_map, "06b_floodzone") && !now_riding() && me.x > 16.0f && me.x < 56.0f && me.y > -62.0f && me.y < -4.0f && me.z > -193.8f && foes_obj(me, 13.0f) >= 2) return 0;      /* Quarantine Zone, factory 1: three Flood with guns in its hall; the run put the SMG away for the sword and walked in among them, 3-6 s into every life (09:32:03-09:33:10, 2026-12-31) */
    if (strstr(s_mem_map, "07a_") && me.z > 20.0f && me.y < -123.0f && door_open(v3(-216.5f, -124.2f, 21.3f)) >= 0 && door_open(v3(-216.5f, -124.2f, 21.3f)) < 0.5f) return 0;      /* the council chamber: shut in until they are all dead */
    for (i = 0; i < g_h2_ng_n; i++) {
        V3 q = ng_v(i), h = q;
        float d = dist3d(q, me);
        if (s_st_reach[i] != 1 || d >= best || d < 0.5f) continue;
        if (cliffs_out() && now_riding() && q.x > 220.0f && q.x < 244.0f && q.y > 90.0f && q.y < 114.0f && q.z > 45.0f) continue;      /* place 12: riding past at full speed got through every time, braking for it among them was death every time (4 rides of 5, 2026-12-30; run 2 the same) */
        if (strstr(s_mem_map, "06a_sentinelwalls") && q.z < me.z - 2.5f) continue;      /* under a floor whose plug is still in */
        h.z += 0.4f;
        for (j = (s_sv_ran > s_sv_hi ? s_sv_ran : s_sv_hi) + 1; j < s_sv_n && s_sv_g[j] <= s_sv_g[s_sv_hi] + 3 + (s_sv_ran > s_sv_hi ? 1 : 0); j++) if (!(j == 7 && s_sv_hi < 7 && strstr(s_mem_map, "03b_newmombasa")) /* Metropolis' park: this box is up on the walkway, "took too long, 4 away" with his guns empty (12:18:39, and 22:27:11 in run 3); the other box of the same save, at (215,158), took 33 s */ && !((shut || (hangar_lane(GetTickCount()) > 1 && hangar_rods(GetTickCount()))) && s_sv_g[j] >= 7) && d + 12.0f * (s_sv_g[j] - s_sv_g[s_sv_hi] - 1) < best && (s_box_m = 1.0f, box_in(s_sv[j], h))) { best = d + 12.0f * (s_sv_g[j] - s_sv_g[s_sv_hi] - 1); hit = j; *out = q; break; }      /* the next one rather than the one after */
    }
    s_box_m = 0.0f; s_sv_last = hit;
    if (hit < 0 && flood_drive() && me.z < -150.0f && me.x > 395.0f && !(me.x > 428.5f && fabsf(me.y + 28.0f) < 3.0f) && (i = ng_near(v3(431.0f, -28.0f, -192.8f), 2.5f, 1.5f)) >= 0 && s_st_reach[i] == 1) {      /* the last of the drive: out by its doors, whoever is about */
        *out = ng_v(i); bot_log("[BOT] story: running for the way out at %.1f %.1f %.1f (%.0f away)\n", out->x, out->y, out->z, dist3d(*out, me)); return 1;
    }
    if (hit < 0 && cliffs_out() && s_sv_hi >= 15 && (now_riding() || yard_brutes() <= 1) && (i = ng_near(v3(174.0f, 11.5f, 12.2f), 2.5f, 2.5f)) >= 0 && s_st_reach[i] == 1) {      /* Uprising's last stretch: out by its far end */
        *out = ng_v(i); bot_log("[BOT] story: running for the way out at %.1f %.1f %.1f (%.0f away)\n", out->x, out->y, out->z, dist3d(*out, me)); return 1;
    }
    if (hit >= 0) bot_log("[BOT] story: this fight gets nowhere: running for the save place %d of %d at %.1f %.1f %.1f (%.0f away)\n", hit + 1, s_sv_n, out->x, out->y, out->z, dist3d(*out, me));
    return hit >= 0;
}
/* rounds in the guns he carries, a sword or a plasma gun not counted (s_ckp_rounds takes a sword for 99) */
static int bullets(void)
{
    int k, n = 0; uint32_t o, p;
    if (!s_mine_obj) return 0;
    for (k = 0; k < 4; k++) if ((o = MEM32(s_mine_obj + 0x218 + k * 4)) != NONE_IDX && (p = object_ptr(o)) != 0 && !energy_named(MEM32(p)) && !strstr(tag_name(MEM32(p)), "energy_blade")) n += weapon_rounds(p) + (int16_t)MEM16(p + 0x22C);
    return n;
}
static int arm_drive(V3 me, DWORD now)      /* Quarantine Zone up to the dam: with next to nothing to shoot no run of 100 through the Flood (sword and 22 rounds, four lives, 2026-12-30 19:32-19:34); run 3 fought there first and went on with 141 */
{
    static DWORD said;
    if (!flood_drive() || me.x < -90.0f || me.x > 20.0f || me.z > -170.0f || now - s_st_riding < 1500 || now - s_life_t > 75000 || bullets() >= 60) return 0;
    s_gon_arm = now;
    if (now - said > 15000) { said = now; bot_log("[BOT] story: %d rounds: a gun first, then on\n", bullets()); }
    return 1;
}
/* the stage of the level it is in now: what is left of the ones before is left */
static const struct { const char *map; int save; const char *grp; } s_sv_grp[] = {      /* levels whose names don't tell: this save place is in that group */
    { "04a_gasgiant", 10, "first_hall" }, { "04a_gasgiant", 11, "underhangar" }, { "04a_gasgiant", 12, "second_hall" }, { "04a_gasgiant", 13, "second_hall" }, { "04a_gasgiant", 14, "bottling" },
    { "05a_deltaapproach", 6, "bridge" }, { "05a_deltaapproach", 7, "winding" }, { "05a_deltaapproach", 8, "winding" }, { "05a_deltaapproach", 9, "temple_ent" }, { "05a_deltaapproach", 10, "temple_ent" },
    { "05a_deltaapproach", 11, "temple_ent" }, { "05a_deltaapproach", 12, "temple_ent" }, { "05a_deltaapproach", 13, "tunnel" }, { "05a_deltaapproach", 14, "tunnel" }, { "05a_deltaapproach", 15, "tunnel" },
    { "05a_deltaapproach", 16, "old_temple" }, { "05a_deltaapproach", 17, "old_temple" }, { "05a_deltaapproach", 18, "old_temple" }, { "05a_deltaapproach", 19, "old_temple" }, { "05a_deltaapproach", 20, "grotto" },
    { "05a_deltaapproach", 21, "grotto" }, { "05a_deltaapproach", 22, "grotto" }, { "05a_deltaapproach", 23, "approach" }, { "05a_deltaapproach", 24, "tower1" },
    { "05b_deltatowers", 1, "tower1" }, { "05b_deltatowers", 2, "tower1" }, { "05b_deltatowers", 3, "tower1" }, { "05b_deltatowers", 4, "tower1" }, { "05b_deltatowers", 5, "bridge" }, { "05b_deltatowers", 6, "bridge" }, { "05b_deltatowers", 7, "bridge" }, { "05b_deltatowers", 8, "tower2" }, { "05b_deltatowers", 9, "tower2" }, { "05b_deltatowers", 10, "central" }, { "05b_deltatowers", 11, "gondola_01" }, { "05b_deltatowers", 12, "tower3" }, { "05b_deltatowers", 13, "tunnel" }, { "05b_deltatowers", 14, "sunk" }, { "05b_deltatowers", 15, "tunnel_02" }, { "05b_deltatowers", 16, "tunnel_02" }, { "05b_deltatowers", 17, "tunnel_02" }, { "05b_deltatowers", 18, "tunnel_02" }, { "05b_deltatowers", 19, "island" }, { "05b_deltatowers", 20, "island" }, { "05b_deltatowers", 21, "island" }, { "05b_deltatowers", 22, "island" }, { "05b_deltatowers", 23, "island" }, { "05b_deltatowers", 24, "temple" }, { "05b_deltatowers", 25, "temple" }, { "05b_deltatowers", 26, "temple" },
    { "07a_highcharity", 2, "grand_a" }, { "07a_highcharity", 3, "ledge_" }, { "07a_highcharity", 4, "ledge_" }, { "07a_highcharity", 5, "hall_a" }, { "07a_highcharity", 6, "room_a" }, { "07a_highcharity", 7, "hall_c" }, { "07a_highcharity", 8, "grand_b" }, { "07a_highcharity", 9, "garden_a" }, { "07a_highcharity", 10, "garden_a" }, { "07a_highcharity", 11, "garden_a" }, { "07a_highcharity", 12, "garden_a" }, { "07a_highcharity", 13, "midtower" }, { "07a_highcharity", 14, "garden_b" }, { "07a_highcharity", 15, "garden_b" }, { "07a_highcharity", 16, "garden_b" }, { "07a_highcharity", 17, "ext_b" }, { "07a_highcharity", 18, "ext_b" }, { "07a_highcharity", 19, "maus_room" }, { "07a_highcharity", 20, "maus_bridge" }, { "07a_highcharity", 21, "maus_bridge" }, { "07a_highcharity", 22, "maus_bridge" }, { "07a_highcharity", 23, "maus_inner" },
};
static void save_stage(int j)
{
    char pre[32];
    int i, g = -1;
    if (s_sv_e[j] > 0) snprintf(pre, sizeof pre, "e%d_", s_sv_e[j]);
    else {
        for (i = 0; i < (int)(sizeof s_sv_grp / sizeof s_sv_grp[0]); i++) if (s_sv_grp[i].save == j + 1 && strstr(s_mem_map, s_sv_grp[i].map)) break;
        if (i == (int)(sizeof s_sv_grp / sizeof s_sv_grp[0])) return;
        snprintf(pre, sizeof pre, "%s", s_sv_grp[i].grp);
    }
    for (i = 0; i < s_st_n; i++) if (!strncmp(s_st[i].nm, pre, strlen(pre))) { g = s_st[i].g; break; }
    if (g < 0 || (g <= s_st_g && s_st_g <= g + 3)) return;
    if (g < s_st_g) for (i = 0; i < s_st_n; i++) if (s_st[i].g >= g) s_st[i].done = 0;      /* it had run far ahead of itself: back */
    for (i = 0; i < s_st_n; i++) if (s_st[i].g < g) s_st[i].done = 1;
    s_st_g = g; s_st_skip = 1;
    bot_log("[BOT] story: now in group %d of %d (the save place says so)\n", g + 1, s_st_groups);
}
/* Runs that end in death from the same save place: after three, two lives are fought from where it starts, letting them
 * come a few at a time, then the run again (2026-12-26 Quarantine Zone: 12 runs into the same doorway full of Flood). */
static int s_run_dead, s_run_hi = -1;
static int run_hold(V3 me, DWORD now, V3 *g)
{
    static DWORD life; static V3 at; static int cnt, told, up;
    if (!s_solo || s_all_empty || all_empty(s_mine_obj)) return 0;      /* nothing to hold it with */
    if (now_riding() || (flood_drive() && me.x > 255.0f && me.x < 315.0f && me.z > -206.0f && me.z < -190.0f)) return 0;      /* not on wheels, and not in Quarantine Zone's factory 2: a Ghost won there went back to the place he held, into a dead end (2026-12-31 10:43:17), 100 s stood in every such life */
    if (s_run_hi != s_sv_hi) { s_run_hi = s_sv_hi; s_run_dead = 0; cnt = 0; }
    if (life != s_life_t) {      /* a hold that lasted 45 s does better than the runs: up to six of them (The Arbiter, under the hangar: 15 s a run, 110 s the first hold, 5 of them down to 2; 2026-12-29) */
        int lim = cnt && s_life_t - life > 45000 ? 6 : 2;
        life = s_life_t; at = me; told = 0; if (s_run_dead >= 3 && ++cnt > lim) { cnt = 0; s_run_dead = 0; }
        up = 0;
        if (strstr(s_mem_map, "04a_gasgiant") && dist3d(me, v3(119.6f, -1.4f, 38.5f)) < 3.0f && ng_on()) {      /* below The Arbiter's hangar, five of them round him as a life begins: up the ramp into the hangar he has cleared, guns lie there, and fight down it (16 lives at the bottom 11 to 27 s, the one that went up 110 s, 2 left) */
            int a = ng_near(v3(125.0f, 0.3f, 40.0f), 1.5f, 1.0f);
            if (a >= 0) { at = ng_v(a); up = 1; if (s_run_dead < 3) s_run_dead = 3; if (!cnt) cnt = 1; }
        }
    }
    if (cnt && s_ck_seen_t && (int)(s_ck_seen_t - life) > 3000) { cnt = 0; s_run_dead = 0; bot_log("[BOT] story: a new checkpoint: no more holding here\n"); }
    if (s_run_dead < 3 || !cnt || now - life > 240000 || (now - life > (up ? 40000u : 20000u) && now - s_visible_t > 8000)) return 0;
    if (!told) { told = 1; bot_log("[BOT] story: %d runs from here ended in death: holding at %.1f %.1f and letting them come (%d)\n", s_run_dead, at.x, at.y, cnt); }
    if (up == 1 && now - life > 900) {      /* the needler by his feet first, then up at a run: two lives of three were fought out at the bottom on the way (5 to 10 s) */
        up = 2;
        if (dist2d(me, at) > 2.5f) { s_push_at = at; s_push_t = s_rush_t = now; s_push_hard = 1; s_push_d = dist3d(me, at); bot_log("[BOT] story: up the ramp at a run (%.0f away)\n", s_push_d); }
    }
    if (g) *g = at;
    return 1;
}
/* the late levels full of Covenant: they do run out, so no racing past them (2026-12-26, the ledge of Gravemind: 5 runs, 5 deaths) */
static int foes_end(void) { return strstr(s_mem_map, "07a_") || strstr(s_mem_map, "07b_") || strstr(s_mem_map, "08a_") || strstr(s_mem_map, "08b_"); }
static DWORD s_got_t; static V3 s_got_at;      /* a save place was reached: the game gives up saving after a few seconds with somebody near, so back a little way, there and then */
static V3 s_life_at;      /* where this life began */
/* he has been inside the Mausoleum in this life: the bridge's rules (hold its near end, back into the room before it) are over. They had him at x 368 for a minute and a half, twice (2026-12-31) */
static int maus_been(void) { return strstr(s_mem_map, "07a_highcharity") && ((s_maus_in && (int)(s_maus_in - s_life_t) > 0 && GetTickCount() - s_maus_in < 600000) || (s_life_at.x > 403.0f && s_life_at.x < 440.0f && s_life_at.y < -150.0f)); }
static DWORD s_refuge_ms;      /* how long of a life he fights from there */
static const struct { const char *map; V3 lo, hi, to; DWORD ms; } s_refuge[] = {      /* a better place to get the shields back than where it saved */
    { "07a_highcharity", { -226.0f, -147.0f, 19.5f }, { -206.0f, -72.0f, 25.0f }, { -213.8f, -102.5f, 22.7f }, 300000 },      /* behind the hall's door */
    { "07a_highcharity", { 360.0f, -182.0f, -13.0f }, { 408.0f, -162.0f, -5.0f }, { 356.5f, -167.5f, -8.9f }, 270000 },      /* the Mausoleum's bridge: two fuel rod guns shoot down all of it; round the corner in the room before it (10 deaths on it) */
    { "07a_highcharity", { 404.0f, -177.0f, -9.8f }, { 442.0f, -167.0f, -5.0f }, { 406.8f, -174.9f, -7.9f }, 600000 },      /* just inside: the corner the south gallery (Elites) cannot see; past x 421 two more Hunters come */
    { "07a_highcharity", { 404.0f, -186.0f, -13.0f }, { 442.0f, -158.0f, -5.0f }, { 424.0f, -182.0f, -9.3f }, 600000 },      /* inside: the low way under the south gallery (Brutes start on the north one) */
};
static V3 refuge(V3 me)
{
    unsigned i;
    for (i = 0; i < sizeof s_refuge / sizeof *s_refuge; i++)
        if (s_sv_hi >= 2 && !(s_refuge[i].lo.x == 360.0f && maus_been()) && strstr(s_mem_map, s_refuge[i].map) && me.x > s_refuge[i].lo.x && me.x < s_refuge[i].hi.x && me.y > s_refuge[i].lo.y && me.y < s_refuge[i].hi.y && me.z > s_refuge[i].lo.z && me.z < s_refuge[i].hi.z) { s_refuge_ms = s_refuge[i].ms; return s_refuge[i].to; }
    s_refuge_ms = 300000;
    return s_life_at;
}
static DWORD s_run_t;      /* the run over the Mausoleum's bridge: stops for nothing */
static void got_place(V3 me, DWORD now)
{
    int c;
    if ((s_run_t && now - s_run_t < 1000) || (s_gate_run && now - s_gate_run < 3000)) return;
    if (s_solo && strstr(s_mem_map, "07a_highcharity") && me.z > 20.0f && me.y > -113.0f) return;      /* the ledge: it has saved there; he went down the stairs for it again and again (16:41-16:43) */
    s_got_t = now; s_got_at = me;
    if (!foes_end() || now - s_visible_t > 5000) return;
    for (c = s_crumb_n - 1; c >= 0; c--) if (dist2d(s_crumb[c], me) > 10.0f && dist3d(s_crumb[c], me) < 22.0f) { s_got_at = s_crumb[c]; bot_log("[BOT] story: it saves with nobody near: back to %.1f %.1f\n", s_got_at.x, s_got_at.y); return; }
    if (dist2d(s_life_at, me) > 8.0f && dist3d(s_life_at, me) < 24.0f) { s_got_at = s_life_at; bot_log("[BOT] story: it saves with nobody near: back to where this life began, %.1f %.1f\n", s_got_at.x, s_got_at.y); }
    else bot_log("[BOT] story: it saves with nobody near, but there is nowhere to go back to (began %.1f away)\n", dist3d(s_life_at, me));
}
/* nobody in it has to die, by its script: Outskirts from the Hunters' door on */
static int open_level(void) { return (s_sv_hi >= 4 && strstr(s_mem_map, "03a_oldmombasa")) || ((g_h2_ng_bsp == 0 || (g_h2_ng_bsp == 1 && s_sv_hi < 10)) && strstr(s_mem_map, "03b_newmombasa") /* bridge, tunnel, park: stages start by arriving (e18-e20), nobody has to die before the hospital square */); }
/* 1: on its way to one (s_push_t set) */
/* back with every gun empty at a place that keeps killing him (2026-12-28, under The Arbiter's hangar: held it, or walked back to them for a gun) */
static int dry_start(V3 me, DWORD now)
{
    static DWORD life, look;
    int on = life == s_life_t && s_dry_run > s_life_t && now - s_dry_run < 40000 && s_my_sh > 0.0f && s_got_t > s_dry_run;      /* there, and still nothing to shoot with: on to the next one */
    if (!s_solo || (!on && (life == s_life_t || now - s_life_t > 6000 || now - s_life_t < 900 /* a look round for a gun first */)) || now - look < 200 || s_ng_tank == 1) return 0;
    look = now;
    if (MEM32(s_mine_obj + 0x14) != NONE_IDX || solo_lessons(me) < 3 || !all_empty(s_mine_obj)) return 0;
    life = s_life_t;
    return 1;
}
static DWORD s_wait_t;      /* waiting for them in a good place: no run for a save place now */
static int save_push(V3 me, DWORD now)
{
    if (now - s_wait_t < 1000) { s_push_t = 0; return 0; }
    static V3 round_at;
    static DWORD round_t, in_t, none_t;
    int j;
    V3 h = me;
    h.z += 0.3f;
    if (now - in_t > 250) {
        in_t = now;
        for (j = s_sv_n - 1; j > s_sv_hi; j--)
            if (box_in(s_sv[j], h)) {
                if (s_sv_hi >= 0 && s_sv_g[j] > s_sv_g[s_sv_hi] + 1 && g_h2_ng_bsp == 1 && strstr(s_mem_map, "08a_")) continue;      /* a big box of the canyon that reaches into the building */
                if (s_sv_e[j] - 1 > s_st_g + 2 && strstr(s_mem_map, "08b_")) continue;      /* the canyon is driven twice, on the way in and at the end: its later boxes are not for now */
                while (j + 1 < s_sv_n && s_sv_g[j + 1] == s_sv_g[j]) j++;      /* the same save's other boxes */
                if (!(cliffs_out() && now_riding() && ((me.x > 215.0f && me.x < 250.0f && me.y > 85.0f && me.z > 45.0f) || j >= 15 /* the last yard: 45 s at its entrance, 13:54:17, 2026-12-31 */))) got_place(me, now);      /* place 12 on the ride: through it, no stop to let it save (it ended the run and he stood among them for 10 s, 2026-12-30) */
                s_sv_hi = j; round_t = now; round_at = me; save_stage(j);
                bot_log("[BOT] story: at the save place %d of %d\n", j + 1, s_sv_n);
                if (s_push_t && !s_push_hard) { s_push_t = 0; s_dash = 0; }
                break;
            }
        if (foes_end() && s_sv_hi >= 0) {      /* back at it in another life: it still has to save */
            static DWORD life;
            if (life != s_life_t && !(s_run_t && now - s_run_t < 1000) && box_in(s_sv[s_sv_hi], h)) { life = s_life_t; if (now - s_life_t > 4000 && !(cliffs_out() && now_riding() && me.x > 180.0f && (me.z > 45.0f || s_sv_hi >= 15))) { got_place(me, now); s_push_t = 0; bot_log("[BOT] story: at the save place %d again: holding it\n", s_sv_hi + 1); } }
        }
    }
    hangar_stage(me, now);
    if (s_ckp_back && now - s_ckp_back > 1500) {      /* the kept checkpoint is in: the menu save's place, seen for a moment before it, says nothing (Delta Halo: from the grotto back to the bridge) */
        int i;
        s_ckp_back = 0; s_sv_hi = -1; s_push_t = 0;
        if (s_res_g >= 0 && s_res_g < s_st_groups) {
            for (i = 0; i < s_st_n; i++) s_st[i].done = s_st[i].g < s_res_g;
            s_st_g = s_res_g; s_sw_been = s_res_been;
            bot_log("[BOT] story: the kept checkpoint is in: on from group %d of %d\n", s_st_g + 1, s_st_groups);
        }
    }
    if (s_sv_hi < 0 && s_sv_n) {      /* a game loaded: the save place it is nearest to is where it has got to */
        static DWORD look_t;
        uint32_t d = ob_scnr();
        if (now - look_t > 2000 && d && MEM32(d + 0x10C)) {
            float best = 20.0f;
            int hit = -1;
            look_t = now;
            for (j = 0; j < s_sv_n; j++) {
                uint32_t e = MEM32(d + 0x10C) + s_sv[j] * 68;
                V3 f = v3_at(e + 12), r = v3_at(e + 36), x = v3_at(e + 48), m;
                m = v3(r.x + f.x * x.x * 0.5f - f.y * x.y * 0.5f, r.y + f.y * x.x * 0.5f + f.x * x.y * 0.5f, me.z);
                if (flood_drive() && me.z < -150.0f && r.z < -150.0f) { if (m.x < me.x - 3.0f) { best = dist2d(m, me); hit = j; } continue; }      /* that level runs from west to east */
                if (s_sv_e[j] - 1 > s_st_g + 2 && strstr(s_mem_map, "08b_")) continue;
                if (s_sv[j] >= (int)MEM32(d + 0x108) || fabsf(r.z - me.z) >= 6.0f || me.z > r.z + x.z + 0.5f || (r.z > me.z + 2.0f && strstr(s_mem_map, "04a_gasgiant"))) continue;      /* not one on a floor below (The Arbiter: riding the lift, it took the hall under it and skipped the hangar) */
                { V3 h = me; float dd = dist2d(m, me); h.z += 0.4f; if (box_in(s_sv[j], h)) dd = 0.0f; if (dd < best) { best = dd; hit = j; } }
            }
            if (hit >= 0) { while (hit + 1 < s_sv_n && s_sv_g[hit + 1] == s_sv_g[hit]) hit++; if (cliffs_out() && s_sv_n > 15 && ((me.x > 170.0f && me.x < 236.0f && me.y > 0.0f && me.y < 62.0f && me.z < 17.0f) || (me.x >= 236.0f && me.x < 262.0f && me.y > 34.0f && me.y < 56.0f && me.z < 25.0f))) hit = 15;      /* from the save above the yard: down into it, not back up the road (every second life, 2026-12-29) */ s_sv_hi = hit; save_stage(hit); bot_log("[BOT] story: near the save place %d of %d (%.0f away): on from there\n", hit + 1, s_sv_n, best); }
        }
    }
    { static DWORD lf = 1; static V3 was;      /* a new life, or put somewhere else at once (a game loaded) */
      if ((lf != s_life_t && now - s_life_t > 1500) || dist3d(was, me) > 30.0f) { lf = s_life_t; s_life_at = me; }
      was = me; }
    if (!round_t || dist3d(me, round_at) > 20.0f || (foes_end() && s_life_t > round_t)) { round_at = me; round_t = now; }
    if (s_fly_k >= 0 && !s_push_t && !s_fly_on && dist2d(me, s_flights[s_fly_k].foot) < 24.0f && fabsf(me.z - s_flights[s_fly_k].foot.z) < 3.0f && dist2d(me, s_flights[s_fly_k].foot) > 1.2f) {
        int a = ng_near(s_flights[s_fly_k].foot, 1.5f, 1.5f);      /* landed among them: straight to where the script waits */
        if (a >= 0) { s_push_at = ng_v(a); s_push_t = now; s_push_d = dist3d(me, s_push_at); bot_log("[BOT] flight: on foot, running for %.1f %.1f %.1f (%.0f away)\n", s_push_at.x, s_push_at.y, s_push_at.z, s_push_d); }
    }
    static DWORD sunk_life;
    if (cliffs_out() && s_push_t) {      /* got on a Ghost on the way: the time starts again, and no turning back (2026-12-27: turned round half way) */
        static DWORD rode;
        if (now - s_st_riding < 500) { if (now - rode > 3000) { s_push_t = now; s_push_d = dist3d(me, s_push_at); s_push_hard = 1; } rode = now; }
    }
    int dam = g_h2_ng_bsp == 0 && strstr(s_mem_map, "03b_newmombasa") != NULL;      /* the dam at the end of Metropolis' tunnel: six of them, back after every death; past them the next part of the level begins */
    if (dam && s_push_t) {
        if (now - s_st_riding < 500 && me.x < 230.0f) { s_push_t = 0; s_push_hard = 0; s_dash = 0; round_t = now; }      /* dead on the run, back in the Ghost */
        else if (now - s_st_riding > 500 && me.x > 236.0f && me.y < 266.0f) s_push_hard = 1;      /* no turning back for cover (2026-12-29: 15 short of it) */
    }
    static DWORD dam_back;
    if (dam && s_push_t && s_push_hard && now - s_st_riding > 500 && now - dam_back > 12000 && me.x > 236.0f && me.y > 250.0f && me.y < 266.0f && s_my_sh < 0.4f) {      /* hit hard before the narrow part: back round the corner, whom he shot stays dead */
        int a = ng_near(v3(240.7f, 264.0f, -15.6f), 1.5f, 1.5f);
        if (a >= 0) { dam_back = now; s_push_at = ng_v(a); s_push_t = now; s_push_d = dist3d(me, s_push_at); bot_log("[BOT] story: the dam: shields %.2f at %.1f %.1f: back round the corner first\n", s_my_sh, me.x, me.y); }
    }
    if (dam && s_push_t && s_push_hard && now - s_st_riding > 500 && now - dam_back > 12000 && me.x > 244.0f && me.y > 226.0f && me.y < 242.0f && s_my_sh < 0.5f) {      /* the last room: back into the narrow part he cleared (dead at (250,230) with the way behind him empty) */
        int a = ng_near(v3(255.4f, 247.0f, -15.9f), 1.5f, 1.5f);
        if (a >= 0) { dam_back = now; s_push_at = ng_v(a); s_push_t = now; s_push_d = dist3d(me, s_push_at); bot_log("[BOT] story: the dam: shields %.2f at %.1f %.1f: back into the narrow part first\n", s_my_sh, me.x, me.y); }
    }
    if (s_push_t && !s_push_hard && s_sv_hi == 10 && strstr(s_mem_map, "04a_gasgiant") && s_push_at.x > 147.0f && s_push_at.z < 37.0f && me.x > 139.0f && dist3d(me, s_push_at) < 11.0f) {      /* the doorway out of the room under the hangar, Grunts in it: no stopping for cover among them (3 deaths at 145 to 147, 8 s standing there, the save place at 149; 2026-12-29) */
        s_push_hard = 1; s_rush_t = now; bot_log("[BOT] story: %.0f short of the save place: no stopping now\n", dist3d(me, s_push_at));
    }
    if (s_push_t) {
        const char *why = NULL;
        float left = dist3d(me, s_push_at);
        if (s_life_t > s_push_t) why = "died";
        else if (!s_push_hard && !((flood_drive() || drive_on()) && now - s_st_riding < 500) && s_my_sh < 0.05f && s_my_body < 0.8f && left > 35.0f) why = "shields gone";
        else if (now - s_push_t > (DWORD)(15000 + s_push_d * 700.0f + (left < 30.0f ? 30000.0f : 0.0f))) why = "took too long";
        else if (left < 1.2f) why = "there";
        else if (foes_end() && !s_push_hard && s_crowd >= 3 && left > 4.0f && now - s_push_t > 1500) why = "met a crowd, fighting them from here";      /* Gravemind's garden: past six and into the open, twice */
        if (why && !strcmp(why, "died")) s_run_dead++;
        if (why) { bot_log("[BOT] story: the run for the save place: %s, %.0f away\n", why, left); s_push_t = 0; s_push_hard = 0; s_dash = 0; round_t = now;
            if (left < 1.2f && s_sv_last > s_sv_hi && solo_lessons(me) >= 0 && strstr(s_mem_map, "06a_sentinelwalls")) {      /* the Flood here never ends: straight on to the next */
                s_sv_ran = s_sv_last; s_sv_ran_hi = s_sv_hi; s_sv_ran_t = now;
                if (save_find(me, &s_push_at)) { s_push_t = now; s_push_d = dist3d(me, s_push_at); }
            }
        }
    } else if (dam && s_st_riding && s_my_sh > 0.95f && s_my_body > 0.5f && now - s_st_riding > 18000 && now - dam_back > 2500 && me.x > 232.0f && dist2d(me, v3(251.0f, 257.0f, 0)) < 25.0f) {
        /* the first 18 s at the corner: the Jackals there, cover, their weapons. Then through, with full shields (2026-12-29: straight off the Ghost
         * dead at (256,240) twice; after a rest at (240.7,264) with those gone to (253,233)) */
        int a = ng_near(v3(235.0f, 218.0f, -11.1f), 2.0f, 2.0f);
        if (a >= 0) { s_push_at = ng_v(a); s_push_t = now; s_push_d = dist3d(me, s_push_at); s_push_hard = 1; s_rush_t = now; round_t = now; bot_log("[BOT] story: the dam: a run through it (%.0f away, %.0f s after the Ghost)\n", s_push_d, (now - s_st_riding) / 1000.0f); }
    } else if (hangar_out(me, now)) {
        s_push_t = now; s_push_d = dist3d(me, s_push_at); s_push_hard = 1; s_rush_t = now; round_t = now;
        bot_log("[BOT] story: the hangar is done: a run for its way out and down (%.0f away)\n", s_push_d);
    } else if (!(s_pick_idx != NONE_IDX && object_ptr(s_pick_idx) && dist3d(v3_at(object_ptr(s_pick_idx) + 0x64), me) < 8.0f) /* a loaded gun this near first (before the temple, 2026-12-30: 100 rounds 3.5 away, ran past it with empty hands and died, 4 lives) */ && dry_start(me, now) && save_find(me, &s_push_at)) {
        s_push_t = now; s_push_d = dist3d(me, s_push_at); s_push_hard = 1; s_rush_t = now; s_dry_run = now; round_t = now;
        bot_log("[BOT] story: nothing to shoot with and they are round me: straight for the save place %d (%.0f away)\n", s_sv_hi + 2, s_push_d);
    } else if (strstr(s_mem_map, "06a_sentinelwalls") && s_ckp_rounds < 80 && s_ck_dead >= 2 && s_my_sh > 0.95f && now - s_life_t > 400 && now - s_life_t < 9000 && sunk_life != s_life_t && me.x > -224.0f && me.x < -206.0f && me.y > 128.0f && me.y < 146.0f && me.z > -3.0f && me.z < 3.0f && ng_near(v3(-202.5f, 139.0f, -5.4f), 1.5f, 1.2f) >= 0) {
        /* Sacred Icon, the room over the eighth door's: the Flood in it never end and the guns lie behind a drop. Unseen past them to the next save, 20 on (2026-12-30 18:18-18:24, 7 lives with 60 rounds) */
        sunk_life = s_life_t; s_push_at = ng_v(ng_near(v3(-202.5f, 139.0f, -5.4f), 1.5f, 1.2f)); s_push_t = now; s_push_d = dist3d(me, s_push_at); s_push_hard = 1; s_rush_t = now; round_t = now;
        bot_log("[BOT] story: %d rounds only: unseen past them to %.1f %.1f %.1f (%.0f away)\n", s_ckp_rounds, s_push_at.x, s_push_at.y, s_push_at.z, s_push_d);
    } else if (g_h2_ng_bsp == 1 && s_sv_hi == 3 && me.z > 62.0f && me.x > 140.0f && s_my_sh > 0.95f && now - s_life_t < 6000 && solo_lessons(me) >= 4 && strstr(s_mem_map, "08a_") && save_find(me, &s_push_at)) {
        /* Uprising's stair tower: back at its top with eight Brutes below: unseen past them all, to the Elites' next save place */
        s_push_t = now; s_push_d = dist3d(me, s_push_at); s_push_hard = 1; s_rush_t = now; round_t = now;
    } else if (g_h2_ng_bsp == 1 && me.x < 3.0f && me.x > -30.0f && s_my_sh > 0.95f && now - s_life_t > 500 && now - s_life_t < 9000 && sunk_life != s_life_t && solo_lessons(me) >= 2 && strstr(s_mem_map, "05b_") && save_find(me, &s_push_at)) {
        /* Regret's sunken chamber: more and more come as he goes in, but its far doors open as soon as he is there: a run, two lives of three */
        static int nth;
        sunk_life = s_life_t;
        if (nth++ % 3 < 2) { s_push_t = now; s_push_d = dist3d(me, s_push_at); s_push_hard = 1; s_rush_t = now; round_t = now; bot_log("[BOT] story: the sunken chamber: a run through it to %.1f %.1f %.1f (%.0f away)\n", s_push_at.x, s_push_at.y, s_push_at.z, s_push_d); }
    } else if (!(cliffs_out() && s_sv_hi >= 15 && yard_brutes() <= 1) && run_hold(me, now, NULL)) { round_t = now;
    } else if (s_sv_hi >= 0 && s_tunnel_t && now - s_tunnel_t < 4000 && !(s_life_t > s_tunnel_t)) {
        s_tunnel_t = 0; round_t = now;
        if (save_find(me, &s_push_at)) { s_push_t = now; s_push_d = dist3d(me, s_push_at); }
    } else if (arm_drive(me, now)) { round_t = now;
    } else if (s_sv_hi >= 0 && !s_arm_first && now - s_siege_t > 5000 && s_my_sh > 0.95f && s_my_body > 0.8f && now - s_visible_t < 10000 && (now - s_st_riding > 3000 || s_ng_tank != 1 || flood_drive()) &&
               now - round_t > (solo_lessons(me) >= 8 && s_ck_dead > 3 && now - none_t > 15000 && !foes_end() ? 2500u : foes_end() ? (s_sv_hi == 2 && strstr(s_mem_map, "07a_highcharity") ? 420000u : 150000u) : flood_drive() ? (none_t && now - none_t < 15000 ? 15000u : 6000u) : solo_lessons(me) >= 3 || open_level() ? 25000u : 60000u)) {
        round_t = now - (solo_lessons(me) >= 3 ? 10000u : 40000u);      /* none in reach: look again in a while */
        if (save_find(me, &s_push_at)) { s_push_t = now; s_push_d = dist3d(me, s_push_at); } else none_t = now;
    } else if (cliffs_out() && s_sv_hi >= 15 && now - s_st_riding > 1000 && now - none_t > 3000 && me.x < 224.0f && yard_brutes() <= 1) {      /* the last yard is won: nothing but its way out, on foot */
        s_walk_out = 1;
        if (save_find(me, &s_push_at)) { s_push_t = now; s_push_d = dist3d(me, s_push_at); s_push_hard = 1; bot_log("[BOT] story: the yard is won: walking out (%.0f away)\n", s_push_d); } else none_t = now;
    } else if ((flood_drive() || cliffs_out() || drive_on()) && s_sv_hi >= 0 && now - s_st_riding < 500 && now - none_t > (cliffs_out() ? 4000u : 15000u)) {      /* mounted on the long drive: straight for the next save place, whoever is about */
        if (save_find(me, &s_push_at)) { s_push_t = now; s_push_d = dist3d(me, s_push_at); if (cliffs_out()) s_push_hard = 1; bot_log("[BOT] story: mounted: straight for the next save place (%.0f away)\n", s_push_d); } else none_t = now;
    } else if (s_solo && s_sv_hi >= 0 && !s_arm_first && now - s_siege_t > 5000 && now - s_visible_t > 12000 && s_my_sh > 0.9f && (now - s_st_riding > 3000 || s_ng_tank != 1 || flood_drive())) {
        static DWORD quiet_t; static int quiet_hi = -1;      /* nobody about: on to the next save place, not round all the empty places first */
        if (quiet_hi != s_sv_hi || now - quiet_t > 90000) {
            quiet_hi = s_sv_hi; quiet_t = now;
            if (save_find(me, &s_push_at)) { s_push_t = now; s_push_d = dist3d(me, s_push_at); bot_log("[BOT] story: quiet here: straight on to the next save place (%.0f away)\n", s_push_d); }
        }
    }
    if (!cliffs_out() || s_sv_hi < 15 || now - s_st_riding < 500) s_walk_out = 0;
    s_push_end = s_push_t && dist3d(me, s_push_at) < 35.0f;
    return s_push_t != 0;
}

/* the box that ends the level, from its own script (what it waits for ahead of game_won); a level not here ends with a fight or a ride */
static const struct { const char *map; V3 at; } s_st_end[] = {
    { "03a_oldmombasa", { -472.8f, 325.6f, -11.2f } }, { "05a_deltaapproach", { -8.8f, -214.4f, 17.1f } }, { "05b_deltatowers", { -8.8f, 155.3f, 19.4f } },
    { "06b_floodzone", { 330.0f, -57.7f, 789.6f } }, { "07b_forerunnership", { 418.0f, 15.1f, -113.2f } }, { "08a_deltacliffs", { 174.2f, 11.6f, 12.2f } },
};
/* a level whose place names do not sort by what comes before the first _ : its stages in order. Anything else is no place to go to */
static const struct { const char *map; const char *st[24]; } s_order[] = {
    { "07a_highcharity", { "council", "grand_a", "ledge_", "hall_a", "hall_b", "room_a", "jail", "room_b", "hall_c", "hall_d", "grand_b", "ext_a", "garden_a", "midtower", "garden_b", "ext_b", "maus_hall", "maus_room", "maus_bridge", "maus_inner" } },
};
static void story_load(void)
{
    uint32_t d = ob_scnr(), c, q, i;
    char grp[64][12];
    int ng = 0;
    s_st_n = s_st_groups = s_st_g = 0;
    if (!d) return;
    c = MEM32(d + 0x160); q = MEM32(d + 0x164);
    if (!q || c > 1000) return;
    for (i = 0; i < c && s_st_n < STORY_MAX; i++) {
        uint32_t e = q + i * 116, n = MEM32(e + 0x48), l = MEM32(e + 0x4C);
        char nm[33], pre[12];
        int k;
        for (k = 0; k < 32; k++) nm[k] = (char)MEM8(e + k);
        nm[32] = 0;
        if (!n || n > 256 || !l || (int16_t)MEM16(l + 16) != -1) continue;
        if (strstr(s_mem_map, "01b_spacestation") && !strncmp(nm, "lvr_cov_wv2", 11)) continue;      /* never there on Normal */
        if (!strncmp(nm, "maus_bridge_buggers", 19)) continue;      /* these start high in the air and come to him */
        if (strstr(nm, "juggernaut")) continue;      /* cut from the game, the squads are still in the map */
        if (!strncmp(nm, "bottling_return", 15) && strstr(s_mem_map, "04b_floodlab") && v3_at(l + 4).z > 33.0f) continue;      /* these drop in from the ceiling: no place to go to */
        if (!strncmp(nm, "test", 4) || strstr(nm, "_test") || !strncmp(nm, "intro", 5) || !strncmp(nm, "x0", 2)) continue;
        for (k = 0; k < 11 && nm[k] && nm[k] != '_'; k++) pre[k] = nm[k];
        pre[k] = 0;
        for (k = 0; k < ng; k++) if (!strcmp(grp[k], pre)) break;
        if (k == ng) {
            int x;
            for (x = 0; x < (int)(sizeof s_ng_cross / sizeof *s_ng_cross); x++) {      /* a place of its own just ahead of this group */
                if (!s_ng_cross[x].before || strcmp(s_ng_cross[x].before, pre) || !strstr(s_mem_map, s_ng_cross[x].map) || ng > 62 || s_st_n > STORY_MAX - 2) continue;
                snprintf(grp[ng], sizeof grp[0], "+%d", x);
                memset(&s_st[s_st_n], 0, sizeof s_st[0]);
                s_st[s_st_n].part = -1;
                s_st[s_st_n].at = s_ng_cross[x].to; s_st[s_st_n].g = ng++; s_st[s_st_n].cross = (uint8_t)(x + 1);
                snprintf(s_st[s_st_n].nm, sizeof s_st[0].nm, "%s", s_ng_cross[x].nm);
                s_st_n++;
            }
            k = ng;
            if (ng == 64) break;
            strcpy(grp[ng++], pre);
        }
        s_st[s_st_n].part = story_part(d, e, pre);
        if (strstr(s_mem_map, "07a_") && v3_at(l + 4).x > 340.0f) s_st[s_st_n].part = 5;      /* its zone says 4, its floor is in 5: he walked back for the other part, over and over, and it began again */
        s_st[s_st_n].cross = 0; s_st[s_st_n].at = v3_at(l + 4); s_st[s_st_n].g = k; s_st[s_st_n].done = 0; s_st[s_st_n].fails = 0; s_st[s_st_n].retry = 0;
        snprintf(s_st[s_st_n].nm, sizeof s_st[0].nm, "%s", nm);
        s_st_n++;
    }
    for (i = 0; i < sizeof s_order / sizeof *s_order; i++) if (strstr(s_mem_map, s_order[i].map)) {
        int a, b, n = 0;
        while (n < 24 && s_order[i].st[n]) n++;
        for (a = 0; a < s_st_n; a++) {
            for (b = 0; b < n; b++) if (!strncmp(s_st[a].nm, s_order[i].st[b], strlen(s_order[i].st[b]))) break;
            if (b < n) s_st[a].g = b; else { s_st[a].g = 0; s_st[a].done = 1; }
        }
        ng = n;
    }
    for (i = 0; i < sizeof s_st_end / sizeof *s_st_end; i++)
        if (strstr(s_mem_map, s_st_end[i].map) && ng < 64 && s_st_n < STORY_MAX) {
            memset(&s_st[s_st_n], 0, sizeof s_st[0]);
            s_st[s_st_n].at = s_st_end[i].at; s_st[s_st_n].g = ng++; s_st[s_st_n].part = -1;
            snprintf(s_st[s_st_n].nm, sizeof s_st[0].nm, "the end of the level");
            s_st_n++;
        }
    s_st_groups = ng;
    for (i = 0; i < (uint32_t)s_st_n; i++) {      /* where its own side starts is no place to go to, unless the group has nothing else */
        int k, cov = 0;
        if (!strstr(s_st[i].nm, "_mars") && !strstr(s_st[i].nm, "_hum")) continue;
        for (k = 0; k < s_st_n; k++) if (s_st[k].g == s_st[i].g && strstr(s_st[k].nm, "_cov")) cov = 1;
        if (cov) s_st[i].done = 1;
    }
    for (i = 0; i < (uint32_t)s_st_n; i++) {      /* nor is where a vehicle comes in from (Outskirts' Ghosts: 108 back along the beach) */
        static const char *veh[] = { "_ghost", "_phantom", "_creep", "_shadow", "_banshee", "_wraith", "_spectre", "_dropship" };
        int k, v = 0, inf = 0;
        for (k = 0; k < 8; k++) if (strstr(s_st[i].nm, veh[k])) v = 1;
        if (!v) continue;
        for (k = 0; k < s_st_n; k++) if (s_st[k].g == s_st[i].g && strstr(s_st[k].nm, "_cov_inf")) inf = 1;
        if (s_st[i].g == s_st_groups - 2 && !strcmp(s_st[s_st_n - 1].nm, "the end of the level")) inf = 1;     /* the last group: straight on to the end */
        if (inf) s_st[i].done = 1;
    }
    { uint32_t sd = ob_scnr(); if (sd) story_switches(sd); }
    { int last = -9, k; for (k = 0; k < s_st_n; k++) if (s_st[k].g != last) { last = s_st[k].g; bot_log("[BOT] story: group %d (%s) is in part %d\n", last + 1, s_st[k].nm, s_st[k].part); } }
    bot_log("[BOT] story: %s: %d places in %d groups\n", s_mem_map, s_st_n, ng);
}
/* every floor point it can walk to from `a` */
static int story_flood(int a)
{
    int h = 0, n = 0, k, i, x, y, tot = g_h2_ng_n;
    DWORD now = GetTickCount();
    memset(s_st_reach, 0, NG_MAX);
    for (k = 0; k < 12; k++) {      /* where it got stuck lately (a locked door, its lights red): a wall for now */
        V3 p = s_ng_block[k].at;
        int cx = (int)floorf(p.x / NG_G + 0.5f), cy = (int)floorf(p.y / NG_G + 0.5f);
        if (!s_ng_block[k].until || (int)(s_ng_block[k].until - now) < 0) continue;
        for (x = -2; x <= 2; x++) for (y = -2; y <= 2; y++)
            for (i = g_h2_ng_h[ng_key(cx + x, cy + y)]; i >= 0; i = g_h2_ng[i].next)
                if (g_h2_ng[i].x == cx + x && g_h2_ng[i].y == cy + y && fabsf(g_h2_ng[i].z - p.z) < 1.0f) s_st_reach[i] = 2;
    }
    if (s_st_reach[a] == 2) {       /* standing right at such a spot: this side of it is open */
        V3 me = ng_v(a);
        for (k = 0; k < 12; k++) {
            V3 p = s_ng_block[k].at;
            if (!s_ng_block[k].until || (int)(s_ng_block[k].until - now) < 0 || dist2d(p, me) > 2.0f || fabsf(p.z - me.z) > 1.0f) continue;
            for (x = -6; x <= 6; x++) for (y = -6; y <= 6; y++)
                for (i = g_h2_ng_h[ng_key(g_h2_ng[a].x + x, g_h2_ng[a].y + y)]; i >= 0; i = g_h2_ng[i].next) {
                    V3 q = ng_v(i);
                    if (g_h2_ng[i].x != g_h2_ng[a].x + x || g_h2_ng[i].y != g_h2_ng[a].y + y || s_st_reach[i] != 2) continue;
                    if ((q.x - p.x) * (me.x - p.x) + (q.y - p.y) * (me.y - p.y) > 0.05f) s_st_reach[i] = 0;
                }
        }
    }
    s_st_q[n++] = a; s_st_reach[a] = 1;
    while (h < n) {
        int c = s_st_q[h++];
        for (k = 0; k < 9; k++) {
            int b = g_h2_ng[c].e[k];
            if (k == 8 && g_h2_ng[c].t[8] == 6 && GetTickCount() - s_visible_t < 4000) continue;      /* not over a swinging machine under fire */
            if (b >= 0 && b < tot && !s_st_reach[b]) { s_st_reach[b] = 1; s_st_q[n++] = b; }
        }
    }
    return n;
}
static void story_see(V3 me)
{
    int cx = (int)floorf(me.x / NG_G + 0.5f), cy = (int)floorf(me.y / NG_G + 0.5f), x, y, i;
    for (x = -8; x <= 8; x++) for (y = -8; y <= 8; y++) {
        if (x * x + y * y > 64) continue;
        for (i = g_h2_ng_h[ng_key(cx + x, cy + y)]; i >= 0; i = g_h2_ng[i].next)
            if (g_h2_ng[i].x == cx + x && g_h2_ng[i].y == cy + y && fabsf(g_h2_ng[i].z - me.z) < 1.5f) s_st_seen[i] = 1;
    }
}
/* no walk to this place: is its floor a short way down or across from floor it can reach? The best such leap becomes a link
 * (kind 5). After Cairo's airlock the way on is a drop to the docks below (2026-12-25). Where it fell to its death before
 * (SPOT_FALL): not again. Needs s_st_reach of story_flood */
static int story_leap_look(int cur)
{
    static uint8_t *isl;
    int p = ng_near(s_st[cur].at, 2.0f, 1.5f), h = 0, n = 0, i, k, x, y, ba = -1, bb = -1, rays = 0;
    float bc = 1e9f;
    if (p < 0 || s_st_reach[p] == 1) return 0;
    if (!isl && !(isl = (uint8_t *)malloc(NG_MAX))) return 0;
    memset(isl, 0, NG_MAX);
    isl[p] = 1; s_st_q[n++] = p;
    while (h < n) {
        int q = s_st_q[h++];
        for (k = 0; k < 8; k++) { int b = g_h2_ng[q].e[k]; if (b >= 0 && b < g_h2_ng_n && !isl[b] && s_st_reach[b] != 1) { isl[b] = 1; s_st_q[n++] = b; } }
    }
    for (i = 0; i < g_h2_ng_n && rays < 3000; i++) {
        int out = 0;
        V3 a;
        if (s_st_reach[i] != 1 || g_h2_ng[i].e[8] >= 0) continue;
        for (k = 0; k < 8; k++) out += g_h2_ng[i].e[k] >= 0 && !g_h2_ng[i].t[k];
        if (out == 8) continue;
        a = ng_v(i);
        for (k = 0; k < s_spot_n; k++) if (s_spots[k].kind == SPOT_FALL && dist3d(a, v3(s_spots[k].x, s_spots[k].y, s_spots[k].z)) < 0.9f) break;
        if (k < s_spot_n) continue;
        for (x = -10; x <= 10; x++) for (y = -10; y <= 10; y++) {
            int j;
            if (x * x + y * y > 100 || x * x + y * y < 1) continue;
            for (j = g_h2_ng_h[ng_key(g_h2_ng[i].x + x, g_h2_ng[i].y + y)]; j >= 0; j = g_h2_ng[j].next) {
                V3 b, up;
                float hz, dz, cost;
                if (!isl[j] || g_h2_ng[j].x != g_h2_ng[i].x + x || g_h2_ng[j].y != g_h2_ng[i].y + y) continue;
                b = ng_v(j); hz = dist2d(a, b); dz = b.z - a.z;
                if (dz > 0.9f || dz < -9.0f || (dz > -0.5f && hz > 2.6f) || hz > 1.6f + 0.9f * sqrtf(dz < 0 ? -dz * 0.53f : 0.0f) + (dz > -0.5f ? 1.0f : 0.4f)) continue;      /* what it covers in the time the fall takes */
                cost = hz + (dz < 0 ? -0.35f * dz : 2.0f + 2.0f * dz);
                for (k = 0, out = 0; k < 8; k++) out += g_h2_ng[j].e[k] >= 0;
                cost += (8 - out) * 0.25f;      /* land on the middle of it, not on its rim */
                if (cost >= bc) continue;
                up = v3(b.x, b.y, (dz > 0 ? b.z : a.z) + 0.9f);
                rays += 2;
                if (!ray_test(NONE_IDX, NONE_IDX, v3(a.x, a.y, a.z + 0.9f), up, 0x0084000Du) ||
                    !ray_test(NONE_IDX, NONE_IDX, up, v3(b.x, b.y, b.z + 0.25f), 0x0084000Du)) continue;
                bc = cost; ba = i; bb = j;
            }
        }
    }
    if (ba < 0) {
        static DWORD said;
        if (GetTickCount() - said > 60000) {       /* how far apart they are */
            int j, ca = -1, cb = -1, na = 0, sa, sb; float cd = 1e9f;
            said = GetTickCount();
            for (i = 0; i < g_h2_ng_n; i++) na += s_st_reach[i] == 1;
            sa = na / 1500 + 1; sb = n / 1500 + 1;      /* a sample of each: all against all held the game for 53 s (190775 points, Delta Halo 06:13:57, 2027-01-01) */
            for (i = 0, na = 0; i < g_h2_ng_n; i++) if (s_st_reach[i] == 1 && na++ % sa == 0)
                for (j = 0; j < n; j += sb) {
                    float dx = (float)(g_h2_ng[i].x - g_h2_ng[s_st_q[j]].x), dy = (float)(g_h2_ng[i].y - g_h2_ng[s_st_q[j]].y), dz = (g_h2_ng[i].z - g_h2_ng[s_st_q[j]].z) * 2.0f, q = dx * dx + dy * dy + dz * dz;
                    if (q < cd) { cd = q; ca = i; cb = s_st_q[j]; }
                }
            if (ca >= 0) { V3 a = ng_v(ca), b = ng_v(cb);
                bot_log("[BOT] story: no leap to %s (%d floor points there, %d rays): nearest %.1f %.1f %.1f and %.1f %.1f %.1f\n", s_st[cur].nm, n, rays, a.x, a.y, a.z, b.x, b.y, b.z); }
        }
        return 0;
    }
    {
        V3 a = ng_v(ba), b = ng_v(bb);
        g_h2_ng[ba].t[8] = 5; g_h2_ng[ba].e[8] = bb; g_h2_ng_x++;
        s_ngr_n = 0;
        bot_log("[BOT] story: a leap to %s's floor: %.1f %.1f %.1f to %.1f %.1f %.1f (%d floor points there, %d rays)\n", s_st[cur].nm, a.x, a.y, a.z, b.x, b.y, b.z, n, rays);
    }
    return 1;
}
/* 1: *g is where to go */
static int s_leap_cur, s_leap_ok;
static void story_leap_gt(void) { s_leap_ok = story_leap_look(s_leap_cur); }
static int story_leap(int cur) { s_leap_cur = cur; s_leap_ok = 0; return gt_run(story_leap_gt) && s_leap_ok; }

/* it died near here before, and it knows of a heavy weapon lying about (seen on an earlier try): that first */
static int story_arm(V3 me, DWORD now, V3 *g)
{
    static int going = -1;
    static char map[64];
    if (strcmp(map, s_mem_map)) { snprintf(map, sizeof map, "%s", s_mem_map); s_arm_t = now; going = -1; }
    if (now - s_arm_t > 60000 || MEM32(s_mine_obj + 0x14) != NONE_IDX) { going = -1; return 0; }      /* only right after coming back: not back for it once it is through */
    static DWORD t0, tried[WSP_MAX];
    int i, n = 0, a, best = -1;
    float bd = 45.0f;
    if (going >= 0) {
        WSpot *w = &s_wsp[going];
        if (going >= s_wsp_n || w->k == s_cur_wk || w->k == s_oth_wk) { going = -1; }
        else if (now - t0 > 45000 || (dist2d(me, w->at) < 1.0f && fabsf(me.z - w->at.z) < 1.2f && s_pick_idx == NONE_IDX && now - w->seen_t > 6000)) {
            bot_log("[BOT] lesson: no %s to be had at %.1f %.1f\n", wk_name(w->k), w->at.x, w->at.y);
            going = -1;
        } else { a = ng_near(w->at, 1.5f, 1.4f); if (a >= 0) { *g = ng_v(a); return 1; } going = -1; }
    }
    if (now - s_visible_t < 3000) return 0;
    solo_lessons(me);
    for (i = 0; i < 8; i++) if (s_lesson[i].n && dist3d(s_lesson[i].at, me) < 60.0f) n += s_lesson[i].n;
    if (n < 3) return 0;
    for (i = 0; i < s_wsp_n && i < WSP_MAX; i++) {
        WSpot *w = &s_wsp[i];
        float d = dist3d(w->at, me), pw = s_wk[w->k].power;
        if (w->k == s_cur_wk || w->k == s_oth_wk || pw < 0.35f || (tried[i] && now - tried[i] < 50000)) continue;
        if (s_cur_wk >= 0 && s_oth_wk >= 0 && pw <= s_wk[s_cur_wk].power + 0.04f && pw <= s_wk[s_oth_wk].power + 0.04f) continue;
        if (flood_drive() && (w->at.x < me.x - 6.0f || d > 25.0f)) continue;      /* not back into what he got out of */
        if (strstr(s_mem_map, "06a_sentinelwalls") && w->at.z > me.z + 2.0f) continue;      /* down the holes only */
        if (d < bd && ng_near(w->at, 1.5f, 1.4f) >= 0) { bd = d; best = i; }
    }
    if (best < 0) return 0;
    going = best; t0 = tried[best] = now;
    bot_log("[BOT] lesson: died %d times round here: the %s at %.1f %.1f first (%.0f away)\n", n, wk_name(s_wsp[best].k), s_wsp[best].at.x, s_wsp[best].at.y, bd);
    *g = ng_v(ng_near(s_wsp[best].at, 1.5f, 1.4f));
    return 1;
}
/* a stage that ends only when the enemy's vehicles are destroyed (Metropolis' street before the hospital: its script waits for
 * every Ghost and Wraith, then opens the doors): the heavy weapon that lies there first, then after them */
static const struct { const char *map, *from, *to, *key; V3 kit; } s_siege[] = {
    { "03b_newmombasa", "e21_", "e22_", "rocket_launcher", { 361.8f, 118.4f, -14.8f } },
};
static int st_group_of(const char *pre)
{
    int i;
    for (i = 0; i < s_st_n; i++) if (!strncmp(s_st[i].nm, pre, strlen(pre))) return s_st[i].g;
    return -1;
}
static int story_siege(V3 me, DWORD now, V3 *g)
{
    static DWORD at_t, set_t, no_t, said_t; static int saw, kit_on;
    static uint32_t last;
    uint32_t size, hw, data, i, best = NONE_IDX;
    int q, k, a, have = 0, n = 0, armed = 0;
    float bd = 200.0f;
    V3 bat = me;
    for (q = 0; q < (int)(sizeof s_siege / sizeof s_siege[0]) && !strstr(s_mem_map, s_siege[q].map); q++);
    if (q == (int)(sizeof s_siege / sizeof s_siege[0]) || (k = st_group_of(s_siege[q].from)) < 0 || s_st_g < k || s_st_g > st_group_of(s_siege[q].to)) return 0;
    if (dist3d(me, s_siege[q].kit) > 80.0f || !pool(0x5020C8, &size, &hw, &data)) return 0;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj;
        V3 at;
        if (!MEM16(e) || !MEM8(e + 9) || !(obj = object_ptr(MEM32(e + 0x18))) || (MEMF(obj + 0xEC) <= 0.0f && MEMF(obj + 0xF0) <= 0.0f)) continue;
        if (!teams_enemy((int16_t)MEM16(s_mine_obj + 0x138), (int16_t)MEM16(obj + 0x138))) continue;
        k = enemy_kind(obj);
        if ((k != EK_WRAITH && k != EK_GHOST) || strstr(tag_name(MEM32(obj)), "turrets")) continue;
        at = v3_at(obj + 0x30);
        if (dist3d(at, s_siege[q].kit) > 75.0f) continue;      /* one left behind in the park does not count for the script */
        n++;
        if (dist3d(at, me) < bd) { bd = dist3d(at, me); best = MEM32(e + 0x18); bat = at; }
    }
    if (best != NONE_IDX) s_siege_t = now;
    for (k = 0; k < 4; k++) {
        uint32_t w = object_ptr(MEM32(s_mine_obj + 0x218 + k * 4));
        if (MEM32(s_mine_obj + 0x218 + k * 4) == NONE_IDX || !w) continue;
        if (strstr(tag_name(MEM32(w)), s_siege[q].key)) { armed = 1; if (weapon_rounds(w) + (int16_t)MEM16(w + 0x22C) > 0) have = 1; } /* the spare ones too: reloading read as empty and sent him off in the middle of the fight (2026-12-31 12:42:23) */
    }
    if (kit_on && s_life_t > set_t) kit_on = 0;
    if (!have && !(n == 0 && s_siege_t && now - s_siege_t > 12000) /* all of them wrecks: a minute for a launcher nobody needs (16:02:49-16:03:45, run 4) */ && (MEM32(s_mine_obj + 0x14) == NONE_IDX || !s_ng_tank) /* a Ghost cannot beat a Wraith: it takes him to the rockets */ && (!no_t || s_life_t > no_t || now - no_t > 180000) && (a = ng_near(s_siege[q].kit, 2.0f, 1.5f)) >= 0) {
        if (!kit_on || now - set_t > 120000) { if (kit_on) { kit_on = 0; no_t = now; return 0; } kit_on = 1; set_t = now; at_t = 0; bot_log("[BOT] story: the %s at %.0f %.0f first (%.0f away): %d vehicles to destroy\n", s_siege[q].key, s_siege[q].kit.x, s_siege[q].kit.y, dist3d(me, s_siege[q].kit), n); }
        if (dist3d(me, ng_v(a)) < 1.3f) { if (!at_t) at_t = now; if (now - at_t > 5000) { kit_on = 0; no_t = now; bot_log("[BOT] story: no %s there\n", s_siege[q].key); return 0; } }
        s_kit_t = now; s_kit_at = ng_v(a);
        *g = ng_v(a);
        return 1;
    }
    kit_on = 0;
    (void)armed;
    if (best == NONE_IDX) { if (saw) { saw = 0; bot_log("[BOT] story: every vehicle destroyed: on\n"); } last = NONE_IDX; return 0; }
    saw = 1;
    if ((a = ng_near(bat, 6.0f, 4.0f)) < 0) return 0;
    if (best != last && now - said_t > 5000) { said_t = now; last = best; bot_log("[BOT] story: after the %s at %.1f %.1f (%.0f away, %d left)\n", s_ek_names[enemy_kind(object_ptr(best))], bat.x, bat.y, bd, n); }
    *g = ng_v(a);
    return 1;
}
/* Metropolis' Scarab: a moving machine; its floor is in its own first node's frame (forward, left, up, position) */
typedef struct { V3 f, l, u, p; } Frame;
static uint32_t s_scarab;
static int scarab_frame(DWORD now, Frame *fr)
{
    static DWORD look_t;
    uint32_t o, m;
    if (!strstr(s_mem_map, "03b_newmombasa")) return 0;
    if (now - look_t > 2000) {
        uint32_t size, hw, data, i;
        look_t = now; s_scarab = NONE_IDX;
        if (!pool(0x4ECBD0, &size, &hw, &data)) return 0;
        for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size;
            const char *n;
            if (!MEM16(e) || MEM8(e + 3) == 0 || !(o = MEM32(e + 8)) || !(n = tag_name(MEM32(o))) || !strstr(n, "scarab\\scarab")) continue;
            s_scarab = ((uint32_t)MEM16(e) << 16) | i;
            break;
        }
    }
    if (s_scarab == NONE_IDX || !(o = object_ptr(s_scarab)) || !MEM16(o + 0x116)) return 0;
    m = o + MEM16(o + 0x116);
    fr->f = v3_at(m + 4); fr->l = v3_at(m + 16); fr->u = v3_at(m + 28); fr->p = v3_at(m + 40);
    return 1;
}
/* a running jump over a gap: back a little, run, jump at the rim, on over it. Whatever else it is doing */
static V3 s_vt_from, s_vt_to; static DWORD s_vt_t, s_vt_run, s_rim_t;     /* s_rim_t: on a narrow place over nothing: no step past its floor */
static int vault_step(V3 me, DWORD now, V3 *move)
{
    float dx = s_vt_to.x - s_vt_from.x, dy = s_vt_to.y - s_vt_from.y, l = sqrtf(dx * dx + dy * dy), u;
    V3 back;
    if (!s_vt_t || l < 0.1f) return 0;
    dx /= l; dy /= l;
    u = (me.x - s_vt_from.x) * dx + (me.y - s_vt_from.y) * dy;
    if (now - s_vt_t > 9000 || (s_vt_run && now - s_vt_run > 4000) || (u > 0.8f * l && fabsf(me.z - s_vt_to.z) < 0.5f) || me.z < s_vt_to.z - 1.5f) {
        bot_log("[BOT] leap: over at %.1f %.1f %.1f after %lu ms\n", me.x, me.y, me.z, (unsigned long)(now - s_vt_t));
        s_vt_t = s_vt_run = 0;
        return 0;
    }
    back = v3(s_vt_from.x - dx * 1.6f, s_vt_from.y - dy * 1.6f, me.z);
    if (!s_vt_run && dist2d(me, back) < 0.35f) s_vt_run = now;
    if (!s_vt_run) { move->x = back.x - me.x; move->y = back.y - me.y; }
    else {
        move->x = s_vt_to.x + dx - me.x; move->y = s_vt_to.y + dy - me.y; s_leap_t = now;
        if (u > -0.12f && u < 0.6f && now - s_vt_run > 200) s_jump_until = now + 100;
    }
    s_unstick_until = 0; s_slow_t = 0; s_stuck_t = now; s_probe_off_until = now + 300;
    return 1;
}
/* the platform's rim and the deck of the Scarab: the shortest clear leap */
static V3 s_vl_c; static int s_vl_a, s_vl_b, s_vl_n, s_vl_m, s_vl_rays;
static void scarab_leap_look(void)
{
    int i, j, k, x, y, out; float bc = 1e9f;
    s_vl_a = s_vl_b = -1; s_vl_n = s_vl_m = s_vl_rays = 0;
    for (i = 0; i < g_h2_ng_n; i++) {
        V3 a = ng_v(i);
        if (a.x < 480.4f || a.x > 485.6f || a.y < 6.4f || a.y > 9.0f || fabsf(a.z + 5.6f) > 0.4f) continue;
        s_vl_m++;
        for (x = -4; x <= 4; x++) for (y = -10; y <= -4; y++)
            for (j = g_h2_ng_h[ng_key(g_h2_ng[i].x + x, g_h2_ng[i].y + y)]; j >= 0; j = g_h2_ng[j].next) {
                V3 b, up; float cost;
                if (g_h2_ng[j].x != g_h2_ng[i].x + x || g_h2_ng[j].y != g_h2_ng[i].y + y) continue;
                b = ng_v(j);
                if (b.z < s_vl_c.z + 2.0f || b.z > -6.3f) continue;
                s_vl_n++;
                for (k = 0, out = 0; k < 8; k++) out += g_h2_ng[j].e[k] >= 0 && fabsf(ng_v(g_h2_ng[j].e[k]).z - b.z) < 0.4f;
                if (out < 7) continue;
                cost = dist2d(a, b) + 0.1f * fabsf(a.x - 484.8f);
                if (cost >= bc || s_vl_rays > 4000) continue;
                up = v3(b.x, b.y, a.z + 0.9f); s_vl_rays++;
                if (!ray_test(NONE_IDX, NONE_IDX, v3(a.x, a.y, a.z + 0.9f), up, 0x0080000Du) || !ray_test(NONE_IDX, NONE_IDX, v3(a.x, a.y + 1.2f, a.z + 0.5f), v3(b.x, b.y, a.z + 0.4f), 0x0080000Du) ||
                    !ray_test(NONE_IDX, NONE_IDX, up, v3(b.x, b.y, b.z + 0.25f), 0x0080000Du)) continue;
                bc = cost; s_vl_a = i; s_vl_b = j;
            }
    }
}
/* enemies alive within r of a place; *near_at: the nearest to me */
static int foes_at(V3 mid, float r, V3 me, V3 *near_at)
{
    uint32_t size, hw, data, i; float bd = 1e9f; int n = 0;
    if (!pool(0x5020C8, &size, &hw, &data)) return 0;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj;
        V3 at;
        if (!MEM16(e) || !MEM8(e + 9) || !(obj = object_ptr(MEM32(e + 0x18))) || (MEMF(obj + 0xEC) <= 0.0f && MEMF(obj + 0xF0) <= 0.0f)) continue;
        if (!teams_enemy((int16_t)MEM16(s_mine_obj + 0x138), (int16_t)MEM16(obj + 0x138))) continue;
        at = v3_at(obj + 0x30);
        if (dist3d(at, mid) > r) continue;
        n++;
        if (near_at && dist3d(at, me) < bd) { bd = dist3d(at, me); *near_at = at; }
    }
    return n;
}
/* a lift whose panel is dead: the script waits for the last of a wave (Oracle's control room, hs_04b: ai_nonswarm_count = 0, ai_living_count = 0), and one
 * sits where he does not see it (2026-12-28 6 min, 2026-12-30 6 min and more of pressing). Every enemy actor there is, awake or not; the nearest: *at */
static DWORD s_dead_lift, s_lift_on /* a run for the lift since */;
static int left_over(V3 me, float r, V3 *at)
{
    static DWORD said; uint32_t size, hw, data, i; float bd = 1e9f; int n = 0, tell = GetTickCount() - said > 15000;
    if (!pool(0x5020C8, &size, &hw, &data)) return 0;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj; V3 p; float d;
        if (!MEM16(e) || !(obj = object_ptr(MEM32(e + 0x18))) || !teams_enemy((int16_t)MEM16(s_mine_obj + 0x138), (int16_t)MEM16(obj + 0x138))) continue;
        p = v3_at(obj + 0x30); d = dist3d(p, me);
        if (d > r) continue;
        if (tell) { said = GetTickCount(); bot_log("[BOT] story: still there: %s at %.1f %.1f %.1f (%.0f away), awake %d, body %.2f shields %.2f\n", tag_name(MEM32(obj)) ? tag_name(MEM32(obj)) : "?", p.x, p.y, p.z, d, MEM8(e + 9), MEMF(obj + 0xEC), MEMF(obj + 0xF0)); }
        n++;
        if (d < bd) { bd = d; *at = p; }
    }
    if (tell && !n) { said = GetTickCount(); bot_log("[BOT] story: nobody left within %.0f\n", r); }
    return n;
}
static V3 on_frame(const Frame *fr, float x, float y, float z)
{
    return v3(fr->p.x + fr->f.x * x + fr->l.x * y + fr->u.x * z, fr->p.y + fr->f.y * x + fr->l.y * y + fr->u.y * z, fr->p.z + fr->f.z * x + fr->l.z * y + fr->u.z * z);
}
/* the end of Metropolis: along the walkway to its last platform, where the Scarab stops; its deck cleared from there, then a
 * leap down onto it, in by the stairwell (that is what brings out the last of its crew), and after every one of them */
static int story_scarab(V3 me, DWORD now, V3 *g)
{
    static DWORD said, here_t, look_t, was_t, gun_t, gun_last, on_t, clear_t; static V3 was_at; static int gen = -1, linked, been_in; static V3 to; static int have;
    Frame fr;
    int a;
    if (st_group_of("e23_") < 0 || s_st_g < st_group_of("e23_") || me.x < 414.0f || !scarab_frame(now, &fr)) return 0;
    if (gen != g_h2_ng_gen) { gen = g_h2_ng_gen; linked = 0; been_in = 0; g_h2_ng_on_want = 0; }
    V3 d = v3(me.x - fr.p.x, me.y - fr.p.y, me.z - fr.p.z), lo;
    int rest = fr.p.x > 484.0f && fr.f.x > 0.95f;
    lo = v3(d.x * fr.f.x + d.y * fr.f.y + d.z * fr.f.z, d.x * fr.l.x + d.y * fr.l.y + d.z * fr.l.z, d.x * fr.u.x + d.y * fr.u.y + d.z * fr.u.z);
    int on = rest && fabsf(lo.x) < 12.0f && fabsf(lo.y) < 5.0f && lo.z > 0.3f && me.z < -6.3f;
    if (rest && g_h2_ng_on_want == 0 && g_h2_ng_full == g_h2_ng_gen) {
        g_h2_ng_on_mid = fr.p;
        g_h2_ng_on[0] = on_frame(&fr, 0, 0, 5.0f); g_h2_ng_on[1] = on_frame(&fr, 0, 2.2f, 2.6f); g_h2_ng_on[2] = on_frame(&fr, 0, 0, 1.6f); g_h2_ng_on[3] = on_frame(&fr, -3.9f, 0, 2.0f);
        InterlockedExchange(&g_h2_ng_on_want, 1);
    }
    if (rest && g_h2_ng_on_want == 3 && !linked) {      /* the platform's edge and the nearest of the deck */
        int i, k;
        s_vl_c = fr.p; s_vl_a = -1;
        linked = gt_run(scarab_leap_look);
        if (linked && s_vl_a >= 0) { s_vt_from = ng_v(s_vl_a); s_vt_to = ng_v(s_vl_b); }
        if (linked) bot_log("[BOT] story: onto the Scarab: %s %.1f %.1f %.1f to %.1f %.1f %.1f (%d points on the platform, %d pairs, %d rays)\n", s_vl_a >= 0 ? "a leap from" : "no leap found, last", s_vt_from.x, s_vt_from.y, s_vt_from.z, s_vt_to.x, s_vt_to.y, s_vt_to.z, s_vl_m, s_vl_n, s_vl_rays);
    }
    a = ng_near(v3(484.5f, 9.0f, -5.6f), 3.0f, 3.0f);
    if (!on) {
        if (a < 0) return 0;
        if (me.x < 434.0f && me.z > -7.0f && me.y < 70.0f && !(me.y < 12.9f)) {      /* the bend square: no cutting its corner, there is nothing under it */
            *g = v3(431.0f, 12.2f, -5.6f); s_kit_t = now;
            return 1;
        }
        if (me.x > 466.0f && me.x < 481.2f && me.z > -6.3f && me.y > 10.0f && !s_vt_t) {      /* the walkway meets the last platform: straight on, then the turn. He cut that corner and fell 11 deep (479.5,10.3, 2026-12-31 12:46:18) */
            int c = ng_near(v3(482.4f, 11.8f, -5.6f), 1.0f, 0.6f);
            if (c >= 0) { s_rim_t = now; *g = ng_v(c); g->y = 11.8f; was_at = me; was_t = now; here_t = now; return 1; }
        }
        if (dist3d(me, ng_v(a)) > 6.0f) { s_kit_t = now; here_t = now; } else if (!s_vt_t) { s_deck_t = now; on_t = 0; }
        if (s_vt_t && me.y < 7.0f) { s_deck_t = 0; s_aboard_t = now; }      /* in the air: the shotgun out before he lands (he swapped guns in a two-second duel, 09:43) */
        if (dist3d(me, was_at) > 2.5f || now - was_t > 3000) here_t = now;      /* back from a checkpoint */
        int left = foes_at(fr.p, 16.0f, me, NULL), gun = 0;
        static int left0; static DWORD left_t, stall_said;      /* four of them below, out of the gun's sight: 2.5 min on it for nothing, then 24 s of the leap still sitting in it (16:16:25-16:19:15, run 4) */
        if (left != left0 || !rest || s_life_t > left_t) { left0 = left; left_t = now; }
        int stall = rest && left <= 4 && now - left_t > 25000;
        if (stall) { s_deck_go = now; if (now - stall_said > 30000) { stall_said = now; bot_log("[BOT] story: %d of the Scarab's crew left and none hit for 25 s: down there\n", left); } }
        if (rest && (left <= 2 || stall) && dist3d(me, ng_v(a)) < 8.0f && !((s_cur_wk >= 0 && !strcmp(s_wk[s_cur_wk].key, "shotgun")) || (s_oth_wk >= 0 && !strcmp(s_wk[s_oth_wk].key, "shotgun")))) {
            if (now - gun_last > 5000 || MEM32(s_mine_obj + 0x14) != NONE_IDX) { gun_t = now; s_deck_go = now; }      /* the 14 s ran out while he still sat in the gun: down with the rifle, dead twice (16:27:50, 16:29:02) */
            gun_last = now;
            if (now - gun_t < 14000) { s_aboard_t = now; gun = 1; }      /* the shotgun by the crates first: it is narrow in there */
        }
        if (gun || !rest || !linked || g_h2_ng_on_want != 3 || s_vl_a < 0 || s_my_sh < 0.95f || (now - here_t < 240000 && left > 2 && !stall && now - s_visible_t < 30000)) {
            if (me.z > -6.3f && me.y < 13.0f) s_rim_t = now;
            if (now - said > 20000) { said = now; bot_log("[BOT] story: along the walkway to where the Scarab stops (%.0f away)\n", dist3d(me, ng_v(a))); }
            *g = ng_v(a);
            if (left && now - s_visible_t > 4000 && dist3d(me, ng_v(a)) < 8.0f && !gun) {      /* the last of them out of sight below: along the edge, a look from each end (40 s stood still, then down onto three, 2026-12-28) */
                static const float px[4] = { 484.9f, 481.2f, 483.2f, 480.8f }, py[4] = { 7.2f, 7.4f, 7.0f, 8.6f };
                int q = (now / 5000) & 3, w = ng_near(v3(px[q], py[q], -5.6f), 1.2f, 0.6f);
                if (w >= 0) *g = ng_v(w);
            }
            was_at = me; was_t = now;
            return 1;
        }
        s_kit_t = now;      /* now: down onto it */
        was_at = me; was_t = now;
        if (now - s_st_riding < 300 || MEM32(s_mine_obj + 0x14) != NONE_IDX) { s_deck_go = now; if (now > s_exit_until + 1500) s_exit_until = now + 900; } else      /* off the platform's turret first: the leap's clock ran out on it, 9 s each (2026-12-31 13:00:37) */
        if (!s_vt_t && dist2d(me, s_vt_from) < 5.0f && me.z > -6.3f) { s_vt_t = now; s_vt_run = 0; bot_log("[BOT] leap: down onto the Scarab, from %.1f %.1f\n", me.x, me.y); }
        *g = v3(s_vt_from.x, s_vt_from.y + 1.6f, s_vt_from.z);
        return 1;
    }
    if (on) { s_deck_t = 0; if (!on_t) { on_t = now; clear_t = 0; been_in = 0; } s_aboard_t = now; }
    if (on && lo.x > -4.91f && lo.x < -2.93f && fabsf(lo.y) < 1.7f && lo.z > 1.1f && lo.z < 3.1f) { if (!been_in) bot_log("[BOT] story: in the Scarab's stairwell\n"); been_in = 1; }
    if (now - look_t > 1000 || !have) {      /* where to: the stairwell first, then the nearest of the crew */
        int n;
        V3 at = me;
        look_t = now;
        n = foes_at(fr.p, 16.0f, me, &at);
        to = on_frame(&fr, -3.9f, 0, 1.6f); have = 1;
        if (!been_in && now - on_t < 45000) {      /* the deck first, then his shields: going down brings out the last of them (09:08: down at a quarter of his shields, one still up here) */
            if (n) { to = at; clear_t = 0; }
            else { if (!clear_t) { clear_t = now; bot_log("[BOT] story: the Scarab's deck is clear, shields %.2f\n", s_my_sh); } if (s_my_sh < 0.95f && now - clear_t < 12000) to = me; }
        }
        if (been_in) to = n ? at : on_frame(&fr, ((now / 12000) & 1) ? 3.5f : -3.9f, 0, 1.6f);
        if (now - said > 10000) { said = now; bot_log("[BOT] story: on the Scarab: at %.1f %.1f %.1f of it, to %.1f %.1f %.1f, %d of the crew left\n", lo.x, lo.y, lo.z, to.x, to.y, to.z, n); }
    }
    if ((a = ng_near(to, 2.5f, 1.6f)) < 0) { *g = to; return 1; }
    *g = ng_v(a);
    return 1;
}
/* what a level's script waits for besides places and enemies: 0 an airlock (stand in it until the part of the level changes),
 * 1 a lift with a panel (onto it, press, ride), 2 a panel. via: floor in front of it, from there straight to `stand` */
static const struct { const char *map; int part; const char *from; int kind; V3 via, stand, sw, dev; } s_steps[] = {
    { "04a_gasgiant", 0, "rec_center", 0, { 97.0f, 0.0f, 70.0f }, { 102.3f, 1.9f, 70.0f }, { 0 } },
    { "04a_gasgiant", 3, "hangar_her", 1, { 120.8f, 0.0f, 64.5f }, { 122.9f, 0.0f, 64.5f }, { 123.65f, 0.0f, 65.1f } },
    { "04a_gasgiant", 3, "hangar_her", 2, { 147.3f, -6.15f, 40.0f }, { 147.5f, -6.15f, 40.0f }, { 148.3f, -6.15f, 41.25f }, { 150.2f, 0.0f, 43.8f } },
    { "04b_floodlab", 3, "lab_", 0, { 0.0f, 39.2f, 20.0f }, { 0.0f, 38.6f, 20.0f }, { 0 }, { 4.6f, 0.0f, 1.0f } },      /* between the lab's exit doors: the one behind has to shut (only once in there: dev.x) */
    { "04b_floodlab", 0, "control_", 1, { 0.0f, -3.2f, 32.5f }, { 0.0f, 0.95f, 32.5f }, { 0.0f, 1.5f, 33.0f } },      /* up to the cables */
    { "04b_floodlab", 1, "control_", 1, { 0.0f, 14.2f, 25.0f }, { 0.0f, 15.75f, 25.0f }, { 0.0f, 16.65f, 25.5f } },      /* after them: behind the shield, down to the power core */
    { "05a_deltaapproach", 0, "bridge_", 3, { -189.0f, -266.3f, 28.9f }, { -187.2f, -266.3f, 28.9f }, { -186.4f, -266.3f, 29.05f }, { -165.6f, -266.3f, 23.0f } },      /* the bunker's upper floor: the bridge comes out */
    { "05b_deltatowers", 0, "tower3", 1, { 146.6f, -24.4f, 19.4f }, { 149.0f, -24.38f, 19.4f }, { 149.79f, -24.38f, 19.72f } },      /* tower 3: down under the water */
    { "05b_deltatowers", 1, "tunnel_02", 1, { -70.6f, -40.3f, -52.5f }, { -73.0f, -40.32f, -52.5f }, { -73.8f, -40.32f, -52.24f } },      /* and up to the island */
};
#define STEP_N ((int)(sizeof s_steps / sizeof s_steps[0]))
static DWORD s_go_t;      /* on such a run: nothing turns it round */
static V3 s_face_at; static DWORD s_face_t;      /* through a narrow place: eyes on where it goes, no shooting */
static DWORD s_sw_drop_t;      /* over a ledge on purpose until then */
static V3 s_pit_to; static DWORD s_pit_t; static V3 s_sw_walk, s_press_at; static DWORD s_sw_walk_t, s_press_t, s_press_any /* the panel before any enemy */;      /* straight there, whatever the floor map says; the panel to press */
/* the bridge (two machines at one place, both 1 while it is in): the larger of the two, -1 none there */
static float bridge_in(V3 at)
{
    uint32_t size, hw, data, i; float m = -1.0f;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return -1.0f;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj;
        if (!MEM16(e) || MEM8(e + 3) != 7 || !(obj = MEM32(e + 8)) || dist3d(v3_at(obj + 0x64), at) > 1.5f) continue;
        if (MEMF(obj + 0x140) > m) m = MEMF(obj + 0x140);
    }
    return m;
}
/* the switch at a place (a control, type 8) has been pressed: Delta Halo's went from 1 to 0 within a second, the bridge itself comes
 * only after a save and 10 to 25 s of talk (2026-12-30: he held X there until he was dead, four times) */
static int panel_used(V3 at)
{
    static DWORD t; static V3 was; static int r;
    uint32_t size, hw, data, i;
    if (GetTickCount() - t < 100 && dist3d(was, at) < 0.1f) return r;
    t = GetTickCount(); was = at; r = 0;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return 0;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj;
        if (!MEM16(e) || MEM8(e + 3) != 8 || !(obj = MEM32(e + 8)) || dist3d(v3_at(obj + 0x30), at) > 1.0f) continue;
        if (MEMF(obj + 0x140) < 0.3f) r = 1;
    }
    return r;
}
static const V3 s_bunk_in = { -193.4f, -263.5f, 28.9f }, s_bunk_low = { -182.0f, -261.0f, 25.3f };
static DWORD s_bunk_hold;      /* the bunker's panel is pressed, the bridge not out yet: stay alive in there */
/* the door (or other machine) at a place: how far it is open, 0..1; -1 none there */
static float door_open(V3 at)
{
    uint32_t size, hw, data, i;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return -1.0f;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj;
        if (!MEM16(e) || MEM8(e + 3) != 7 || !(obj = MEM32(e + 8)) || dist3d(v3_at(obj + 0x30), at) > 1.5f) continue;
        return MEMF(obj + 0x140);
    }
    return -1.0f;
}
/* big lifts: platforms that are machines, so the floor map has nothing there. On from the doorway, near the middle all the way
 * (a stop on the way is not the end), off at the other end. 1: walk to *to, 2: on it, free to fight, 3: stand still */
static const struct { const char *map; V3 mid; float r, z_end; V3 from, out; int panel; } s_lifts[] = {      /* panel: started by one, only the ride itself is here */
    { "04b_floodlab", { 0.0f, 82.2f, 52.0f }, 8.0f, 22.0f, { 0.0f, 89.0f, 52.0f }, { -10.5f, 82.2f, 22.0f } },      /* the silo: 6 stages down */
    { "04b_floodlab", { 0.0f, 0.0f, 32.5f }, 3.0f, 91.0f, { 0 }, { 0 }, 1 },      /* control room to the cables, through three parts of the level */
};
static int lift_step(V3 me, int foe, DWORD now, V3 *to)
{
    static DWORD said, end_t; static float z0; static DWORD z_t;
    int k;
    for (k = 0; k < (int)(sizeof s_lifts / sizeof *s_lifts); k++) {
        V3 c = s_lifts[k].mid;
        float top = c.z, end = s_lifts[k].z_end, d = dist2d(me, c);
        int at_start = fabsf(me.z - top) < 1.3f;
        if (!strstr(s_mem_map, s_lifts[k].map)) continue;
        if (s_lifts[k].panel && (at_start || me.z > end - 0.6f || (g_h2_ng_bsp == 4 && me.z > 89.3f))) continue;      /* the tilted room above has floor from 91 on */
        if (at_start && d >= s_lifts[k].r - 1.5f && dist2d(me, s_lifts[k].from) < 3.2f) {
            if (foe) return 0;      /* what is in the way first */
            if (now - said > 15000) { said = now; bot_log("[BOT] lift: onto it at %.1f %.1f %.1f\n", c.x, c.y, c.z); }
            *to = v3(c.x, c.y, me.z);
            {   /* beside the line through the doorway: onto it first, or he presses against the frame (the silo, 2026-12-28: over 90 s) */
                V3 f = s_lifts[k].from; float ax = c.x - f.x, ay = c.y - f.y, l = sqrtf(ax * ax + ay * ay), t, off;
                if (l > 0.1f) {
                    ax /= l; ay /= l; t = (me.x - f.x) * ax + (me.y - f.y) * ay; off = fabsf((me.x - f.x) * ay - (me.y - f.y) * ax);
                    if (off > 0.7f && t < 1.0f) *to = v3(f.x + ax * t, f.y + ay * t, me.z);
                }
            }
            return 1;
        }
        if (d > s_lifts[k].r || me.z > (top > end ? top : end) + 1.5f || me.z < (top < end ? top : end) - 1.0f) continue;
        if (fabsf(me.z - z0) > 0.1f) { z0 = me.z; z_t = now; }
        if (fabsf(me.z - end) < 1.0f && now - z_t > 1500) {
            if (now - end_t > 15000) { end_t = now; bot_log("[BOT] lift: at the end, off by %.1f %.1f %.1f\n", s_lifts[k].out.x, s_lifts[k].out.y, s_lifts[k].out.z); }
            *to = s_lifts[k].out; return 1;
        }
        if (now - said > 15000) { said = now; bot_log("[BOT] lift: riding, at %.1f %.1f %.1f\n", me.x, me.y, me.z); }
        if (d > (s_lifts[k].panel ? 1.2f : 2.6f)) { *to = v3(c.x, c.y, me.z); return 1; }      /* turned, it has a gap from about 4 out */
        return foe ? 2 : 3;
    }
    return 0;
}
/* Oracle's cable room: three cables, 120 degrees apart and 15 out from the middle, to cut with the sword; the room (a machine, so
 * no floor map) turns after each. The cables are machines of their own: open means cut. 1: walk to *to, 2: at it, cut */
static int s_has_sword;
static DWORD s_cut_t, s_cut_shoot; static V3 s_cut_at;      /* s_cut_shoot: with the gun, from a few steps back: the end of a cut cable knocked it across the room into the pit */
static int s_cable_left; static V3 s_cable_at, s_cable_sw; static DWORD s_cable_t, s_cable_fin;      /* for the run to the next one */
static int cable_step(V3 me, int foe, int busy, DWORD now, V3 *to)      /* foe: one close; busy: several about or one shooting from farther */
{
    static DWORD look_t, said, turn_t, here_t, last_t; static uint32_t c[3]; static int n, was = -1, had;
    static V3 mv_at[3]; static int mv_have[3], mv_dirty; static DWORD mv_look, mv_t, fin_t; int mv_done = 0;
    int i, k = -1, left = 0;
    float bd = 1e9f, r = sqrtf(me.x * me.x + me.y * me.y);
    V3 at = v3(0, 0, 0);
    if (!strstr(s_mem_map, "04b_floodlab") || me.z < 50.0f || me.z > 100.0f || r > 22.0f || (me.z < (g_h2_ng_bsp == 4 ? 89.3f : 90.4f) && r < 3.0f) || (me.z < 87.0f && me.y > 60.0f)) return 0;
    if (now - look_t > 2000) {
        uint32_t size, hw, data, o; const char *nm;
        look_t = now; n = 0;
        if (!pool(0x4ECBD0, &size, &hw, &data)) return 0;
        for (i = 0; i < (int)hw && n < 3; i++) {
            uint32_t e = data + i * size;
            if (!MEM16(e) || MEM8(e + 3) != 7 || !(o = MEM32(e + 8)) || !(nm = tag_name(MEM32(o))) || !strstr(nm, "cableroom_cables")) continue;
            c[n++] = ((uint32_t)MEM16(e) << 16) | (uint32_t)i;
        }
    }
    for (i = 0; i < n; i++) {
        uint32_t o = object_ptr(c[i]), m; Frame fr; V3 q; float d;
        if (!o || !MEM16(o + 0x116) || MEMF(o + 0x140) > 0.3f) continue;
        m = o + MEM16(o + 0x116);
        fr.f = v3_at(m + 4); fr.l = v3_at(m + 16); fr.u = v3_at(m + 28); fr.p = v3_at(m + 40);
        q = on_frame(&fr, 0.0f, -14.95f, -20.5f); left++;
        if (now - mv_look >= 250) {      /* does the room turn? */
            if (mv_have[i] && dist3d(q, mv_at[i]) > 0.02f) { mv_t = now; mv_dirty = 1; }
            mv_at[i] = q; mv_have[i] = 1; mv_done = 1;
        }
        d = dist2d(q, me) - (i == was ? 3.0f : 0.0f);
        if (d < bd) { bd = d; k = i; at = q; }
    }
    if (mv_done) mv_look = now;
    /* the game saves while the room still turns after a cut: back from a death it turns on, and the floor scanned at once was the one of before
     * (2026-12-28: 20 falls at full health where the map had floor). While it turns: stay; at rest: the floor again */
    if (left && mv_dirty) {
        if (now - mv_t > 1000) { mv_dirty = 0; turn_t = 0; g_h2_ng_bsp = -2; bot_log("[BOT] cables: the room is at rest, me %.1f %.1f %.1f: its floor again\n", me.x, me.y, me.z); }
        *to = me; had = left; s_cross_t = now; return 3;      /* s_cross_t: no pushes by the floor map */
    }
    s_cable_left = left; s_cable_at = at; s_cable_t = now;
    if (now - said > 5000) { said = now; bot_log("[BOT] cables: %d of %d left, me %.1f %.1f %.1f, next at %.1f %.1f %.1f\n", left, n, me.x, me.y, me.z, at.x, at.y, at.z); }
    if (left < had) turn_t = here_t = now;
    if (n == 3 && !left && had) { fin_t = now; turn_t = 0; }
    if (n == 3 && !left && fin_t) {      /* the last one cut: the room swings back in 2 s, 14 s after the cut it drops: by then he should be at the lift, by a floor map of the room as it is */
        if (now - fin_t < 2800) { *to = me; had = 0; s_cross_t = now; return 3; }
        fin_t = 0; turn_t = 0; g_h2_ng_bsp = -2;
        bot_log("[BOT] cables: the last one is cut, me %.1f %.1f %.1f: the floor again, then to the lift\n", me.x, me.y, me.z);
    }
    if (now - last_t > 1500) here_t = now;
    last_t = now;
    had = left;
    if (turn_t && now - turn_t > 14000) { turn_t = 0; g_h2_ng_bsp = -2; }      /* the room has turned: its floor again */
    if (left && turn_t && r > 9.0f) { *to = me; return 3; }      /* turning: the floor it knows is wrong, there is a pit */
    if ((n == 3 && left == 0) || (n == 0 && g_h2_ng_bsp == 4)) {      /* all cut: back to the lift in the middle, its panel, and down; the room is coming apart */
        static DWORD ctl_t, down_said; static V3 sw; static int have;
        uint32_t size, hw, data, o; V3 wp, st; int g;
        if (now - ctl_t > 250) {
            ctl_t = now; have = 0;
            if (!pool(0x4ECBD0, &size, &hw, &data)) return 0;
            for (i = 0; i < (int)hw; i++) {
                uint32_t e = data + i * size; V3 q;
                if (!MEM16(e) || MEM8(e + 3) != 8 || !(o = MEM32(e + 8))) continue;
                q = v3_at(o + 0x30);
                if (q.z > 50.0f && q.z < 100.0f && q.x * q.x + q.y * q.y < 16.0f) { sw = q; have = 1; break; }
            }
        }
        if (!have) return 0;
        s_cable_fin = now; s_cable_sw = sw;
        if (now - down_said > 5000) { down_said = now; bot_log("[BOT] cables: all cut: to the lift's panel at %.1f %.1f %.1f, me %.1f %.1f %.1f\n", sw.x, sw.y, sw.z, me.x, me.y, me.z); }
        { float l = sqrtf(sw.x * sw.x + sw.y * sw.y), f = l > 0.95f ? (l - 0.8f) / l : 0.0f; st = v3(sw.x * f, sw.y * f, sw.z - 0.5f); }      /* its reach is about 0.9 */
        g = ng_on() ? ng_near(st, 1.5f, 1.5f) : -1;
        if (n == 3 && !ng_on() && dist2d(me, st) > 3.0f) { *to = me; s_cross_t = now; return 3; }      /* the scan runs */
        s_press_at = sw;
        if (dist2d(me, st) < 0.3f) { *to = me; s_press_t = s_press_any = now; return 3; }
        if (dist2d(me, st) < 0.8f) s_press_t = s_press_any = now;
        if (g_h2_ng_bsp == 4 && me.z < 90.3f) {      /* the dropped room: the walkway bends round holes on both sides, no corner cut there */
            float s = me.x < 0.0f ? -1.0f : 1.0f, ax = fabsf(me.x);
            if (ax < 1.7f && me.y > 1.2f && me.y < 3.0f) { *to = ax < 1.3f ? v3(s * 1.8f, me.y, me.z) : v3(s * 1.8f, 0.6f, me.z); return 4; }      /* dropped in behind the panel: pressed against its back for 20 s (12:24:57, 2027-01-01) */
            if (ax < 3.3f && me.y > -3.7f && me.y < 3.0f) { *to = v3(st.x, st.y, me.z); return 4; }
            if (ax < 5.4f && me.y > -3.8f && me.y < -2.2f) { *to = v3(s * 2.3f, -3.0f, me.z); return 4; }
            if (ax < 7.4f && me.y > -3.8f && me.y < -2.1f) { *to = v3(s * 4.8f, -3.0f, me.z); return 4; }
            if (ax > 6.6f && ax < 9.0f && me.y > -2.2f && me.y < 0.8f) { *to = v3(s * 6.9f, -2.7f, me.z); return 4; }
        }
        *to = g >= 0 && dist2d(me, st) > 2.0f ? (ng_next(me, ng_v(g), now, &wp) == 1 ? wp : me) : v3(st.x, st.y, me.z);
        return 1;
    }
    if (k < 0) return 0;
    was = k;
    if (!ng_on()) { *to = me; return 3; }
    if (((foe && (left > 1 || s_my_sh < 0.7f)) || (busy && now - here_t < (left > 2 ? 70000u : 12000u)) || s_my_sh < 0.5f) && dist2d(me, at) > 2.5f) {      /* thin them out first, from the alcove behind the console: the middle is open on all sides */
        int g = ng_near(v3(0.0f, 9.2f, 92.1f), 1.5f, 1.0f); V3 wp;
        if (foe || left < 3 || g < 0 || dist2d(me, ng_v(g)) < 2.2f || r > 11.0f || ng_next(me, ng_v(g), now, &wp) != 1) return 0;
        *to = wp;
        return 1;
    }
    {
        float l = sqrtf(at.x * at.x + at.y * at.y);
        static DWORD shot0, shot_last; static int tried = -1;      /* with a sword on him: no shots, they do nothing, and each Flood that came between began the 9 s in the open anew (2026-12-28) */
        int gun = tried != k + 10 * left && !s_has_sword, g = ng_near(v3(at.x / l * (l - (gun ? 4.6f : 1.5f)), at.y / l * (l - (gun ? 4.6f : 1.5f)), at.z - (gun ? 1.8f : 1.2f)), 2.5f, 3.5f);
        V3 wp;
        if (gun && g >= 0 && (dist2d(me, ng_v(g)) < 0.8f || (now - shot_last < 1000 && dist2d(me, at) < 7.5f))) {
            if (now - shot_last > 5000) { shot0 = now; bot_log("[BOT] cables: shooting it from %.1f away\n", dist3d(me, at)); }
            shot_last = now;
            if (now - shot0 > 9000) { tried = k + 10 * left; bot_log("[BOT] cables: shots do nothing: the sword\n"); }
            s_cut_t = s_cut_shoot = now; s_cut_at = at; *to = me;
            return 2;
        }
        if (dist2d(me, at) > 2.4f && g >= 0) {
            *to = ng_next(me, ng_v(g), now, &wp) == 1 ? wp : me;
            if (dist2d(me, ng_v(g)) > 0.7f) return 1;
        }
        *to = dist2d(me, at) > 1.4f ? v3(at.x, at.y, me.z) : me;
    }
    s_cut_t = now; s_cut_at = at;
    return 2;
}
/* windows between a ledge and the floor below: whole when the floor was scanned, so the map has no way there. Fight from the
 * ledge a while, then up to the glass, melee it and drop. 1: walk to *to, 2: and swing at the glass */
static const struct { const char *map; int part; float x0, x1, y0, y1, z; V3 in, out; DWORD wait; } s_panes[] = {
    { "04b_floodlab", 3, -12.0f, -3.9f, 44.0f, 66.0f, 22.0f, { -5.6f, 61.6f, 22.0f }, { -2.0f, 61.6f, 20.0f }, 25000 },      /* the lab: enemies keep coming till it stands on the floor */
};
static DWORD s_pane_t; static V3 s_pane_out;      /* going through one: when, and where it looks */
/* how many of the cables still hold; -1: none about */
static int cables_left(DWORD now)
{
    static DWORD look_t; static int left = -1;
    uint32_t size, hw, data, o; const char *nm; int i, n = 0;
    if (now - look_t < 2000) return left;
    look_t = now; left = -1;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return left;
    for (i = 0; i < (int)hw; i++) {
        uint32_t e = data + i * size;
        if (!MEM16(e) || MEM8(e + 3) != 7 || !(o = MEM32(e + 8)) || !(nm = tag_name(MEM32(o))) || !strstr(nm, "cableroom_cables")) continue;
        n++; if (left < 0) left = 0;
        if (MEMF(o + 0x140) <= 0.3f) left++;
    }
    return left;
}
static int pane_step(V3 me, int n_near, DWORD now, V3 *to)
{
    static DWORD here_t, last_t, go_t, lock_t;
    int k;
    for (k = 0; k < STEP_N; k++) {      /* in an airlock: to its far end and fight from there, or the door behind never shuts */
        V3 st = s_steps[k].stand;
        if (s_steps[k].kind || s_steps[k].dev.z != 1.0f || !strstr(s_mem_map, s_steps[k].map) || s_steps[k].part != g_h2_ng_bsp || fabsf(me.z - st.z) > 1.5f || dist2d(me, st) > s_steps[k].dev.x) continue;
        if (now - lock_t > 15000) bot_log("[BOT] airlock: staying at its far end, %.1f %.1f\n", st.x, st.y);
        lock_t = now;
        V3 wp;
        *to = dist2d(me, st) > 1.0f && ng_next(me, st, now, &wp) == 1 ? wp : v3(st.x, st.y, me.z);
        return dist2d(me, st) > 0.7f ? 1 : 3;
    }
    for (k = 0; k < (int)(sizeof s_panes / sizeof *s_panes); k++) {
        if (!strstr(s_mem_map, s_panes[k].map) || s_panes[k].part != g_h2_ng_bsp || fabsf(me.z - s_panes[k].z) > 0.9f ||
            me.x < s_panes[k].x0 || me.x > s_panes[k].x1 || me.y < s_panes[k].y0 || me.y > s_panes[k].y1) continue;
        if (now - last_t > 3000) { here_t = now; go_t = 0; }
        last_t = now;
        if (!go_t) {
            if (now - here_t < s_panes[k].wait || s_my_sh < 0.95f || (n_near > 2 && now - here_t < 2 * s_panes[k].wait)) return 0;
            go_t = now;
            bot_log("[BOT] window: through it at %.1f %.1f, down to the floor\n", s_panes[k].in.x, s_panes[k].in.y);
        }
        if (now - go_t > 25000) { go_t = 0; here_t = now; return 0; }
        s_pane_out = s_panes[k].out;
        if (me.x < s_panes[k].in.x - 0.5f || fabsf(me.y - s_panes[k].in.y) > 0.8f) {
            V3 wp;
            *to = ng_next(me, s_panes[k].in, now, &wp) == 1 ? wp : s_panes[k].in;
            return 1;
        }
        s_pane_t = now;
        *to = v3(s_panes[k].out.x, s_panes[k].out.y, me.z);
        return 2;
    }
    return 0;
}
static V3 s_tank_at; static DWORD s_tank_t;      /* an empty Scorpion to go and take */
static int tank_near(V3 p, float r, V3 *at)
{
    uint32_t size, hw, data, i; static DWORD said; int say = GetTickCount() - said > 15000;
    if (s_vehicle_type < 0 || !pool(0x4ECBD0, &size, &hw, &data)) return 0;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj; const char *n;
        if (!MEM16(e) || MEM8(e + 3) != (uint32_t)s_vehicle_type || !(obj = MEM32(e + 8)) || MEM32(obj + 0x14) != NONE_IDX) continue;
        if (!(n = tag_name(MEM32(obj))) || !strstr(n, "scorpion")) continue;
        if (say) { said = GetTickCount(); bot_log("[BOT] tank: one at %.1f %.1f %.1f (%.0f away), state %.2f %.2f, %s\n", MEMF(obj + 0x64), MEMF(obj + 0x68), MEMF(obj + 0x6C), dist2d(v3_at(obj + 0x64), p), MEMF(obj + 0xEC), MEMF(obj + 0xF0), vehicle_taken(((uint32_t)MEM16(e) << 16) | i) ? "taken" : "empty"); }
        if (dist2d(v3_at(obj + 0x64), p) > r || (MEMF(obj + 0xEC) < 0.0f || MEMF(obj + 0xF0) < 0.0f)) continue;
        if (vehicle_taken(((uint32_t)MEM16(e) << 16) | i)) continue;
        *at = v3_at(obj + 0x64); return 1;
    }
    return 0;
}
/* Delta Halo's bunker before the bridge: its defenders come one after another as long as nobody stands inside, so 4 s without an enemy in view (what
 * the panel waited for) never come; a stolen Ghost at its very door drove up and down for 40 s (2026-12-28). With a Ghost, or from the foot of the
 * slope with full shields: straight for the door, in, press */
static DWORD s_bunk_t, s_bunk_run;
/* the opening in the west wall: a mounted gun beside the north door (-194.1,-260.8) shoots the length of the way to that one (3 deaths, 5 short of it) */
static const V3 s_bunk_door = { -194.5f, -263.7f, 28.9f }, s_bunk_rim = { -216.0f, -262.0f, 34.3f };
static DWORD s_look_done = 1;      /* the life in which he is through up there */
static DWORD s_look_sn, s_look_snd = 1;      /* on the ledge again with the sniper rifle; the life in which that is done */
static int s_sn_left, s_gun_st;
static const V3 s_bunk_gun = { -203.5f, -277.7f, 32.8f };      /* a sniper rifle and two boxes for it, on the rim south-west of the bunker */
/* on a stolen Ghost round the bunker: with low shields away to the landing place at full speed, back when they are full; with the
 * panel pressed he stays there until the bridge is out (2026-12-30 02:33: he had one, with 0.74, and died in the middle of them) */
static DWORD s_quiet_t;
static int ghost_quiet(V3 me, DWORD now, V3 *g)
{
    static int away; static DWORD said; int a = -1; float b;
    if (!strstr(s_mem_map, "05a_deltaapproach") || g_h2_ng_bsp != 0 || now - s_st_riding > 700 || s_ng_tank == 1 || me.x < -240.0f || me.x > -165.0f || me.y < -300.0f || me.y > -205.0f) { away = 0; return 0; }
    if ((b = bridge_in(v3(-165.6f, -266.3f, 23.0f))) < 0.02f) { away = 0; return 0; }
    if (s_my_sh < 0.6f) away = 1; else if (s_my_sh > 0.97f) away = 0;
    if (!away && !panel_used(v3(-186.4f, -266.3f, 29.05f))) {      /* full shields: back to the door, and off it there */
        if ((a = ng_near(v3(-196.0f, -263.4f, 28.9f), 1.5f, 1.2f)) < 0) return 0;
        if (dist2d(me, ng_v(a)) < 5.0f) { s_kit_at = ng_v(a); s_kit_t = now; }
        s_dash = 1; s_quiet_t = now; *g = ng_v(a);
        return 1;
    }
    {   /* not parked: to and fro between two places he can drive to (2026-12-30 02:41: up on the ledge with full shields, then shot standing by the three Ghosts after him) */
        static const V3 at[2] = { { -212.4f, -238.0f, 35.2f }, { -217.5f, -255.5f, 35.3f } }; static int leg; static DWORD t0;
        if (now - s_quiet_t > 3000) { leg = 0; t0 = now; }
        if (dist2d(me, at[leg]) < 3.5f || now - t0 > 9000) { leg = !leg; t0 = now; }
        a = ng_near(at[leg], 3.0f, 1.8f);
    }
    if (a < 0) return 0;
    if (now - said > 15000) { said = now; bot_log("[BOT] story: on the Ghost, shields %.2f: off to the ledge, %.0f away (bridge %.2f)\n", s_my_sh, dist3d(me, ng_v(a)), b); }
    if (s_push_t) { s_push_t = 0; s_push_hard = 0; s_bunk_run = 0; }
    s_dash = 1; s_quiet_t = now; *g = ng_v(a);
    return 1;
}
/* Delta Halo's end: game_won comes with the tower's guards dead (or 267 s after the second pair) and him inside it. The list went on
 * to "jets" instead: he had won and walked out to the snipers (2026-12-30 03:42) */
static int tower_stay(V3 me, DWORD now, int fighting, V3 *g)
{
    static DWORD said; int a;
    if (s_st_g < 14 || g_h2_ng_bsp != 1 || !strstr(s_mem_map, "05a_deltaapproach") || me.y < -262.0f || (fighting && now - s_visible_t < 3000)) return 0;
    if ((a = ng_near(v3(-9.5f, -218.0f, 17.1f), 1.5f, 1.0f)) < 0) return 0;
    if (now - said > 15000) { said = now; bot_log("[BOT] story: the end of the level is in the tower: to %.1f %.1f %.1f (%.0f away)\n", ng_v(a).x, ng_v(a).y, ng_v(a).z, dist3d(me, ng_v(a))); }
    *g = ng_v(a); return 1;
}
/* Regret's middle platform: the gondola comes only with both Hunters dead (script: central_platform_hunters < 1). They stay in the middle
 * and he looked for a way over the water for 7 minutes, in the hollow beside it (2026-12-30 04:00, and 3 hours on 2026-12-28) */
static int hunters_first(V3 me, DWORD now, int fighting, V3 *g)
{
    static DWORD look_t, said, keep_t; static V3 hat, goal; static int have; uint32_t size, hw, data, i; float best = 45.0f, r; int a, k;
    if (g_h2_ng_bsp != 0 || !strstr(s_mem_map, "05b_deltatowers") || s_st_g < st_group_of("central")) return 0;
    if (now - look_t > 500) {
        look_t = now; have = 0;
        if (pool(0x4ECBD0, &size, &hw, &data)) for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size, o; V3 at;
            if (!MEM16(e) || MEM8(e + 3) != 0 || !(o = MEM32(e + 8)) || MEMF(o + 0xEC) <= 0.001f || enemy_kind(o) != EK_HUNTER) continue;
            at = v3_at(o + 0x64); if (at.z > 21.5f) continue; /* still in its Phantom: he went for a place under it and over the edge, three times (14:20:08, 14:20:22, 14:20:44, 2027-01-01) */ if (dist3d(at, me) >= best) continue;
            best = dist3d(at, me); have = 1;
            if (dist3d(at, hat) > 4.0f) keep_t = 0;
            hat = at;
        }
    }
    if (!have || (fighting && now - s_visible_t < 2500)) return 0;
    if (!keep_t || now - keep_t > 20000) {      /* a place 6 to 14 from him on his floor, on this side */
        static const float turn[] = { 0, 0.6f, -0.6f, 1.2f, -1.2f, 2.0f, -2.0f, 3.1f }; float yaw = atan2f(me.y - hat.y, me.x - hat.x); int ok = 0;
        for (k = 0; k < 8 && !ok; k++) for (r = 12.0f; r > 5.0f; r -= 2.0f)
            if ((a = ng_near(v3(hat.x + r * cosf(yaw + turn[k]), hat.y + r * sinf(yaw + turn[k]), hat.z - 0.5f), 1.5f, 0.8f)) >= 0 && ng_v(a).y < -183.0f /* the corner at (-7,-181) has no floor */) { goal = ng_v(a); ok = 1; break; }
        if (!ok) return 0;
        keep_t = now;
    }
    if (dist3d(me, goal) < 1.2f) { if ((a = ng_near(v3(hat.x, hat.y, hat.z - 0.5f), 2.0f, 1.0f)) >= 0) goal = ng_v(a); }      /* there and still not in sight: nearer */
    if (now - said > 10000) { said = now; bot_log("[BOT] story: the Hunters first, the gondola waits for them: at %.1f %.1f %.1f, to %.1f %.1f %.1f (%.0f away)\n", hat.x, hat.y, hat.z, goal.x, goal.y, goal.z, dist3d(me, goal)); }
    *g = goal; return 1;
}
static void bunker_run(V3 me, DWORD now)
{
    float b; int a;
    if (!strstr(s_mem_map, "05a_deltaapproach") || g_h2_ng_bsp != 0 || me.x < -226.0f || me.x > -180.0f || me.y < -287.0f || me.y > -228.0f) return;
    if ((b = bridge_in(v3(-165.6f, -266.3f, 23.0f))) < 0.9f) { if (s_bunk_run) { s_bunk_run = 0; s_push_t = 0; s_push_hard = 0; s_dash = 0; } return; }
    if (panel_used(v3(-186.4f, -266.3f, 29.05f))) {
        if (now - s_bunk_hold > 5000) bot_log("[BOT] story: the panel is pressed: holding out in the bunker until the bridge comes\n");
        s_bunk_hold = now; s_bunk_t = 0;
        if (s_bunk_run) { s_bunk_run = 0; s_push_t = 0; s_push_hard = 0; s_dash = 0; }
        return;
    }
    if (me.z > 28.0f && me.z < 30.2f && ((me.x > -193.2f && me.x < -186.3f && me.y > -268.8f && me.y < -262.4f) || (now - s_st_riding > 700 && dist2d(me, s_bunk_door) < 1.7f))) {
        if (now - s_bunk_t > 5000) bot_log("[BOT] story: at the bunker: in to the panel, whoever is about\n");
        s_bunk_t = now;
        if (me.x > -191.8f && me.x < -187.7f && fabsf(me.y + 266.3f) < 1.3f && s_my_sh < 0.6f) {      /* the last 3 to the panel with the shields gone: he side-stepped there 17 s and died, twice (15:57:08, 15:57:45, 2026-12-30) */
            static DWORD said; s_pit_to = v3(-187.2f, -266.3f, me.z); s_pit_t = now;
            if (now - said > 5000) { said = now; bot_log("[BOT] story: straight on to the panel from %.1f %.1f, shields %.2f\n", me.x, me.y, s_my_sh); }
        }
        if (s_bunk_run) { s_bunk_run = 0; s_push_t = 0; s_push_hard = 0; s_dash = 0; }
        return;
    }
    if (s_bunk_run && !s_push_t) s_bunk_run = 0;
    if (s_push_t || now - s_life_t < 3000 || s_my_sh < (dist3d(me, s_bunk_gun) < 6.0f || s_gun_st == 4 ? 0.0f : 0.95f)) return;      /* no waiting in front of the mounted gun */
    if (now - s_st_riding > 1500 && !(me.z < 33.5f && solo_lessons(me) >= 1) && s_look_done != s_life_t) return;
    if (now - s_st_riding > 1500) {      /* the sniper rifle first, and what it reaches from there (he came in with half a rifle and an empty launcher against an Elite and three: 2026-12-30, 25 deaths) */
        static DWORD life = 1, off_t, at_t;
#define st s_gun_st
        int sn = wk_by_key("sniper_rifle"), has = sn >= 0 && (s_cur_wk == sn || s_oth_wk == sn);
        if (life != s_life_t) { life = s_life_t; st = 0; at_t = 0; }
        if (st == 1 && dist3d(me, s_bunk_gun) < 3.0f) { st = 2; at_t = now; }
        if (st == 2) {
            if (!has && now - at_t < 7000) { s_snipe_want = now; return; }
            st = has ? 4 : 3; off_t = now; bot_log("[BOT] story: %s\n", has ? "with the sniper rifle back to the ledge: the ones outside from there first" : "no sniper rifle: on without it");
        }
        if (st == 4) {      /* they came in after him, every time: two Elites off their Ghosts (2026-12-30) */
            V3 l = { -212.0f, -238.5f, 35.0f };
            if (dist3d(me, l) < 3.0f) { st = 5; s_look_sn = now; }
            else if (!has || now - off_t > 45000) st = 3;
            else {
                if (me.y < -258.0f && me.x > -213.0f) l = s_bunk_rim;
                if ((a = ng_near(l, 1.5f, 1.4f)) >= 0) { s_push_at = ng_v(a); s_push_t = s_bunk_run = s_rush_t = now; s_push_hard = 1; s_push_d = dist3d(me, s_push_at); return; }
                st = 3;
            }
        }
        if (st == 5) { if (s_look_snd != s_life_t && now - s_look_sn < 110000) return; st = 3; }
        if (st == 1 && now - off_t > 25000) st = 3;
        if (0 /* tried 12 lives: the mounted gun strips him on that rim in 3 s; the plain run pressed the panel 8 times in 11 */ && (st == 0 || st == 1) && !has && me.x < -198.0f && me.y < -256.0f && me.z > 30.5f && (a = ng_near(s_bunk_gun, 1.5f, 1.4f)) >= 0) {
            if (!st) { st = 1; off_t = now; }
            s_push_at = ng_v(a); s_push_t = s_bunk_run = s_rush_t = now; s_push_hard = 1; s_push_d = dist3d(me, s_push_at);
            bot_log("[BOT] story: a run for the sniper rifle on the rim (%.0f away)\n", s_push_d);
            return;
        }
#undef st
    }
    /* on foot and still north of it: along the rim first, out of the guns' way */
    if ((a = ng_near(now - s_st_riding > 1500 && me.x < -205.0f && me.y > -256.0f ? s_bunk_rim : s_bunk_door, 1.5f, 1.2f)) < 0) return;
    s_push_at = ng_v(a); s_push_t = s_bunk_run = s_rush_t = now; s_push_hard = 1; s_push_d = dist3d(me, s_push_at);
    bot_log("[BOT] story: a run for %s (%.0f away)%s\n", s_push_at.x < -205.0f ? "the rim west of the bunker" : "the bunker's west door", s_push_d, now - s_st_riding < 1500 ? ", riding" : "");
}
static int story_step(V3 me, DWORD now, V3 *g)
{
    if (s_fly_k >= 0 && dist2d(me, s_flights[s_fly_k].foot) < 24.0f && fabsf(me.z - s_flights[s_fly_k].foot.z) < 4.0f) {      /* landed: on foot to where the script waits */
        int a = ng_near(s_flights[s_fly_k].foot, 1.5f, 1.5f);
        if (a >= 0) { *g = ng_v(a); return 1; }
    }
    if (s_fly_k >= 0 && now - s_visible_t > 2500) {      /* the Banshees: to them as soon as the way is open */
        int gi = st_group_of(s_flights[s_fly_k].from), a, n;
        static DWORD at_t, look_t; static int ok;
        if (gi >= 0 && s_st_g >= gi - 1) {
            a = ng_near(s_flights[s_fly_k].ledge, 3.0f, 2.0f); n = ng_near(me, 1.5f, 0.8f);
            if (now - look_t > 3000) { look_t = now; ok = a >= 0 && n >= 0 && story_flood(n) > 0 && s_st_reach[a] == 1; }
            if (a >= 0 && ok && me.x > 118.0f && fabsf(me.y) < 7.4f) {      /* the window between has glass: round by the side door */
                int b = ng_near(v3(122.7f, me.y < 0 ? -8.3f : 8.3f, 28.0f), 1.5f, 1.0f);
                if (b >= 0 && s_st_reach[b] == 1) a = b;
            }
            if (a >= 0 && ok) {
                *g = ng_v(a);
                if (now - at_t > 15000) { at_t = now; bot_log("[BOT] story: to the Banshees at %.1f %.1f %.1f (%.0f away)\n", g->x, g->y, g->z, dist3d(me, *g)); }
                return 1;
            }
        }
    }
    static DWORD done[STEP_N], press0, still_t, said; static int riding = -1; static float z0; static char map[64];
    int i, k, a;
    if (strcmp(map, s_mem_map)) { snprintf(map, sizeof map, "%s", s_mem_map); memset(done, 0, sizeof done); riding = -1; press0 = 0; }
    for (i = 0; i < STEP_N; i++) {
        V3 st = s_steps[i].stand;
        int gi, left = 0;
        if (!strstr(s_mem_map, s_steps[i].map) || s_steps[i].part != g_h2_ng_bsp) continue;
        if (riding == i) {
            if (fabsf(me.z - z0) > 0.03f) still_t = now;
            z0 = me.z;
            if (dist2d(me, st) > 3.0f || now - still_t > 2500) {
                riding = -1; press0 = 0;
                if (fabsf(me.z - st.z) > 2.0f) { done[i] = now; bot_log("[BOT] story: off the lift at %.1f %.1f %.1f\n", me.x, me.y, me.z); }
                continue;
            }
            s_sw_walk = dist2d(me, st) < 1.2f ? me : v3(st.x, st.y, me.z); s_sw_walk_t = s_cross_t = now; *g = s_sw_walk;      /* a step while it drops away under the feet is a fall of the whole way */
            return 1;
        }
        if (s_steps[i].kind == 1 && done[i] && now - done[i] > 8000 && now - done[i] < 200000 && fabsf(me.z - st.z) < 3.0f) done[i] = 0;      /* back up after a death: ride again */
        if ((done[i] && now - done[i] < 240000) || fabsf(me.z - st.z) > 9.0f || (gi = st_group_of(s_steps[i].from)) < 0) continue;
        if (s_st_g > gi + (s_steps[i].kind == 1 || s_steps[i].kind == 3 ? 3 : 1) || (s_steps[i].kind == 1 && dist2d(me, st) > 40.0f)) continue;
        if (s_st_g < gi) for (k = 0; k < s_st_n; k++) left += s_st[k].g < gi && !s_st[k].done && st_here(k);
        if (left) continue;
        if (s_steps[i].kind == 3) {
            static DWORD out_t; static int scanned = -1; static float last;
            float b = bridge_in(s_steps[i].dev);
            if (b < 0) continue;
            if (b != last) { bot_log("[BOT] story: the bridge is at %.2f\n", b); last = b; out_t = now; }
            if (b < 0.02f) {
                if (now - out_t > 3000 && scanned != g_h2_ng_gen && g_h2_ng_full == g_h2_ng_gen) {
                    scanned = g_h2_ng_gen; press0 = 0;
                    g_h2_ng_on_mid = v3(s_steps[i].dev.x, s_steps[i].dev.y, s_steps[i].dev.z);
                    g_h2_ng_on[0] = g_h2_ng_on[1] = g_h2_ng_on[2] = g_h2_ng_on[3] = v3(s_steps[i].dev.x, s_steps[i].dev.y, 25.8f);
                    g_h2_ng_on[1].x -= 5.0f; g_h2_ng_on[2].x += 5.0f;
                    InterlockedExchange(&g_h2_ng_on_edge, 1); InterlockedExchange(&g_h2_ng_on_want, 1);
                    bot_log("[BOT] story: the bridge is out\n");
                }
                /* the Pelican brings a Scorpion: it comes down only while nobody stands at that spot. Across the bridge wait Ghosts and a Wraith */
                if (me.x < -176.0f && me.y > -290.0f) {
                    static DWORD had, tsaid; V3 at; int n;
                    if (s_ng_tank == 1 && now - s_st_riding < 500) had = now;
                    if ((now - s_st_riding < 500 && s_ng_tank == 1) || (had && had > s_life_t)) continue;      /* on a Ghost too: to the tank, and off it there */
                    if (tank_near(v3(-199.0f, -259.0f, 29.0f), 30.0f, &at)) {
                        s_tank_at = at; s_tank_t = now; if (now - s_st_riding < 500 && dist2d(me, at) < 5.0f) { s_kit_at = at; s_kit_t = now; }
                        if ((n = ng_near(at, 5.0f, 2.5f)) >= 0) { *g = ng_v(n); if (now - tsaid > 10000) { tsaid = now; bot_log("[BOT] story: to the tank at %.1f %.1f %.1f (%.0f away)\n", at.x, at.y, at.z, dist3d(me, at)); } return 1; }
                    } else if (now - out_t < 110000 && now - s_life_t < 130000 && (n = ng_near(v3(-195.2f, -268.5f, 28.9f), 2.0f, 1.0f)) >= 0) {
                        *g = ng_v(n);
                        if (now - tsaid > 10000) { tsaid = now; bot_log("[BOT] story: waiting for the tank\n"); }
                        return 1;
                    }
                }
                continue;
            }
            if (press0 && now - press0 > 9000) {      /* pressed: the bridge starts 24 s later; stay there, then press again */
                if (now - press0 > 36000) press0 = 0;
                else if (now - s_visible_t > 4000 && dist2d(me, st) < 3.0f && fabsf(me.z - st.z) < 1.0f) { s_sw_walk = *g = me; s_sw_walk_t = now; return 1; }
                continue;
            }      /* pressed: let it come out; again after a while */
        }
        if (s_steps[i].kind == 1 && s_steps[i].part == 0 && strstr(s_mem_map, "04b_floodlab") && cables_left(now) == 0) continue;
        if (s_steps[i].kind == 1 && s_steps[i].part == 1 && g_h2_ng_bsp == 1 && strstr(s_mem_map, "04b_floodlab")) {      /* back in the control room: the places of the first visit are over (2026-12-28: he went round them, away from the heretics before the lift) */
            int z, left_out = 0;
            for (z = 0; z < s_st_n; z++) if (!s_st[z].done && !strncmp(s_st[z].nm, "control_", 8) && strncmp(s_st[z].nm, "control_return", 14)) { s_st[z].done = 1; left_out++; }
            if (left_out) bot_log("[BOT] story: back in the control room: %d places of the first visit left out\n", left_out);
        }
        if (s_steps[i].kind == 0 && s_steps[i].dev.z == 1.0f && dist2d(me, st) > s_steps[i].dev.x) continue;
        if (s_steps[i].kind == 2 && door_open(s_steps[i].dev) > 0.02f) { done[i] = now; press0 = 0; bot_log("[BOT] story: the panel's door is open\n"); continue; }
        if (!(s_steps[i].kind == 3 && (now - s_bunk_t < 5000 || (s_bunk_hold && now - s_bunk_hold < 500) /* pressed: away from there, whoever is in sight */)) && now - s_visible_t < (s_steps[i].kind >= 2 ? 4000u : s_steps[i].kind == 1 ? (dist2d(me, st) < 5.0f && fabsf(me.z - st.z) < 1.0f ? 600u : 5000u) : 0u)) continue;      /* beside the lift already (the script put him there after a scene): not off again for those 5 s (2026-12-28: down the pit, 6 minutes) */
        if (s_steps[i].kind == 3 && !(s_bunk_hold && now - s_bunk_hold < 500) && me.z > st.z + 1.3f && dist2d(me, st) < 9.0f) {      /* it hopped up on the roof over the panel: off its west side */
            static DWORD rsaid;
            if (now - rsaid > 5000) { rsaid = now; bot_log("[BOT] story: on the roof over the panel: down on the west side\n"); }
            s_sw_walk = *g = v3(-198.0f, -266.3f, me.z); s_sw_walk_t = now;
            if ((now / 1200) % 3 == 0) s_jump_until = now + 150;
            return 1;
        }
        if (s_steps[i].kind == 3 && !(s_bunk_hold && now - s_bunk_hold < 500) /* it pulled him back to the pressed panel at every step away (2026-12-30) */ && dist2d(me, st) < 14.0f) {      /* in by the door on the north side (the floor map went over the roof), then round to the panel */
            const V3 door = { -188.75f, -259.7f, 28.9f }; int n;
            int lvl = me.z > 28.0f && me.z < 30.2f, in = lvl && me.x > -193.2f && me.x < -186.3f && me.y > -268.8f && me.y < -262.4f;
            if (in && dist2d(me, st) > 1.6f) {      /* inside: west along the corridor, south, then east to the panel */
                static const float w[5][2] = { { -189.0f, -262.8f }, { -191.0f, -263.1f }, { -192.0f, -264.2f }, { -192.7f, -266.6f }, { -190.6f, -266.5f } };
                static int at; static DWORD at_t; float bd = 1e9f; int q;
                if (now - at_t > 1500) { for (q = 0; q < 5; q++) { float d = dist2d(me, v3(w[q][0], w[q][1], 0)); if (d < bd) { bd = d; at = q; } } if (me.y < -264.8f && me.x > -191.6f) at = 5; else if (at == 4) at = 3; }
                at_t = now;
                while (at < 5 && dist2d(me, v3(w[at][0], w[at][1], 0)) < 0.45f) at++;
                *g = at < 5 ? v3(w[at][0], w[at][1], me.z) : v3(st.x, st.y, me.z);
                if (me.x < -192.4f && me.y > -264.3f && me.y < -262.7f) *g = v3(-192.2f, -262.4f, me.z);      /* in by the west opening: round the pillar first */
                {
                    static V3 wp; static DWORD wt, map_until;
                    if (now - wt > 60000 || dist2d(me, wp) > 0.5f) { wp = me; wt = now; }
                    else if (now - wt > 2500) { map_until = now + 3000; wt = now; bot_log("[BOT] story: held up at %.1f %.1f on the way to the panel: by the floor map\n", me.x, me.y); }
                    if (now < map_until) { if ((q = ng_near(v3(st.x, st.y, 28.9f), 1.5f, 0.6f)) >= 0) *g = ng_v(q); return 1; }
                }
                s_sw_walk = *g; s_sw_walk_t = now;
                return 1;
            }
            if (!in && lvl && now - s_bunk_t < 5000 && me.x < -193.0f && me.x > -197.5f && fabsf(me.y + 263.7f) < 2.0f) {      /* the west opening: line up, then in */
                s_sw_walk = *g = fabsf(me.y + 263.7f) > 0.35f && me.x < -194.2f ? v3(-194.7f, -263.7f, me.z) : v3(-192.9f, -263.7f, me.z); s_sw_walk_t = now; return 1;
            }
            if (!in) {
                if (lvl && fabsf(me.x - door.x) < 0.3f && me.y < -259.2f && me.y > -262.6f) { s_sw_walk = *g = v3(door.x, me.y - 1.0f, me.z); s_sw_walk_t = now; return 1; }
                if (lvl && dist2d(me, door) < 2.0f && me.y > -260.4f) { s_sw_walk = *g = v3(door.x, door.y, me.z); s_sw_walk_t = now; return 1; }      /* line up with the opening first */
                if ((n = ng_near(door, 1.5f, 1.0f)) >= 0) { *g = ng_v(n); return 1; }
            }
        }
        if (s_steps[i].kind == 1 && strstr(s_mem_map, "05b_")) {      /* is it up? Its shaft stood open and he walked into it (2026-12-29); the script sends it when the tower is cleared */
            static DWORD lt, ls; static int up;
            if (now - lt > 300) {
                uint32_t sz, hw, da, e, o, q; const char *n; float z = -999.0f;
                lt = now; up = 0;
                if (pool(0x4ECBD0, &sz, &hw, &da)) for (q = 0; q < hw; q++) {
                    V3 p; e = da + q * sz;
                    if (!MEM16(e) || MEM8(e + 3) != 7 || !(o = MEM32(e + 8)) || !(n = tag_name(MEM32(o))) || !strstr(n, "elev_underwater") || !MEM16(o + 0x116)) continue;
                    p = v3_at(o + MEM16(o + 0x116) + 40);
                    if (dist2d(p, st) < 2.5f) { z = p.z; if (fabsf(p.z - st.z + 0.8f) < 2.0f) up = 1; }
                }
                if (now - ls > 15000) { ls = now; bot_log("[BOT] story: the lift is %s (at %.1f)\n", up ? "here" : "not here yet", z); }
            }
            if (!up) {      /* it comes when the tower is empty (or 2 min after each lot): he stood on the dock with two Drones left over him (07:17:26-07:19, 2027-01-01) */
                V3 at, w; int q = -1;
                if (me.x > 130.0f && me.x < 160.0f && me.y > -56.0f && me.y < -16.0f && me.z > 15.0f && now - s_visible_t > 2500 && left_over(me, 45.0f, &at) > 0) {
                    static DWORD said; float r;
                    for (r = 2.0f; r < 13.0f && q < 0; r += 2.0f) if ((q = ng_near(v3(at.x, at.y, 18.8f), r, 5.0f)) >= 0 && (ng_v(q).z < 17.0f || ng_v(q).z > 19.8f || near_fall(ng_v(q)))) q = -1;
                    if (at.z > 20.3f) {      /* a gunner up on the ledge: seen from farther off, one place after the other. Up to him from the dock was over the side, twice (14:34:37, 14:34:57, 2027-01-01) */
                        static const float from[5][2] = { { 142.5f, -38.5f }, { 146.0f, -36.5f }, { 148.5f, -32.5f }, { 144.5f, -31.0f }, { 150.5f, -29.0f } }; static int fi; static DWORD ft; int f;
                        q = -1;
                        if (now - ft > 9000) { fi = (fi + 1) % 5; ft = now; }
                        for (f = 0; f < 5 && q < 0; f++) { V3 c = v3(from[(fi + f) % 5][0], from[(fi + f) % 5][1], 18.6f); float d = dist2d(c, at); if (d < 3.5f || d > 11.0f) continue; if ((q = ng_near(c, 1.5f, 0.8f)) >= 0 && ng_next(me, ng_v(q), now, &w) != 1) q = -1; }
                    }
                    if (q >= 0 && dist2d(me, ng_v(q)) > 1.2f && ng_next(me, ng_v(q), now, &w) == 1) {
                        if (now - said > 6000) { said = now; bot_log("[BOT] story: the lift waits for the last ones: to the one at %.1f %.1f %.1f, by %.1f %.1f\n", at.x, at.y, at.z, ng_v(q).x, ng_v(q).y); }
                        *g = ng_v(q); return 1;
                    }
                }
                continue;
            }
        }
        if (s_steps[i].kind == 1 && s_dead_lift && now - s_dead_lift < 90000 && strstr(s_mem_map, "04b_floodlab")) {
            V3 at;
            if (left_over(me, 60.0f, &at) > 0 && (a = ng_near(at, 6.0f, 9.0f)) >= 0 && dist2d(me, ng_v(a)) > 1.2f) { *g = ng_v(a); return 1; }
        }
        a = ng_near(s_steps[i].via, 2.5f, 1.5f);
        if (s_steps[i].kind == 3 && panel_used(s_steps[i].sw)) {
            press0 = 0;
            if (now - s_st_riding < 1500) {      /* on a stolen Ghost: back where he came from, out of the fight, so that the game saves (99 s alive after the press and no save, 2026-12-30 02:19) */
                int q = ng_near(v3(-212.4f, -238.0f, 35.2f), 2.5f, 1.5f);
                static DWORD qs;
                if (q >= 0) { if (now - qs > 15000) { qs = now; bot_log("[BOT] story: the panel is pressed: with the Ghost to a quiet place until the bridge comes (%.0f away)\n", dist3d(me, ng_v(q))); } *g = ng_v(q); return 1; }
            }
            /* on foot: back to the inside of the west door. By the panel he lost 3 bars of shield in 30 s, there 2.7 in 80, and the Ghosts come within reach (2026-12-30) */
            if ((a = ng_near(s_bunk_low, 1.5f, 1.2f)) < 0 && (a = ng_near(s_bunk_in, 1.2f, 1.2f)) < 0) continue; *g = ng_v(a);
            { static DWORD ls; if (now - ls > 4000) { ls = now; bot_log("[BOT] story: off from the panel to %.1f %.1f %.1f (%.0f away), shields %.2f, bridge %.2f\n", g->x, g->y, g->z, dist3d(me, *g), s_my_sh, bridge_in(s_steps[i].dev)); } }
            if (me.z > 27.5f && dist2d(me, *g) > 1.5f) {      /* the fight kept him standing by the panel with no shields, 8 and 11 s, dead both times (16:01:45, 16:02:19, 2026-12-30): the way out has the last word */
                static DWORD wt; static V3 w; static int ok;
                if (now - wt > 150) { wt = now; ok = ng_next(me, *g, now, &w); }
                if (ok && dist2d(me, w) > 0.05f) { s_pit_to = w; s_pit_t = now; }
            } else if (me.z < 27.5f && dist2d(me, s_bunk_low) < 4.0f) {      /* down there: never on one spot. Dead 31 to 45 s after the press on four lives running, twice stood still with nobody in sight; the bridge takes 33 to 46 (17:52-17:56, run 4) */
                static const float dx[3] = { -183.4f, -181.2f, -182.2f }, dy[3] = { -260.3f, -262.3f, -261.1f }; static DWORD st_, sd; static int di; int q;
                if (now - st_ > 1100) { st_ = now; di = (di + 1) % 3; }
                if ((q = ng_near(v3(dx[di], dy[di], 25.6f), 0.9f, 1.0f)) >= 0) {
                    if (now - sd > 10000) { sd = now; bot_log("[BOT] bunker: waiting for the bridge, always moving, shields %.2f\n", s_my_sh); }
                    *g = ng_v(q); s_stuck_t = now; s_pick_idx = NONE_IDX;
                    if (dist2d(me, ng_v(q)) > 0.3f) { s_pit_to = ng_v(q); s_pit_t = now; }
                }
            }
            return 1;      /* below it on the east side: 15 s there with full shields (02:47), out of the heavy gunner's sight, who hits him at the panel */
        }
        if (s_steps[i].kind == 3 && ((dist2d(me, st) > 3.0f && dist2d(me, s_bunk_in) < 2.5f) || (s_room_elite && now - s_room_elite < 1500)) && fabsf(me.z - s_bunk_in.z) < 1.0f) {      /* fill the shields there before the press, and the Elite first */
            static DWORD life, wt; int q;
            if (life != s_life_t) { life = s_life_t; wt = 0; }
            if (!wt) wt = now;
            if ((s_my_sh < 0.8f || (s_room_elite && now - s_room_elite < 1500)) && now - wt < 15000 && (q = ng_near(s_bunk_in, 1.2f, 1.2f)) >= 0) { *g = ng_v(q); return 1; }
        }
        if (now - said > 15000) { said = now; bot_log("[BOT] story: to %s at %.1f %.1f %.1f (%.0f away)\n", s_steps[i].kind == 0 ? "the airlock" : s_steps[i].kind == 1 ? "the lift" : "the panel", st.x, st.y, st.z, dist3d(me, st)); }
        k = dist2d(me, st) < dist2d(s_steps[i].via, st) + 0.8f && fabsf(me.z - st.z) < 1.5f;
        if (strstr(s_mem_map, "05b_") && (fabsf(me.y - st.y) > 0.6f || (dist2d(me, st) > 0.6f && (me.x - st.x) * (s_steps[i].via.x - st.x) + (me.y - st.y) * (s_steps[i].via.y - st.y) < 0.0f))) k = 0;      /* these lifts have side walls: in by the door only */
        if (!k) { if (a < 0) continue; *g = ng_v(a); if (dist2d(me, *g) > 0.8f || fabsf(me.z - g->z) > 1.5f) return 1; }
        s_sw_walk = st; s_sw_walk_t = now; *g = st;
        if (dist2d(me, st) < 0.45f && s_steps[i].kind) {
            static DWORD in_t, in_last;
            if (now - in_last > 400) in_t = now;
            in_last = now;
            if (s_steps[i].kind == 1) {      /* right up to the panel (from 0.1 farther off the press does nothing: run 2, 15:59-16:02, and run 3, 00:20-00:39), then stand still */
                if (now - in_t < 900) return 1;
                s_sw_walk = me; if (now - in_t < 1600) return 1;
            }
            s_press_at = s_steps[i].sw; s_press_t = now; if (s_steps[i].kind == 3 || s_lift_on) s_press_any = now;
            if (!press0) { press0 = now; z0 = me.z; bot_log("[BOT] story: pressing the panel at %.1f %.1f %.1f from %.2f %.2f\n", s_press_at.x, s_press_at.y, s_press_at.z, me.x, me.y); }
            if (s_steps[i].kind == 1 && fabsf(me.z - z0) > 0.15f) { riding = i; still_t = now; z0 = me.z; bot_log("[BOT] story: the lift moves\n"); }
            if (s_steps[i].kind != 3 && now - press0 > (s_steps[i].kind == 2 ? 3500u : 20000u)) { done[i] = now; press0 = 0; if (s_steps[i].kind == 1) { done[i] = now - 230000; s_dead_lift = now; bot_log("[BOT] story: the lift doesn't move: again in a while\n"); } }
        }
        return 1;
    }
    return 0;
}
static int step_walk(V3 me, DWORD now, V3 *move, int *moving)
{
    if (now - s_sw_walk_t > 250) return 0;
    move->x = s_sw_walk.x - me.x; move->y = s_sw_walk.y - me.y;
    *moving = dist2d(me, s_sw_walk) > 0.25f;
    if (!*moving) move->x = move->y = 0;
    s_unstick_until = 0; s_stuck_t = now; s_probe_off_until = now + 300;
    return 1;
}
/* Oracle's control room after its scene: the panel has power already and the Flood only comes once he is on his way; up at a run and press, not the fight
 * against six of them and three Sentinels first (2026-12-30: six dead there in two tries, the lift needs none of them killed) */
static int lift_run(V3 me, DWORD now, V3 *g)
{
    static DWORD ran = 1; int a; V3 x;
    if (g_h2_ng_bsp != 0 || !strstr(s_mem_map, "04b_floodlab")) { if (g_h2_ng_bsp != 1) s_lift_on = 0; return 0; }
    if (s_lift_on && s_life_t > s_lift_on) { s_lift_on = 0; s_push_t = 0; s_push_hard = 0; s_dash = 0; }
    if (!s_lift_on) {
        if (ran == s_life_t || now - s_life_t > 15000 || dist2d(me, v3(0, 0, 0)) > 12.0f || me.z < 23.0f || me.z > 34.0f || left_over(me, 40.0f, &x)) return 0;
        ran = s_life_t; s_lift_on = now;      /* the camouflage by itself where they drop in, not down here */
        bot_log("[BOT] story: nobody here yet: up to the lift at a run\n");
    }
    if (now - s_lift_on > 50000 || me.z > 45.0f) { bot_log("[BOT] story: the run for the lift: %s\n", me.z > 45.0f ? "on the way up" : "took too long"); s_lift_on = 0; s_push_t = 0; s_push_hard = 0; s_dash = 0; return 0; }
    s_dash = 1; s_go_t = now;
    if (me.z > 31.6f && dist2d(me, v3(0, 0.95f, 0)) < 5.2f) { s_push_t = 0; s_push_hard = 0; return story_step(me, now, g); }
    if ((a = ng_near(v3(0, -3.2f, 32.5f), 2.5f, 1.5f)) < 0) return 0;
    s_push_at = ng_v(a); s_push_t = now; s_push_d = dist3d(me, s_push_at); s_push_hard = 1; *g = s_push_at;
    return 1;
}
/* the way back through it, the cables cut: the Flood keep coming until the heretics at the way out are dead (hs_04b 3725-3990: ai_living_count
 * control_return_heretics = 0), so to those first, at a run, and then into the lift behind them with the Flood still about */
static int exit_run(V3 me, DWORD now, V3 *g)
{
    static DWORD on, look; static int n; static V3 at; int a;
    if (g_h2_ng_bsp != 1 || !strstr(s_mem_map, "04b_floodlab") || me.z < 23.0f || me.z > 34.5f || dist2d(me, v3(0, 0, 0)) > 18.0f) { if (on) { on = s_lift_on = 0; s_push_t = 0; s_push_hard = 0; s_dash = 0; } return 0; }
    if (now - look > 400) { look = now; n = foes_at(v3(0, 13.5f, 25.0f), 7.0f, me, &at); }
    if (on && (s_life_t > on || now - on > 40000)) { bot_log("[BOT] story: the run for the way out: %s\n", s_life_t > on ? "died" : "took too long"); on = s_lift_on = 0; s_push_t = 0; s_push_hard = 0; s_dash = 0; }
    if (!on) {
        if (now - s_life_t < 300 || s_my_sh < 0.95f || s_retreat) return 0;
        if (me.y > 9.0f && n) return 0;      /* there already: the fight */
        on = now;
        bot_log("[BOT] story: %s\n", n ? "to the heretics at the way out at a run, not the Flood" : "nobody at the way out: into the lift");
    }
    s_dash = 1;
    if (n) {
        if (me.y > 9.0f) { on = 0; s_push_t = 0; s_push_hard = 0; s_dash = 0; return 0; }
        if ((a = ng_near(v3(-1.5f, 11.0f, 25.0f), 2.5f, 1.5f)) < 0) return 0;
    } else {
        s_lift_on = now;
        if (dist2d(me, v3(0, 15.75f, 0)) < 4.5f) { s_go_t = now; s_push_t = 0; s_push_hard = 0; return story_step(me, now, g); }
        if ((a = ng_near(v3(0, 13.6f, 25.0f), 2.5f, 1.5f)) < 0) return 0;
    }
    s_push_at = ng_v(a); s_push_t = now; s_push_d = dist3d(me, s_push_at); s_push_hard = 1; *g = s_push_at;
    return 1;
}
/* a Scorpion somebody else drives (the Marines) */
static int s_ally_tank, s_swap_n; static DWORD s_swap_life;
 static V3 s_ally_tank_at, s_ally_tank_f;
static void ally_tank_look(DWORD now)
{
    static DWORD look; uint32_t size, hw, data, i; const char *n;
    if (now - look < 500) return;
    look = now; s_ally_tank = 0;
    if (s_vehicle_type < 0 || !pool(0x4ECBD0, &size, &hw, &data)) return;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj;
        if (!MEM16(e) || MEM8(e + 3) != (uint32_t)s_vehicle_type || !(obj = MEM32(e + 8)) || !(n = tag_name(MEM32(obj))) || !strstr(n, "scorpion") || MEM32(obj + 0x14) != NONE_IDX) continue;
        if (vehicle_taken(((uint32_t)MEM16(e) << 16) | i)) { s_ally_tank = 1; s_ally_tank_at = v3_at(obj + 0x64); s_ally_tank_f = v3_at(obj + 0x70); }
    }
}
/* Delta Halo from the bridge to the temple: the road wide enough for the tank all along (a place on a ledge drew it into a
 * side pocket that only goes on by foot, and the temple's guns killed him on foot 9 times) */
static DWORD s_tank_go;      /* the tank drives its road whoever is about */
static int tank_road(V3 me, int fighting, DWORD now, V3 *g)
{
    static const V3 road[] = { { -156, -295.5f, 25 }, { -165, -296.5f, 25.1f }, { -170, -301, 25.1f }, { -175, -301.5f, 25.1f }, { -180, -305.5f, 25.2f }, { -184, -310.5f, 24.4f }, { -185, -316, 24.9f },
        { -185, -325.5f, 27.1f }, { -180.5f, -329.5f, 27.4f }, { -175.5f, -330.5f, 28.2f }, { -170.5f, -330.5f, 29.4f }, { -168, -325.5f, 29.4f }, { -165, -321, 29.4f }, { -155, -320.5f, 29.4f },
        { -150.5f, -316, 29 }, { -150.5f, -311, 28.9f }, { -146, -307, 28.4f }, { -141.5f, -307, 27.4f }, { -140, -312, 25.8f }, { -139, -317, 25.6f }, { -131, -321, 24.9f }, { -122, -321.5f, 24.9f } };
    static int at = -1, n_try, done; static DWORD ride_t, near_t, off_until, said, hold_t;
    static DWORD tank_back; int i, n = (int)(sizeof road / sizeof *road), a; V3 v;
    if (!strstr(s_mem_map, "05a_deltaapproach") || g_h2_ng_bsp != 0 || me.y > -290.0f || me.x > -120.0f) return 0;
    if (s_ng_tank == 1 && now - s_st_riding < 500) {
        {   /* a death in the tank writes no life (s_life_t): the 35 s with the cannon from the ledge were over for good after the first one, down into the court at once, thirteen lives 12:59-13:11 (2027-01-01) */
            static V3 lp; static DWORD lp_t; static int back_n;
            if (lp_t && now - lp_t < 120000 && dist2d(me, lp) > 7.0f) { ride_t = 0; hold_t = 0; tank_back = now; bot_log("[BOT] story: the tank is back at %.1f %.1f (%d): the cannon first\n", me.x, me.y, ++back_n); }
            lp = me; lp_t = now;
        }
        if (now - ride_t > 1500) { for (at = 0, i = 1; i < n; i++) if (dist2d(me, road[i]) + fabsf(me.z - road[i].z) < dist2d(me, road[at]) + fabsf(me.z - road[at].z)) at = i; if (me.y > -304.0f && at > 3) at = me.x > -165.0f ? 0 : 2; /* from the bridge's side: the end of the road is near, behind a wall */ bot_log("[BOT] story: the tank's road from its place %d of %d\n", at + 1, n); }
        ride_t = now; near_t = 0;
        while (at < n && dist2d(me, road[at]) < (at >= 19 ? 4.2f : at >= 14 ? 3.4f : 4.0f) /* stood 3.04 from (-139,-317) for good (13:30:33) */ && fabsf(me.z - road[at].z) < 2.0f) at++;
        {   /* the ledge over the court: its Ghosts never end while he stays up there. The cannon for 35 s, then down the ramp and across to the temple (2026-12-28: over the edge on to its roof, three times of three) */
            static DWORD up_t;
            if (at < 13) up_t = 0; else if (!up_t || up_t < s_life_t || up_t < tank_back) up_t = now;
            if (up_t && now - up_t > (me.z < 27.0f ? 90000u : 35000u) /* down at the court's edge (-137,-321) he stood a minute under fire with 1.00 (13:22:57-13:23:57): its squads are finite there */) { if (now - s_tank_go > 5000) bot_log("[BOT] story: the tank: down the ramp and across the court\n"); s_tank_go = now; }
        }
        if (me.x > -146.0f && me.x < -120.0f && me.z < 27.0f) {      /* in the court: shields gone = back to its edge till they are whole; hung up with whole ones = out, on foot to the tunnel (13:24:07-13:24:20 at (-128.2,-321.5): 13 s on the spot, dead) */
            static int bk; static V3 sp; static DWORD sp_t, bsaid;
            if (s_my_sh < 0.4f && me.x > -139.0f) bk = 1; else if (s_my_sh > 0.95f || tank_back > now - 300) bk = 0;
            if (dist2d(sp, me) > 1.2f) { sp = me; sp_t = now; }
            if (bk && (a = ng_near(v3(-142.0f, -321.0f, 25.2f), 2.5f, 1.5f)) >= 0) {
                if (now - bsaid > 8000) { bsaid = now; bot_log("[BOT] story: the tank: back to the court's edge, shields %.2f at %.1f %.1f\n", s_my_sh, me.x, me.y); }
                s_tank_go = now; sp_t = now; *g = ng_v(a); return 1;
            }
            if (((me.x > -131.0f && now - sp_t > 4000) || (now - sp_t > 7000 && now - s_visible_t > 7000)) && s_my_sh > 0.6f && now > s_exit_until + 3000) { s_exit_until = now + 900; done = 1; bot_log("[BOT] story: the tank hangs at %.1f %.1f: out, on foot to the tunnel, shields %.2f\n", me.x, me.y, s_my_sh); }
        }
        if (at >= n) {      /* in the temple's court: the cannon until nobody comes any more (its Ghosts: 28 of them), then on by foot */
            if (!hold_t) { hold_t = now; bot_log("[BOT] story: the tank is in the court: clearing it from here\n"); }
            if (now - hold_t > 1500 && (s_my_sh > 0.8f || now - hold_t > 20000) /* out with 0.5: dead in 5 s (13:26:13) */) {
                if (now > s_exit_until + 1500) { s_exit_until = now + 900; done = 1; bot_log("[BOT] story: the court is quiet after %d s: out of the tank\n", (int)((now - hold_t) / 1000)); }
            }
            *g = road[n - 1];
            return 1;
        }
        hold_t = 0;
        if ((a = ng_near(road[at], 2.5f, 1.5f)) < 0) return 0;
        *g = ng_v(a);
        return 1;
    }
    if (done) return 0;
    ally_tank_look(now);
    if (s_swap_life != s_life_t) { s_swap_life = s_life_t; }
    if (!fighting && s_ally_tank && s_swap_n < 2 && now - s_visible_t > 2500 && dist2d(me, s_ally_tank_at) < 45.0f) {      /* the Marines have it: to its right side and hold X */
        static DWORD press0, saw; V3 st; float fl = sqrtf(s_ally_tank_f.x * s_ally_tank_f.x + s_ally_tank_f.y * s_ally_tank_f.y), fx, fy;
        if (fl < 0.1f) return 0;
        fx = s_ally_tank_f.x / fl; fy = s_ally_tank_f.y / fl;
        st = v3(s_ally_tank_at.x + fx * 0.7f + fy * 2.0f, s_ally_tank_at.y + fy * 0.7f - fx * 2.0f, s_ally_tank_at.z);
        if (now - saw > 10000) { saw = now; bot_log("[BOT] story: to the Marines' tank at %.1f %.1f %.1f (%.0f away)\n", s_ally_tank_at.x, s_ally_tank_at.y, s_ally_tank_at.z, dist3d(me, s_ally_tank_at)); }
        if (dist2d(me, st) < 3.0f && fabsf(me.z - st.z) < 1.5f) {
            s_sw_walk = st; s_sw_walk_t = now; *g = st;
            if (dist2d(me, st) < 0.8f) {
                if (!press0) { press0 = now; bot_log("[BOT] story: holding X at the Marines' tank\n"); }
                s_press_at = s_ally_tank_at; if (now - press0 > 600) s_press_t = s_press_any = now;      /* let go of X between tries */
                if (now - press0 > 5000) { press0 = 0; s_swap_n++; bot_log("[BOT] story: the Marine keeps the tank (%d)\n", s_swap_n); }
            }
            return 1;
        }
        if ((a = ng_near(st, 3.0f, 2.0f)) < 0) return 0;
        *g = ng_v(a);
        return 1;
    }
    if (fighting || now < off_until || now - s_visible_t < 2500 || n_try > 12 || !tank_near(me, 45.0f, &v) || v.x > -122.0f || (a = ng_near(v, 5.0f, 2.5f)) < 0) return 0;
    if (dist2d(me, v) < 5.0f) {
        if (!near_t) near_t = now;
        if (now - near_t > 20000) { near_t = 0; n_try++; off_until = now + 120000; bot_log("[BOT] story: no way into the tank: on without it\n"); return 0; }
    }
    s_tank_at = v; s_tank_t = now; *g = ng_v(a);
    if (now - said > 10000) { said = now; bot_log("[BOT] story: back to the tank at %.1f %.1f %.1f (%.0f away)\n", v.x, v.y, v.z, dist3d(me, v)); }
    return 1;
}
/* Quarantine Zone's second factory: a spare Ghost stands 7 below the save (280.9,-30.7): it was the way out in run 3 (08:43:00). First thing in
 * a life, unseen, the fight has no say (2026-12-30 19:58-20:00: five lives on foot among them, the Ghost taken once, with no shields left) */
static int ng_next(V3 me, V3 goal, DWORD now, V3 *wp);
static int spare_ghost(V3 me, DWORD now, V3 *g)
{
    static DWORD life, wt; static int on; static V3 w; static int ok; int a; const V3 gh = { 280.9f, -30.7f, -200.2f };
    if (!flood_drive() || me.x < 276.0f || me.x > 293.0f || me.y < -41.0f || me.y > -26.0f || me.z > -190.0f || now - s_st_riding < 1500) return 0;
    if (life != s_life_t && ng_near(gh, 2.5f, 1.5f) >= 0) { life = s_life_t; on = now - s_life_t < 60000 && s_my_sh > 0.7f && dist2d(me, v3(283.8f, -37.3f, 0)) < 4.0f; if (on) bot_log("[BOT] story: the spare Ghost first, %.0f away\n", dist3d(me, gh)); }
    if (!on || life != s_life_t) return 0;
    if (dist3d(me, gh) < 2.6f || now - s_life_t > 75000) { on = 0; return 0; }
    if ((a = ng_near(gh, 2.5f, 1.5f)) < 0) return 0;
    s_push_t = 0; s_push_hard = 0; s_wait_t = now; s_dash = 1; s_nopick_t = now; s_pick_idx = NONE_IDX; s_rush_t = now;
    if (now - wt > 150) { wt = now; ok = ng_next(me, ng_v(a), now, &w); }
    if (ok && dist2d(me, w) > 0.05f) { s_pit_to = w; s_pit_t = now; }
    *g = ng_v(a); return 1;
}
/* Delta Halo's temple court: its Ghosts come back (28 of them) until the player is deep inside, so no fight out there: straight
 * through to the tunnel, on foot or on a stolen Ghost. 1: *g set */
static int temple_run(V3 me, DWORD now, V3 *g)
{
    static const V3 road[] = { { -146, -321, 25.2f }, { -136, -321, 24.9f }, { -126, -321, 24.8f }, { -121, -324, 24.8f }, { -116, -326, 25.6f }, { -110, -327, 25.8f }, { -106, -329, 23.2f },
        { -101, -331, 23.2f }, { -98, -328.5f, 23.1f }, { -95.5f, -323.5f, 21 }, { -92, -317, 18.6f }, { -84, -314, 18.6f }, { -78, -317, 19.6f }, { -70, -320, 19.6f } };
    static DWORD ride_t; static int at;
    int i, a, n = (int)(sizeof road / sizeof *road);
    static DWORD through = 1;
    if (now - ride_t > 1000) s_tight_ride = 0;
    if (strstr(s_mem_map, "05a_deltaapproach") && g_h2_ng_bsp == 0 && dist2d(me, road[n - 1]) < 5.0f && fabsf(me.z - road[n - 1].z) < 3.0f && through != s_life_t) {      /* at the tunnel's far end: what lies behind is over (2026-12-28: a squad's place 22 back turned him round, in among them) */
        int left_out = 0;
        through = s_life_t;
        for (i = 0; i < s_st_n; i++) if (!s_st[i].done && s_st[i].at.x < road[n - 1].x + 3.0f && (!strncmp(s_st[i].nm, "tunnel", 6) || !strncmp(s_st[i].nm, "temple_ent", 10) || !strncmp(s_st[i].nm, "winding", 7) || !strncmp(s_st[i].nm, "w_path", 6))) { s_st[i].done = 1; left_out++; }
        bot_log("[BOT] story: through the tunnel: %d places behind left out\n", left_out);
    }
    if (through == s_life_t && me.x > -100.0f) return 0;
    if (s_st_g >= 9 && me.x > -96.0f) return 0;      /* through the tunnel already */
    if (!strstr(s_mem_map, "05a_deltaapproach") || g_h2_ng_bsp != 0 || me.x < -157.0f || me.x > -72.0f || me.y > -300.0f || me.y < -345.0f || me.z > 30.0f || dist2d(me, road[n - 1]) < 4.0f) return 0;
    if (now - s_st_riding < 500 && s_ng_tank != 1) {
        if (now - ride_t > 1500) {
            for (at = 0, i = 1; i < n; i++) if (dist3d(me, road[i]) < dist3d(me, road[at])) at = i;
            bot_log("[BOT] story: through the court on this one, from place %d of %d\n", at + 1, n);
        }
        ride_t = now; s_run_ride_t = now; s_tight_ride = 1;
        while (at < n && dist2d(me, road[at]) < 3.5f) at++;
        if (at >= n || (a = ng_near(road[at], 2.0f, 1.5f)) < 0) return 0;
        *g = ng_v(a);
        return 1;
    }
    if (!s_push_t && now - s_st_riding > 1500 && now - s_life_t > 3000 && (s_my_sh > 0.95f || me.z < 27.5f) && (a = ng_near(road[n - 1], 2.0f, 1.5f)) >= 0) {
        s_push_at = ng_v(a); s_push_t = now; s_push_hard = 1; s_push_d = dist3d(me, s_push_at);
        bot_log("[BOT] story: straight through the court and the tunnel (%.0f away)\n", s_push_d);
    }
    return 0;
}
/* a ledge with a view of a place that is too strong to walk into: from there with a rifle until nobody shows himself for 7 s (at most
 * 100 s a life), two spots in turn. 1: *to = where to stand */
static const struct { const char *map; int part; V3 a, b; } s_look[] = {
    { "05a_deltaapproach", 0, { -214.5f, -236.5f, 36.0f }, { -212.0f, -238.5f, 35.0f } },      /* the bunker before the bridge */
};
static int overlook(V3 me, int rifle, int seen, int known, int left, DWORD now, V3 *to)
{
    static DWORD life = 1, t0, seen_t; static int was = -1, over;
    int i;
    static DWORD sn_t;
    if (life != s_life_t) { life = s_life_t; t0 = 0; over = 0; }
    if (s_look_sn && s_look_sn != sn_t) { sn_t = s_look_sn; if (now - sn_t < 1000) { over = 0; t0 = 0; } }
    if (s_gun_st == 5 && over) s_look_snd = s_life_t;
    for (i = 0; i < (int)(sizeof s_look / sizeof *s_look); i++) if (strstr(s_mem_map, s_look[i].map) && g_h2_ng_bsp == s_look[i].part && (dist3d(me, s_look[i].a) < 3.5f || dist3d(me, s_look[i].b) < 3.5f)) break;
    if (over) s_look_done = s_life_t;
    if (i == (int)(sizeof s_look / sizeof *s_look)) return 0;
    if (over && was != i) { over = 0; t0 = 0; }
    if (over) return 0;
    if (!rifle) return 0;
    if (!t0 || was != i) { t0 = seen_t = now; was = i; bot_log("[BOT] overlook: shooting from up here first, at %.1f %.1f %.1f\n", me.x, me.y, me.z); }
    if (seen) seen_t = now;
    if (s_gun_st == 5 ? s_sn_left < 2 : left <= 18) { over = 1; bot_log("[BOT] overlook: %d rounds left: those are for down there\n", left); return 0; }      /* Delta Halo 2026-12-28: the game saved him with two empty rifles */
    if (now - seen_t > (known ? 14000u : 7000u) || now - t0 > 100000) { over = 1; bot_log("[BOT] overlook: %s after %d s: on\n", now - t0 <= 100000 ? "nobody left in view" : "time is up", (int)((now - t0) / 1000)); return 0; }
    *to = (now / 6000) & 1 ? s_look[i].a : s_look[i].b;
    return 1;
}
/* Sacred Icon: a chain of plugs in the floor, each a few units lower than the one before; four switches on each (or shoot its
 * absorber), and it stays in only while somebody is in the way of it. The next one is known by how high he stands */
static const V3 s_pist[] = { { -458.1f, 28.6f, 55.0f }, { -443.4f, 31.2f, 19.7f }, { -433.7f, 62.7f, 16.2f }, { -408.3f, 111.4f, 12.7f }, { -400.9f, 145.2f, 9.2f },
    { -221.8f, 130.0f, 1.8f }, { -203.6f, 142.9f, -1.9f }, { -226.2f, 106.0f, -5.4f }, { -222.5f, 73.2f, -9.1f }, { -192.0f, -11.8f, -12.6f }, { -185.5f, -11.4f, -16.1f },
    { -172.0f, -11.8f, -22.8f }, { -172.0f, -11.8f, -100.7f } };
/* a door by the place it was put at: how far open, -1 none there */
static float door_at(V3 at)
{
    uint32_t size, hw, data, i;
    if (pool(0x4ECBD0, &size, &hw, &data)) for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, o;
        if (MEM16(e) && MEM8(e + 3) == 7 && (o = MEM32(e + 8)) && dist3d(v3_at(o + 0x64), at) < 1.0f) return MEMF(o + 0x140);
    }
    return -1.0f;
}
/* where the plug lands: the one door out opens when the Enforcer is dead (or after 5 minutes); its twin never does */
/* down in a crevice with no way back up (Quarantine Zone's valley, 105 -38, 2026-12-26: two minutes and more on a ledge over the goo): what a
 * player does: off the edge and back at the last save */
static V3 s_hole_at; static DWORD s_hole_at_t, s_reach_t; static int s_reach_n;
static int trapped_step(V3 me, int foe, DWORD now, V3 *g)
{
    static V3 at; static DWORD at_t, said;
    if (!at_t || dist2d(me, at) > 14.0f || fabsf(me.z - at.z) > 5.0f || s_reach_n >= 400 || now - s_reach_t > 60000 || now - s_st_riding < 3000 || now - s_life_t < 5000) { at = me; at_t = now; return 0; }
    if (now - at_t < 40000 || (foe && s_my_sh < 0.99f) || now - s_hole_at_t > 90000 || dist2d(me, s_hole_at) > 14.0f) return 0;
    if (now - said > 10000) { said = now; bot_log("[BOT] trapped: %d floor points in reach at %.1f %.1f %.1f: off the edge at %.1f %.1f, back to the last save\n", s_reach_n, me.x, me.y, me.z, s_hole_at.x, s_hole_at.y); }
    {
        float d = dist2d(me, s_hole_at), k = d > 0.1f ? (d + 2.0f) / d : 0;
        s_sw_walk = *g = v3(me.x + (s_hole_at.x - me.x) * k, me.y + (s_hole_at.y - me.y) * k, me.z);
        s_sw_walk_t = s_sw_drop_t = s_cross_t = now;
    }
    return 1;
}
/* the way leads down over a ledge and he stands at its rail (Quarantine Zone's dam, 43.3 -53): over it with a jump, not round it for half a minute */
static int ledge_step(V3 me, DWORD now, V3 *g)
{
    static V3 at, to; static DWORD at_t, go_t; int i;
    if (now - s_st_riding < 1500) { go_t = at_t = 0; return 0; }      /* not in a vehicle */
    if (now - go_t < 1400) {
        if (me.z < to.z + 1.5f) { go_t = 0; return 0; }
        s_sw_walk = *g = v3(to.x, to.y, me.z); s_sw_walk_t = now; s_sw_drop_t = now;
        if (now - go_t > 250 && now - go_t < 450) s_jump_until = now + 100;
        return 1;
    }
    if (!at_t || dist2d(me, at) > 0.7f || now - at_t > 20000) { at = me; at_t = now; }
    if (now - at_t < 1200 || !ng_on()) return 0;
    for (i = s_ngr_pos; i < s_ngr_n && i < s_ngr_pos + 8; i++) {
        V3 q = ng_v(s_ngr[i]);
        if (dist2d(q, me) > 3.0f) break;
        if (q.z < me.z - 1.5f && q.z > me.z - 5.0f) {
            float d = dist2d(q, me), k = d > 0.1f ? 2.2f / d : 0;
            to = v3(me.x + (q.x - me.x) * k, me.y + (q.y - me.y) * k, q.z); go_t = now; at_t = 0;
            bot_log("[BOT] ledge: the way goes down %.1f here: over it with a jump, toward %.1f %.1f\n", me.z - q.z, to.x, to.y);
            return 0;
        }
    }
    return 0;
}
/* a door that opens only once the player has stood by a certain thing (Gravemind: where Cortana shows up), and after the
 * fight: with nobody in view, there and wait */
static const struct { const char *map; V3 door, spot; } s_calls[] = {
    { "07a_highcharity", { -216.5f, -124.2f, 21.3f }, { -215.2f, -128.0f, 21.3f } },
    { "07a_highcharity", { -216.5f, -100.2f, 22.7f }, { -215.6f, -103.0f, 22.7f } },
    { "07a_highcharity", { -216.5f, -75.8f, 21.5f }, { -215.3f, -78.0f, 21.7f } },
    { "07a_highcharity", { -216.5f, -101.5f, 8.1f }, { -217.6f, -98.6f, 8.1f } },
};
static int call_step(V3 me, int fighting, DWORD now, V3 *g)
{
    static DWORD there_t[8], said, off[8]; static char been[8]; int i, a; float v;      /* been: he has been through it: it opens by itself now */
    if (fighting || now - s_visible_t < 2500) return 0;
    for (i = 0; i < (int)(sizeof s_calls / sizeof *s_calls); i++) {
        if (!strstr(s_mem_map, s_calls[i].map) || dist2d(me, s_calls[i].spot) > 32.0f || fabsf(me.z - s_calls[i].spot.z) > 3.0f) continue;
        if ((i == 0 && s_sv_hi >= 1) || (i == 1 && s_sv_hi >= 2)) continue;      /* past the council chamber */
        { V3 dr = s_calls[i].door, sp = s_calls[i].spot; if ((me.x - dr.x) * (sp.x - dr.x) + (me.y - dr.y) * (sp.y - dr.y) < 0) { there_t[i] = 0; been[i] = 1; continue; } }      /* he is through it already */
        if (been[i] && s_sv_hi < 1) been[i] = 0;
        if (been[i] || now < off[i] || (v = door_open(s_calls[i].door)) < 0 || v > 0.5f) { there_t[i] = 0; continue; }
        if ((a = ng_near(s_calls[i].spot, 1.5f, 1.2f)) < 0 || !s_st_reach || s_st_reach[a] != 1) continue;
        if (now - said > 10000) { said = now; bot_log("[BOT] story: the door at %.1f %.1f is shut (%.2f): to where it is opened from, %.1f %.1f\n", s_calls[i].door.x, s_calls[i].door.y, v, s_calls[i].spot.x, s_calls[i].spot.y); }
        *g = ng_v(a);
        if (dist2d(me, *g) < 1.0f) {
            if (!there_t[i]) there_t[i] = now;
            else if (now - there_t[i] > (been[i] ? 3000u : 30000u)) { there_t[i] = 0; off[i] = now + (been[i] ? 90000 : 20000); bot_log("[BOT] story: it stays shut: looking elsewhere for a while\n"); continue; }
            *g = me;
        }
        return 1;
    }
    return 0;
}
/* gravity shafts down: a hole on the floor map. Open (some once he stands by them): straight into the middle and down */
static const struct { const char *map; V3 at; float z; int near_opens, sv; } s_drops[] = {
    { "07a_highcharity", { -216.5f, -75.8f, 21.5f }, 21.5f, 0, 3 },      /* the ledge */
    { "07a_highcharity", { -179.7f, -135.3f, 6.0f }, 8.1f, 1, 0 },      /* to the jail */
};
static int drop_step(V3 me, int fighting, DWORD now, V3 *g)
{
    static DWORD said, wait_t, off; int i, a;
    for (i = 0; i < (int)(sizeof s_drops / sizeof *s_drops); i++) {
        V3 c = s_drops[i].at; float d = dist2d(me, c), v, l;
        if (!strstr(s_mem_map, s_drops[i].map)) continue;
        if (d < 2.6f && me.z < s_drops[i].z - (s_drops[i].near_opens ? 2.6f : 1.2f) && me.z > s_drops[i].z - 8.0f) {      /* on the way down: the middle of it */
            s_sw_walk = *g = v3(c.x, c.y, me.z); s_sw_walk_t = s_sw_drop_t = s_cross_t = now; return 1;
        }
        if (((fighting || now - s_visible_t < 2500) && !(s_drops[i].near_opens && me.z < s_drops[i].z - 0.8f && d < 9.0f && door_open(c) > 0.5f)) || now < off || s_sv_hi < s_drops[i].sv || fabsf(me.z - s_drops[i].z) > (s_drops[i].near_opens ? 2.7f : 1.8f) || d > (s_drops[i].near_opens ? 14.0f : 34.0f)) continue;
        v = door_open(c);
        if (now - said > 8000) { said = now; bot_log("[BOT] shaft: at %.1f %.1f, open %.2f, %.1f away\n", c.x, c.y, v, d); }
        l = d > 0.1f ? 2.6f / d : 0.0f;
        if (v >= 0 && v <= 0.5f) {
            if (!s_drops[i].near_opens) continue;
            if (d < 4.5f) {
                if (!wait_t) wait_t = now;
                if (now - wait_t > 45000) { wait_t = 0; off = now + 30000; continue; }
                if (d > 1.8f) { s_sw_walk = *g = v3(c.x, c.y, me.z); s_sw_walk_t = s_sw_drop_t = s_cross_t = now; return 1; }
                *g = me; return 1;
            }
        } else {
            wait_t = 0;
            if (d < 4.0f) { s_sw_walk = *g = v3(c.x, c.y, me.z); s_sw_walk_t = s_sw_drop_t = s_cross_t = now; return 1; }
        }
        a = ng_near(v3(c.x + (me.x - c.x) * l, c.y + (me.y - c.y) * l, me.z), 2.0f, 1.8f);
        if (a >= 0 && s_st_reach && s_st_reach[a] == 1) { *g = ng_v(a); return 1; }
    }
    return 0;
}
/* Gravemind's prison: three rings, two cells the game opens in a random order (each once its guards are dead), then the shaft up
 * from the middle of the top ring. Round and round by those places till it lifts him; nobody in the way */
static int jail_step(V3 me, int fighting, DWORD now, V3 *g)
{
    static const V3 st[] = { { -198.5f, -138.9f, -86.5f }, { -159.0f, -144.6f, -89.5f }, { -178.6f, -135.6f, -82.3f }, { -179.7f, -135.3f, -82.3f } };
    static int k; static DWORD go_t, at_t, been_t[2], top_t, shut_t[2]; static float best; int a; float d;
    if (strstr(s_mem_map, "07a_highcharity") && me.x > -187.5f && me.x < -171.5f && me.y > -144.0f && me.y < -126.0f && me.z > -11.6f && me.z < -9.4f && now - s_visible_t > 1500 && !fighting) {
        /* the sunken floor round the shaft's upper end: its steps are blocked (3 min and 5 min lost, 2026-12-29/30); the stream in the middle lifts him out, from the south side (its north has holes) */
        static DWORD in_t, at_t, last_t; const V3 so = { -179.0f, -141.4f, -10.4f };
        if (now - last_t > 3000) { in_t = now; at_t = 0; } last_t = now;
        if (now - in_t > 4000 && now - in_t < 40000) {
            s_push_t = 0; s_push_hard = 0; s_wait_t = now; s_pick_idx = NONE_IDX;
            if (!at_t && dist2d(me, so) < 1.0f) { at_t = now; bot_log("[BOT] sunken floor: into the stream in the middle\n"); }
            if (at_t && now - at_t > 9000) at_t = 0;
            if (at_t) { s_sw_walk = *g = v3(-179.7f, -135.3f, me.z); s_sw_walk_t = s_cross_t = now; return 1; }
            if ((a = ng_near(so, 1.5f, 1.2f)) >= 0) { s_dash = 1; *g = ng_v(a); return 1; }
        }
        if (now - in_t > 60000) in_t = now;
    }
    if (!strstr(s_mem_map, "07a_highcharity") || me.x < -212.0f || me.x > -148.0f || me.y > -118.0f || me.y < -156.0f || me.z > -60.0f) return 0;
    if (dist2d(me, st[3]) < 3.0f && me.z > -81.0f) { s_sw_walk = *g = v3(st[3].x, st[3].y, me.z); s_sw_walk_t = s_cross_t = now; return 1; }      /* on the way up */
    if (now - s_visible_t < 2500) go_t = now;      /* in a fight too: the story's groups here are behind red doors, that never open */
    if (!go_t) go_t = now;
    if (k < 2 && been_t[k] && now - been_t[k] < 240000 && !at_t) { k = (k + 1) & 3; best = 1e9f; go_t = now; }      /* that one is done */
    if (k >= 2 && (!been_t[0] || !been_t[1])) { static int alt; k = been_t[0] ? 1 : been_t[1] ? 0 : (alt ^= 1); at_t = 0; best = 1e9f; go_t = now; }      /* the last ones only come once he has been in both cells: no waiting in the middle before */
    if (k < 2 && !at_t && !been_t[1 - k] && shut_t[k] && now - shut_t[k] < 150000 && !(shut_t[1 - k] && now - shut_t[1 - k] < 150000)) { k = 1 - k; best = 1e9f; go_t = now; }      /* that door was shut a moment ago, a life ago too: the other one (17:45:38-17:46:02: 30 s to B and back after every death) */
    {      /* in a cell, bound for elsewhere: out by its door first */
        static const V3 in[2] = { { -189.3f, -136.0f, -85.8f }, { -168.8f, -138.7f, -88.8f } }, ot[2] = { { -187.4f, -136.3f, -85.8f }, { -171.0f, -138.1f, -88.8f } }; static int lv = -1; static DWORD lv_t; int c;
        if (lv >= 0 && now - lv_t < 3000 && k != lv && dist2d(me, in[lv]) < 3.5f && dist2d(me, ot[lv]) > 0.6f) { s_sw_walk = *g = ot[lv]; s_sw_walk_t = now; return 1; }      /* till he is well through it */
        lv = -1;
        for (c = 0; c < 2; c++) {
            int inside = c ? me.x > -169.6f && me.z < -87.5f : me.x < -188.6f && me.x > -212.0f && me.z < -84.0f && me.z > -87.8f && me.y < -132.0f;
            if (!inside || k == c) continue;
            if (dist2d(me, in[c]) < 2.0f) { lv = c; lv_t = now; s_sw_walk = *g = ot[c]; s_sw_walk_t = now; return 1; }
            if ((a = ng_near(v3(in[c].x + (c ? 0.9f : -0.9f), in[c].y - 0.3f, in[c].z), 1.2f, 1.0f)) >= 0 && now - go_t < 20000) { *g = ng_v(a); return 1; }
        }
    }
    if (k < 2 && !(k ? me.x > -168.4f && me.z < -87.5f : me.x < -189.8f && me.z < -84.0f && me.z > -87.8f && me.y < -132.0f)) {      /* a cell: its door is a gap in the floor map; to the door, and on through once it is open */
        static const V3 out[2] = { { -187.6f, -136.3f, -85.8f }, { -170.8f, -138.2f, -88.8f } }, dr[2] = { { -189.3f, -136.0f, -85.8f }, { -168.8f, -138.7f, -88.8f } };
        static DWORD door_t, said, push_t; float v = door_open(dr[k]); V3 thr = v3(dr[k].x + (dr[k].x - out[k].x) * 0.7f, dr[k].y + (dr[k].y - out[k].y) * 0.7f, dr[k].z);
        /* through the middle of the door first, then deep into the cell: straight for the cell he pressed against the frame (2026-12-29: 3 min); after 5 s of that a step back in front of it */
        if (!push_t || now - push_t > 7000) push_t = now;
#define JAIL_IN(k) ((k) ? me.x < -168.6f : me.x > -189.5f) ? (now - push_t > 5000 ? out[k] : thr) : st[k]
        if (fabsf(me.z - out[k].z) < 1.2f && dist2d(me, out[k]) < 1.3f && !at_t) {
            if (!door_t) door_t = now;
            if (now - said > 6000) { said = now; bot_log("[BOT] prison: at the door of cell %c, open %.2f\n", 'A' + k, v); }
            if (v < 0 || v > 0.6f) { s_sw_walk = *g = JAIL_IN(k); s_sw_walk_t = s_cross_t = now; return 1; }
            if (now - door_t > 4000) { door_t = 0; shut_t[k] = now; k++; go_t = now; best = 1e9f; return 0; }
            *g = me; return 1;
        }
        if (now - door_t > 9000) door_t = 0;
        if (fabsf(me.z - st[k].z) < 1.2f && dist2d(me, dr[k]) < 1.9f && !at_t && (v < 0 || v > 0.6f)) { s_sw_walk = *g = JAIL_IN(k); s_sw_walk_t = s_cross_t = now; if (dist2d(me, st[k]) < 0.8f) at_t = now; return 1; }
        if (!at_t && (a = ng_near(out[k], 1.5f, 1.2f)) >= 0 && s_st_reach && s_st_reach[a] == 1) {
            d = dist3d(me, out[k]);
            if (d < best - 0.5f) { best = d; go_t = now; }
            if (now - go_t < 25000) { *g = ng_v(a); return 1; }
        }
    }
    { static DWORD jl; if (jl != s_life_t) { jl = s_life_t; been_t[0] = been_t[1] = 0; } }      /* a new life: the save may be from before a cell was opened (cell A ticked off 16 s before he died, then 2 min at a lift that was never on, 2026-12-30 21:17-21:19) */
    a = ng_near(st[k], 2.0f, 1.5f);
    { static DWORD f_t; int m; if (a >= 0 && s_st_reach && s_st_reach[a] != 1 && now - f_t > 2000 && (m = ng_near(me, 1.2f, 1.2f)) >= 0) { f_t = now; story_flood(m); } }
    if (a < 0 || !s_st_reach || s_st_reach[a] != 1) {
        static DWORD no_t; static int no;
        if (now - no_t > 700) {
            no_t = now;
            if (++no % 12 == 1) bot_log("[BOT] prison: stop %d of 4: no way there (%d) from %.1f %.1f %.1f\n", k + 1, a, me.x, me.y, me.z);
            k = (k + 1) & 3; go_t = now; at_t = 0; best = 1e9f;
        }
        return 0;
    }
    d = dist3d(me, st[k]);
    if (k == 3 && d < 3.0f && dist2d(me, st[3]) > 0.35f) { if (!at_t) { at_t = now; bot_log("[BOT] prison: into the middle\n"); } if (now - at_t < 9000) { s_sw_walk = *g = v3(st[3].x, st[3].y, me.z); s_sw_walk_t = s_cross_t = now; return 1; } }      /* the shaft up takes him there once the last ones are dead */
    if (d < best - 0.5f) { best = d; go_t = now; }
    if (d < 1.4f || (k == 3 && at_t)) {
        if (!at_t) { at_t = now; bot_log("[BOT] prison: at stop %d of 4\n", k + 1); }
        if (now - at_t > (k == 3 ? 10000u : 3500u)) { if (k < 2) { been_t[k] = now; bot_log("[BOT] prison: cell %c is done\n", 'A' + k); } if (k == 3 && been_t[0] && been_t[1] && now - been_t[0] < 180000 && now - been_t[1] < 180000) k = 1; else if (k == 3 && now - top_t < 50000) k = 0; else if (k == 2 && now - top_t > 110000) top_t = now; k = (k + 1) & 3; at_t = 0; go_t = now; best = 1e9f; }
        *g = me; return 1;
    }
    if (now - go_t > 25000) { bot_log("[BOT] prison: stop %d of 4: got no nearer than %.1f\n", k + 1, best); k = (k + 1) & 3; at_t = 0; go_t = now; best = 1e9f; return 0; }
    *g = ng_v(a); return 1;
}
/* Quarantine Zone's last part: the scene that puts him by the Key starts one step past the end of the floor */
static DWORD s_ride_t; static V3 s_ride_at;
static DWORD s_gon_arm; static DWORD s_gon_t; static Frame s_gon_fr;      /* on a gondola under way: its frame */
static int gon_has(V3 p)      /* does it lie in that car? */
{
    V3 d = v3(p.x - s_gon_fr.p.x, p.y - s_gon_fr.p.y, p.z - s_gon_fr.p.z);
    float x = d.x * s_gon_fr.f.x + d.y * s_gon_fr.f.y + d.z * s_gon_fr.f.z, y = d.x * s_gon_fr.l.x + d.y * s_gon_fr.l.y + d.z * s_gon_fr.l.z, z = d.x * s_gon_fr.u.x + d.y * s_gon_fr.u.y + d.z * s_gon_fr.u.z;
    return fabsf(x) < 9.0f && fabsf(y) < 4.6f && z > -4.0f && z < 2.5f;
}
/* Gravemind's gardens: a car carries him over each gap. Stand still in its middle until it is across; the rail under it leads nowhere */
static int tram_step(V3 me, DWORD now, V3 *g)
{
    static const float x0[4] = { -64.0f, 28.5f, 115.9f, 208.5f }; static float last; static DWORD moved, said, rail; int i;
    if (!strstr(s_mem_map, "07a_highcharity") || fabsf(me.y + 172.0f) > 5.0f || me.z > -14.6f || me.z < -20.0f) { rail = 0; return 0; }
    for (i = 0; i < 4; i++) if (me.x > x0[i] - 2.4f && me.x < x0[i] + 38.5f) break;
    if (i == 4) { rail = 0; moved = now; return 0; }
    if (me.z < -17.0f && me.x < x0[i] + 37.5f) {      /* on the rail: no way up from it. Off it, and again from the save */
        if (!rail) { rail = now; bot_log("[BOT] tram: down on the rail at %.1f %.1f %.1f: off it, to try again\n", me.x, me.y, me.z); }
        if (now - rail < 1500) return 0;
        s_sw_walk = *g = v3(me.x, me.y + (me.y > -172.0f ? 6.0f : -6.0f), me.z); s_sw_walk_t = s_sw_drop_t = s_cross_t = now; return 1;
    }
    rail = 0;
    if (fabsf(me.x - last) > 0.4f) { last = me.x; moved = now; }
    if (now - moved > (me.x > x0[i] + 30.0f ? 1200u : 25000u)) return 0;      /* across, or it does not go */
    if (now - said > 20000) { said = now; bot_log("[BOT] tram: on it at %.1f, standing still\n", me.x); }
    s_ride_t = now; s_ride_at = me;
    if (me.x < x0[i] + 0.3f || fabsf(me.y + 172.0f) > 1.0f) { s_ride_at = v3(me.x < x0[i] + 0.3f ? x0[i] + 0.3f : me.x, -172.0f, me.z); s_sw_walk = s_ride_at; s_sw_walk_t = now; }
    *g = s_ride_at;
    return 1;
}
/* High Charity, second visit: what its script waits for. Part 0: once the first hall is quiet, the big gravity lift at (513, -172) up to
 * the city; the places on the hall's upper gallery are only for the Flood that jump down from it. */
static V3 s_plat_to; static DWORD s_plat_t;      /* on High Charity's platforms: where to, whatever a fight wants (no floor map there: side-steps went over the rim, 2026-12-27) */
static int fore_plat(V3 p, V3 me)
{
    static const float l[][4] = { { 460.0f, -172.0f, 447.0f, -172.6f }, { 447.0f, -172.6f, 443.7f, -174.35f }, { 426.9f, -191.5f, 421.7f, -191.6f }, { 404.8f, -174.4f, 402.0f, -172.5f }, { 402.0f, -172.5f, 380.0f, -172.0f } }; int k;
    if (g_h2_ng_bsp != 1 || me.z < 98.0f || me.z > 103.0f || !strstr(s_mem_map, "07b_forerunnership")) return 0;
    for (k = 0; k < (int)(sizeof l / sizeof *l); k++) {
        float dx = l[k][2] - l[k][0], dy = l[k][3] - l[k][1], t = ((p.x - l[k][0]) * dx + (p.y - l[k][1]) * dy) / (dx * dx + dy * dy);
        t = t < 0 ? 0 : t > 1 ? 1 : t; if (hypotf(p.x - l[k][0] - dx * t, p.y - l[k][1] - dy * t) < 1.0f) return 1;
    }
    return 0;
}
/* High Charity's runs: where the Flood come back for as long as he is there (the script places more while he stands in it), the way through
 * to the next save, whatever a fight wants; the gun goes on by itself */
/* Tartarus (The Great Journey, part 3): a ring platform round -29 198, radius 11, holes round the middle, a gap of 4 to the
 * ledge where the fight starts. His shield only opens (to any hit) while the player is on the platform, he has two lives
 * on Normal, and his hammer kills at once: over with a run and a jump, then round the outer lane, away from him, shooting */
static int boss_run(V3 me, DWORD now, V3 *to)
{
    const float cx = -29.0f, cy = 198.0f, R = 9.4f;
    static int dir = 1, over, run; static DWORD said, jt, dt, life, was_t; static V3 was;
    uint32_t size, hw, data, boss = 0, bmax = 0; int i, near_n = 0; float nd = 1e9f, bd; V3 nc = me, b = me;
    if (now - was_t > 1500 || dist3d(was, me) > 4.0f) { over = run = 0; life = now; }
    was = me; was_t = now;
    if (pool(0x4ECBD0, &size, &hw, &data)) for (i = 0; i < (int)hw; i++) {
        uint32_t e = data + i * size, o = MEM16(e) && MEM8(e + 3) == 0 ? MEM32(e + 8) : 0; const char *n; V3 a;
        if (!o || !(n = tag_name(MEM32(o))) || !strstr(n, "brute") || dist3d(a = v3_at(o + 0x64), me) > 40.0f) continue;
        if (strstr(n, "tartarus") || MEMF(o + 0xE8) > 900.0f || MEMF(o + 0xE4) > 900.0f) { boss = o; b = a; }
        if (MEMF(o + 0xEC) <= 0.0f) continue;
        near_n++; if (dist3d(a, me) < nd) { nd = dist3d(a, me); nc = a; }
    }
    if (now - dt > 4000) dt = now;
    (void)bmax;
    if (!boss) { b = nc; bd = nd; } else bd = dist3d(b, me);
    s_boss_t = now;
    if (me.x > -17.0f && me.z > 21.0f && !over) {      /* on the ledge */
        if (!near_n || nd < 6.0f || (b.x > -17.5f && bd < 14.0f)) { run = 0; return 0; }      /* he is still up here, or others are */
        if (s_my_sh < 0.95f || now - life < 9000 || b.x > -17.5f) { run = 0; *to = v3(-11.0f, 196.5f, me.z); return dist2d(me, *to) < 0.6f ? 2 : 1; }
        if (!run) { *to = v3(-11.5f, 198.0f, me.z); if (dist2d(me, *to) < 0.5f) run = 1; else { return 1; } }
        *to = v3(-20.0f, 198.3f, me.z); s_leap_t = now;
        if (me.x < -14.1f && now - jt > 1500) { jt = now; over = 1; s_jump_until = now + 300; }
        return 1;
    }
    if (now - jt < 1800 && me.x > -18.3f) { *to = v3(-20.0f, 198.2f, me.z); s_leap_t = now; return 1; }
    if (me.z < 19.0f) return 0;
    {
        float a = atan2f(me.y - cy, me.x - cx), ba = atan2f(b.y - cy, b.x - cx), off = wrap(a - ba), step; float r = dist2d(me, v3(cx, cy, 0));
        if (fabsf(off) < 2.2f && fabsf(off) > 0.12f) dir = off > 0 ? 1 : -1;      /* the way that leaves him behind */
        {   /* open: to where he is in sight, 7 to 11 away, and at him; not into the hammer */
            int open = boss && MEMF(boss + 0xF0) <= 0.03f, seen = now - s_visible_t < 250;
            if (open && nd > bd - 0.5f && bd > 6.5f && (bd > 11.0f || !seen)) dir = -dir;
        }
        step = r < 8.4f ? 0.15f : 0.45f;
        *to = v3(cx + R * cosf(a + dir * step), cy + R * sinf(a + dir * step), me.z);
        if (boss && MEMF(boss + 0xF0) > 0.03f && nd > bd - 0.5f) s_boss_hold = now;      /* shots only while it is open */
        else if (boss && bd > 6.5f && bd < 13.0f && nd > 6.0f && r > 8.0f && r < 10.2f && now - s_visible_t < 250) return 2;
        return bd > 9.0f && nd > 6.0f && r > 8.6f && r < 10.0f ? 2 : 1;
    }
}
static float door_up(V3 at)      /* as door_open(), for a door that slides up: open, it hangs 2.5 higher (four minutes before the open door of the sanctum) */
{
    uint32_t size, hw, data, i;
    if (pool(0x4ECBD0, &size, &hw, &data)) for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj;
        if (MEM16(e) && MEM8(e + 3) == 7 && (obj = MEM32(e + 8)) && hypotf(MEMF(obj + 0x64) - at.x, MEMF(obj + 0x68) - at.y) < 0.8f) return MEMF(obj + 0x140);
    }
    return -1.0f;
}
static int ng_next(V3 me, V3 goal, DWORD now, V3 *wp);
/* The Great Journey's prison hall (e6): the way out opens once at most two of the first Brutes are alive, he comes with two plasma
 * guns nearly empty (18 lives, 2026-12-29). Unseen in,
 * the energy blade and a carbine from the platform, where nobody sees him; the fight after that is the usual one (the cell shields
 * take no harm from rounds). Once a life */
static int s_jb_done, s_jb_arm; static DWORD s_cut_t, s_cut_shoot, s_jb_x; static V3 s_cut_at;
static int prison_run(V3 me, DWORD now, V3 *to)
{
    static const struct { int name; V3 at; } sh[2] = { { 5, { 42.4f, 7.9f, 22.1f } }, { 2, { 38.9f, 16.9f, 22.1f } } };
    static const V3 blade = { 31.5f, 11.1f, 22.8f };
    static DWORD life, from, said, cloak, look_t; static float body[2]; static int sword_there, carb; static V3 carb_at; int own = 0; V3 wp; uint32_t size, hw, data, i; int k, n;
    if (!strstr(s_mem_map, "08b_") || g_h2_ng_bsp != 1 || me.z < 20.4f || me.z > 25.0f || me.x < 18.0f || me.x > 47.0f || me.y < 4.0f || me.y > 20.0f) { from = 0; return 0; }
    if (life != s_life_t || !from) { life = s_life_t; from = now; cloak = 0; look_t = 0; }
    if (now - from > 60000) return 0;
    if (now - look_t > 300 && pool(0x4ECBD0, &size, &hw, &data)) {
        look_t = now; body[0] = body[1] = 0; sword_there = 0; carb = 0;
        for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size, o; const char *nm;
            if (!MEM16(e) || !(o = MEM32(e + 8))) continue;
            if (MEM8(e + 3) == 6) { for (k = 0; k < 2; k++) if ((int16_t)MEM16(o + 0xAC) == sh[k].name) body[k] = MEMF(o + 0xEC); }
            else if (MEM8(e + 3) == 2 && MEM32(o + 0x14) == NONE_IDX && dist3d(v3_at(o + 0x64), blade) < 3.0f && (nm = tag_name(MEM32(o))) && strstr(nm, "energy_blade")) sword_there = 1;
            if (MEM8(e + 3) == 2 && MEM32(o + 0x14) == NONE_IDX && dist3d(v3_at(o + 0x64), blade) < 4.0f && (nm = tag_name(MEM32(o))) && strstr(nm, "carbine") && weapon_rounds(o) >= 6) { carb = 1; carb_at = v3_at(o + 0x64); }
        }
        s_jb_done = body[0] <= 0.0f;
    }
    if (!s_jb_arm && now - from < 30000) {
        if (me.x > 25.0f && !cloak) cloak = now;
        if (cloak && now - cloak < 400) s_rush_t = now;
        V3 foot = { 27.4f, 12.0f, 21.4f };
        if (now - said > 1000) { said = now; bot_log("[BOT] jailbreak: to the weapons on the platform, at %.1f %.1f %.1f, shields %.2f\n", me.x, me.y, me.z, s_my_sh); }
        s_dash = 1; s_run_t = now;
        n = me.z > 21.7f && me.x > 27.6f && me.x < 33.0f;      /* on the ramp or up there */
        if (n) *to = me.x < 30.4f && fabsf(me.y - 12.0f) > 0.7f ? v3(me.x, 12.0f, me.z) : blade;
        else if (dist2d(me, foot) < 0.6f) *to = v3(30.6f, 12.0f, 22.8f);
        else if (me.x < 27.8f && fabsf(me.y - 12.0f) < 0.5f) *to = v3(30.6f, 12.0f, 22.8f);
        else { s_ng_own = foot; s_ng_own_t = now; *to = ng_next(me, foot, now, &wp) == 1 ? wp : foot; }
        if (s_mine_obj) for (k = 0; k < 4; k++) { uint32_t o = MEM32(s_mine_obj + 0x218 + k * 4), oo; const char *nm; if (o != NONE_IDX && (oo = object_ptr(o)) && (nm = tag_name(MEM32(oo))) && strstr(nm, "energy_blade")) own = 1; }
        if (own && carb && dist2d(me, blade) < 2.5f && me.z > 22.2f) { float cx = carb_at.x < 30.3f ? 30.3f : carb_at.x > 32.6f ? 32.6f : carb_at.x; *to = v3(cx, carb_at.y, me.z); { static DWORD cs; if (now - cs > 1000) { cs = now; bot_log("[BOT] jailbreak: right up to the carbine at %.1f %.1f %.1f, %.1f off\n", carb_at.x, carb_at.y, carb_at.z, dist2d(me, carb_at)); } } if (dist2d(me, *to) < 0.45f) s_jb_x = now; }      /* of three guns on one spot he took the one beside it (00:15:32, 2027-01-02) */
        else if (dist2d(me, blade) < 1.0f && me.z > 22.2f) s_jb_x = now;      /* what to press there: h2_bot.c */
        return 1;
    }
    return 0;
}
static int fore_run(V3 me, DWORD now, V3 *to)      /* 1: walk to *to, 2: stay there */
{
    if (prison_run(me, now, to)) return 1;
    if (g_h2_ng_bsp == 3 && strstr(s_mem_map, "08b_")) {
        static const float w[][2] = { { 3.0f, 163.0f }, { -1.5f, 167.0f }, { -1.5f, 172.0f }, { -1.7f, 178.0f }, { -1.7f, 184.0f }, { -2.5f, 190.0f }, { -4.5f, 194.0f }, { -8.0f, 196.5f } };
        if (me.x < -4.0f && me.x > -45.0f && me.y > 183.0f && me.y < 213.0f) return boss_run(me, now, to);
        if (me.y > 160.0f && me.y < 200.0f && me.x < 7.0f && me.z > 22.5f) {      /* gone back for a gun: no, on with the fight */
            float bb = 1e9f; int i, k = 0;
            for (i = 0; i < 8; i++) { float d = dist2d(me, v3(w[i][0], w[i][1], 0)); if (d < bb) { bb = d; k = i; } }
            if (k < 7) k++;
            *to = v3(w[k][0], w[k][1], me.z); return 1;
        }
    }
    static const struct { int part; float z0, z1, p[16][2]; } L[] = {
        { 1, 96.0f, 101.0f, { { 353.6f, -146.0f }, { 353.9f, -140.0f }, { 354.0f, -133.2f }, { 358.5f, -132.2f }, { 361.5f, -131.6f }, { 363.6f, -130.3f }, { 363.8f, -126.0f }, { 361.6f, -124.4f }, { 357.0f, -123.7f }, { 353.5f, -122.8f },
            { 353.4f, -119.5f }, { 353.5f, -113.6f }, { 361.0f, -113.0f }, { 364.3f, -111.8f }, { 365.3f, -105.0f }, { 365.6f, -101.5f } } },
        { 2, 94.0f, 111.0f, { { 367.0f, -101.4f }, { 375.6f, -102.0f }, { 376.3f, -107.0f }, { 378.7f, -110.6f }, { 382.6f, -111.3f }, { 385.0f, -107.5f }, { 385.8f, -103.5f }, { 387.8f, -101.5f }, { 391.2f, -101.4f },      /* Cortana opens the door there */
            { 401.8f, -101.4f }, { 401.8f, -94.5f }, { 401.8f, -88.8f } } },      /* the lift to the sanctum starts by itself */
        { 2, 111.0f, 118.0f, { { 401.8f, -88.8f }, { 401.8f, -80.0f }, { 401.8f, -70.0f }, { 401.8f, -58.3f }, { 401.8f, -54.5f }, { 404.5f, -50.0f }, { 409.0f, -48.6f }, { 412.8f, -48.6f }, { 416.3f, -48.6f } } },
        { 4, -116.0f, -100.0f, { { 418.0f, -78.0f }, { 418.0f, -66.0f }, { 418.0f, -50.0f }, { 418.0f, -44.0f }, { 418.0f, -36.0f } } } };      /* the pipe: over the ramp is the end */
    int k, l, b, n; float bd; static DWORD said; float dv;
    if (strstr(s_mem_map, "08b_") && g_h2_ng_bsp == 2 && me.y > 150.0f && me.y < 184.0f && me.x < 20.0f && me.z > 20.5f && me.z < 25.5f) {      /* the Brutes before the control room: too many at once up close: back through the door they must come through, till the shields are up */
        static const float w[][2] = { { 16.5f, 153.0f }, { 14.5f, 156.0f }, { 12.0f, 159.5f }, { 7.9f, 160.8f }, { 2.5f, 163.0f }, { -1.5f, 167.0f }, { -1.5f, 172.0f }, { -1.7f, 178.0f }, { -1.7f, 184.0f } };
        static int back; static DWORD tl; float bb = 1e9f; int bk = 0, bn = 0; V3 bc = me; static int pc = -1; static DWORD pt;
        if (s_my_sh < 0.4f) back = 1; else if (s_my_sh > 0.9f) back = 0;
        {   /* Brutes: how many are up, and the nearest */
            uint32_t size, hw, data; int i; float nd = 1e9f;
            if (pool(0x4ECBD0, &size, &hw, &data)) for (i = 0; i < (int)hw; i++) {
                uint32_t e = data + i * size, o = MEM16(e) && MEM8(e + 3) == 0 ? MEM32(e + 8) : 0; const char *n; V3 a;
                if (!o || MEMF(o + 0xEC) <= 0.0f || !(n = tag_name(MEM32(o))) || !strstr(n, "brute") || dist3d(a = v3_at(o + 0x64), me) > 30.0f) continue;
                bn++; if (dist3d(a, me) < nd) { nd = dist3d(a, me); bc = a; }
            }
            {   /* the pit: walls on every side but the ramp in the north-west, a trench up to the last door */
                static DWORD calm; int pit = me.z < 22.35f && me.x > 0.4f && me.x < 7.5f && me.y > 161.5f && me.y < 169.0f;
                (void)pt; (void)bc;
                if (!calm || (bn && nd < 7.5f) || back || now - calm > 60000) calm = now;
                if (pit && (back || (bn > 1 && now - calm < 9000) || (bn && nd < 5.0f))) {      /* cover in the south, the rim in sight from the middle: they come to the rim one by one */
                    if (back) pc = 1; else if (pc != 0) pc = 0;
                    *to = pc ? v3(3.4f, 162.7f, me.z) : v3(3.2f, 164.9f, me.z);
                    return dist2d(me, *to) < 0.4f ? 2 : 1;
                }
                if (pit) {      /* out: from the open spot a jump south, onto the floor over the pit's south half (the north side has a ceiling over it) */
                    static DWORD go, jt; float d = dist2d(me, v3(1.7f, 166.4f, 0));
                    if (d < 0.4f && me.z > 21.95f && now - go > 1800) go = now;
                    if (now - go < 1200) { *to = v3(4.2f, 164.2f, me.z); if (now - jt > 1200) { jt = now; s_jump_until = now + 250; } }
                    else *to = me.y < 165.4f && me.x > 2.4f ? v3(2.7f, 165.8f, me.z) : v3(1.6f, 166.5f, me.z);
                    return 1;
                }
            }
        }
        if (!back) return 0;
        for (k = 0; k < 9; k++) { float d = dist2d(me, v3(w[k][0], w[k][1], 0)); if (d < bb) { bb = d; bk = k; } }
        if (bk > 0) bk--;
        *to = v3(w[bk][0], w[bk][1], me.z);
        return bk == 0 && dist2d(me, *to) < 0.8f ? 2 : 1;
    }
    if (strstr(s_mem_map, "08b_") && g_h2_ng_bsp == 1 && me.z > 17.5f && me.z < 20.5f && me.x > -3.0f && me.x < 3.0f && me.y > -3.4f && me.y < 7.8f) {      /* The Great Journey: a walkway 2 wide with a pit on both sides: over it down the middle, no footwork */
        static const float w[][2] = { { -0.5f, -3.0f }, { -0.5f, 0.8f }, { 0.0f, 2.4f }, { -1.2f, 3.6f }, { -1.2f, 5.2f }, { 0.0f, 6.5f }, { 0.0f, 7.4f }, { -1.0f, 9.4f } };
        static int back;      /* hurt: back over it, behind the pillars, till the shields are up again */
        if (s_my_sh < 0.35f) back = 1; else if (s_my_sh > 0.95f) back = 0;
        if (back) {
            for (k = 7; k > 0 && w[k][1] > me.y - 0.3f; k--) ;
            *to = v3(w[k][0], w[k][1], me.z);
            return me.y < -1.8f ? 2 : 1;
        }
        for (k = 0; k < 7 && w[k][1] < me.y + 0.45f; k++) ;
        *to = v3(w[k][0], w[k][1], me.z);
        {   /* off the middle: first straight back to it (the save is at the edge, behind a pillar) */
            float t = k ? (me.y - w[k - 1][1]) / (w[k][1] - w[k - 1][1]) : 1.0f, x = k ? w[k - 1][0] + (w[k][0] - w[k - 1][0]) * (t < 0 ? 0 : t > 1 ? 1 : t) : w[0][0];
            if (fabsf(me.x - x) > 0.6f) *to = v3(x, me.y - 0.35f, me.z);
        }
        return 1;
    }
    if (!strstr(s_mem_map, "07b_forerunnership")) return 0;
    for (l = 0; l < (int)(sizeof L / sizeof *L); l++) {
        const float (*p)[2] = L[l].p;
        if (g_h2_ng_bsp != L[l].part || me.z < L[l].z0 || me.z >= L[l].z1) continue;
        for (n = 0; n < 16 && p[n][0] != 0.0f; n++) ;
        for (k = 0, b = -1, bd = l == 0 ? 2.6f : 4.5f; k + 1 < n; k++) {
            float dx = p[k + 1][0] - p[k][0], dy = p[k + 1][1] - p[k][1], t = ((me.x - p[k][0]) * dx + (me.y - p[k][1]) * dy) / (dx * dx + dy * dy), d;
            t = t < 0 ? 0 : t > 1 ? 1 : t; d = hypotf(me.x - p[k][0] - dx * t, me.y - p[k][1] - dy * t);
            if (d <= bd) { bd = d; b = k; }
        }
        if (b < 0) return 0;
        if (hypotf(p[b + 1][0] - me.x, p[b + 1][1] - me.y) < 0.9f && b + 2 < n) b++;
        *to = v3(p[b + 1][0], p[b + 1][1], me.z);
        if (l == 0 && b == n - 2 && me.y > -102.3f) *to = v3(369.5f, -101.4f, me.z);
        k = 1;
        if (l == 1 && b == 8 && me.x < 392.5f && (dv = door_open(v3(392.8f, -101.4f, 97.8f))) >= 0.0f && dv < 0.6f) { *to = v3(391.2f, -101.4f, me.z); k = 2; }
        if (l == 1 && me.y > -90.6f && me.x > 399.5f) { *to = v3(401.8f, -88.8f, me.z); k = 2; if (me.z < 98.6f && dist2d(me, *to) < 0.6f) { static DWORD pt, pl; if ((pl != s_life_t || now - pt > 14000) && now % 1600 > 1200) { pl = s_life_t; pt = now; } if (pt && now - pt < 1250) {      /* X is held in the first second of every 1.6: one whole hold */ s_press_at = v3(403.7f, -89.1f, me.z + 1.0f); s_press_t = s_press_any = now; } } }      /* once, then wait: every further press turns it round again (up and down between 97.9 and 98.6 for a minute, 14:11:30, 2026-12-30) */      /* its panel */
        if (l == 2 && me.y < -57.0f) {      /* the sanctum's door opens when the battle's waves are over, a minute or so, whoever kills them: in the lift's corner till then */
            static DWORD in_t, last; static DWORD life;
            if (now - last > 3000 || life != s_life_t) { in_t = now; life = s_life_t; }
            last = now; dv = door_up(v3(401.8f, -57.1f, 0));
            if (now - in_t < 75000 && dv < 0.3f) { if (me.y > -84.0f) return 0; *to = v3(399.7f, -90.3f, me.z); k = 2; }
            else if (dv < 0.4f && me.y > -59.6f) { *to = v3(401.8f, -58.4f, me.z); k = 2; }
        }
        if (l == 2 && b >= 6 && me.x < 410.3f && (dv = door_open(v3(410.5f, -48.6f, 112.7f))) >= 0.0f && dv < 0.4f) { *to = v3(409.2f, -48.6f, me.z); k = 2; }
        return k;
    }
    return 0;
}
static float fore_dev(const char *nm, V3 at)      /* where that machine stands: its value, 0 docked; 9 none there */
{
    uint32_t size, hw, data, i;
    if (pool(0x4ECBD0, &size, &hw, &data)) for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, obj;
        if (MEM16(e) && MEM8(e + 3) == 7 && (obj = MEM32(e + 8)) && hypotf(MEMF(obj + 0x64) - at.x, MEMF(obj + 0x68) - at.y) < 3.0f && strstr(tag_name(MEM32(obj)), nm)) return MEMF(obj + 0x140);
    }
    return 9.0f;
}
static int fore_step(V3 me, int fighting, DWORD now, V3 *g)
{
    static DWORD said, lift_t; static int west; int a;
    if (!strstr(s_mem_map, "07b_forerunnership")) return 0;
    if (g_h2_ng_bsp == 0) {
        if (me.z > 60.0f) {      /* up there */
            s_sw_walk = *g = v3(504.0f, -172.0f, me.z); s_sw_walk_t = s_cross_t = now; return 1;
        }
        {   /* off the first walkway onto the pipes or the two ledges below it: nothing leads back up */
            static DWORD low, seen;
            if (!(me.z < -23.6f && me.x > 540.0f && me.x < 564.0f && me.y > -171.0f && me.y < -148.0f)) low = 0;
            else {
                if (!low || now - seen > 2000) low = now;
                seen = now;
                if (now - low > 5000) { low = now; bot_log("[BOT] story: down at %.1f %.1f %.1f, no way up from here: back to the last checkpoint\n", me.x, me.y, me.z); MEM8(0x556E04) = 1; MEM8(0x556E05) = 1; MEM8(0x556DFF) = 1; }
            }
        }
        if (me.z < -23.4f && me.x > 542.0f) return 0;
        if (me.x < 535.0f) west = 1;
        if (fabsf(me.x - 513.0f) < 2.6f && fabsf(me.y + 172.0f) < 2.6f && me.z > -24.0f) {      /* in it: its middle, and up */
            if (!lift_t || now - lift_t > 60000) { lift_t = now; bot_log("[BOT] story: in the big lift at %.1f %.1f %.1f\n", me.x, me.y, me.z); }
            s_ride_t = now; s_ride_at = v3(513.0f, -172.0f, me.z); s_sw_walk = *g = s_ride_at; s_sw_walk_t = s_cross_t = now; return 1;
        }
        if (me.z > -15.0f || !west || fighting || now - s_visible_t < 4000) return 0;
        if ((a = ng_near(v3(517.0f, -172.0f, -22.3f), 1.5f, 1.2f)) < 0) return 0;
        if (now - said > 15000) { said = now; bot_log("[BOT] story: the hall is quiet: to the big lift at 513.0 -172.0\n"); }
        s_dash = 1;
        if (me.x < 519.0f && fabsf(me.y + 172.0f) < 2.0f) { s_sw_walk = *g = v3(513.0f, -172.0f, me.z); s_sw_walk_t = s_cross_t = now; return 1; }
        *g = ng_v(a); return 1;
    }
    if (g_h2_ng_bsp == 1 && me.x > 384.0f && me.x < 466.0f && me.z > 90.0f && me.z < 112.0f && fabsf(me.y + 172.0f) < 45.0f) {      /* the four round platforms */
        /* A (454, -172), B (424, -202), D (394, -172), 24 across, docked at the walls; not on the floor map. A pad at a platform's rim
         * carries over to the next one some seconds after somebody stands on it: A's to B, B's to D */
        static const V3 mid[3] = { { 454.3f, -172.0f, 99.7f }, { 424.1f, -202.1f, 99.7f }, { 394.0f, -172.0f, 99.7f } }, pad[2] = { { 443.7f, -174.35f, 99.8f }, { 421.8f, -191.6f, 99.8f } };
        static int on = -1, was = -2; int k; V3 to;
        for (k = 0; k < 3; k++) if (dist2d(me, mid[k]) < 13.0f) on = k;
        if (on < 0 || (on == 0 && me.x > 459.0f && !(me.x < 463.0f && fabsf(me.y + 172.0f) < 2.0f && !fighting))) return 0;
        if (on != was) { was = on; bot_log("[BOT] story: on platform %d of 3 at %.1f %.1f %.1f\n", on + 1, me.x, me.y, me.z); }
        if (on == 2) {
            static DWORD in_life; if (in_life == s_life_t || me.x < 381.5f) { in_life = s_life_t; return 0; }      /* through both doors: the save is just behind the first (383.4 - 388.9) */
            s_dash = 1;
            s_sw_walk = *g = me.x > 402.5f && fabsf(me.y + 172.0f) > 1.0f ? v3(402.0f, -172.5f, me.z) : v3(380.5f, -172.0f, me.z); s_sw_walk_t = s_cross_t = now; s_plat_to = *g; s_plat_t = now; return 1;
        }
        to = pad[on]; to.z = me.z;
        if (dist2d(me, mid[on]) > 13.0f || dist2d(me, to) < 0.35f || (dist2d(me, to) > 14.0f && on == 1)) {      /* carried over, or on the pad: stand still */
            s_ride_t = now; s_ride_at = me; *g = me; s_cross_t = now; s_stuck_t = now; s_plat_to = me; s_plat_t = now; return 1;
        }
        s_dash = 1;
        if (on == 0 && me.x > 453.5f && fore_dev("maus_platform_a", mid[0]) > 0.01f) { to = v3(457.0f, -172.0f, me.z); s_ride_t = now; s_ride_at = to; s_sw_walk = *g = to; s_sw_walk_t = now; s_plat_to = to; s_plat_t = now; return 1; }      /* still gliding in */
        if (on == 0 && me.x > 447.5f) to = v3(447.0f, -172.6f, me.z);
        s_sw_walk = *g = to; s_sw_walk_t = s_cross_t = now; s_plat_to = to; s_plat_t = now; return 1;
    }
    return 0;
}
static int key_step(V3 me, DWORD now, V3 *g)
{
    int i;
    if (me.z < 290.0f || me.z > 700.0f) return 0;
    if (me.x < -1170.0f && me.x > -1230.0f) {
        if (me.x > -1186.0f && fabsf(me.y + 40.5f) < 3.0f) { s_sw_walk = *g = v3(-1174.0f, -40.5f, me.z); s_sw_walk_t = s_sw_drop_t = s_cross_t = now; return 1; }
        i = ng_near(v3(-1181.0f, -40.5f, 309.0f), 2.0f, 1.5f);
        if (i >= 0) { *g = ng_v(i); return 1; }
    }
    return 0;
}
static int landing_step(V3 me, int foe, DWORD now, V3 *g)
{
    static DWORD said; const V3 door = { -220.6f, 152.7f, 2.7f }; const float fx = 0.574f, fy = 0.819f; float v, along, side; V3 in; int a;      /* it stands at an angle */
    if (me.x < -236.5f || me.x > -217.5f || me.y < 134.0f || me.y > 157.5f || me.z < 0.0f || me.z > 6.0f) return 0;
    along = (me.x - door.x) * fx + (me.y - door.y) * fy; side = (me.x - door.x) * -fy + (me.y - door.y) * fx;
    if (along > 1.8f || (me.x + 220.4f) * fx - (me.y - 137.4f) * fy > 0.3f || (me.x > -219.0f && me.y < 150.0f && along > -1.2f)) return 0;       /* through (its shut twin has a far side too) */
    v = door_at(door); in = v3(door.x - fx * 1.7f, door.y - fy * 1.7f, 1.4f);
    if (now - said > 10000) { said = now; bot_log("[BOT] landing: the door out is at %.2f; me %.1f %.1f %.1f, %.1f along and %.1f beside it\n", v, me.x, me.y, me.z, along, side); }
    if (foe && !(v > 0.9f && s_my_sh > 0.45f)) return 0;
    if (v > 0.9f) s_dash = 1;       /* the Flood in here never ends: out as soon as it is open */
    if (v > 0.9f && along > -2.4f && fabsf(side) < 0.7f) {
        s_sw_walk = *g = v3(door.x + fx * 2.6f, door.y + fy * 2.6f, me.z); s_sw_walk_t = now;
        if (now % 6000 < 3500) { s_face_at = v3(door.x + fx * 4.0f, door.y + fy * 4.0f, me.z + 0.5f); s_face_t = now; }
        if (along > -1.35f && along < 0.9f && now % 1300 < 200) s_jump_until = now + 150;      /* a cover block stands in the doorway: over it */
        return 1;
    }
    if (along > -0.9f && fabsf(side) < 1.6f && v > 0.9f) { s_sw_walk = *g = v3(door.x + fx * 2.6f, door.y + fy * 2.6f, me.z); s_sw_walk_t = now; return 1; }      /* on top of it */
    if (dist2d(me, in) > 0.5f) {
        if (dist2d(me, in) > 2.0f && (a = ng_near(in, 1.5f, 1.5f)) >= 0 && dist2d(me, ng_v(a)) > 0.8f) { *g = ng_v(a); return 1; }
        s_sw_walk = *g = v3(in.x, in.y, me.z); s_sw_walk_t = now; return 1;
    }
    *g = me; s_sw_walk = me; s_sw_walk_t = now;
    return 1;
}
static int piston_step(V3 me, int foe, DWORD now, V3 *g)
{
    static DWORD said, press0, open_t, since; static int cur = -1; static float was = -1.0f;
    uint32_t size, hw, data, i; int k, a; V3 sw = { 0 }, pp = { 0 }; float bd = 1e9f, v = -1.0f, vd = 1e9f; const char *n; V3 sws[16]; int ns = 0;
    if (!strstr(s_mem_map, "06a_sentinelwalls")) return 0;
    if (me.z < -110.0f && s_sv_hi >= 0 && s_sv_hi == s_sv_n - 1) {      /* the end: the hill, clear it and hold it until the Phantom comes */
        static DWORD told;
        if (foe) return 0;
        if ((a = ng_near(v3(-119.5f, -3.5f, -188.5f), 3.0f, 2.5f)) < 0) return 0;
        if (now - told > 20000) { told = now; bot_log("[BOT] the end: to the hill at %.1f %.1f %.1f, %.0f away\n", ng_v(a).x, ng_v(a).y, ng_v(a).z, dist3d(me, ng_v(a))); }
        *g = dist2d(me, ng_v(a)) > 2.0f ? ng_v(a) : me; return 1;
    }
    if (me.z < -110.0f && me.x < -165.5f) {      /* down the last slide: the door out is to the east, and opens for him */
        s_push_t = 0; s_push_hard = 0; s_dash = 1;
        if (me.z > -183.0f) { *g = me; return 0; }
        s_sw_walk = *g = fabsf(me.y + 9.9f) > 0.5f && me.x > -171.5f && me.x < -168.0f ? v3(-171.5f, -9.9f, me.z) : v3(me.x < -172.0f ? -171.0f : -164.5f, -9.9f, me.z); s_sw_walk_t = now; return 1;
    }
    for (k = 0; k < (int)(sizeof s_pist / sizeof *s_pist); k++) if (me.z > s_pist[k].z - 2.0f && (k < 5 || me.x > -260.0f)) break;
    if (k >= (int)(sizeof s_pist / sizeof *s_pist) || (k >= 5 && me.x < -260.0f)) return 0;
    if (k > 8 && me.y > 30.0f && me.x > -260.0f && me.z > -12.1f) k = 8;      /* a pit in the hall before the ninth: the ones after it are far to the south */
    if (k + 1 == cur && me.z < s_pist[k].z - 0.3f) k = cur;      /* a jump is not the way back up */
    if (k != cur) { cur = k; since = now; press0 = 0; open_t = 0; bot_log("[BOT] wall door: next is number %d at %.1f %.1f %.1f (%.0f away)\n", k + 1, s_pist[k].x, s_pist[k].y, s_pist[k].z, dist3d(me, s_pist[k])); }
    if (dist2d(me, s_pist[k]) > (k == 8 ? 45.0f : 30.0f) || me.z > s_pist[k].z + 5.0f || !pool(0x4ECBD0, &size, &hw, &data)) return 0;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, o; V3 p;
        if (!MEM16(e) || (MEM8(e + 3) != 7 && MEM8(e + 3) != 8) || !(o = MEM32(e + 8))) continue;
        p = v3_at(o + 0x30);
        if (dist3d(p, s_pist[k]) > 9.0f || !(n = tag_name(MEM32(o)))) continue;
        if (now - said > 10000) bot_log("[BOT] wall door: %d: type %d %s at %.1f %.1f %.1f / %.1f %.1f %.1f value %.2f\n", k + 1, MEM8(e + 3), strrchr(n, '\\') ? strrchr(n, '\\') + 1 : n, p.x, p.y, p.z, MEMF(o + 0x64), MEMF(o + 0x68), MEMF(o + 0x6C), MEMF(o + 0x140));
        if (MEM8(e + 3) == 8) { if (ns < 16) sws[ns++] = p; }
        else if (strstr(n, "piston") && dist3d(p, s_pist[k]) < vd) { vd = dist3d(p, s_pist[k]); v = MEMF(o + 0x140); pp = p; }
    }
    for (i = 0; (int)i < ns; i++) if ((v < 0.0f || dist2d(sws[i], pp) < 2.6f) && dist3d(sws[i], me) < bd) { bd = dist3d(sws[i], me); sw = sws[i]; }      /* its own four: the last door's came down with it */
    if (now - said > 10000) { said = now; bot_log("[BOT] wall door: number %d: value %.2f, nearest switch %.1f away; me %.1f %.1f %.1f\n", k + 1, v, bd < 1e8f ? bd : -1.0f, me.x, me.y, me.z); }
    if (v < 0.0f) return 0;
    if (was != v && (v > 0.95f) != (was > 0.95f)) bot_log("[BOT] wall door: number %d is %s\n", k + 1, v > 0.95f ? "in: through" : "shut or moving");
    was = v;
    if (v > 0.02f && dist2d(me, pp) < 6.0f && me.z < s_pist[k].z + 1.6f && me.z > s_pist[k].z - 1.5f) {      /* it shuts again as soon as he is out of its box: he went 2 off for a sword and a fight with the last one open (08:54:26, 2027-01-01) */
        s_pick_idx = NONE_IDX; s_nopick_t = s_rush_t = s_stuck_t = now;
        if (dist2d(me, pp) > (v > 0.35f ? 0.25f : 1.4f)) { s_pit_to = v3(pp.x, pp.y, me.z); s_pit_t = now; }
    }
    if (v > 0.35f) {      /* lifted out of the floor: down the hole under it */
        if (!open_t) open_t = now;
        s_dash = 1; s_go_t = now; s_push_t = 0; s_push_hard = 0;
        if (dist2d(me, pp) > 9.0f && (a = ng_near(v3(sw.x, sw.y, me.z), 2.5f, 2.0f)) >= 0) { *g = ng_v(a); return 1; }
        s_sw_walk = *g = pp; s_sw_walk_t = now; return 1;
    }
    open_t = 0;
    if (v > 0.02f && dist2d(me, pp) < 5.0f && fabsf(me.z - s_pist[k].z) < 2.5f) {      /* coming up: stay beside it, in a second or two it is the way out */
        s_dash = 1; s_go_t = now; s_push_t = 0; s_push_hard = 0;
        s_sw_walk = *g = dist2d(me, pp) > 1.5f ? v3(pp.x, pp.y, me.z) : me; s_sw_walk_t = now; return 1;
    }
    if (bd > 1e8f || v > 0.02f) return 0;
    {   /* not down there with nothing to shoot: up to 25 s to find a gun first (2026-12-29: a checkpoint below with 0 rounds and no gun in reach) */
        static DWORD e0, elife; static int ek = -1;
        if (s_ckp_rounds >= 6 || (k == 6 && me.z < 0.8f && bd < 26.0f) /* the seventh: Flood without end round him, 18 from the way out (08:20:44-08:22:33, three lives) */) e0 = 0;
        else if (ek != k || elife != s_life_t || !e0) { ek = k; elife = s_life_t; e0 = now; bot_log("[BOT] wall door: guns empty: a gun first, then number %d\n", k + 1); }
        if (e0 && now - e0 < 25000) return 0;
    }
    if (k == 7 && me.x > -232.0f && bd > 3.0f && fabsf(me.z + 5.4f) < 1.6f) {
        /* the hall before the eighth: about twelve of them, and no more come while he stays out of the boxes past the floor door. Not into them: back in the
         * room behind and the shotgun as they come through the passage (2026-12-29: 7 deaths in the passage, the one pack that followed him back cost nothing) */
        static DWORD life8, free8, hold8, pack8; static int st8; V3 at8; const V3 back = { -196.0f, 122.5f, -5.4f };
        int n8 = foes_at(v3(me.x, me.y, me.z), 13.0f, me, &at8);
        if (life8 != s_life_t || !hold8) { life8 = s_life_t; free8 = 0; hold8 = now; st8 = 0; }
        if (n8 >= 2 || foe) free8 = 0; else if (!free8) free8 = now;
        static DWORD run8; if (run8 != s_life_t && s_ck_dead >= 2 && !(s_ck_dead & 1) && bd < 20.0f && now - s_life_t < 6000 && s_my_sh > 0.9f) { run8 = s_life_t; bot_log("[BOT] wall door: from this save every other life unseen straight for the switch, %.0f away\n", bd); }
        if (run8 == s_life_t) { if (now - s_life_t < 9000) s_rush_t = now; st8 = 0; }
        if (st8 == 0 && run8 != s_life_t && n8 >= 2 && now - hold8 < 320000 && s_ckp_rounds > 4) { st8 = 1; pack8 = now; bot_log("[BOT] wall door: %d of them near: back to the room behind and let them come\n", n8); }
        if (st8 == 1 && ((free8 && now - free8 > 3500) || now - pack8 > 120000 /* each pack its own time: 150 s for all of them ended in the middle of the second, out among four (08:36:27) */ || s_ckp_rounds <= 4)) { st8 = 0; bot_log("[BOT] wall door: on to the switch, %d near, %lu s\n", n8, (unsigned long)(now - hold8) / 1000); }
        if (st8 == 1) {
            s_wait_t = now;
            s_push_t = 0; s_push_hard = 0;
            if (dist2d(me, back) > 3.5f && (a = ng_near(back, 2.0f, 1.5f)) >= 0) { s_dash = 1; *g = ng_v(a); } else { s_dash = 0; *g = me; }
            return 1;
        }
    }
    if (k == 8 && me.y > 97.5f && me.x > -234.0f && me.z < -7.5f) {
        /* below the eighth: in the side room under the hole he is still outside tv_ledge_a_top_b, where the endless ones start: shoot the first few from there,
         * and the save the level wants to make here is made as soon as it is quiet (2026-12-29: three times to the ninth switch and dead without it) */
        static DWORD life9, free9, hold9; static int st9, d1; V3 at9; const V3 room = { -223.5f, 107.5f, -9.1f };
        int n9 = foes_at(me, 11.0f, me, &at9);
        if (life9 != s_life_t || !hold9 || now - hold9 > 120000) { life9 = s_life_t; hold9 = now; free9 = 0; st9 = 1; d1 = 0; bot_log("[BOT] wall door: below the eighth: waiting in the side room, %d near\n", n9); }
        if (n9 || foe) free9 = 0; else if (!free9) free9 = now;
        if (st9 == 1 && ((free9 && now - free9 > 6000) || now - hold9 > 60000 || s_ckp_rounds <= 4)) { st9 = 0; bot_log("[BOT] wall door: on to the ninth, %d near, %lu s\n", n9, (unsigned long)(now - hold9) / 1000); }
        if (st9 == 1) {
            s_push_t = 0; s_push_hard = 0; s_wait_t = now;
            if (dist2d(me, room) > 1.8f && (a = ng_near(room, 1.5f, 1.2f)) >= 0) { s_dash = 1; *g = ng_v(a); } else { s_dash = 0; *g = me; }
            return 1;
        }
        if (!d1 && me.x > -226.7f && me.y < 100.5f) {      /* on the walkway: the next ones are put there now, one with a gun that kills at once: let them come too */
            d1 = 1; st9 = 1; hold9 = now - 15000; free9 = 0; bot_log("[BOT] wall door: on the walkway: back, and let the next ones come\n");
            return 1;
        }
        if (!d1 && (a = ng_near(v3(-226.0f, 99.3f, -9.1f), 0.8f, 1.0f)) >= 0) { s_dash = 1; s_push_t = 0; s_push_hard = 0; s_wait_t = now; *g = ng_v(a); return 1; }
    }
    {   /* what comes here comes for ever: after a minute it runs for the switch, and once it runs it goes through with it */
        static DWORD life, go9; static int go;
        if (life != s_life_t) { life = s_life_t; go = 0; }
        if (!go) go9 = now;
        if (foe && bd > 2.0f && !go) { if ((now - since < 60000 && solo_lessons(me) < 3 && !(k == 8 && bd < 20.0f) && !(k == 6 && me.z < 0.8f && bd < 26.0f)) || s_my_sh < (k == 8 ? 0.35f : 0.6f)) return 0; go = 1; bot_log("[BOT] wall door: running for the switch, %.0f away\n", bd); }
        if (go) {      /* the save place it was running for is under this floor: the switch first */
            s_dash = 1; s_go_t = now; s_push_t = 0; s_push_hard = 0;
            if (foe && bd > 1.6f && (k != 8 || bd < 6.0f || (now - go9 > 10000 && s_my_sh > 0.45f) /* four minutes in the fight below the eighth, two lives, the order to run given and never followed (19:37:48-19:42, run 4) */)) {      /* the way has the last word: the fight held him 18 from it */
                static DWORD wt; static V3 w; static int ok; int q;
                if (now - wt > 150) { wt = now; q = ng_near(v3(sw.x, sw.y, me.z), 2.0f, 2.0f); ok = q >= 0 && ng_next(me, ng_v(q), now, &w) == 1; }
                if (ok && dist2d(me, w) > 0.05f) { s_pit_to = w; s_pit_t = s_rush_t = s_stuck_t = now; s_pick_idx = NONE_IDX; if (bd < 15.0f) s_nopick_t = now; }
            }
            if (bd < 6.0f && bd > 1.1f && fabsf(sw.z - 0.6f - me.z) < 1.2f) { s_sw_walk = v3(sw.x, sw.y, me.z); s_sw_walk_t = now; }
        }
    }
    if ((a = ng_near(v3(sw.x, sw.y, me.z), 2.0f, 2.0f)) >= 0 && dist2d(me, ng_v(a)) > 0.7f && bd > 1.6f) { *g = ng_v(a); return 1; }
    s_pick_idx = NONE_IDX; if (bd > 0.95f && bd < 4.0f) { s_pit_to = v3(sw.x, sw.y, me.z); s_pit_t = now; }      /* nothing but the switch now: a sword 3 off took the same button and pulled him away (the last one of Sacred Icon, 2026-12-30 19:19:03, dead 12 s after) */
    *g = me; s_press_at = sw; s_press_t = s_press_any = now;
    if (bd > 1.1f) { s_sw_walk = sw; s_sw_walk_t = now; }
    if (now - press0 > 5000) { press0 = now; bot_log("[BOT] wall door: pressing the switch at %.1f %.1f %.1f, %.1f away\n", sw.x, sw.y, sw.z, bd); }
    return 1;
}

/* a save that needs a quiet moment ("game_save_no_timeout"): once its place is touched, back into shelter until it is made
 * (Sacred Icon below the eighth floor door, the way out of factory 2: he ran on and died without it, 2026-12-29) */
static const struct { const char *map; V3 lo, hi, hold; uint32_t most; } s_svw[] = {
    { "06b_floodzone", { 276.5f, -46.0f, -202.0f }, { 292.0f, -33.0f, -192.0f }, { 270.5f, -39.5f, -197.0f }, 25000 },
    { "07a_highcharity", { -204.1f, -122.8f, 7.5f }, { -198.3f, -116.4f, 10.5f }, { -206.5f, -105.0f, 8.1f }, 50000 },      /* the lower hall: its far corner starts the talk that ends in a save */
};
static int quiet_step(V3 me, DWORD now, V3 *g)
{
    static DWORD life, t0; static int cur = -1, over = -1; int i, a; static uint8_t made[sizeof s_svw / sizeof *s_svw];
    if (life != s_life_t) { life = s_life_t; cur = over = -1; }
    if (cur < 0) {
        for (i = 0; i < (int)(sizeof s_svw / sizeof *s_svw); i++)
            if (i != over && !made[i] && strstr(s_mem_map, s_svw[i].map) && me.x > s_svw[i].lo.x && me.x < s_svw[i].hi.x && me.y > s_svw[i].lo.y && me.y < s_svw[i].hi.y && me.z > s_svw[i].lo.z && me.z < s_svw[i].hi.z) break;
        if (i >= (int)(sizeof s_svw / sizeof *s_svw)) return 0;
        if (s_ck_seen_t && now - s_ck_seen_t < 4000) { over = i; return 0; }
        cur = i; t0 = now; bot_log("[BOT] save: its place is touched: back to %.1f %.1f until it is made\n", s_svw[i].hold.x, s_svw[i].hold.y);
    }
    if ((s_ck_seen_t && (int)(s_ck_seen_t - t0) > 0) || now - t0 > s_svw[cur].most) { if (now - t0 > s_svw[cur].most) made[cur] = 1; /* once is enough: factory 2 cost 64 s in every life (2026-12-31 10:28:55, 10:30:40) */ bot_log("[BOT] save: %s after %lu s: on\n", s_ck_seen_t && (int)(s_ck_seen_t - t0) > 0 ? "made" : "not made", (unsigned long)(now - t0) / 1000); if (s_ck_seen_t && (int)(s_ck_seen_t - t0) > 0) made[cur] = 1; over = cur; cur = -1; return 0; }
    s_push_t = 0; s_push_hard = 0; s_wait_t = now;
    if (dist2d(me, s_svw[cur].hold) > 2.5f && (a = ng_near(s_svw[cur].hold, 2.0f, 1.5f)) >= 0) { s_dash = 1; *g = ng_v(a); } else { s_dash = 0; *g = me; }
    return 1;
}
/* Regret's temple: the second lot (two sword Elites, two Elites, Grunts, Jackals) comes when he is on the raised middle of the hall, and they
 * killed him there five lives running with full guns (2026-12-30). Run 2 went down its right side to the far end and shot them from there for a
 * minute and a half with full shields, until the game saved */
static int temple_elites(DWORD now)      /* Elites alive in the hall: up to Regret only when there are none (dead on the climb five times in six, 06:20-06:25; the once it was won the hall was empty) */
{
    static DWORD t; static int n; uint32_t size, hw, data, q;
    if (now - t < 500) return n;
    t = now;
    if (!pool(0x4ECBD0, &size, &hw, &data)) return n;
    for (n = 0, q = 0; q < hw; q++) {
        uint32_t e = data + q * size, o; V3 p; int k;
        if (!MEM16(e) || MEM8(e + 3) != 0 || !(o = MEM32(e + 8)) || o == s_mine_obj || MEMF(o + 0xEC) <= 0.0f) continue;
        p = v3_at(o + 0x64);
        if (p.x < -18.0f || p.x > 1.0f || p.y < 137.0f || p.y > 157.0f || p.z < 18.0f || p.z > 24.5f) continue;
        k = enemy_kind(o); if (k == EK_SWORD || k == EK_ELITE) n++;
    }
    return n;
}
static int temple_step(V3 me, DWORD now, V3 *g)
{
    static const V3 ways[2][3] = { { { -5.0f, 143.2f, 20.7f }, { -6.7f, 146.6f, 19.5f }, { -9.0f, 151.4f, 19.5f } },
        { { -12.8f, 143.1f, 20.7f }, { -11.1f, 146.6f, 19.5f }, { -10.5f, 150.9f, 19.5f } } };      /* the left side is its mirror image, 4 from the save there instead of 10; the same jump */
    static const V3 *way = ways[0]; static int held;
    static DWORD life, t0; static int leg = -1, over; static float born_y; int a;
    if (s_regret_t > s_life_t && now - s_regret_t < 45000 && strstr(s_mem_map, "05b_deltatowers") && (a = ng_near(v3(-8.8f, 155.3f, 19.4f), 2.0f, 1.5f)) >= 0) {      /* he is dead: the level's end, whoever is about */
        s_push_t = 0; s_push_hard = 0; s_dash = 1; s_wait_t = s_temple_t = now; *g = ng_v(a); return 1;
    }
    if (strstr(s_mem_map, "05b_deltatowers") && me.x > -20.0f && me.x < -4.0f && me.y > 118.0f && me.y < 135.0f && me.z > 17.0f && me.z < 23.5f && s_ckp_rounds < 60) s_gon_arm = now;      /* a full gun first: the hall was only crossed with one (17:37:16), five lives with 34 rounds ended in its door */
    if (!strstr(s_mem_map, "05b_deltatowers") || me.x < -17.0f || me.x > 0.0f || me.y < 131.0f || me.y > 154.0f || me.z < 17.0f || me.z > 23.5f) { leg = -1; return 0; }
    if (life != s_life_t) { life = s_life_t; born_y = me.y; leg = -1; held = 0; over = me.y > 146.0f || (s_sv_n > 20 && s_sv_hi >= s_sv_n - 1) /* Regret's own save, made at y 144.5: back into the hall for a minute each life (07:53:00, 2027-01-01) */; }      /* back at a save made there: on */
    if (born_y > 143.5f && s_sv_n > 20 && s_sv_hi >= s_sv_n - 1) over = 1;      /* the save place is only known a second after a load (07:56:44) */
    if (over) {      /* on to Regret, not back into the hall (06:08:54); fighting on the way */
        if (held && me.y > 140.0f && s_hijack_idx == NONE_IDX && s_my_sh > 0.7f && (a = ng_near(v3(-12.8f, 151.4f, 21.0f), 1.5f, 1.0f)) >= 0 && dist2d(me, ng_v(a)) > 1.2f) { s_push_t = 0; s_push_hard = 0; *g = ng_v(a); return 1; }
        return 0;
    }
    if (leg < 0) {
        if (me.y < (s_ckp_rounds >= 60 ? 135.6f : 138.6f) || me.z < 19.5f || s_my_sh < 0.6f || s_all_dry) return 0;      /* with a loaded gun from the door on: he stood in it until dead (17:42:20-17:42:37 with 192 rounds) */
        leg = 0; t0 = now; way = ways[me.x < -9.0f]; bot_log("[BOT] story: the temple's hall: down its %s side to the far end\n", me.x < -9.0f ? "left" : "right");
    }
    if ((s_ck_seen_t && (int)(s_ck_seen_t - t0) > 6000 /* the one the game was loaded from is seen 2.5 s in */) || now - t0 > 240000 || (leg == 2 && now - t0 > 15000 && s_my_sh > 0.95f && temple_elites(now) <= (now - t0 > 60000))) { over = 1; held = leg == 2; bot_log("[BOT] story: the temple's hall: %s after %lu s, %d Elites left: on\n", !(s_ck_seen_t && (int)(s_ck_seen_t - t0) > 6000) ? "no save" : "saved", (unsigned long)(now - t0) / 1000, temple_elites(now)); return 0; }
    while (leg < 2 && dist2d(me, way[leg]) < 1.4f) leg++;
    s_push_t = 0; s_push_hard = 0; s_wait_t = s_temple_t = now;
    if (leg == 1 && me.z > 20.0f && dist2d(me, way[0]) < 2.8f) {      /* over its edge: the floor map knows no drop there, run 2 jumped it (04:18:22) */
        static DWORD jt;
        s_dash = 1; s_sw_walk = *g = v3(way[1].x, way[1].y, me.z); s_sw_walk_t = s_cross_t = s_leap_t = now;
        if (now - jt > 1200) { jt = now; s_jump_until = now + 300; }
        return 1;
    }
    if (dist2d(me, way[leg]) > (leg < 2 ? 0.8f : 2.0f) && (a = ng_near(way[leg], 1.5f, 1.2f)) >= 0) { s_dash = dist2d(me, way[2]) > 3.0f; *g = ng_v(a); } else { s_dash = 0; *g = me; }
    return 1;
}

/* halls full of Flood that do not come for ever: wait for them in the narrow place before the hall, then through (Sacred Icon, 2026-12-29:
 * the hall before the eighth floor door, 40 deaths running in, none of the packs that came to him cost more than one) */
static const struct { const char *map; V3 lo, hi, hold; uint32_t most; } s_den[] = {
    { "01b_spacestation", { -7.0f, -45.5f, -7.5f }, { 8.0f, -30.0f, -4.0f }, { 1.0f, -41.0f, -6.0f }, 150000 },      /* before the gun ramp: a gunner on a turret behind his shield, two Elites: into the airlock's corner, out of the gunner's sight, for the Elites (2026-12-29: 9 lives of 30 s in the open) */
    { "06a_sentinelwalls", { -205.5f, 117.5f, -7.0f }, { -189.0f, 137.5f, -4.0f }, { -198.0f, 136.0f, -5.4f }, 120000 },      /* the room before the eighth floor door, its pack already in it: the bend of the passage before it (5 lives of 25 s in the room, 2026-12-30) */
    { "06a_sentinelwalls", { -226.0f, 58.0f, -14.0f }, { -203.0f, 80.0f, -11.0f }, { -225.0f, 75.9f, -12.6f }, 150000 },
    { "06a_sentinelwalls", { -216.0f, 25.0f, -14.5f }, { -197.0f, 58.0f, -11.0f }, { -206.3f, 51.5f, -13.0f }, 80000 },
    { "06a_sentinelwalls", { -216.0f, -12.0f, -14.5f }, { -197.0f, 24.0f, -11.0f }, { -206.2f, 17.0f, -13.0f }, 80000 },
    { "06a_sentinelwalls", { -190.5f, -16.5f, -103.0f }, { -176.0f, -3.5f, -98.0f }, { -188.0f, -12.8f, -100.7f }, 50000 },      /* the landing under the long slide: the small room beside it */
    { "06b_floodzone", { 228.0f, -38.0f, -203.0f }, { 247.0f, -28.0f, -195.0f }, { 230.0f, -31.5f, -199.4f }, 120000 },      /* the cave behind the gorge: its Flood are placed once */
    { "07a_highcharity", { -223.0f, -112.0f, 21.4f }, { -207.0f, -95.5f, 25.0f }, { -216.0f, -118.5f, 21.3f }, 400000 },      /* the ledge over the first hall: Brutes on top of him in its doorway (10 lives, 2026-12-30): back down into the empty hall for them */
    { "07a_highcharity", { -221.0f, -111.0f, 7.5f }, { -196.0f, -96.0f, 10.5f }, { -217.8f, -98.0f, 8.1f }, 70000 },      /* the lower hall: Brutes in two lots, placed once: at the lift door they come one at a time */
    { "07a_highcharity", { 6.0f, -167.0f, -17.0f }, { 28.0f, -150.0f, -12.0f }, { 8.8f, -155.4f, -15.3f }, 90000 },      /* the first garden's far half: Elites, two with swords, two in the air: from the alcove, not out in the middle of them */
    { "07a_highcharity", { 165.0f, -181.0f, -19.5f }, { 183.0f, -166.0f, -15.0f }, { 172.0f, -158.9f, -15.8f }, 90000 },      /* the second garden's steps: Grunts and two Brutes: with the needler from the steps back up, the Brutes come (3 lives among them, 2026-12-30) */
    { "07a_highcharity", { 336.0f, -183.0f, -12.0f }, { 358.0f, -161.0f, -5.0f }, { 339.0f, -172.0f, -8.9f }, 170000 },      /* the room before the Mausoleum's bridge: a second lot comes in when he steps into its far half: back to the door for them */
    { "07a_highcharity", { 360.0f, -179.0f, -12.0f }, { 399.5f, -165.0f, -5.0f }, { 362.5f, -170.8f, -8.9f }, 90000 },      /* the bridge: its last lot (two Hunters, Grunts) stands bunched at the far end: at the near end they come one after the other */
    { "08b_deltacontrol", { 24.8f, -2.0f, 20.3f }, { 50.0f, 23.5f, 26.0f }, { 19.3f, 15.0f, 21.3f }, 120000 },      /* the prison hall: five Brutes and Jackals up on the gallery (5 lives of 45 s): behind its narrow door, the freed Elites go on fighting in there */
    /* out since 2026-12-30: the way to it leads over the gap at (547.1,-167.4): two falls in three lives   { "07b_forerunnership", ... { 548.6f, -161.5f, -20.7f }, 100000 }, */      /* High Charity's first hall: Brutes and Flood at each other's throats: from the walkway he came in by (12 s a life in the middle) */
    { "08a_deltacliffs", { 113.0f, 121.5f, 63.0f }, { 150.0f, 139.5f, 67.6f }, { 117.6f, 143.5f, 64.3f }, 110000 },      /* the room with the ledge over it: Brutes with brute shots up there, no cover in its middle: at the foot of the way in */
    { "08a_deltacliffs", { 137.0f, 97.0f, 65.5f }, { 143.2f, 106.0f, 69.0f }, { 140.8f, 102.2f, 66.5f }, 100000 },      /* the stair tower: every floor is a drop with no way back up: from its top down at them first */
    { "08a_deltacliffs", { 125.0f, 66.0f, 53.0f }, { 151.0f, 84.0f, 58.0f }, { 152.0f, 77.8f, 55.5f }, 120000 },      /* the ledge over the canyon: five Brutes and Jackals at its door: back round the pillar for them (10 lives of seconds) */
};
static int den_step(V3 me, int foe, DWORD now, V3 *g)
{
    static DWORD life, free_t, from, foe_t; static int st, cur = -1, quiet; int i, n, a; V3 at;
    if (s_solo && strstr(s_mem_map, "07a_highcharity") && me.x > 276.0f && me.x < 304.0f && me.y < -156.0f && me.y > -184.0f && me.z > -16.0f && me.z < -4.0f) {
        /* the canyon before the Mausoleum: Elites and Brutes below, everybody shoots at the one on its rim (7 deaths, 2026-12-30); the next save is 25 away at its left side: from the third death on every other life over the rim and straight there */
        static DWORD cl, c_t; static int nc, leg = -1; static float cb; const V3 A = { 286.2f, -171.0f, -7.9f }, B = { 290.6f, -170.6f, -13.0f }, S = { 298.3f, -160.4f, -10.6f }; float d;
        if (cl != s_life_t) { cl = s_life_t; leg = -1; if (me.x < 285.0f && me.z > -9.5f && solo_lessons(me) >= 3 && !(nc++ & 1)) { leg = 0; c_t = now; cb = 1e9f; bot_log("[BOT] canyon: over the rim and straight to the save\n"); } }
        if (leg == 0 && (dist2d(me, A) < 0.9f || me.x > 286.2f)) { leg = 1; c_t = now; cb = 1e9f; }
        if (leg == 1 && me.z < -11.3f) { leg = 2; c_t = now; cb = 1e9f; bot_log("[BOT] canyon: down after %.1f s, shields %.2f\n", (now - s_life_t) / 1000.0f, s_my_sh); }
        if (leg >= 0) {
            d = dist2d(me, leg == 0 ? A : leg == 1 ? B : S);
            if (d < cb - 0.5f) { cb = d; c_t = now; }
            if (leg == 2 && d < 1.3f) { leg = -1; bot_log("[BOT] canyon: at the save place after %.1f s, shields %.2f\n", (now - s_life_t) / 1000.0f, s_my_sh); }
            else if (now - c_t > 5000) { bot_log("[BOT] canyon: leg %d no nearer than %.1f at %.1f %.1f %.1f: fighting after all\n", leg, cb, me.x, me.y, me.z); leg = -1; }
            else {
                s_push_t = 0; s_push_hard = 0; s_wait_t = now; s_dash = 1; s_melee_press = 0; s_pick_idx = NONE_IDX;
                s_nopick_t = now;      /* the way has the last word: the fight held him 5 short of the rim (2026-12-30 22:03:37) */
                if (leg < 2) { s_pit_to = leg ? v3(B.x + 0.6f, B.y, me.z) : v3(A.x + 0.4f, A.y, me.z); s_pit_t = now; }
                else { static DWORD wt; static V3 w; static int ok; int q; if (now - wt > 150) { wt = now; q = ng_near(S, 1.5f, 1.5f); ok = q >= 0 && ng_next(me, ng_v(q), now, &w); } if (ok && dist2d(me, w) > 0.05f) { s_pit_to = w; s_pit_t = now; } }
                if (leg == 1) { s_sw_walk = *g = v3(B.x, B.y, me.z); s_sw_walk_t = s_cross_t = now; return 1; }
                if ((a = ng_near(leg ? S : A, 1.5f, 1.5f)) >= 0) { *g = ng_v(a); return 1; }
                s_sw_walk = *g = v3(leg ? S.x : A.x, leg ? S.y : A.y, me.z); s_sw_walk_t = now; return 1;
            }
        }
    }
    if (s_solo && strstr(s_mem_map, "07a_highcharity") && me.x > -136.0f && me.x < -84.0f && me.y < -155.0f && me.y > -186.0f && me.z > -16.0f && me.z < -4.0f) {
        /* the ramp outside: Elites on top, two Hunters in the dip, and the save is made once he is over (run 2: x -87): from the third death on every other life straight over */
        static DWORD xl, x_t; static int nx, run; static float xb; const V3 over = { -87.0f, -171.9f, -11.9f };
        if (xl != s_life_t) { xl = s_life_t; run = 0; if (me.x < -108.0f && solo_lessons(me) >= 3 && !(nx++ & 1)) { run = 1; x_t = now; xb = 1e9f; bot_log("[BOT] ramp: not fighting this time: straight over\n"); } }
        if (run) {
            float d = dist2d(me, over);
            if (d < xb - 1.0f) { xb = d; x_t = now; }
            if (d < 2.0f) { run = 0; bot_log("[BOT] ramp: over it after %.1f s\n", (now - s_life_t) / 1000.0f); }
            else if (now - x_t > 8000) { run = 0; bot_log("[BOT] ramp: no nearer than %.0f at %.1f %.1f %.1f: fighting after all\n", xb, me.x, me.y, me.z); }
            else if ((a = ng_near(over, 2.5f, 2.0f)) >= 0) { s_push_t = 0; s_push_hard = 0; s_wait_t = now; s_dash = 1; s_melee_press = 0; s_pick_idx = NONE_IDX; *g = ng_v(a); return 1; }
        }
    }
    if (s_solo && strstr(s_mem_map, "06b_floodzone")) {      /* the cave behind the gorge: the gorge's pack comes in behind him, the way on is free: every other life straight through, the way run 2 went (06:33:21-06:33:46) */
        static const V3 cw[8] = { { 231.4f, -31.7f, -199.5f }, { 234.6f, -32.3f, -198.3f }, /* the step up is only there, 2 on it is a wall (19:53:22) */ { 236.7f, -33.0f, -198.0f }, { 242.4f, -34.7f, -198.9f }, { 244.3f, -35.5f, -199.7f }, { 246.0f, -39.0f, -200.4f }, { 247.6f, -44.1f, -199.2f }, { 255.6f, -44.6f, -197.8f } };
        static DWORD cl, at_t, from_t; static int nl, leg = -1;
        if (cl != s_life_t && ng_near(cw[0], 1.5f, 1.5f) >= 0) {      /* the floor is known (after a restart that takes 45 s) */
            cl = s_life_t; leg = -1; from_t = 0;
            if (me.x > 208.0f && me.x < 224.5f && me.y > -55.0f && me.y < -39.0f && fabsf(me.z + 199.5f) < 2.5f && solo_lessons(me) >= 2) { leg = 0; at_t = from_t = now; bot_log("[BOT] cave: from the gorge's end unseen straight through\n"); }
            else if (me.x > 224.0f && me.x < 236.0f && me.y > -42.0f && me.y < -29.0f && fabsf(me.z + 199.8f) < 2.0f && solo_lessons(me) >= 3 && !(nl++ & 1)) { leg = 0; at_t = now; bot_log("[BOT] cave: not waiting this time: straight through\n"); }
        }
        if (leg >= 0 && from_t && now - from_t < 14000) s_rush_t = now;
        if (leg >= 0 && now - at_t > (from_t && !leg ? 26000u /* 33 to walk: 16 s ran out with him 8 short, still on his way, six times */ : 7000u)) { bot_log("[BOT] cave: no nearer to its point %d from %.1f %.1f %.1f: the old way\n", leg, me.x, me.y, me.z); leg = -1; }
        while (leg >= 0 && dist2d(me, cw[leg]) < (leg ? 1.0f : 1.5f)) { at_t = now; if (++leg > 7) { bot_log("[BOT] cave: through after %.1f s\n", (now - s_life_t) / 1000.0f); leg = -1; } }
        if (leg >= 0) { s_push_t = 0; s_push_hard = 0; s_wait_t = now; s_dash = 1; s_melee_press = 0; s_pick_idx = NONE_IDX; s_nopick_t = now; { static DWORD wt; static V3 w; static int ok; if (from_t) { if (leg) { s_pit_to = v3(cw[leg].x, cw[leg].y, me.z); s_pit_t = now; } else { if (now - wt > 150) { /* one way, not now this, now that side of (226,-37) */ int q = ng_near(me.x < 227.3f && me.y < -38.0f ? v3(228.3f, -38.6f, -199.6f) : me.y < -36.3f ? v3(231.2f, -35.7f, -199.3f) : cw[0], 1.5f, 1.5f); wt = now; ok = q >= 0 && ng_next(me, ng_v(q), now, &w); } if (ok && dist2d(me, w) > 0.05f) { s_pit_to = w; s_pit_t = now; } } } } /* the way has the last word, a fight stopped him half way (19:49:25) */ if (!leg && (a = ng_near(cw[0], 1.5f, 1.5f)) >= 0) { *g = ng_v(a); return 1; } s_sw_walk = *g = v3(cw[leg].x, cw[leg].y, me.z); s_sw_walk_t = s_cross_t = now; return 1; }
    }
    if (s_solo && strstr(s_mem_map, "08b_") && g_h2_ng_bsp == 1 && me.x > 24.0f && me.x < 46.0f && me.y > 1.0f && me.y < 23.0f && me.z > 20.5f && me.z < 25.0f && now - s_run_t > 1400) {
        /* the prison hall: from beside the cell at (35.5,17.5) one load of the carbine brought four or five of the Brutes down, 100 s with hardly a scratch (14:44:58-14:46:22, 2026-12-30); walking about the hall 20-60 s a life */
        static DWORD pl, pt, ls; static int in; static float d47, d43; const V3 spot = { 35.5f, 17.5f, 21.4f }; int br = 0, k2, gun = 0; uint32_t size, hw, data, q, mu = s_mine_obj;
        if (pl != s_life_t) { pl = s_life_t; pt = now; in = 0; }
        if (mu) for (k2 = 0; k2 < 4; k2++) { uint32_t o = MEM32(mu + 0x218 + k2 * 4), oo; const char *nm; if (o != NONE_IDX && (oo = object_ptr(o)) && (nm = tag_name(MEM32(oo))) && strstr(nm, "carbine")) gun += weapon_rounds(oo) + (int16_t)MEM16(oo + 0x22C); else if (o != NONE_IDX && (oo = object_ptr(o)) && (nm = tag_name(MEM32(oo))) && strstr(nm, "beam_rifle") && weapon_rounds(oo) > 4) gun += weapon_rounds(oo); }      /* the beam rifle too: 5 lives walking about with 95 in it (23:55-00:01, 2027-01-02) */
        if (pool(0x4ECBD0, &size, &hw, &data)) for (q = 0; q < hw; q++) {
            uint32_t e = data + q * size, o; V3 p;
            if (!MEM16(e) || MEM8(e + 3) != 0 || !(o = MEM32(e + 8)) || MEMF(o + 0xEC) <= 0.001f || enemy_kind(o) != EK_BRUTE) continue;
            p = v3_at(o + 0x64); if (p.x > 24.0f && p.x < 56.0f && p.y > -6.0f && p.y < 23.0f && p.z > 20.0f && p.z < 26.0f) br++;
        }
        d43 = door_open(v3(43.8f, 12.0f, 22.1f)); d47 = door_open(v3(47.8f, 12.0f, 22.1f));
        if (now - ls > 3000) { ls = now; bot_log("[BOT] hall: %d Brutes, %d rounds in the carbine, doors %.2f %.2f, at %.1f %.1f, shields %.2f\n", br, gun, d43, d47, me.x, me.y, s_my_sh); }
        if (br && gun > 0 && now - pt < 240000) {
            if (!in) { in = 1; bot_log("[BOT] hall: to the spot beside the cell, %d Brutes\n", br); }
            s_push_t = 0; s_push_hard = 0; s_wait_t = now;
            if (dist2d(me, spot) > 1.0f && (a = ng_near(spot, 1.0f, 1.5f)) >= 0) { s_dash = dist2d(me, spot) > 3.0f; *g = ng_v(a); } else { s_dash = 0; *g = me; }
            return 1;
        }
    }
    for (i = 0; i < (int)(sizeof s_den / sizeof *s_den); i++)
        if (!(s_den[i].lo.x == 360.0f && maus_been()) && strstr(s_mem_map, s_den[i].map) && me.x > s_den[i].lo.x && me.x < s_den[i].hi.x && me.y > s_den[i].lo.y && me.y < s_den[i].hi.y && me.z > s_den[i].lo.z && me.z < s_den[i].hi.z) break;
    if (i >= (int)(sizeof s_den / sizeof *s_den)) return 0;
    if (s_den[i].hold.x == -188.0f) {      /* the landing under the long slide: more keep coming (7 lives of 20-40 s in the small room, 2026-12-30), and the switch of the last floor door is 13 away: every other life straight for it */
        static DWORD ll; static int nl, run;
        if (ll != s_life_t) { ll = s_life_t; run = solo_lessons(me) >= 3 && !(nl++ & 1); if (run) bot_log("[BOT] den: not waiting this time: straight for the last switch\n"); }
        if (run) { if (me.z < -97.8f && now - s_life_t < 25000) s_rush_t = now; if (s_ckp_rounds > 20) { s_nopick_t = now; s_pick_idx = NONE_IDX; } return 0; }      /* unseen */
    }
    if (s_den[i].hold.x == -225.0f) {      /* the tunnel's first hall, saved with 30 rounds: the full battle rifle 5 off first, then into the dead end behind (12 lives of 15 s in the open, 2026-12-30) */
        static DWORD gl; static int got; const V3 gun = { -218.0f, 77.7f, -12.6f };
        if (gl != s_life_t) { gl = s_life_t; got = dist2d(me, gun) > 9.0f; }
        if (!got && (dist2d(me, gun) < 0.6f || now - s_life_t > 7000)) { got = 1; bot_log("[BOT] den: the rifle first: %.1f from it after %.1f s, back into the corner\n", dist2d(me, gun), (now - s_life_t) / 1000.0f); }
        if (!got) {
            s_push_t = 0; s_push_hard = 0; s_wait_t = now; s_dash = 1;
            if (dist2d(me, gun) < 2.5f) { s_sw_walk = *g = gun; s_sw_walk_t = now; } else *g = (a = ng_near(gun, 1.2f, 1.0f)) >= 0 ? ng_v(a) : gun;
            return 1;
        }
    }
    if (s_den[i].hold.x == -198.0f) {      /* once across that room it is the door's own rule, not back through all of them (the save is at -202.8 118: 2 lives, 2026-12-30) */
        static DWORD pl; static int past;
        if (pl != s_life_t) { pl = s_life_t; past = 0; }
        if (me.x < -200.0f && me.y < 122.5f) past = 1;
        if (past) return 0;
    }
    if (s_den[i].lo.x == 360.0f && me.x > 378.0f) {      /* the rod gun before them, then its rods into the bunch from 12 away */
        if (rod_dash(now)) { s_push_t = 0; s_push_hard = 0; return 0; }
        if (now - s_rods_t < 400 && foe && s_my_sh > 0.3f) { s_push_t = 0; s_push_hard = 0; s_dash = 0; s_wait_t = now; *g = (a = ng_near(v3(388.0f, -172.3f, -9.7f), 1.5f, 1.5f)) >= 0 && fabsf(me.x - 388.0f) > 2.0f ? ng_v(a) : me; return 1; }
    }
    if (s_den[i].lo.x == 360.0f && (now - s_run_t < 400 || (me.x < 383.0f && foes_at(me, 26.0f, me, &at) <= 2))) return 0;      /* the sprint for the entrance has begun, or few are left */
    if (strstr(s_mem_map, "08b_") && (now - s_run_t < 1400 || now - s_cut_t < 400 || s_jb_arm || s_jb_done)) return 0;
    if (i != cur || life != s_life_t || !from) { cur = i; life = s_life_t; from = now; free_t = 0; foe_t = now; st = 0; quiet = 0; }
    if ((s_den[i].hold.y == -118.5f || s_den[i].hold.x == 172.0f) && quiet >= 2 && !st) return 0;      /* those left do not come down to him: up to them (3 min of back and forth, 2026-12-30) */
    n = foes_at(me, strstr(s_mem_map, "01b_") ? 24.0f : 14.0f, me, &at);
    foe = foe && now - s_visible_t < 1500;      /* seen, not just known of behind a wall */
    if (foe) foe_t = now; if (n >= 2 || foe) free_t = 0; else if (!free_t) free_t = now;
    if (!st && foe && n >= 2 && now - from < s_den[i].most && s_ckp_rounds > 4) { st = 1; bot_log("[BOT] den: %d near: waiting for them at %.1f %.1f %.1f\n", n, s_den[i].hold.x, s_den[i].hold.y, s_den[i].hold.z); }
    if (st && (n < 2 || (s_den[i].hold.y == -118.5f && door_open(v3(-216.5f, -100.2f, 23.5f)) < 0.1f) /* those behind the shut door are no reason to go back down (4 min of it, 2026-12-30 20:32:20-20:36:30) */) && ((free_t && now - free_t > 3500) || now - foe_t > 6000)) quiet++;
    if (st && ((free_t && now - free_t > 3500) || now - foe_t > 6000 || now - from > s_den[i].most || s_ckp_rounds <= 4)) { st = 0; bot_log("[BOT] den: on through it, %d near, %lu s\n", n, (unsigned long)(now - from) / 1000); }
    if (!st && s_den[i].hold.z == 66.5f && n >= 2 && now - from < 25000) s_tow_t = now;      /* some below, none in sight yet: not over the edge either */
    if (!st) return 0;
    if (s_den[i].hold.z == 66.5f) s_tow_t = now;
    s_push_t = 0; s_push_hard = 0; s_wait_t = now;
    if (strstr(s_mem_map, "07a_") && s_den[i].hold.x < 300.0f) s_den_t = now;      /* and no way back to where it saved, through all of them (the first garden's alcove, 5 lives, 2026-12-30) */
    if (s_den[i].hold.x == -198.0f && s_pick_idx != NONE_IDX && object_ptr(s_pick_idx) && dist2d(v3_at(object_ptr(s_pick_idx) + 0x64), me) > 4.0f) s_pick_idx = NONE_IDX;      /* the battle rifle lies in the middle of them */
    if (dist2d(me, s_den[i].hold) > 3.0f && (a = ng_near(s_den[i].hold, 2.0f, 1.5f)) >= 0) { s_dash = 1; *g = ng_v(a); } else { s_dash = 0; *g = me; }
    return 1;
}
static DWORD s_plug_t;      /* standing on the big plug: its edges are the end of the floor, fight or not */
/* Sacred Icon: the big plug in the hall below the fifth door: four locks, then its own switch, then it carries him across */
static int plug_step(V3 me, int foe, DWORD now, V3 *g)
{
    static DWORD said, look_t, still_t, press0, sent; static uint32_t plug, lock[4], own; static V3 last; static int nl, scan_gen = -1, scan_far = -1, crossed;
    uint32_t size, hw, data, i, o, sw = 0; const char *n; Frame fr; V3 at, lo, d; int k, a, left = 0, on, far_end; float bd = 1e9f;
    if (!strstr(s_mem_map, "06a_sentinelwalls") || me.z > 7.2f || me.x < -412.0f || me.x > -205.0f) return 0;
    if (now - look_t > 500 && pool(0x4ECBD0, &size, &hw, &data)) {
        look_t = now; plug = own = NONE_IDX; nl = 0;
        for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size, idx = (uint32_t)MEM16(e) << 16 | i;
            if (!MEM16(e) || (MEM8(e + 3) != 7 && MEM8(e + 3) != 8) || !(o = MEM32(e + 8)) || !(n = tag_name(MEM32(o)))) continue;
            if (MEM8(e + 3) == 7 && strstr(n, "detail_keyplug") && !strstr(n, "switch")) plug = idx;
            else if (MEM8(e + 3) == 8 && strstr(n, "switch_plug") && nl < 4) lock[nl++] = idx;
            else if (MEM8(e + 3) == 8 && !strstr(n, "bullshit") && dist3d(v3_at(o + 0x30), me) < 20.0f) own = idx;
        }
    }
    if (plug == NONE_IDX || !plug || !(o = object_ptr(plug)) || !MEM16(o + 0x116)) return 0;
    { uint32_t m = o + MEM16(o + 0x116); fr.f = v3_at(m + 4); fr.l = v3_at(m + 16); fr.u = v3_at(m + 28); fr.p = v3_at(m + 40); }
    if (dist3d(fr.p, last) > 0.01f) { still_t = now; last = fr.p; }
    d = v3(me.x - fr.p.x, me.y - fr.p.y, me.z - fr.p.z);
    lo = v3(d.x * fr.f.x + d.y * fr.f.y + d.z * fr.f.z, d.x * fr.l.x + d.y * fr.l.y + d.z * fr.l.z, d.x * fr.u.x + d.y * fr.u.y + d.z * fr.u.z);
    on = fabsf(lo.x) < 8.0f && fabsf(lo.y) < 7.0f && lo.z > 2.0f && lo.z < 6.5f; far_end = fr.p.x > -300.0f;
    if (!far_end && fabsf(lo.x) < 8.5f && fabsf(lo.y) < 7.0f && lo.z > 0.5f && lo.z < 6.5f) {
        static DWORD rs; int j;
        s_plug_t = now;
        if (now - rs > 10000 && s_ngr_n > 1 && now - s_ngr_t < 3000) {      /* the way it takes on it, to look at */
            char b[900]; int l = 0; rs = now;
            for (j = s_ngr_pos; j < s_ngr_n && j < s_ngr_pos + 34 && l < 850; j++) { V3 q = ng_v(s_ngr[j]); int e = j + 1 < s_ngr_n ? ng_dir(s_ngr[j], s_ngr[j + 1]) : -1; l += sprintf(b + l, " %.1f,%.1f,%.1f/%d", q.x, q.y, q.z, e >= 0 && e < 8 ? g_h2_ng[s_ngr[j]].t[e] : e); }
            bot_log("[BOT] plug: way:%s\n", b);
        }
    }
    for (k = 0; k < nl; k++) if ((o = object_ptr(lock[k])) && MEMF(o + 0x140) < 0.5f) { left++; at = v3_at(o + 0x30); if (dist3d(at, me) < bd) { bd = dist3d(at, me); sw = o; } }
    if (now - said > 10000) { said = now; bot_log("[BOT] plug: at %.1f %.1f %.1f fwd %.2f %.2f, %d of %d locks left, its own switch %s; me %.1f %.1f %.1f of it, on it %d\n", fr.p.x, fr.p.y, fr.p.z, fr.f.x, fr.f.y, left, nl, own != NONE_IDX && object_ptr(own) ? "there" : "not there", lo.x, lo.y, lo.z, on); }
    if (now - still_t > 2500 && scan_far != far_end && g_h2_ng_full == g_h2_ng_gen && g_h2_ng_on_want != 1 && g_h2_ng_on_want != 2 && dist3d(me, fr.p) < 30.0f) {      /* its floor, where it stands */
        scan_far = far_end; scan_gen = g_h2_ng_gen;
        g_h2_ng_on_mid = v3(fr.p.x, fr.p.y, fr.p.z + 1.5f);
        g_h2_ng_on[0] = on_frame(&fr, 3.0f, 2.5f, 4.2f); g_h2_ng_on[1] = on_frame(&fr, -3.0f, 2.5f, 4.2f); g_h2_ng_on[2] = on_frame(&fr, 3.0f, -2.5f, 4.2f); g_h2_ng_on[3] = on_frame(&fr, -3.0f, -2.5f, 4.2f);
        InterlockedExchange(&g_h2_ng_on_edge, 1); InterlockedExchange(&g_h2_ng_on_want, 1);
        bot_log("[BOT] plug: scanning its floor\n");
    } else if (scan_gen != g_h2_ng_gen) scan_far = -1;
    if (!on && now - still_t < 700 && lo.z > 0.5f && lo.z <= 2.0f && fabsf(lo.x) < 7.5f && fabsf(lo.y) < 6.0f) {      /* on its lower deck, where the game's own save puts him: walked on over its edge into the chasm (08:10:40, 2027-01-01) */
        static DWORD ls; if (now - ls > 8000) bot_log("[BOT] plug: on its lower deck, %.1f %.1f: standing still while it moves\n", lo.x, lo.y);
        ls = now; s_plug_t = s_ride_t = now; s_ride_at = me; *g = me; return 1;
    }
    if (on && now - still_t < 2000) {      /* under way */
        if (!sent) bot_log("[BOT] plug: it moves\n");
        sent = now; crossed = 0; s_ride_t = now; s_ride_at = fabsf(lo.x) < 4.0f && fabsf(lo.y) < 3.5f ? me : on_frame(&fr, -2.5f, 0, lo.z); *g = s_ride_at;
        return 1;
    }
    if (far_end || (sent && now - sent < 6000 && !far_end)) {
        if (!far_end) { s_ride_t = now; s_ride_at = me; *g = me; return 1; }      /* between two stretches of its way */
        if (!crossed && on) { crossed = 1; bot_log("[BOT] plug: across\n"); }
        return 0;
    }
    if (foe && s_my_sh < 0.5f) return 0;
    if (left) at = v3_at(sw + 0x30);
    else if (nl == 4 && own != NONE_IDX && (o = object_ptr(own))) { at = v3_at(o + 0x30); bd = dist3d(at, me); }
    else if (nl == 4 && on) { s_ride_t = now; s_ride_at = on_frame(&fr, 0.5f, 0, lo.z); *g = s_ride_at; return 1; }      /* its switch comes up */
    else return 0;
    s_dash = 1;
    if (bd > 1.75f) {
        if ((a = ng_near(v3(at.x + (fr.p.x - at.x) * 0.15f, at.y + (fr.p.y - at.y) * 0.15f, at.z - 0.6f), 1.3f, 1.0f)) >= 0 && dist2d(me, ng_v(a)) > 0.5f) { *g = ng_v(a); return 1; }
        *g = at; if (on || dist2d(me, at) < 4.0f) { s_sw_walk = at; s_sw_walk_t = now; }
        return 1;
    }
    *g = me; s_press_at = at; s_press_t = s_press_any = now;
    if (now - press0 > 5000) { press0 = now; bot_log("[BOT] plug: pressing the switch at %.1f %.1f %.1f, %.1f away (%d locks left)\n", at.x, at.y, at.z, bd, left); }
    if (bd > 1.2f) { s_sw_walk = at; s_sw_walk_t = now; }
    {       /* pressed and pressed and nothing: a wreck beside the panel holds him off it at 1.3 (19:21:49 on, run 4). A hop, and every other time from the panel's other side */
        static DWORD in_t, in_last; DWORD w;
        if (now - in_last > 1500) in_t = now;
        in_last = now; w = now - in_t;
        if (w > 4000) {
            static DWORD hop, sd; float sy = (w / 6000) & 1 ? -1.2f : 1.2f; V3 q = v3(at.x - 1.5f, at.y + (me.y < at.y ? sy : -sy), me.z);
            if (now - sd > 5000) { sd = now; bot_log("[BOT] plug: the switch does not take it, %.1f away at %.1f %.1f: a hop and another side\n", bd, me.x, me.y); }
            if (w % 6000 < 2500) { s_pit_to = q; s_pit_t = now; } else if (w % 6000 < 4000) { s_pit_to = v3(at.x - 0.5f, at.y, me.z); s_pit_t = now; }
            if (now - hop > 2000) { hop = now; s_jump_until = now + 200; }
        }
    }
    return 1;
}
/* the floor of a car under way, in the car's own frame: felt out with rays while he rides (from a checkpoint half way there is no
 * scan of it from the dock), then the way on it to a gun or back up to the panel (Regret, 2026-12-29: pinned under its middle, 80 s) */
#define CM_X 48
#define CM_Y 28
#define CM_F 3
#define CM_S 0.4f
static float s_cm_z[CM_X * CM_Y * CM_F]; static uint8_t s_cm_e[CM_X * CM_Y * CM_F][8], s_cm_rim[CM_X * CM_Y * CM_F];      /* floor height, -99 none; 1 + the floor it leads to, +4 a jump */
static uint32_t s_cm_car; static int s_cm_at, s_cm_ph; static Frame s_cm_fr;
static const int CM_DX[8] = { 1, 1, 0, -1, -1, -1, 0, 1 }, CM_DY[8] = { 0, 1, 1, 1, 0, -1, -1, -1 };
static V3 cm_loc(V3 p)
{
    V3 d = v3(p.x - s_gon_fr.p.x, p.y - s_gon_fr.p.y, p.z - s_gon_fr.p.z);
    return v3(d.x * s_gon_fr.f.x + d.y * s_gon_fr.f.y + d.z * s_gon_fr.f.z, d.x * s_gon_fr.l.x + d.y * s_gon_fr.l.y + d.z * s_gon_fr.l.z, d.x * s_gon_fr.u.x + d.y * s_gon_fr.u.y + d.z * s_gon_fr.u.z);
}
static int cm_ray(float x0, float y0, float z0, float x1, float y1, float z1) { return !ray_test(s_my_index, NONE_IDX, on_frame(&s_cm_fr, x0, y0, z0), on_frame(&s_cm_fr, x1, y1, z1), 0x0080000Du); }
static void cm_rays(void)      /* game thread: a part of it each time */
{
    int n, c, f, k;
    for (n = 0; n < 40 && s_cm_ph < 2; n++) {
        int cx = s_cm_at % CM_X, cy = s_cm_at / CM_X; float x = (cx - CM_X / 2 + 0.5f) * CM_S, y = (cy - CM_Y / 2 + 0.5f) * CM_S;
        if (s_cm_ph == 0) {
            float z = 3.0f; int tries = 0;
            for (f = 0; f < CM_F; f++) s_cm_z[s_cm_at * CM_F + f] = -99.0f;
            for (f = 0; f < CM_F && z > -4.5f && tries < 5; tries++) {
                float h;
                if (!cm_ray(x, y, z, x, y, -5.0f)) break;
                h = z + (-5.0f - z) * s_ray_t;
                if (z - h > 0.05f && !cm_ray(x, y, h + 0.12f, x, y, h + 0.75f)) s_cm_z[s_cm_at * CM_F + f++] = h;
                z = h - 0.35f;
            }
        } else for (f = 0; f < CM_F; f++) {
            float z = s_cm_z[c = s_cm_at * CM_F + f]; int walk = 0;
            memset(s_cm_e[c], 0, 8); s_cm_rim[c] = 0;
            if (z < -50.0f) continue;
            for (k = 0; k < 8; k++) {
                int nx = cx + CM_DX[k], ny = cy + CM_DY[k], g, b = -1; float q, top;
                if (nx < 0 || ny < 0 || nx >= CM_X || ny >= CM_Y) continue;
                for (g = 0; g < CM_F; g++) if ((q = s_cm_z[(ny * CM_X + nx) * CM_F + g]) > -50.0f && q < z + 0.95f && (b < 0 || q > s_cm_z[(ny * CM_X + nx) * CM_F + b])) b = g;
                if (b < 0) continue;
                q = s_cm_z[(ny * CM_X + nx) * CM_F + b]; top = q > z ? q : z;
                if (cm_ray(x, y, top + 0.42f, x + CM_DX[k] * CM_S, y + CM_DY[k] * CM_S, top + 0.42f)) continue;
                s_cm_e[c][k] = (uint8_t)(1 + b + (q > z + 0.38f ? 4 : 0));
                if (fabsf(q - z) < 0.38f) walk++;
            }
            s_cm_rim[c] = (uint8_t)(8 - walk);
        }
        if (++s_cm_at >= CM_X * CM_Y) { s_cm_at = 0; s_cm_ph++; }
    }
}
static int cm_cell(V3 l, float r)      /* the floor point nearest to a place in the car */
{
    int cx = (int)floorf(l.x / CM_S) + CM_X / 2, cy = (int)floorf(l.y / CM_S) + CM_Y / 2, i, j, f, b = -1; float bd = r;
    for (j = cy - 3; j <= cy + 3; j++) for (i = cx - 3; i <= cx + 3; i++) for (f = 0; f < CM_F; f++) {
        int c = (j * CM_X + i) * CM_F + f; float x, y, d;
        if (i < 0 || j < 0 || i >= CM_X || j >= CM_Y || s_cm_z[c] < -50.0f) continue;
        x = (i - CM_X / 2 + 0.5f) * CM_S - l.x; y = (j - CM_Y / 2 + 0.5f) * CM_S - l.y;
        d = sqrtf(x * x + y * y) + 1.5f * fabsf(s_cm_z[c] - l.z);
        if (d < bd) { bd = d; b = c; }
    }
    return b;
}
static int cm_next(V3 me, V3 to, DWORD now, V3 *wp, int *jump)      /* 1: *wp is the next step to it on the car's floor */
{
    static float dist[CM_X * CM_Y * CM_F]; static int goal = -1, q[CM_X * CM_Y * CM_F + 1]; static uint8_t in[CM_X * CM_Y * CM_F]; static DWORD t0; static uint32_t car;
    const int N = CM_X * CM_Y * CM_F; int a, b, c, k, h = 0, t = 0, s;
    if (s_cm_ph < 2) return 0;
    a = cm_cell(cm_loc(me), 1.6f); b = cm_cell(cm_loc(to), 1.6f);
    if (a < 0 || b < 0) return 0;
    if (a == b) { *wp = to; return 1; }
    if (b != goal || car != s_cm_car) {      /* from the goal outward, over the edges that lead to it */
        goal = b; car = s_cm_car; t0 = now;
        for (c = 0; c < N; c++) { dist[c] = 1e9f; in[c] = 0; }
        dist[b] = 0; q[t++] = b; in[b] = 1;
        while (h != t) {
            int cx, cy, f; c = q[h]; h = (h + 1) % (N + 1); in[c] = 0; f = c % CM_F; cx = c / CM_F % CM_X; cy = c / CM_F / CM_X;
            for (k = 0; k < 8; k++) {      /* the neighbour whose edge k comes here */
                int nx = cx - CM_DX[k], ny = cy - CM_DY[k], g;
                if (nx < 0 || ny < 0 || nx >= CM_X || ny >= CM_Y) continue;
                for (g = 0; g < CM_F; g++) {
                    int m = (ny * CM_X + nx) * CM_F + g, e = s_cm_e[m][k]; float d;
                    if (!e || ((e - 1) & 3) != f) continue;
                    d = dist[c] + ((k & 1) ? 1.414f : 1.0f) + (((e - 1) & 4) ? 6.0f : 0) + s_cm_rim[m] * 0.35f;
                    if (d < dist[m] - 0.01f) { dist[m] = d; if (!in[m]) { in[m] = 1; q[t] = m; t = (t + 1) % (N + 1); } }
                }
            }
        }
    }
    if (dist[a] > 1e8f) return 0;
    *jump = 0;
    for (s = 0, c = a; s < 2 && c != b; s++) {
        int bk = -1, bn = -1; float bd = 1e9f;
        for (k = 0; k < 8; k++) {
            int e = s_cm_e[c][k], m;
            if (!e) continue;
            m = ((c / CM_F / CM_X + CM_DY[k]) * CM_X + c / CM_F % CM_X + CM_DX[k]) * CM_F + ((e - 1) & 3);
            if (dist[m] + (((e - 1) & 4) ? 6.0f : 0) < bd) { bd = dist[m] + (((e - 1) & 4) ? 6.0f : 0); bk = k; bn = m; }
        }
        if (bn < 0) return 0;
        if ((s_cm_e[c][bk] - 1) & 4) { *jump = 1; c = bn; break; }
        c = bn;
    }
    *wp = on_frame(&s_gon_fr, (c / CM_F % CM_X - CM_X / 2 + 0.5f) * CM_S, (c / CM_F / CM_X - CM_Y / 2 + 0.5f) * CM_S, s_cm_z[c]);
    return 1;
}
static void cm_say(void)      /* its floor as rows of text in the log: height in half metres from -4 as a digit */
{
    int x, y, f; char row[CM_X + 1];
    for (y = CM_Y - 1; y >= 0; y--) {
        for (x = 0; x < CM_X; x++) { float z = s_cm_z[(y * CM_X + x) * CM_F]; for (f = 1; z > 1.0f && f < CM_F; f++) z = s_cm_z[(y * CM_X + x) * CM_F + f]; row[x] = z < -50.0f ? '.' : (char)('0' + (int)((z + 4.0f) * 2.0f) % 10); }
        row[CM_X] = 0; bot_log("[BOT] car floor %2d %s\n", y, row);
    }
}
/* a car on a cable (Regret's gondolas): the panel is fixed to the car, and the car stops when the player leaves its middle.
 * Its floor is scanned while it stands at the dock; on the way everything is told from the car itself. 1: *g set */
static int gondola_step(V3 me, int fighting, DWORD now, V3 *g)
{
    static DWORD look_t, still_t, press0, said, scan_t, end_t, on_t; static uint32_t car, panel; static float last; static int scan_gen, scan_side = -1;
    uint32_t size, hw, data, i, o, c; Frame fr; V3 d, lo, sw, st; float v, fx, fy, fl; int on, a, side;
    if (!strstr(s_mem_map, "05b_deltatowers")) return 0;
    if (now - look_t > 1000) {      /* the nearest car with a panel on it */
        float best = 60.0f;
        look_t = now;
        if (pool(0x4ECBD0, &size, &hw, &data)) {
            uint32_t was = car; car = panel = NONE_IDX;
            for (i = 0; i < hw; i++) {
                uint32_t e = data + i * size, obj, par; const char *n;
                if (!MEM16(e) || MEM8(e + 3) != 8 || !(obj = MEM32(e + 8)) || (par = MEM32(obj + 0x14)) == NONE_IDX || !(n = tag_name(MEM32(obj))) || !strstr(n, "gondola_switch")) continue;
                if (dist3d(v3_at(obj + 0x30), me) < best) { best = dist3d(v3_at(obj + 0x30), me); car = par; panel = ((uint32_t)MEM16(e) << 16) | i; }
            }
            if (car != was) { still_t = now; press0 = 0; scan_side = -1; end_t = 0; }
        }
    }
    if (car == NONE_IDX || !car || !(o = object_ptr(car)) || !(c = object_ptr(panel)) || !MEM16(o + 0x116)) return 0;
    { uint32_t m = o + MEM16(o + 0x116); fr.f = v3_at(m + 4); fr.l = v3_at(m + 16); fr.u = v3_at(m + 28); fr.p = v3_at(m + 40); }
    v = MEMF(o + 0x140);
    if (fabsf(v - last) > 0.0005f) { last = v; still_t = now; }
    d = v3(me.x - fr.p.x, me.y - fr.p.y, me.z - fr.p.z);
    lo = v3(d.x * fr.f.x + d.y * fr.f.y + d.z * fr.f.z, d.x * fr.l.x + d.y * fr.l.y + d.z * fr.l.z, d.x * fr.u.x + d.y * fr.u.y + d.z * fr.u.z);
    on = fabsf(lo.x) < 9.5f && fabsf(lo.y) < 5.5f && lo.z > -4.0f && lo.z < 5.0f;
    if (g_h2_ng_bsp == 0 && v > 0.97f && me.z > 17.6f && me.z < 19.9f && me.x > -10.6f && me.x < -4.9f && me.y > -184.3f && me.y < -178.0f) {      /* the little strip north of the dock: water on its other side and nothing to get there, fight or no fight (18:37:49, 18:41:36, run 4) */
        static DWORD sd;
        if (now - sd > 1500) { sd = now; bot_log("[BOT] gondola: off the strip by the water, at %.1f %.1f\n", me.x, me.y); }
        s_pit_to = v3(-9.2f, -186.2f, me.z); s_pit_t = now; s_gate_run = now; s_stuck_t = now; s_jump_until = 0; *g = s_pit_to; return 1;
    }
    sw = v3_at(c + 0x30);
    fx = fr.p.x - sw.x; fy = fr.p.y - sw.y; fl = sqrtf(fx * fx + fy * fy);
    if (fl < 1.0f) return 0;
    st = v3(sw.x + fx / fl * 0.8f, sw.y + fy / fl * 0.8f, on ? me.z : sw.z - 0.4f);      /* on the car's side of the panel */
    if (now - said > 10000 && (on || dist3d(me, fr.p) < 25.0f)) { said = now; bot_log("[BOT] gondola: the car at %.1f %.1f %.1f fwd %.2f %.2f, value %.2f, the panel at %.1f %.1f %.1f; me %.1f %.1f %.1f on it %d\n", fr.p.x, fr.p.y, fr.p.z, fr.f.x, fr.f.y, v, sw.x, sw.y, sw.z, lo.x, lo.y, lo.z, on); }
    int from = g_h2_ng_bsp == 2 ? 0 : 1;       /* the second one starts at 0 and ends at 1 */
    side = v > 0.97f ? 1 : v < 0.03f ? 0 : -1;
    if (side >= 0 && now - still_t > 2500 && scan_side != side && g_h2_ng_full == g_h2_ng_gen && dist3d(me, fr.p) < 30.0f && (scan_gen != g_h2_ng_gen || now - scan_t > 20000)) {
        scan_side = side; scan_gen = g_h2_ng_gen; scan_t = now;
        g_h2_ng_on_mid = v3(fr.p.x, fr.p.y, sw.z - 1.5f);
        g_h2_ng_on[0] = v3(st.x, st.y, sw.z + 0.3f); g_h2_ng_on[1] = on_frame(&fr, 3.0f, 0, 1.0f); g_h2_ng_on[2] = on_frame(&fr, -7.0f, 1.5f, 1.0f); g_h2_ng_on[3] = on_frame(&fr, 7.0f, 0, 1.0f);
        InterlockedExchange(&g_h2_ng_on_edge, 1); InterlockedExchange(&g_h2_ng_on_want, 1);
        bot_log("[BOT] gondola: at the dock (value %.2f): scanning its floor\n", v);
    }
    if (on && side < 0) {      /* under way, or stopped half way for a fight: at the panel, whatever comes */
        on_t = now; end_t = 0; press0 = 0; s_ride_t = now; s_ride_at = st; *g = st; s_gon_t = now; s_gon_fr = fr;
        if (s_cm_car != car) { s_cm_car = car; s_cm_at = s_cm_ph = 0; }
        if (s_cm_ph < 2) { s_cm_fr = fr; gt_run(cm_rays); if (s_cm_ph == 2) cm_say(); }
        return 1;
    }
    if (on && side == 1 - from && on_t && now - on_t < 600000 && !end_t) { end_t = now; bot_log("[BOT] gondola: across\n"); }
    if (on && side == 1 - from && end_t) {      /* over there: off it by its floor, else straight ahead off the front */
        if (now - end_t < 6000) { s_ride_t = now; s_ride_at = me; *g = me; return 1; }
        if (now - end_t > 45000 && !fighting && from == 0 /* the first one has its front to the sea over there: he stood on it against its wall, 130.1 -52.5, and the tower was not done (07:17:26-07:20:40, 2027-01-01) */) { V3 out = on_frame(&fr, 13.0f, 0, 0); s_sw_walk = *g = v3(out.x, out.y, me.z); s_sw_walk_t = now; return 1; }
        return 0;
    }
    if (side != from || now - still_t < 3000 || end_t || s_st_g < st_group_of("central") || (!on && (fighting || now - s_visible_t < 4000) && dist3d(me, fr.p) < 14.0f)) return 0;      /* Grunts in sight far off on the car: still to the dock */
    /* before the ride: a gun with something in it from those who came with the car (2026-12-30 04:21: aboard with 18 + 9 rounds, empty at the middle where 950 deaths were in run 2) */
    {
        static DWORD life, t0, none_t; static int done, was;
        if (life != s_life_t) { life = s_life_t; t0 = 0; done = was = 0; }
        if (!done && (t0 ? dist3d(me, fr.p) < 45.0f : dist3d(me, fr.p) < 16.0f && !fighting)) {      /* once begun, also when the gun lies farther off (05:12:37: turned back 20 times at 10 away) */
            if (!t0) { t0 = none_t = now; }
            if (s_pick_idx != NONE_IDX) none_t = now;
            if (s_ckp_rounds >= 100 || now - t0 > 60000 || now - none_t > 6000) { done = 1; bot_log("[BOT] gondola: %d rounds with him, %lu s for guns: aboard\n", s_ckp_rounds, (unsigned long)((now - t0) / 1000)); }
            else { if (!was) { was = 1; bot_log("[BOT] gondola: only %d rounds: a better gun before the ride\n", s_ckp_rounds); } s_gon_arm = now; *g = me; return 1; }
        }
    }
    if (from == 1 && g_h2_ng_bsp == 0 && !fighting && fabsf(me.z - 18.6f) < 1.0f && me.x > -12.0f && me.x < 1.2f && me.y > -189.0f && me.y < -176.0f && dist2d(me, st) > 3.0f) {      /* Regret's first one: water west of the car's front (-6.7,-180.9) and a gap between the car and the strip beside it (0.8,-176.7): down one or the other seven times (18:33:06-18:37:49, run 4). The way of the good rides: along the dock, up to its front, aboard there */
        V3 w = me; static DWORD sd;
        if (me.x < -4.9f) w = me.y > -184.7f ? v3(-8.9f, -185.6f, 0) : v3(-4.2f, -185.5f, 0);
        else if (me.y < -183.0f) w = v3(-2.7f, -182.3f, 0);
        else if (me.y > -178.9f && me.x < 1.0f) w = v3(-2.4f, -181.6f, 0);
        else if (me.x < 0.2f) w = v3(0.8f, -179.2f, 0);
        if (w.x != me.x) {
            w.z = me.z;
            if (now - sd > 1500) { sd = now; bot_log("[BOT] gondola: round to the car's front, at %.1f %.1f, to %.1f %.1f\n", me.x, me.y, w.x, w.y); }
            s_pit_to = w; s_pit_t = now; s_gate_run = now; s_stuck_t = now; s_pick_idx = NONE_IDX; *g = w; return 1;
        }
    }
    if (on && dist2d(me, st) < 3.0f && fabsf(me.z - (sw.z - 0.4f)) < 1.5f) {
        s_sw_walk = *g = st; s_sw_walk_t = now;
        if (dist2d(me, st) < 0.45f) {
            if (!press0) { press0 = now; bot_log("[BOT] gondola: pressing its panel\n"); }
            s_press_at = v3(sw.x, sw.y, sw.z); s_press_t = s_press_any = now;
        }
        return 1;
    }
    if (scan_side == side && g_h2_ng_on_want == 3 && (a = ng_near(v3(st.x, st.y, sw.z - 0.5f), 1.5f, 1.2f)) >= 0) { *g = ng_v(a); return 1; }
    if (!on) {      /* not scanned yet, he is too far: to the dock, behind the car as seen from its panel */
        float q;
        for (q = 9.0f; q < 16.0f; q += 1.5f)
            if ((a = ng_near(v3(fr.p.x + fx / fl * q, fr.p.y + fy / fl * q, sw.z - 0.5f), 1.5f, 1.5f)) >= 0) {
                static DWORD t0;
                if (now - t0 > 10000) { t0 = now; bot_log("[BOT] gondola: to its dock at %.1f %.1f\n", ng_v(a).x, ng_v(a).y); }
                *g = ng_v(a); return 1;
            }
    }
    return 0;
}
/* Regret's two lifts go through three parts of the level, down, along and up: stand still on one until it stops at an end */
static int elev_step(V3 me, DWORD now, V3 *g)
{
    static DWORD look_t, move_t, said; static uint32_t car; static V3 last; static int was;
    uint32_t size, hw, data, i, o; V3 p; float v;
    if (!strstr(s_mem_map, "05b_deltatowers")) return 0;
    if (now - look_t > 500) {
        float best = 4.0f;
        look_t = now; car = NONE_IDX;
        if (pool(0x4ECBD0, &size, &hw, &data)) for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size, obj, m; const char *n;
            if (!MEM16(e) || MEM8(e + 3) != 7 || !(obj = MEM32(e + 8)) || !(n = tag_name(MEM32(obj))) || !strstr(n, "elev_underwater") || !MEM16(obj + 0x116)) continue;
            m = obj + MEM16(obj + 0x116) + 40;
            if (dist3d(v3_at(m), me) < best) { best = dist3d(v3_at(m), me); car = ((uint32_t)MEM16(e) << 16) | i; }
        }
    }
    if (car == NONE_IDX || !car || !(o = object_ptr(car)) || !MEM16(o + 0x116)) return 0;
    p = v3_at(o + MEM16(o + 0x116) + 40); v = MEMF(o + 0x140);
    if (dist3d(p, last) > 0.01f) { move_t = now; last = p; }
    if (now - said > 5000 && v > 0.005f && v < 0.995f) { said = now; bot_log("[BOT] elevator: at %.1f %.1f %.1f, value %.3f, part %d; me %.1f %.1f %.1f\n", p.x, p.y, p.z, v, g_h2_ng_bsp, me.x, me.y, me.z); }
    if (v > 0.995f && now - move_t > 500 && dist2d(p, me) < 1.35f && fabsf(me.z - p.z) < 1.5f) {      /* over there: its walls are not on the floor map (a minute in the cabin, 2026-12-29): out on the side away from its panel */
        static DWORD in_t, in_last, tell; float bd = 1.8f; V3 sw = p; int have = 0;
        if (now - in_last > 1000) in_t = now;
        in_last = now;
        if (now - in_t < 12000 && pool(0x4ECBD0, &size, &hw, &data)) {
            for (i = 0; i < hw; i++) {
                uint32_t e = data + i * size, obj; const char *n;
                if (!MEM16(e) || MEM8(e + 3) != 8 || !(obj = MEM32(e + 8)) || !(n = tag_name(MEM32(obj))) || !strstr(n, "switch")) continue;
                if (dist2d(v3_at(obj + 0x30), p) < bd && fabsf(v3_at(obj + 0x30).z - p.z) < 2.5f) { bd = dist2d(v3_at(obj + 0x30), p); sw = v3_at(obj + 0x30); have = 1; }
            }
            if (have && bd > 0.3f) {
                s_ride_t = now; s_ride_at = v3(p.x + (p.x - sw.x) / bd * 3.4f, p.y + (p.y - sw.y) / bd * 3.4f, me.z); *g = s_ride_at;
                if (now - tell > 5000) { tell = now; bot_log("[BOT] elevator: there; out of it toward %.1f %.1f, the panel is at %.1f %.1f\n", g->x, g->y, sw.x, sw.y); }
                return 1;
            }
        } else in_last = now;
    }
    if (v < 0.005f || v > 0.995f || dist2d(p, me) > 1.6f) { if (was) { was = 0; bot_log("[BOT] elevator: it stands at %.1f %.1f %.1f\n", p.x, p.y, p.z); } return 0; }
    was = 1; s_ride_t = now; s_ride_at = dist2d(p, me) < 0.5f ? me : p; *g = s_ride_at;
    return 1;
}
/* on the Key (Quarantine Zone): a floor that moves and that no scan knows. Rays that see objects tell how far its floor goes
 * each way (cast on the game thread); it fights by itself here, never past that */
static V3 s_kr_me; static float s_kr_r[16];
static void key_rays(void)
{
    static const float at[4] = { 0.7f, 1.4f, 2.2f, 3.2f }; int i, k; float z, z0;
    for (i = 0; i < 16; i++) {
        float c = cosf(i * 0.3926991f), n = sinf(i * 0.3926991f);
        s_kr_r[i] = 0; z0 = s_kr_me.z;
        for (k = 0; k < 4; k++) {
            V3 a = v3(s_kr_me.x + c * at[k], s_kr_me.y + n * at[k], z0 + 0.6f);
            if (ray_test(NONE_IDX, NONE_IDX, a, v3(a.x, a.y, a.z - 1.9f), 0x0080000Du)) break;      /* nothing there to stand on */
            z = a.z - 1.9f * s_ray_t; z0 = z < z0 - 0.5f ? z0 - 0.5f : z > z0 + 0.3f ? z0 + 0.3f : z;
            s_kr_r[i] = at[k];
        }
    }
}
static int key_hold(V3 me, DWORD now, uint32_t mine, Enemy *en, int n_en, V3 *move, int *moving)
{
    static DWORD said, look, ok_t; static int on; int i, k, b = -1, grab = 0; float l, best = 1e9f, want; uint32_t wi, po;
    static V3 was; static DWORD was_t;
    V3 to; const char *what = "standing";
    if (!flood_drive() || me.z < 290.0f || (me.x < -1170.0f && me.z < 312.5f) || (me.x > 200.0f && ng_on() && ng_near(me, 1.5f, 1.2f) >= 0)) { on = 0; return 0; }
    if (!on) { on = 1; ok_t = 0; was_t = now; bot_log("[BOT] on the Key\n"); }
    if (fabsf(me.z - was.z) + fabsf(me.x - was.x) > 3.0f && now - was_t < 4000 && me.x < 279.5f) { was = me; was_t = now; }      /* under way */
    s_key_t = now;
    if (now - look > 120) { look = now; s_kr_me = me; if (gt_run(key_rays)) ok_t = now; }
    for (i = 0; i < n_en; i++) if (en[i].d < best && fabsf(en[i].at.z - me.z) < 1.6f && !flood_bomb(en[i].obj)) { best = en[i].d; b = i; }
    to = me;
    po = s_pick_idx != NONE_IDX ? object_ptr(s_pick_idx) : 0;
    for (i = 0; i < n_en; i++) if (en[i].d < 4.5f && fabsf(en[i].at.z - me.z) < 1.6f && flood_bomb(en[i].obj)) { to = v3(2 * me.x - en[i].at.x, 2 * me.y - en[i].at.y, me.z); what = "from a carrier"; grab = 1; }
    if (!grab && now - was_t > 4000 && me.x > 200.0f && me.z > 780.0f && (b < 0 || best > 5.0f) && !po) { static const float y[3] = { -40.0f, -36.0f, -44.0f }; to = v3(me.x + 8.0f, me.x > 284.0f ? y[(now / 6000) % 3] : -40.0f, me.z); what = "ashore"; grab = 1; }
    if (grab) ;
    else if (po && dist2d(v3_at(po + 0x64), me) < 10.0f && (b < 0 || best > 2.5f)) { if (dist2d(v3_at(po + 0x64), me) > 0.4f) to = v3_at(po + 0x64); what = "to a weapon"; }
    else if (b >= 0 && sword_in(current_weapon(mine, &wi))) { if (best < 7.0f && best > 0.9f) { to = en[b].at; what = "at it with the sword"; } }
    else if (b >= 0 && best < 4.0f) { to = v3(2 * me.x - en[b].at.x, 2 * me.y - en[b].at.y, me.z); what = "back from it"; }
    move->x = to.x - me.x; move->y = to.y - me.y; l = sqrtf(move->x * move->x + move->y * move->y); *moving = l > 0.2f;
    if (*moving) {      /* the nearest way to that with floor under it */
        want = atan2f(move->y, move->x); *moving = 0;
        for (k = 0; k < 9 && now - ok_t < 400; k++) {
            float a = want + (k + 1) / 2 * ((k & 1) ? 0.35f : -0.35f); int q = (int)floorf(a / 0.3926991f + 0.5f) & 15;
            if (s_kr_r[q] > 2.0f && s_kr_r[(q + 1) & 15] > 1.0f && s_kr_r[(q + 15) & 15] > 1.0f) { move->x = cosf(a); move->y = sinf(a); *moving = 1; break; }
        }
    }
    if (!*moving) move->x = move->y = 0;
    s_unstick_until = 0; s_stuck_t = now; s_jump_until = 0; s_probe_off_until = now + 300;
    return 1;
}
/* on a car under way: its own place, not where the floor map or a fight would have it */
static int ride_hold(V3 me, DWORD now, int fighting, V3 *move, int *moving)
{
    /* Cairo's big lift brings six of them up: from the landing, not in among them on it (2026-12-28: twice dead there) */
    if (g_h2_ng_bsp == 3 && strstr(s_mem_map, "01b_spacestation") && me.x > -4.6f && me.x < 4.6f && me.y > -62.0f && me.y < -41.0f && me.z < 3.3f && me.z > -7.0f) {      /* on it while it moves: in its middle; its front edge pushes one off under it (a step too soon at the bottom: dead) */
        static DWORD look, mv_t; static V3 at; V3 p;
        if (now - look > 200) { look = now; if (lift_platform(v3(0.0f, -50.0f, 0.0f), 9.0f, &p) != NONE_IDX) { if (dist3d(p, at) > 0.02f) mv_t = now; at = p; } }
        if (now - mv_t < 1200 && fabsf(me.z - at.z) < 1.0f && fabsf(me.y - at.y) < 5.0f && me.z < 2.9f) {
            if (dist2d(me, at) > (fighting ? 2.0f : 0.8f)) { move->x = at.x - me.x; move->y = at.y - me.y; *moving = 1; }
            else if (!fighting) { move->x = move->y = 0; *moving = 0; }
            s_unstick_until = 0; s_stuck_t = now; s_probe_off_until = now + 300;
            return 1;
        }
    }
    if (g_h2_ng_bsp == 3 && s_near_n >= 2 && now - s_visible_t < 8000 && me.z > 2.3f && me.x > -12.0f && me.x < 14.0f && me.y > -63.5f && me.y < -46.0f && strstr(s_mem_map, "01b_spacestation")) {
        static DWORD said;
        move->x = me.y > -61.5f ? 0.0f : 0.5f - me.x; move->y = -66.0f - me.y; *moving = 1;
        if (now - said > 5000) { said = now; bot_log("[BOT] story: %d about: not onto the lift yet\n", s_near_n); }
        return 1;
    }
    if (now - s_ride_t > 400) return 0;
    if (now - s_gon_t < 400 && s_pick_idx != NONE_IDX && object_ptr(s_pick_idx)) {      /* a gun that lies in the car: to it, not nailed to the panel (Regret, the night of 2026-12-28: empty with four guns within 5 of him, 950 deaths) */
        static uint32_t was; static float best; static DWORD best_t, side_t; static int sgn = 1;
        V3 p = v3_at(object_ptr(s_pick_idx) + 0x64); float d = dist2d(p, me);
        if (gon_has(p)) {
            if (was != s_pick_idx) { was = s_pick_idx; best = d; best_t = now; side_t = 0; bot_log("[BOT] gondola: to the gun in the car, %.1f away\n", d); }
            if (d < best - 0.2f) { best = d; best_t = now; }
            else if (now - best_t > 900 && d > 1.0f) { best_t = now + 700; best = d + 1.0f; side_t = now + 700; sgn = -sgn; }
            move->x = p.x - me.x; move->y = p.y - me.y; *moving = d > 0.3f;
            if ((int)(side_t - now) > 0) { float x = move->x; move->x = -move->y * sgn; move->y = x * sgn; }      /* something between: round it */
            { V3 w; int j = 0; if (*moving && d > 0.8f && cm_next(me, p, now, &w, &j)) { move->x = w.x - me.x; move->y = w.y - me.y; if (j) s_jump_until = now + 200; } }
            if (!*moving) move->x = move->y = 0;
            s_unstick_until = 0; s_stuck_t = now; s_probe_off_until = now + 300;
            return 1;
        }
    }
    if (now - s_gon_t < 400 && dist2d(me, s_ride_at) > 1.4f) {      /* back to the panel by the car's own floor */
        V3 w; int j = 0;
        if (cm_next(me, v3(s_ride_at.x, s_ride_at.y, s_gon_fr.p.z - 0.9f), now, &w, &j)) {
            move->x = w.x - me.x; move->y = w.y - me.y; *moving = 1; if (j) s_jump_until = now + 200;
            s_unstick_until = 0; s_stuck_t = now; s_probe_off_until = now + 300;
            return 1;
        }
    }
    if (dist2d(me, s_ride_at) > (fighting ? 1.4f : 0.4f)) { move->x = s_ride_at.x - me.x; move->y = s_ride_at.y - me.y; *moving = 1; }
    else if (!fighting) { move->x = move->y = 0; *moving = 0; }
    s_unstick_until = 0; s_stuck_t = now; s_probe_off_until = now + 300;
    return 1;
}
/* The Great Journey, the big hall: two Hunters and two pairs of Elites are held behind barriers there. Shot open, they fight on his side */
static V3 s_jail_eye, s_jail_to; static int s_jail_see; static DWORD s_face_fire;
static void jail_ray(void) { s_jail_see = ray_test(s_my_index, NONE_IDX, s_jail_eye, s_jail_to, 0x0080000Du); }
static void cell_step(V3 me, float near_foe, DWORD now)
{
    static const V3 J[] = { { 42.4f, 7.9f, 21.4f }, { 38.8f, 7.1f, 21.4f }, { 38.9f, 16.9f, 21.4f }, { 42.4f, 16.1f, 22.8f } };
    static DWORD look_t, t0, off; static int cur = -1; static float hp0; static V3 at;
    uint32_t size, hw, data, i; int k;
    if (!strstr(s_mem_map, "08b_") || g_h2_ng_bsp != 1 || me.x < 26.0f || me.x > 41.0f || me.y < 1.0f || me.y > 21.0f || me.z < 20.8f || me.z > 25.0f) { cur = -1; return; }
    if (now - look_t > 500) {
        look_t = now; k = cur; cur = -1;
        if (now > off && pool(0x4ECBD0, &size, &hw, &data)) for (i = 0; i < hw; i++) {
            uint32_t e = data + i * size, o; const char *n; int j; V3 p, d; float l;
            if (!MEM16(e) || MEM8(e + 3) != 6 || !(o = MEM32(e + 8))) continue;
            p = v3_at(o + 0x64);
            for (j = 0; j < 4 && dist3d(p, J[j]) > 0.9f; j++) ;
            if (j == 4 || MEMF(o + 0xEC) <= 0.0f || (cur >= 0 && j >= cur)) continue;
            n = tag_name(MEM32(o)); if (!n || !strstr(n, "shield")) continue;
            s_jail_eye = v3(me.x, me.y, me.z + 0.6f); s_jail_to = v3(J[j].x, J[j].y, J[j].z + 0.7f);
            d = v3(s_jail_eye.x - s_jail_to.x, s_jail_eye.y - s_jail_to.y, s_jail_eye.z - s_jail_to.z); l = dist3d(s_jail_eye, s_jail_to);
            at = s_jail_to;
            if (l > 1.5f) { s_jail_to.x += d.x / l * 0.7f; s_jail_to.y += d.y / l * 0.7f; s_jail_to.z += d.z / l * 0.7f; }
            s_jail_see = 0; gt_run(jail_ray);
            if (!s_jail_see) continue;
            cur = j;
            if (j != k) { t0 = now; hp0 = MEMF(o + 0xEC); bot_log("[BOT] jail: barrier %d in view, %.1f away, health %.2f (%s): shooting it open\n", j + 1, l, hp0, n); }
            else if (now - t0 > 7000) { bot_log("[BOT] jail: barrier %d after 7 s: health %.2f -> %.2f\n", j + 1, hp0, MEMF(o + 0xEC)); if (MEMF(o + 0xEC) > hp0 - 0.02f) off = now + 20000; t0 = now; hp0 = MEMF(o + 0xEC); }
        }
        if (k >= 0 && cur != k) { V3 q = J[k]; int there = 0; if (pool(0x4ECBD0, &size, &hw, &data)) for (i = 0; i < hw; i++) { uint32_t e = data + i * size, o; if (MEM16(e) && MEM8(e + 3) == 6 && (o = MEM32(e + 8)) && dist3d(v3_at(o + 0x64), q) < 0.9f && MEMF(o + 0xEC) > 0) there = 1; } if (!there) bot_log("[BOT] jail: barrier %d is open\n", k + 1); }
    }
    if (cur >= 0 && near_foe > 6.0f && s_my_sh > 0.35f) { s_face_at = at; s_face_t = s_face_fire = now; }
}
/* the ledge where the Elites bring the Banshees, and the way in behind the door the Scarab shoots open */
static int journey_ends(V3 me, DWORD now, V3 *g)
{
    static const float W[][3] = { { 18.5f, 150.7f, 23.5f }, { 16.0f, 153.5f, 23.5f }, { 14.5f, 156.0f, 23.4f }, { 12.0f, 159.5f, 23.2f }, { 7.9f, 160.8f, 23.2f }, { 2.5f, 163.0f, 23.0f }, { -1.5f, 167.0f, 23.5f }, { -1.5f, 172.0f, 23.6f }, { -1.7f, 178.0f, 23.6f }, { -1.7f, 182.0f, 23.6f }, { -2.0f, 186.0f, 23.0f }, { -5.0f, 191.0f, 23.0f }, { -9.2f, 196.5f, 23.0f } };
    enum { N = sizeof W / sizeof *W };
    static int k = -1; static V3 was; static DWORD said, was_t; int i;
    if (!strstr(s_mem_map, "08b_") || now - s_st_riding < 1500) { k = -1; return 0; }
    if (g_h2_ng_bsp == 0 && me.x > 38.0f && me.x < 60.0f && me.y > -21.0f && me.y < -5.0f && me.z > 20.0f && me.z < 24.0f) {
        float d; uint32_t v = find_empty_vehicle(v3(48.0f, -16.5f, 21.4f), 9.0f, now, &d), o;
        if (v == NONE_IDX || !(o = object_ptr(v)) || !is_flyer(o)) return 0;
        *g = v3_at(o + 0x64); if ((i = ng_near(*g, 3.0f, 2.5f)) >= 0) *g = ng_v(i);
        if (now - said > 5000) { said = now; bot_log("[BOT] story: a Banshee brought for him at %.1f %.1f %.1f\n", MEMF(o + 0x64), MEMF(o + 0x68), MEMF(o + 0x6C)); }
        return 1;
    }
    {   /* the Brute room: the pit by the way in has no way out on the floor map, he stood in it for minutes (15:06-15:10, 15:12-15:15, 2026-12-30). Up the slope at (3.2,166.5) once nothing has come for 8 s, and at them */
        static V3 pat; static DWORD pat_t, go_t; int in = g_h2_ng_bsp == 2 && me.x > 1.7f && me.x < 4.9f && me.y > 161.8f && me.y < 167.6f && me.z < 23.3f;
        if (!in) { pat_t = now; go_t = 0; pat = me; }
        else {
            if (!go_t && (dist2d(me, pat) > 0.9f || s_my_sh < 0.9f || now - pat_t > 60000)) { pat = me; pat_t = now; }
            if (!go_t && now - pat_t > 8000) { go_t = now; bot_log("[BOT] story: nothing comes: up out of the pit from %.1f %.1f %.1f\n", me.x, me.y, me.z); }
            if (go_t && now - go_t > 6000) { go_t = 0; pat_t = now; pat = me; bot_log("[BOT] story: still in the pit at %.1f %.1f %.1f\n", me.x, me.y, me.z); }
            if (go_t) {
                V3 st = me.y < 165.8f ? v3(3.2f, 166.1f, 22.2f) : me.y < 166.9f && me.x > 2.4f ? v3(3.1f, 167.3f, 22.9f) : v3(1.2f, 167.9f, 23.6f);
                if (now - go_t < 400) s_rush_t = now;      /* unseen out of it */
                s_push_t = 0; s_wait_t = now; s_sw_walk = *g = st; s_sw_walk_t = now; s_pit_to = st; s_pit_t = now; return 1;
            }
        }
    }
    if (me.x < -14.0f || me.x > 31.0f || me.y < 142.0f || me.y > 199.0f || me.z < 20.0f || me.z > 28.0f) { k = -1; return 0; }
    if (k < 0 || dist3d(me, was) > 1.5f || now - was_t > 1500) { float b = 1e9f; for (i = 0; i < N; i++) { float d = dist3d(me, v3(W[i][0], W[i][1], W[i][2])); if (d < b) { b = d; k = i; } } bot_log("[BOT] story: at the door, point %d of %d\n", k + 1, (int)N); }
    was_t = now; was = me;
    while (k < N && dist2d(me, v3(W[k][0], W[k][1], 0)) < 1.6f) { k++; bot_log("[BOT] story: to the control room, on to point %d of %d (part %d) from %.1f %.1f %.1f\n", k + 1, (int)N, g_h2_ng_bsp, me.x, me.y, me.z); }
    if (k >= N) return 0;
    *g = v3(W[k][0], W[k][1], W[k][2]);
    if ((i = ng_near(*g, 2.0f, 2.0f)) >= 0) *g = ng_v(i);
    if (now - said > 5000) { said = now; bot_log("[BOT] story: to the control room: point %d at %.1f %.1f %.1f, %.1f away, %s in this part's floor\n", k + 1, g->x, g->y, g->z, dist3d(me, *g), i >= 0 ? "" : "not"); }
    return 1;
}
/* The Great Journey, inside the control room's building: rooms, bridge and corridors change part of the level six times, and the
 * places of the next group are often in the other one: he turned round and walked out again (2026-12-27). So from room to room */
static int journey_step(V3 me, DWORD now, V3 *g)
{
    static const float W[][4] = {      /* x, y, z, the story's group there */
        { 10.5f, -28.5f, 15.7f, 2 }, { 5.0f, -28.3f, 16.0f, 2 }, { -1.5f, -28.0f, 16.0f, 2 }, { -7.0f, -27.0f, 16.0f, 2 }, { -8.0f, -21.5f, 16.0f, 2 }, { -8.0f, -17.0f, 16.0f, 2 }, { -8.0f, -11.0f, 18.0f, 3 }, { -9.5f, -4.5f, 18.0f, 3 }, { 0.0f, -4.5f, 18.5f, 3 }, { 0.0f, 2.5f, 18.5f, 3 }, { 0.5f, 7.0f, 18.3f, 3 }, { -4.0f, 11.0f, 18.0f, 3 }, { -11.0f, 12.0f, 18.0f, 3 },
        { -15.0f, 14.0f, 18.6f, 4 }, { -16.0f, 17.5f, 19.5f, 4 }, { -16.0f, 21.5f, 20.0f, 4 }, { -13.0f, 24.0f, 20.0f, 4 }, { -9.0f, 24.0f, 20.0f, 4 }, { 0.0f, 25.0f, 20.0f, 4 }, { 9.0f, 24.0f, 20.0f, 4 },
        { 14.0f, 24.0f, 20.0f, 5 }, { 18.5f, 23.5f, 20.0f, 5 }, { 20.0f, 21.3f, 20.0f, 5 }, { 20.0f, 17.8f, 20.7f, 5 }, { 20.0f, 13.0f, 21.4f, 5 }, { 23.0f, 12.0f, 21.4f, 5 }, { 27.0f, 12.0f, 21.4f, 5 }, { 37.0f, 12.0f, 21.4f, 5 },
        { 42.5f, 12.0f, 21.4f, 5 }, { 46.5f, 12.0f, 21.4f, 5 }, { 50.5f, 11.5f, 21.4f, 6 }, { 51.8f, 6.0f, 21.4f, 6 }, { 51.8f, 1.5f, 21.4f, 6 }, { 51.8f, -3.5f, 21.4f, 6 }, { 51.8f, -9.0f, 21.4f, 6 }, { 51.8f, -12.8f, 21.4f, 6 } };
    enum { N = sizeof W / sizeof *W };
    static int k = -1; static V3 was; static DWORD was_t, said; int i;
    if (!strstr(s_mem_map, "08b_") || me.z < 14.8f || me.z > 25.0f || me.x > 56.0f || me.y < -36.0f || me.y > 27.0f || (me.y < -4.5f && me.x > (me.y < -20.0f ? 14.0f : 4.0f) && !(me.x > 48.0f && me.x < 56.0f && me.y > -14.5f)) || (me.x > 8.0f && me.y > -4.5f && me.z < 18.5f) || now - s_st_riding < 1500) { k = -1; return 0; }
    if (k < 0 || dist3d(me, was) > 6.0f || now - was_t > 5000) {
        float b = 1e9f;
        for (i = 0; i < N; i++) { float d = dist3d(me, v3(W[i][0], W[i][1], W[i][2])); if (d < b) { b = d; k = i; } }
        bot_log("[BOT] story: inside, at point %d of %d\n", k + 1, (int)N);
    }
    was = me; was_t = now;
    while (k < N && dist2d(me, v3(W[k][0], W[k][1], W[k][2])) < 1.5f && fabsf(me.z - W[k][2]) < 1.5f) { k++; bot_log("[BOT] story: inside, on to point %d of %d (part %d)\n", k + 1, (int)N, g_h2_ng_bsp); }
    if (k >= N) { s_st_g = 6; return 0; }
    s_st_g = (int)W[k][3];
    *g = v3(W[k][0], W[k][1], W[k][2]);
    if ((i = ng_near(*g, 1.5f, 1.2f)) >= 0) *g = ng_v(i);
    if (now - said > 5000) { said = now; bot_log("[BOT] story: inside: point %d at %.1f %.1f %.1f, %.1f away, %s in this part's floor\n", k + 1, g->x, g->y, g->z, dist3d(me, *g), i >= 0 ? "" : "not"); }
    return 1;
}
/* Cairo Station's first room: the boarders blow its door in with four grenades (1st_waves), and he stood against it (5 deaths in
 * the first 2 minutes, 2026-12-28). He waits at the far end, in cover range of the balcony, and stays until no wave has come for 12 s */
static int first_room(V3 me, int fighting, DWORD now, V3 *g)
{
    static const V3 spot = { 81.5f, -25.0f, 3.0f }; static char map[64]; static DWORD in_t, foe_t, life, said; static int over; static DWORD over_t; int i, a;
    if (!strstr(s_mem_map, "01b_spacestation")) { map[0] = 0; return 0; }
    if (strcmp(map, s_mem_map)) { snprintf(map, sizeof map, "%s", s_mem_map); in_t = foe_t = 0; over = 0; life = s_life_t; }
    if (over && !fighting && s_st_g == 0 && now - over_t < 45000 && me.x > 72.6f && me.y < -19.0f && me.z < 6.5f) {      /* the way out opens when he comes up to it */
        static const V3 out = { 75.8f, -31.2f, 3.0f };
        if ((a = ng_near(out, 1.5f, 1.0f)) >= 0 && dist2d(me, out) > 1.3f && me.y > -31.6f) { *g = ng_v(a); return 1; }
        s_sw_walk = *g = v3(72.0f, -32.1f, me.z); s_sw_walk_t = now;
        return 1;
    }
    if (over || s_st_g != 0 || g_h2_ng_bsp != 0) return 0;
    if (life != s_life_t) { life = s_life_t; in_t = 0; if (foe_t) foe_t = 1; }
    if (me.x < 69.0f || me.y > -19.0f || me.z > 6.5f) return 0;      /* not in it yet */
    if (!in_t) { in_t = now; bot_log("[BOT] story: the first room: waiting for the boarders at %.1f %.1f, away from their door\n", spot.x, spot.y); }
    if (now - s_visible_t < 1500) foe_t = now;
    if (foe_t > 1 ? now - foe_t > 12000 : now - in_t > (foe_t ? 22000u : 75000u)) {
        over = 1; over_t = now;
        for (i = 0; i < s_st_n; i++) if (!strncmp(s_st[i].nm, "1st_cov_wv", 10) || !strncmp(s_st[i].nm, "1st_hum", 7)) s_st[i].done = 1;
        s_st_skip = 1;
        bot_log("[BOT] story: the first room is quiet: on\n");
        return 0;
    }
    if ((a = ng_near(spot, 2.0f, 1.0f)) < 0) return 0;
    *g = ng_v(a);
    if (dist2d(me, *g) < 1.0f) *g = me;
    if (now - said > 15000) { said = now; bot_log("[BOT] story: first room, %.1f from the waiting place\n", dist2d(me, spot)); }
    return 1;
}
/* doors the enemy blows in when the room is won: until it is gone he keeps well off it (Cairo's first hangar, 2026-12-28: he leaned on it
 * and died with it). With nobody in view for half a minute he looks round the room for the last one hiding */
static int blown_door(V3 me, int fighting, DWORD now, V3 *g)
{
    static const struct { const char *map; int part; V3 door, look[4]; float r; int stays; } D[] = {
        { "01b_spacestation", 2, { 56.7f, -46.5f, 3.0f }, { { 66.0f, -43.0f, 3.0f }, { 72.0f, -46.0f, 3.0f }, { 67.0f, -52.0f, 3.0f }, { 64.5f, -39.5f, 3.0f } }, 22.0f, 0 },
        /* Outskirts, the Hunters' door: the waves before them come only while he is not near it (tv_e1_cov_inf1_unsafe) nor at the
         * yard's far sides, so he holds the middle (2026-12-28: leaned on the door for minutes and nobody came). It stays, opened */
        { "03a_oldmombasa", 0, { -570.9f, -612.0f, 0.1f }, { { -586.0f, -614.0f, 0.0f }, { -580.0f, -624.0f, 0.0f }, { -595.0f, -616.0f, 0.0f }, { -583.0f, -606.0f, 0.0f } }, 45.0f, 1 },
    };
    static DWORD look_t, in_t, said; static float open; static int k; int i, a;
    for (i = 0; i < (int)(sizeof D / sizeof D[0]); i++) if (D[i].part == g_h2_ng_bsp && strstr(s_mem_map, D[i].map)) break;
    if (i == (int)(sizeof D / sizeof D[0]) || dist2d(me, D[i].door) > D[i].r || fabsf(me.z - D[i].door.z) > 4.0f) { in_t = 0; return 0; }
    if (now - look_t > 500) { look_t = now; open = door_at(D[i].door); }
    if (D[i].stays) { static DWORD shut_t; if (open < 0.9f) shut_t = now; if (now - shut_t > 7000) {
            /* the way is open: past the two Hunters and on, nobody asks for them dead (2026-12-28: clubbed twice between them) */
            static DWORD ran = 1;
            in_t = 0;
            if (ran != s_life_t && !s_push_t && now - s_life_t > 1500 && me.x < D[i].door.x && dist2d(me, D[i].door) < 25.0f && save_find(me, &s_push_at)) { ran = s_life_t; s_push_t = now; s_push_d = dist3d(me, s_push_at); s_push_hard = 1; bot_log("[BOT] story: the door is open: past them and on, to %.1f %.1f\n", s_push_at.x, s_push_at.y); }
            return 0; } }
    if (open < 0) { if (in_t) bot_log("[BOT] story: the door at %.1f %.1f is gone: on\n", D[i].door.x, D[i].door.y); in_t = 0; return 0; }
    if (fighting || !in_t || now - s_visible_t < 1500) in_t = now;
    k = now - in_t < 30000 ? 0 : (int)((now - in_t) / 8000) % 4;
    if ((a = ng_near(D[i].look[k], 2.0f, 1.0f)) < 0) return 0;
    *g = ng_v(a);
    if (dist2d(me, *g) < 1.0f) *g = me;
    if (now - said > 10000) { said = now; bot_log("[BOT] story: keeping off the door at %.1f %.1f until it is blown in, at place %d\n", D[i].door.x, D[i].door.y, k + 1); }
    return 1;
}
/* held up in one spot for 25 s with one to three of them near and none in view: to the nearest one, not to and fro between two places of the level
 * (2026-12-30, Oracle's control room: 100 s of turning round in the doorway before the last two Elites, shields full, the sword in hand) */
static int hunt_last(V3 me, DWORD now, V3 *g)
{
    static V3 was; static DWORD was_t, on; V3 at; int a, n;
    if (dist3d(me, was) > 5.0f || s_push_t || s_retreat || now - s_st_riding < 1000) { if (!on) { was = me; was_t = now; } }
    if (!on && now - was_t > 25000 && s_my_sh > 0.7f && (n = foes_at(me, 12.0f, me, &at)) > 0 && n <= 3 && foes_at(me, 35.0f, me, NULL) <= 3 /* not in the middle of a big fight (01:05:52, dead) */) { on = now; bot_log("[BOT] story: held up here with %d near: to the nearest one, %.1f %.1f %.1f\n", n, at.x, at.y, at.z); }
    if (!on) return 0;
    if (now - on > 12000 || s_retreat || s_my_sh < 0.2f || !foes_at(me, 14.0f, me, &at) || (a = ng_near(at, 3.0f, 2.0f)) < 0) { on = 0; was = me; was_t = now; return 0; }
    *g = ng_v(a);
    return 1;
}
static int story_goal(V3 me, int fighting, DWORD now, V3 *g)
{
    static char map[64];
    static int gen = -1, cur = -1, node = -1, kind, reach_n, best_left;     /* kind: 0 the place itself, 1 as near as the floor goes, 2 unseen floor */
    static DWORD pick_t, prog_t, see_t, wait_t, walk_t, walk_bad, leap_t;
    static int walk = -1, walk_from, flown = -1;
    static const char *kinds[] = { "going there", "no way there yet: as near as the floor goes", "looking round on floor not seen yet", "to the next part of the level" };
    int i, a, left, tries;
    if (!s_st_seen) {
        s_st_seen = (uint8_t *)calloc(NG_MAX, 1); s_st_reach = (uint8_t *)calloc(NG_MAX, 1);
        s_st_q = (int *)malloc(NG_MAX * sizeof(int));
        if (!s_st_seen || !s_st_reach || !s_st_q) return 0;
    }
    if (strcmp(map, s_mem_map)) { snprintf(map, sizeof map, "%s", s_mem_map); story_load(); save_load(); story_resume(me); node = cur = -1; }
    if (!s_st_n) return 0;
    {   /* the level started over (Restart Level): it stands somewhere far back all at once. A death goes back to the last save place at most */
        static V3 was; static DWORD was_t; uint32_t d = ob_scnr();
        if (was_t && dist3d(me, was) > 30.0f && now - s_st_riding > 3000 && s_sv_hi >= 3 && s_sv_n && d && MEM32(d + 0x10C)) {
            float best = 1e9f; int j, hit = -1;
            for (j = 0; j < s_sv_n; j++) { V3 r = v3_at(MEM32(d + 0x10C) + s_sv[j] * 68 + 36); if (s_sv[j] < (int)MEM32(d + 0x108) && dist3d(r, me) < best) { best = dist3d(r, me); hit = j; } }
            if (hit >= 0 && hit < s_sv_hi - 3 && s_sv_g[hit] < s_sv_g[s_sv_hi] - 1) {
                bot_log("[BOT] story: back at %.1f %.1f %.1f (near save place %d, was at %d): the level has started over\n", me.x, me.y, me.z, hit + 1, s_sv_hi + 1);
                story_load(); save_load(); node = cur = walk = -1; s_st_skip = 1; memset(s_st_seen, 0, NG_MAX);
            }
        }
        was = me; was_t = now;
    }
    story_keep(me);
    ng_cross_links(s_mem_map);
    if (g_h2_ng_bsp == 3 && !s_cross_0 && me.z > -13.6f && strstr(s_mem_map, "01b_spacestation") && !(fabsf(me.x + 9.0f) < 2.6f && fabsf(me.y + 3.5f) < 2.6f)) {
        static DWORD t; int k;      /* the gun's lift once ridden, dead in the room below, back up here: the lift again. He looked for a floor way down into that room (15:17:36, run 4) */
        if (now - t > 2000) {
            t = now;
            for (k = 0; k < s_st_n; k++) if (s_st[k].cross && (s_st[k].done || s_st_g > s_st[k].g) && strstr(s_st[k].nm, "gun_elevator")) {
                s_st[k].done = 0; s_st_g = s_st[k].g; node = cur = walk = -1; s_st_skip = 1;
                bot_log("[BOT] story: above the gun's lift again: back to group %d\n", s_st_g + 1);
            }
        }
    }
    if (!s_cross_0 && cur >= 0 && s_st[cur].cross && !s_st[cur].done) {
        int x = s_st[cur].cross - 1;
        if (dist2d(me, s_ng_cross[x].from) < 1.3f && fabsf(me.z - s_ng_cross[x].from.z) < 0.8f && s_ng_cross[x].part == g_h2_ng_bsp) {
            s_cross_k = x; s_cross_0 = s_cross_t = now; s_ngr_n = 0;
            bot_log("[BOT] story: into %s from %.1f %.1f %.1f\n", s_st[cur].nm, me.x, me.y, me.z);
        }
    }
    if (s_cross_0 && now - s_cross_t < 20000) { prog_t = now; *g = s_ng_cross[s_cross_k].to; return 1; }
    /* near the ramp's upper end his height went over the limit and back: this rule and the way ahead by turns, five minutes on one spot
     * (2026-12-29); once begun it holds up to -3 */
    static DWORD s_ramp_t;
    /* on Cairo's swinging gun ramp with no crossing under way (a fight drew him along its middle, 2026-12-28: two minutes against the
     * platform's front): over to its right side, the only one that leads up, and on */
    if (g_h2_ng_bsp == 3 && !s_cross_0 && me.y > -28.0f && me.y < -8.0f && me.x > -4.5f && me.x < 5.0f && (me.z < (now - s_ramp_t < 3000 ? -3.0f : -4.4f) || (me.y > -14.6f && me.y < -8.6f && me.z < -2.9f)) && me.z > -9.5f && now - s_visible_t > 1500 && strstr(s_mem_map, "01b_spacestation")) {
        static DWORD said;
        if (me.y > -15.0f && me.z > -4.9f) {      /* its end stands over the platform (z -5): straight on down to it. The falling rule and this one turned him back, 2 min (15:05-15:07, 2027-01-01) and 3 (run 3) */
            static DWORD on_t, last, said2;
            if (now - last > 4000) on_t = now;
            last = now;
            if ((now - on_t) % 11000 < 7000) {
                prog_t = now; walk = -1; s_cross_t = now; s_ramp_t = 0;
                if (now - said2 > 4000) { said2 = now; bot_log("[BOT] story: over the end of the gun's ramp at %.1f %.1f %.1f: straight on down\n", me.x, me.y, me.z); }
                s_sw_walk = *g = v3(me.x, me.y + 2.5f, me.z); s_sw_walk_t = now;
                return 1;
            }
        }
        prog_t = now; walk = -1; s_ramp_t = now;
        if (now - said > 5000) { said = now; bot_log("[BOT] story: on the gun's ramp at %.1f %.1f %.1f: to its right side\n", me.x, me.y, me.z); }
        if (me.x > 2.5f) { s_cross_k = 0; s_cross_0 = s_cross_t = now; s_ngr_n = 0; *g = s_ng_cross[0].to; return 1; }
        if (me.y < -26.0f) {      /* its lower end: something stands right of him there (1.8,-27.8: 90 s against it, 15:12:33, run 4): up along it first; no step gained in 3 s = another way */
            static V3 sp; static DWORD sp_t; int w;
            if (!sp_t || now - sp_t > 60000 || dist2d(sp, me) > 0.8f) { sp = me; sp_t = now; }
            w = (int)((now - sp_t) / 3000) % 4;
            s_sw_walk = *g = w == 0 ? v3(me.x + 0.3f, -24.5f, me.z) : w == 1 ? v3(0.0f, -24.5f, me.z) : w == 2 ? v3(0.5f, -31.0f, me.z) : v3(3.3f, -25.0f, me.z); s_sw_walk_t = s_cross_t = now;
            return 1;
        }
        s_sw_walk = *g = v3(3.3f, me.y > -23.5f ? -24.0f : me.y, me.z); s_sw_walk_t = now;
        return 1;
    }
    if (flown != g_h2_ng_gen && g_h2_ng_full == g_h2_ng_gen) {     /* places in the air (fliers): floor well below them, none at their height */
        flown = g_h2_ng_gen;
        for (i = 0; i < s_st_n; i++) {
            float below = 0;
            if (s_st[i].done || s_st[i].cross) continue;
            if (strstr(s_st[i].nm, "phantom") && strstr(s_mem_map, "08a_")) { s_st[i].done = 1; if (i == cur) node = -1; continue; }
            if (ng_near(s_st[i].at, 3.0f, 1.8f) >= 0) continue;
            for (a = 0; a < g_h2_ng_n; a++) { V3 q = ng_v(a); if (dist2d(q, s_st[i].at) < 1.0f && q.z < s_st[i].at.z - 1.8f && s_st[i].at.z - q.z < 12.0f) below = s_st[i].at.z - q.z; }
            if (below > 0) { s_st[i].done = 1; if (i == cur) node = -1; bot_log("[BOT] story: %s is %.1f up in the air: left out\n", s_st[i].nm, below); }
        }
    }
    if (g_h2_ng_bsp == 0 && !s_ng_tank && now - s_st_riding < 1000 && strstr(s_mem_map, "03b_newmombasa")) {      /* Metropolis' bridge and tunnel in a Ghost: straight for the way out, no squads on the way */
        static DWORD said; int m = me.x > -250.0f && me.x < -177.0f ? ng_near(me.x < -193.0f ? v3(-189.5f, 323.3f, 14.9f) : me.x < -182.0f ? v3(-179.0f, 324.5f, 15.2f) : v3(-172.0f, 323.2f, 15.3f), 2.5f, 2.5f) /* three short legs: one straight line from (-193,318) still went over the hole, twice (15:49:19, 15:50:02, run 4) */ /* along the left of the hole in the bridge at (-182.7,317.4): in it, and saved on the way down, 4 times round (10:49:13, 2027-01-01) */ : -1; if (m < 0) m = ng_near(v3(235.1f, 224.2f, -12.7f), 3.0f, 2.0f);
        if (m >= 0) {
            if (now - said > 15000) { said = now; bot_log("[BOT] story: in a Ghost: straight for the tunnel's end, %.0f away\n", dist3d(me, ng_v(m))); }
            *g = ng_v(m); walk = -1; prog_t = now;
            if (s_push_t) { s_push_t = 0; s_push_hard = 0; s_dash = 0; }      /* dead on the run through the dam: the next one starts anew */
            return 1;
        }
    }
    if (g_h2_ng_bsp == 1 && me.y > -372.0f && strstr(s_mem_map, "03a_oldmombasa")) {      /* Outskirts before its last tunnel: a death in there puts him back out here with "the end of the level" next, and the nearest floor to that is the sea's: 400 units out of the level (2026-12-29). Its mouth is the only way on */
        static DWORD said; int m = ng_near(v3(-621.0f, -315.0f, -3.9f), 2.0f, 1.5f);
        if (m >= 0) {
            if (now - said > 15000) { said = now; bot_log("[BOT] story: to the last tunnel's mouth, %.0f away\n", dist3d(me, ng_v(m))); }
            *g = ng_v(m); walk = -1; if (dist2d(me, *g) > 6.0f) prog_t = now;
            return 1;
        }
    }
    if (g_h2_ng_bsp == 2 && drive_on() && now - s_st_riding < 1000) {      /* Outskirts' last tunnel, mounted: straight for its end, not from squad to squad */
        for (i = 0; i < s_st_n; i++) if (s_st[i].g < s_st_groups - 1 && !s_st[i].done) { s_st[i].done = 1; if (i == cur) node = -1; }
    }
    if (s_st_skip) { s_st_skip = 0; node = -1; }
    if (foes_end() && s_got_t && now - s_got_t < 45000 && !(s_life_t > s_got_t) && now - s_visible_t < 7000 && dist3d(me, s_got_at) < 24.0f && (i = ng_near(s_got_at, 1.5f, 1.0f)) >= 0) { s_push_t = 0; *g = ng_v(i); return 1; }
    if (first_room(me, fighting, now, g)) { prog_t = now; walk = -1; return 1; }
    if (hangar_hold(me, now, g)) { prog_t = now; walk = -1; return 1; }
    if (exit_run(me, now, g)) { prog_t = now; walk = -1; return 1; }
    if (lift_run(me, now, g)) { prog_t = now; walk = -1; return 1; }
    if (blown_door(me, fighting, now, g)) { prog_t = now; walk = -1; return 1; }
    if (call_step(me, fighting, now, g)) return 1;
    if (strstr(s_mem_map, "08b_") && den_step(me, fighting, now, g)) { prog_t = now; walk = node = -1; return 1; }
    if (journey_ends(me, now, g) || journey_step(me, now, g)) { prog_t = now; walk = node = -1; s_push_t = 0; return 1; }
    if (fore_step(me, fighting, now, g) || tram_step(me, now, g) || drop_step(me, fighting, now, g) || jail_step(me, fighting, now, g)) return 1;
    if ((flood_drive() && (key_step(me, now, g) || trapped_step(me, fighting, now, g) || ledge_step(me, now, g))) || quiet_step(me, now, g) || temple_step(me, now, g) || den_step(me, fighting, now, g) || (strstr(s_mem_map, "06a_sentinelwalls") && landing_step(me, fighting, now, g)) || piston_step(me, fighting, now, g) || plug_step(me, fighting, now, g) || elev_step(me, now, g) || gondola_step(me, fighting, now, g)) { prog_t = now; walk = -1; return 1; }
    if (tank_road(me, fighting, now, g)) { prog_t = now; walk = -1; return 1; }
    if (hunt_last(me, now, g)) { prog_t = now; walk = -1; return 1; }
    if (spare_ghost(me, now, g)) { prog_t = now; walk = -1; return 1; }
    if (temple_run(me, now, g)) { prog_t = now; walk = -1; return 1; }
    if (ghost_quiet(me, now, g)) { prog_t = now; walk = -1; return 1; }
    if (hunters_first(me, now, fighting, g)) { prog_t = now; walk = -1; return 1; }
    if (tower_stay(me, now, fighting, g)) { prog_t = now; walk = -1; return 1; }
    bunker_run(me, now);
    if (!s_cross_0 && (!fighting || now - s_visible_t > 4000 || now - s_bunk_t < 5000 || (s_bunk_hold && now - s_bunk_hold < 500 && (now - s_st_riding < 1500 || s_my_sh < 0.6f || dist2d(me, s_bunk_low) > 2.5f))) && story_step(me, now, g)) { prog_t = now; walk = -1; return 1; }
    if (!s_cross_0 && g_h2_ng_bsp == 1 && s_sv_hi >= 9 && s_sv_hi < 12 && me.x > 290.0f && strstr(s_mem_map, "03b_newmombasa") && story_siege(me, now, g)) { s_push_t = 0; s_push_hard = 0; prog_t = now; return 1; }      /* the square's vehicles before any run: a game loaded there ran past them for the shut building (12:32:07, 12:37:15, 2026-12-31) */
    if (!s_cross_0 && save_push(me, now)) { prog_t = now; *g = s_push_at; return 1; }
    if (!s_cross_0 && run_hold(me, now, g)) { prog_t = now; walk = -1; return 1; }
    if (!s_cross_0 && story_arm(me, now, g)) { prog_t = now; return 1; }
    if (!s_cross_0 && story_scarab(me, now, g)) { prog_t = now; return 1; }
    if (!s_cross_0 && story_siege(me, now, g)) { prog_t = now; return 1; }
    if (g_h2_ng_bsp == 1 && s_st_g >= 7 && s_sv_hi < 12 && me.x > 340.0f && me.x < 420.0f && strstr(s_mem_map, "03b_newmombasa")) {      /* Metropolis' last building: its doors open once he has been in the middle of the stairs (tv_e22_begin_scarab_sequence, 401.7-407.1 80.2-83.9 -13.4). Up over the balcony he stood 4 min before the shut one at (414,80) (22:31:12-22:35:16, 2026-12-30) */
        static DWORD life = 1, seen; static int been; int m = -1;
        if (life != s_life_t) { life = s_life_t; been = 0; }
        if (!been && me.x > 401.6f && me.x < 407.2f && me.y > 80.1f && me.y < 84.0f && me.z > -13.5f && me.z < -9.0f) { been = 1; bot_log("[BOT] story: in the middle of the stairs: the doors open now\n"); }
        if (s_st_g >= 8 && !been) m = ng_near(v3(404.0f, 82.2f, -11.8f), 1.2f, 0.8f);
        else if (been && me.x < 417.0f) m = ng_near(v3(416.5f, 80.5f, -9.5f), 2.5f, 1.5f);
        if (m >= 0 && s_st_reach[m] == 1 && dist3d(me, ng_v(m)) > 0.5f) {
            if (now - seen > 10000) { seen = now; bot_log("[BOT] story: %s, %.0f away\n", been ? "out by the stairs' upper door" : "to the middle of the stairs, that opens the doors", dist3d(me, ng_v(m))); }
            if (now_riding() && me.x > 386.0f && now > s_exit_until) s_exit_until = now + 900;
            *g = ng_v(m); walk = -1; s_push_t = 0; s_push_hard = 0;
            return 1;
        }
    }
    if (gen != g_h2_ng_gen) { gen = g_h2_ng_gen; memset(s_st_seen, 0, NG_MAX); node = -1; }
    if (now - see_t > 250) {
        see_t = now; story_see(me);
        if (flood_drive() && me.z < -150.0f)      /* left behind on the way east */
            for (i = 0; i < s_st_n; i++) if (!s_st[i].done && s_st[i].at.z < -150.0f && s_st[i].at.x < me.x - 12.0f) { s_st[i].done = 1; if (i == cur) node = -1; }
        if (cliffs_out() && me.x > 236.0f && me.x < 262.0f && me.y > 34.0f && me.y < 60.0f && me.z < 30.0f)      /* Uprising: through the tunnel: what is left in it and in the canyon stays there */
            for (i = 0; i < s_st_n; i++) if (!s_st[i].done && (!strncmp(s_st[i].nm, "e8_", 3) || (!strncmp(s_st[i].nm, "e9_", 3) && s_st[i].at.x > 262.0f))) { s_st[i].done = 1; if (i == cur) node = -1; bot_log("[BOT] story: %s is behind him: left\n", s_st[i].nm); }
        if (strstr(s_mem_map, "06a_sentinelwalls") && me.x > -262.0f && me.z < 7.2f)      /* Sacred Icon: carried over the chasm by the plug: what is left at the other end stays there (walked back into the chasm, 2026-12-29) */
            for (i = 0; i < s_st_n; i++) if (!s_st[i].done && s_st[i].at.x < -330.0f) { s_st[i].done = 1; if (i == cur) node = -1; }
        for (i = 0; i < s_st_n; i++)
            if (!s_st[i].done && st_here(i) && dist2d(me, s_st[i].at) < (s_st[i].cross ? 0.9f : now - s_st_riding < 500 ? 11.0f : 3.0f) && fabsf(me.z - s_st[i].at.z) < (now - s_st_riding < 500 ? 2.5f : 1.0f) && (s_st[i].g == s_st_g || (i == cur && kind == 0) ||
                 (s_st[i].g == s_st_g + 1 && !s_st[i].cross && strstr(s_st[i].nm, "_cov")))) {      /* where the next group's enemies start: on from there, not back for what is left */
                s_st[i].done = 1;
                bot_log("[BOT] story: been at %s\n", s_st[i].nm);
                if (s_st[i].g > s_st_g) { s_st_g = s_st[i].g; bot_log("[BOT] story: now in group %d of %d\n", s_st_g + 1, s_st_groups); node = -1; }
                if (i == cur) node = -1;
            }
    }
    if (walk >= 0) {        /* point by point; back to the floor map as soon as it has the way to the place */
        int j;
        if (fighting) walk_t = now;
        for (j = walk + 3 < s_prog_n - 1 ? walk + 3 : s_prog_n - 1; j >= walk; j--)
            if (dist2d(me, prog_v(j)) < 1.6f && fabsf(me.z - s_prog[j].z) < 1.2f) { walk = j + 1; walk_t = now; walk_from++; break; }
        if (walk < s_prog_n && prog_v(walk).z < me.z - 1.5f && ng_near(prog_v(walk), 2.0f, 1.5f) < 0) { walk = s_prog_n; walk_bad = now; }    /* a fall it learned as a way */
        if (walk >= s_prog_n || now - walk_t > 15000) {
            bot_log("[BOT] story: the way walked before: %s at point %d\n", walk >= s_prog_n ? "its end" : "stuck", walk);
            if (walk < s_prog_n) walk_bad = now;
            walk = -1; walk_from = 0; node = -1;
        } else if (walk_from >= 3 && now - pick_t > 3000) {
            pick_t = now; walk_from = 0;
            a = ng_near(me, 1.5f, 0.7f);
            if (a >= 0 && story_flood(a) > 1500) { bot_log("[BOT] story: on open floor again at point %d\n", walk); walk = -1; node = -1; }
        }
        if (walk >= 0) { *g = prog_v(walk); return 1; }
    }
    if (fighting) prog_t = now;
    left = node >= 0 ? (int)(dist3d(me, ng_v(node)) * 2.0f) + (s_ngr_n > s_ngr_pos ? s_ngr_n - s_ngr_pos : 0) : 0;
    {   /* the route's length jumps when it is planned again: ground covered counts too, for half a minute */
        static V3 far_at; static DWORD left_t; static int far_node;
        if (node != far_node) { far_node = node; far_at = me; left_t = now; }
        if (node >= 0 && left < best_left - 3) { best_left = left; prog_t = left_t = now; far_at = me; }
        else if (dist3d(me, far_at) > 10.0f && now - left_t < 40000) { far_at = me; prog_t = now; }
    }
    if (node >= 0 && dist2d(me, ng_v(node)) < 1.2f && fabsf(me.z - ng_v(node).z) < 1.2f) {
        if (kind == 0) { if (cur >= 0) s_st[cur].done = 1; node = -1; }
        else if (kind == 2) node = -1;
        else if (kind == 3) { for (i = 0; i < s_sw_n; i++) if (dist2d(s_sw[i].at, ng_v(node)) < 3.0f) s_sw[i].retry = now + 20000; node = -1; }
        else {      /* as near as it gets: a door may open, a fight may start: 8 s */
            if (!wait_t) wait_t = now;
            if (now - wait_t > 8000 && !fighting) { kind = 2; node = -1; }
        }
    } else if (node >= 0 && now - prog_t > (strstr(s_mem_map, "07a_highcharity") ? 25000u : 12000u)) {
        V3 q = ng_v(node);
        bot_log("[BOT] story: no nearer to %.1f %.1f %.1f for a while: something else for now\n", q.x, q.y, q.z);
        for (i = 0; i < g_h2_ng_n; i++) if (dist3d(ng_v(i), q) < 3.0f) s_st_seen[i] = 1;
        if (kind == 3) for (i = 0; i < s_sw_n; i++) if (dist2d(s_sw[i].at, q) < 3.0f) s_sw[i].retry = now + 30000;
        if (kind == 0 && cur >= 0) {     /* a door may open later (the story opens most): again in a while, 5 times */
            if (++s_st[cur].fails >= 5) s_st[cur].done = 1;
            s_st[cur].retry = now + 15000u * s_st[cur].fails;
        }
        node = -1;
    } else if (kind == 1 && node >= 0 && now - pick_t > 5000) node = -1;      /* the way may be open now */
    if (node < 0) {
        int was = cur, wkind = kind;
        static int scan_gen = -1; static DWORD scan_t;
        a = ng_near(me, 1.5f, 0.7f);
        if (a < 0) a = ng_near(me, 2.5f, 2.5f);
        if (a < 0) return 0;
        reach_n = story_flood(a);
        if (scan_gen != g_h2_ng_gen) { scan_gen = g_h2_ng_gen; scan_t = now; }
        for (;;) {      /* nothing left of this group that can be reached, and a later one has some: on to that one (a door shut
                         * behind it, or another part of the level) */
            int k, p, here = 0, later = s_st_groups;
            for (k = 0; k < s_st_n; k++) {
                if (s_st[k].g < s_st_g || s_st[k].done) continue;
                if (st_here(k)) {
                    p = ng_near(s_st[k].at, 2.0f, 1.5f);
                    if (p < 0 || s_st_reach[p] != 1) continue;
                } else {        /* in another part: only when the way over can be walked to */
                    if ((p = st_door(k)) < 0) continue;
                    p = ng_near(s_sw[p].at, 1.6f, 1.2f);
                    if (p < 0 || s_st_reach[p] != 1) continue;
                }
                if (s_st[k].g == s_st_g) here++;
                else if (s_st[k].g < later) later = s_st[k].g;
            }
            if (!here && later >= s_st_groups) {      /* none in reach at all: the next group is far nearer than what is left of this one */
                float dh = 1e9f, dl = 1e9f, d;
                for (k = 0; k < s_st_n; k++) {
                    if (s_st[k].done) continue;
                    d = dist3d(me, s_st[k].at);
                    if (s_st[k].g == s_st_g && d < dh) dh = d;
                    if (s_st[k].g == s_st_g + 1 && d < dl) dl = d;
                }
                if (dl < dh - 10.0f) later = s_st_g + 1;
            }
            if (g_h2_ng_full != g_h2_ng_gen && now - scan_t < 60000) break;      /* the floor of this part is still being looked at: nothing is out of reach yet (Delta Halo: 4 s after the grotto's way out it gave up the tower and went back into the cave, 2026-12-28) */
            if (here || later >= s_st_groups || later > s_st_g + (cliffs_in() ? 1 : 4)) break;      /* not to the far end of the list for the one place in reach (The Arbiter's chasers) */
            s_st_g = later;
            bot_log("[BOT] story: nothing more in reach here: on to group %d of %d\n", s_st_g + 1, s_st_groups);
        }
        for (tries = 0; tries < 2 && node < 0; tries++) {
            int gg;
            float bd = 1e9f;
            cur = -1;
            int waiting = 0;
            for (gg = s_st_g; gg < s_st_groups && cur < 0 && !waiting; gg++) {
                for (i = 0; i < s_st_n; i++) {
                    float d = dist3d(me, s_st[i].at);
                    if (s_st[i].g != gg || s_st[i].done) continue;
                    if ((int)(s_st[i].retry - now) > 0) { waiting = 1; continue; }
                    {   /* the ones it can walk to first (Outskirts' snipers on a roof sent it looking for the next part of the level) */
                        int p = ng_near(s_st[i].at, 2.0f, 1.5f);
                        if (p < 0 || s_st_reach[p] != 1) d += 300.0f;
                        else if (me.x > -20.0f && s_st[i].at.x < me.x + 4.0f && now - s_visible_t > 8000 && strstr(s_mem_map, "07a_highcharity")) d += 200.0f;      /* all quiet, and this level runs east: not back round the empty places */
                    }
                    if (d < bd) { bd = d; cur = i; }
                }
            }
            s_st_wait = cur < 0 && waiting;
            if (s_st_wait) {        /* all of them behind something shut: the nearest to being tried again */
                for (i = 0; i < s_st_n; i++)
                    if (s_st[i].g == gg - 1 && !s_st[i].done && (cur < 0 || (int)(s_st[i].retry - s_st[cur].retry) < 0)) cur = i;
            }
            if (cur < 0) {       /* the end of the list: once more from this group on */
                static DWORD said_r;
                if (now - said_r > 20000) { said_r = now; bot_log("[BOT] story: every place done: the round starts over from group %d\n", s_st_g + 1); }
                for (i = 0; i < s_st_n; i++) if (s_st[i].g >= s_st_g) s_st[i].done = 0;
                memset(s_st_seen, 0, NG_MAX);
                continue;
            }
            i = ng_near(s_st[cur].at, 2.0f, 1.5f);
            V3 goal_at = s_st[cur].cross ? s_ng_cross[s_st[cur].cross - 1].from : s_st[cur].at;
            if (!st_here(cur)) {        /* in another part of the level: to the way over there */
                int s = st_door(cur), q;
                i = -1;
                if (s >= 0 && (int)(s_sw[s].retry - now) <= 0) {
                    q = ng_near(s_sw[s].at, 1.6f, 1.2f);
                    if (q >= 0 && s_st_reach[q] == 1) { node = q; kind = 3; break; }
                }
                if (s >= 0) goal_at = s_sw[s].at;
            }
            if ((i < 0 || s_st_reach[i] != 1) && g_h2_ng_full == g_h2_ng_gen) {
                int s, q;
                for (s = 0; s < s_sw_n; s++) {
                    if (s_sw[s].from != g_h2_ng_bsp || (cliffs_in() && s_sw[s].at.x < 120.0f) || s_sw[s].to < 0 || s_sw[s].to > 31 || (s_sw_been >> s_sw[s].to & 1) || (int)(s_sw[s].retry - now) > 0) continue;
                    q = ng_near(s_sw[s].at, 1.6f, 1.2f);
                    if (q >= 0 && s_st_reach[q] == 1) { node = q; kind = 3; break; }
                }
                if (node >= 0) break;
            }
            if (i >= 0 && s_st_reach[i] != 1 && now - leap_t > 6000 && g_h2_ng_full == g_h2_ng_gen) {
                leap_t = now;
                if (story_leap(cur)) reach_n = story_flood(a);
            }
            if (i >= 0 && s_st_reach[i] == 1) { node = i; kind = 0; }
            else {
                int unseen = !s_st[cur].cross && wkind == 2 && was >= 0 && s_st[was].g == s_st[cur].g;
                bd = 1e9f;
                for (i = 0; i < g_h2_ng_n; i++) {
                    float d;
                    if (s_st_reach[i] != 1 || (unseen && s_st_seen[i])) continue;
                    d = dist3d(ng_v(i), goal_at) + (unseen ? 0.5f * dist3d(ng_v(i), me) : 0.0f);
                    { int o = 0, m; for (m = 0; m < 8; m++) o += g_h2_ng[i].e[m] >= 0; if (o < 6) d += 3.0f; }      /* not on the very edge */
                    if (d < bd) { bd = d; node = i; }
                }
                kind = unseen ? 2 : 1;
                if (node < 0) {     /* all of it seen: that group is out of reach for now */
                    int k;
                    bot_log("[BOT] story: all floor here seen, no way to %s\n", s_st[cur].nm);
                    for (k = 0; k < s_st_n; k++) if (s_st[k].g == s_st[cur].g && !s_st[k].done) s_st[k].retry = now + 20000;
                    memset(s_st_seen, 0, NG_MAX); wkind = 0;
                }
            }
        }
        if (node < 0) return 0;
        pick_t = now;
        if ((foes_end() || (!fighting && now - scan_t < 45000)) && (kind == 1 || kind == 2) && g_h2_ng_full != g_h2_ng_gen && dist3d(me, ng_v(node)) > 8.0f) {      /* a new part of the level, its floor not known yet: wait for it, not back into the last part (which starts it over: the Mausoleum) */
            static DWORD said_w;
#if BOT_PAD == 0
            s_ng_hurry = now;
#endif
            if (now - said_w > 20000) { said_w = now; bot_log("[BOT] story: the floor here is still being looked at (%d points): waiting for it\n", g_h2_ng_n); }
            node = -1; cur = was; kind = wkind; *g = me; return 1;
        }
        if ((kind == 1 || kind == 2) && !s_st[cur].cross && s_prog_n > 1 && now - walk_bad > 60000) {      /* no way on the floor map: the way a player walked here before */
            int j = prog_near(me, 0, s_prog_n - 1, 5.0f, 1.2f);
            if (j >= 0 && j + 2 < s_prog_n && walk < 0) {
                walk = j + 1; walk_t = now;
                bot_log("[BOT] story: a gap in the floor map: the way walked before, from point %d of %d\n", walk, s_prog_n);
            }
        }
        if (cur != was || kind != wkind || kind == 2) {
            V3 q = ng_v(node);
            wait_t = 0; prog_t = now;
            bot_log("[BOT] story: next %s (group %d of %d) at %.1f %.1f %.1f, %s: %.1f %.1f %.1f (%.0f away, %d of %d floor points in reach)\n", s_st[cur].nm,
                    s_st[cur].g + 1, s_st_groups, s_st[cur].at.x, s_st[cur].at.y, s_st[cur].at.z, kinds[kind], q.x, q.y, q.z, dist3d(me, q), reach_n, g_h2_ng_n);
        }
        best_left = 1 << 30;
        s_reach_n = g_h2_ng_n > 200000 ? reach_n : 1 << 30; s_reach_t = now;
    }
    if (walk >= 0) { *g = prog_v(walk); return 1; }
    {   /* no way on yet and a fight about: they come to it; it holds where that began instead of walking down to them */
        static V3 hold;
        static DWORD seen_t, hold_t; static int part = -1;
        if (part != g_h2_ng_bsp) { part = g_h2_ng_bsp; seen_t = 0; }
        if (now - s_visible_t < 12000) {
            if (now - seen_t > 12000 || dist3d(hold, me) > 25.0f) { hold = me; hold_t = now; }
            seen_t = now;
            if (kind == 1 && !(drive_on() && now - s_st_riding < 1000) && now >= s_solo_in && dist3d(hold, me) < 25.0f && (s_near_n > 1 || now - hold_t < 10000))      /* the last one may never come (a Ranger in the air, Cairo's docks) */
                { prog_t = now; *g = hold; return 1; }
        }
    }
    *g = ng_v(node);
    return 1;
}

/* cover: the nearest floor (by steps, 9 or less away on foot) that none of the enemies it knows about has a line to. Looked up
 * once a second while it backs off; kept while it holds. 0: none found */
static int solo_cover_look(V3 me, uint32_t mine_idx, const Enemy *en, int n_en, DWORD now, V3 *out)
{
    static V3 at;
    static DWORD t, said;
    static int have;
    static uint8_t dep[4096];
    static struct { V3 at; DWORD t; } bad[4];      /* it was hit there all the same: the shooter stands elsewhere */
    static int bad_n;
    int a, h = 0, n = 0, k, i, rays = 0, use[6], nu = 0;
    static DWORD open_t; int open = 0;      /* there, and one of them has him in plain view: no cover (Regret's tunnel door, 2026-12-30 04:57: the floor map has the floor 1 lower than he stands; still for 5 s without shields until dead) */
    for (i = 0; i < n_en && !open; i++) if (en[i].los == 1 && en[i].d < 28.0f) open = 1;
    if (!open || !have || dist2d(me, at) > 1.0f) open_t = 0; else if (!open_t) open_t = now;
    if (have && t && now - t < 1500 && dist2d(me, at) < 1.0f && fabsf(me.z - at.z) < 2.0f && ((s_unseen_hit && now - s_unseen_hit < 250) || (open_t && now - open_t > 700))) {
        open_t = 0;
        bad[bad_n % 4].at = at; bad[bad_n++ % 4].t = now;
        bot_log("[BOT] cover: hit at %.1f %.1f %.1f: not a safe spot\n", at.x, at.y, at.z);
        t = 0;
    }
    if (t && now - t < 1000) { if (have) *out = at; return have; }
    t = now; have = 0;
    if (!s_st_reach || !s_st_q || (a = ng_near(me, 1.5f, 1.0f)) < 0) return 0;
    for (i = 0; i < n_en && nu < 6; i++) if (en[i].d < 28.0f) use[nu++] = i;
    if (!nu) return 0;
    if (s_quiet_ok && (s_drones >= 2 || s_strong >= 2 || s_stand > 0) && dist3d(me, s_quiet) < (s_stand > 0 ? 30.0f : 16.0f)) {      /* many of them: back where it came from, they follow one by one */
        V3 eye = v3(s_quiet.x, s_quiet.y, s_quiet.z + 0.55f);
        for (k = 0; k < 4 && !(bad[k].t && now - bad[k].t < 20000 && dist3d(bad[k].at, s_quiet) < 2.5f); k++);
        for (i = 0; k == 4 && i < nu && dist3d(s_quiet, en[use[i]].at) > 2.5f && !ray_test(mine_idx, en[use[i]].unit, eye, en[use[i]].at, 0x0084000Du); i++);
        if (k == 4 && i == nu) {
            at = s_quiet; have = 1; *out = at;
            if (now - said > 3000) { said = now; bot_log("[BOT] cover: back to %.1f %.1f %.1f, where the fight began\n", at.x, at.y, at.z); }
            return 1;
        }
    }
    memset(s_st_reach, 0, NG_MAX);
    s_st_q[n] = a; dep[n++] = 0; s_st_reach[a] = 1;
    while (h < n && rays < (s_stand > 0 ? 900 : 400)) {
        int c = s_st_q[h], d = dep[h];
        V3 p = ng_v(c), eye = v3(p.x, p.y, p.z + 0.55f);
        h++;
        for (k = 0; k < 4 && !(bad[k].t && now - bad[k].t < 20000 && dist3d(bad[k].at, p) < 2.5f); k++);
        if (k == 4 && (g_h2_ng[c].x + g_h2_ng[c].y) % 2 == 0) {       /* every other point is enough */
            for (k = 0; k < nu; k++) {
                rays++;
                if (dist3d(p, en[use[k]].at) < 2.5f || ray_test(mine_idx, en[use[k]].unit, eye, en[use[k]].at, 0x0084000Du)) break;
            }
            if (k == nu) {
                at = p; have = 1; *out = at;
                if (now - said > 3000) { said = now; bot_log("[BOT] cover: out of sight of %d at %.1f %.1f %.1f, %d steps away (%d rays)\n", nu, p.x, p.y, p.z, d, rays); }
                return 1;
            }
        }
        if (d >= (s_stand > 0 ? 36 : 18)) continue;
        for (k = 0; d > 1 && k < nu && dist3d(p, en[use[k]].at) > 1.8f; k++);
        if (d > 1 && k < nu) continue;      /* not past one of them */
        for (k = 0; k < 9; k++) {
            int b = g_h2_ng[c].e[k];
            if (b >= 0 && b < g_h2_ng_n && !s_st_reach[b] && n < 4096) { s_st_reach[b] = 1; s_st_q[n] = b; dep[n++] = (uint8_t)(d + 1); }
        }
    }
    if (now - said > 3000) { said = now; bot_log("[BOT] cover: none near (%d enemies, %d floor points, %d rays)\n", nu, n, rays); }
    return 0;
}

static struct { V3 me, out; uint32_t mine; const Enemy *en; int n, have; DWORD now; } s_cv;
static void solo_cover_gt(void) { s_cv.have = solo_cover_look(s_cv.me, s_cv.mine, s_cv.en, s_cv.n, s_cv.now, &s_cv.out); }
static int solo_cover(V3 me, uint32_t mine_idx, const Enemy *en, int n_en, DWORD now, V3 *out)
{
    static DWORD t;
    if (now - t >= 150) {
        t = now;
        s_cv.me = me; s_cv.mine = mine_idx; s_cv.en = en; s_cv.n = n_en; s_cv.now = now;
        gt_run(solo_cover_gt);
    }
    if (s_cv.have) *out = s_cv.out;
    return s_cv.have;
}
