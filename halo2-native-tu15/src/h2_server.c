/* h2_server.c: System Link dedicated server (dev, 2026-12-07).
 *
 * On when data\server.ini has [server] enabled=1. The game boots to the title as usual; the server then
 *   1. walks the menus on pad 0 (title, profile, Don't Sign In, System Link, Create New Game) by screen id,
 *   2. in the pregame lobby sets the playlist entry's game type and map with the lobby's own setters,
 *   3. starts the countdown once enough players have joined (and stayed for start_delay seconds),
 *   4. after the match, back in the lobby, moves to the next playlist entry.
 * Everything on the wire is the game's own, so xemu / Xbox / XLink Kai players can join like any System Link game.
 *
 * The lobby's own calls (traced 2026-12-07 on hpvictus):
 *   sub_00194EE5  set the lobby map: esi = map id, push -1                    (ret 4)
 *   sub_00194F1B  set the game type: push variant (0x130 bytes, name at +4)   (ret 4)
 *   sub_00194F81  Start Game: eax = controller, push 3, push 10 (countdown s)  (ret 8)
 *   sub_00065980  network_session_interface_start_countdown (traced only)
 * Tables: maps = MEM32(MEM32(0x4ECC1C) + 0x17C): count +0x10, entries +0x14, 0xC64 bytes each (id +0, English
 * name wide +8, scenario path +0xB4C). Game types = MEM32(0x52D4A4): count +0, entries +4, 0x1E4 bytes each
 * (file type +0, variant +4). Session = MEM32(0x535F34): member count +0x54, player count +0x1118, state +0x741C.
 * Screens: 5 title, 10 choose profile, 20 sign in to Live, 6 main menu, 30 choose profile (4 boxes),
 * 13 available games, 14 pregame lobby, 23 game setup, 206 select map, 207/208 game type / variant lists.
 *
 * Guest calls run only on the game thread (registers are thread-local): h2_server_frame() is called from the
 * network update (sub_0006EDF0 entry). The menu walk only presses buttons, from its own thread. */
#include <windows.h>
#include <ctype.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <wchar.h>
#include <stdarg.h>
#include <bcrypt.h>
#ifndef H2_LINUX_SERVER
#include <io.h>      /* _open_osfhandle: the -cli terminal (h2_server_ui.inc) */
#include <fcntl.h>
#endif
#include "h2_layout.h"
/* the server's settings file and folder as messages name them: Windows keeps the server's data in
 * <install>\server (h2_layout.h), Linux in its own install's data folder */
#ifdef H2_LINUX_SERVER
#define SRV_INI_TXT "data/server.ini"
#define SRV_DIR_TXT "data/"
#else
#define SRV_INI_TXT "server\\server.ini"
#define SRV_DIR_TXT "server\\"
#endif
#include "gen/recomp_types.h"
#include "h2_maps.h"
/* built in by cmake/embed_file.cmake: the web page (src/webui/index.html) and the profile template
 * (linux-server/docker/profile-template/profile), written back when the server folder lost them (srv_restore_files) */
#include "h2_embed_webui.h"
#include "h2_embed_profile.h"

extern volatile LONG g_h2_screen_id, g_h2_screen_seq, g_h2_screen_prev;   /* h2_diag.c */
extern void (*g_usb_gamepad_report_filter)(int pad, uint8_t *report);
void sub_00194EE5(void);
void sub_00194F1B(void);
void sub_00194F81(void);

#define SRV_MAX_LIST 64
#define SRV_MAX_OPTS 48
/* score/minutes -1: the game type's own. opt_idx/opt_val: game options by the game's setting index (o<index>=<value>
 * in the playlist), set with the game's own setter (sub_0023DDAE) on the copy of the game type */
typedef struct {
    char type[48], map[48], host[16];
    int score, minutes, opt_n;
    short opt_idx[SRV_MAX_OPTS];
    int opt_val[SRV_MAX_OPTS];
    int ban_set;                /* ban= is there: these weapons, in place of [server] ban_weapons */
    uint32_t ban;               /* the weapons that never lie on the map, bits of the game's weapon list */
} SrvEntry;
static CRITICAL_SECTION s_list_cs;   /* s_list: the web page can replace it while the game thread reads it */

static int s_on = -1;
static char s_ini[MAX_PATH], s_dir[MAX_PATH];
static int s_min_players = 1, s_start_delay = 15, s_countdown = 10, s_score_default = -1, s_minutes_default = -1;
static char s_host_default[16] = "spectator";
static SrvEntry s_list[SRV_MAX_LIST];
static int s_list_n, s_list_at;
/* the map the lobby is on now (do_setup), and when it was set: players' map status is read for it (map_check) */
static char s_cur_map[64];
static volatile DWORD s_setup_t;
/* [server] shuffle=1 (2026-12-08, the user: "a shuffle/random option to run the created playlist in a random
 * fashion"): the entries in a random order, each played once before a new order is drawn (a new order never starts
 * with the entry just played, so nothing comes twice in a row). Off: top to bottom as before. */
static int s_shuffle;
static int s_order[SRV_MAX_LIST], s_order_n, s_order_i;
static unsigned s_rng;
static unsigned srv_rand(void)
{
    if (!s_rng) s_rng = (unsigned)GetTickCount() * 2654435761u ^ (unsigned)GetCurrentProcessId() ^ 0x9E3779B9u;
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 17; s_rng ^= s_rng << 5;
    return s_rng;
}
/* [server] vote (user, 2026-12-24: "at the end of a map ... 3 options random maps to load up next and by vote"): seconds the
 * players have to vote between three playlist entries after a match; 0: off */
static int s_vote_secs = 15;
static char s_vote_from[512] = "playlist";      /* what it offers (vote_pick; s_list_cs) */
static void vote_from_set(const char *v)
{
    size_t o = 0;
    while (*v == ' ') v++;
    for (; *v && o < sizeof s_vote_from - 1; v++) if ((unsigned char)*v >= ' ') s_vote_from[o++] = *v;
    while (o && s_vote_from[o - 1] == ' ') o--;
    s_vote_from[o] = 0;
    if (!o) snprintf(s_vote_from, sizeof s_vote_from, "playlist");
}
/* [server] even_teams=1: in team games the server puts the players who join on the smaller of red and blue (even_tick) */
static int s_even_teams;
/* [server] min_with_bots=1: the bots who stay in the match count for min_players too (at least one person has to be in) */
static int s_min_with_bots;
/* the vote chose something that is not in the playlist: it is played in place of s_list[s_list_at] (s_list_cs) */
static volatile LONG s_voted;
/* Weapons (GitHub issue #95): for the whole playlist, [server] start_weapon, second_weapon, map_weapons and ban_weapons;
 * an entry's own o89, o94, o83 (or start=, second=, weapons=) and ban= go first. The first three are the game's own
 * settings, with the game's own values. Where the map would place a banned weapon, another lies (h2_server_weapon_place,
 * gen patch 72; [server] ban_replace): only the host places a map's weapons, so it holds for every player, real consoles too. */
#define OPT_MAP_WEAPONS 83
#define OPT_START_WEAPON 89
#define OPT_SECOND_WEAPON 94
static const struct { const char *name; int start; uint32_t bits; } s_weap[] = {   /* start: the value of o89 / o94 */
    { "Battle Rifle", 3, 1u << 3 }, { "Magnum", 4, 1u << 0 }, { "SMG", 5, 1u << 1 }, { "Shotgun", 9, 1u << 2 },
    { "Sniper Rifle", 10, 1u << 4 }, { "Rocket Launcher", 8, 1u << 5 | 1u << 15 }, { "Plasma Pistol", 6, 1u << 6 },
    { "Plasma Rifle", 7, 1u << 7 }, { "Brute Plasma Rifle", 18, 1u << 8 }, { "Needler", 12, 1u << 9 },
    { "Carbine", 13, 1u << 10 }, { "Beam Rifle", 14, 1u << 13 }, { "Brute Shot", 11, 1u << 12 },
    { "Energy Sword", 17, 1u << 14 }, { "Sentinel Beam", 19, 1u << 16 },
    { "Map Default", 0, 0 }, { "None", 1, 0 }, { "Random", 2, 0 },
};
static const char *const s_wset[] = { "Map Default", "None", "Rockets", "Shotguns", "Swords", "Brute Shots", "Halo Classic",
    "New Classic", "Heavy Weapons", "All Duals", "No Duals", "Rifles", "Sniping", "No Sniping", "Pistols", "Plasma", "Human",
    "Covenant", NULL, "Random Set" };
#define N_WEAP ((int)(sizeof s_weap / sizeof s_weap[0]))
#define N_WSET ((int)(sizeof s_wset / sizeof s_wset[0]))
static int s_def_start = -1, s_def_second = -1, s_def_set = -1;    /* -1: the game type's own */
static uint32_t s_def_ban;
#define BAN_AUTO (-1)               /* the nearest weapon that is allowed */
#define BAN_EMPTY (-2)              /* the place stays empty */
static int s_ban_replace = BAN_AUTO;        /* or a number in the game's weapon list */
static volatile LONG s_ban_now;     /* the match's (do_setup) */
static void trim(char *s);
static void srv_log(const char *fmt, ...);
/* the same letters and digits: "battle rifle", "Battle Rifle" and "battle_rifle" are one */
static int weap_same(const char *a, const char *b)
{
    for (;;) {
        while (*a && !isalnum((unsigned char)*a)) a++;
        while (*b && !isalnum((unsigned char)*b)) b++;
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        if (!*a) return 1;
        a++; b++;
    }
}
static int weap_start(const char *v)    /* a name or a number; -1: neither */
{
    int i;
    for (i = 0; i < N_WEAP; i++) if (weap_same(v, s_weap[i].name)) return s_weap[i].start;
    if (isdigit((unsigned char)*v)) for (i = 0; i < N_WEAP; i++) if (s_weap[i].start == atoi(v)) return atoi(v);
    return -1;
}
static int weap_set(const char *v)
{
    int i;
    for (i = 0; i < N_WSET; i++) if (s_wset[i] && weap_same(v, s_wset[i])) return i;
    return isdigit((unsigned char)*v) && atoi(v) < N_WSET && s_wset[atoi(v)] ? atoi(v) : -1;
}
static uint32_t weap_ban(const char *v)     /* names with commas between; an unknown one is logged */
{
    char t[48];
    uint32_t m = 0;
    while (*v) {
        size_t n = strcspn(v, ",");
        int i;
        snprintf(t, sizeof t, "%.*s", (int)(n < 47 ? n : 47), v);
        trim(t);
        for (i = 0; i < N_WEAP && !weap_same(t, s_weap[i].name); i++) ;
        if (i < N_WEAP) m |= s_weap[i].bits;
        else if (t[0]) srv_log("weapons: \"%s\" is not a weapon's name: not banned\n", t);
        v += n;
        if (*v) v++;
    }
    return m;
}
static void weap_ban_text(uint32_t m, char *out, int n)
{
    int i, o = 0;
    out[0] = 0;
    for (i = 0; i < N_WEAP; i++)
        if (s_weap[i].bits & m) o += snprintf(out + o, o < n ? (size_t)(n - o) : 0, "%s%s", o ? ", " : "", s_weap[i].name);
}
static const char *weap_start_name(int v)
{
    int i;
    for (i = 0; i < N_WEAP; i++) if (s_weap[i].start == v) return s_weap[i].name;
    return "";
}
/* the match's weapons, on the map and in hands, a few seconds after its start: what the settings above came to */
static void weapons_log(uint32_t size, uint32_t hw, uint32_t data)
{
    uint32_t ui = MEM32(0x4ECC1C), tags = MEM32(0x4F0414), g, list, i, obj;
    int count[32] = { 0 }, k, n, o = 0;
    char out[600] = "";
    if (!ui || !tags || !data || hw > 0x4000) return;
    g = MEM32(tags + (MEM32(ui + 0x16C) & 0xFFFF) * 16 + 8);        /* the multiplayer globals, as sub_0015D060 finds them */
    if (!g || !(g = MEM32(g + 0xC)) || !(list = MEM32(g + 0x6C)) || (n = (int)MEM32(g + 0x68)) > 32) return;
    for (i = 0; i < hw; i++)
        if (MEM16(data + i * size) && MEM8(data + i * size + 3) == 2 && (obj = MEM32(data + i * size + 8)) != 0)
            for (k = 0; k < n; k++) if (MEM32(list + (uint32_t)k * 8 + 4) == MEM32(obj)) { count[k]++; break; }
    for (i = 0; i < (uint32_t)N_WEAP; i++) {
        int c = 0;
        for (k = 0; k < 32; k++) if (s_weap[i].bits >> k & 1) c += count[k];
        if (c && o < (int)sizeof out - 40) o += snprintf(out + o, sizeof out - (size_t)o, "%s%d %s", o ? ", " : "", c, s_weap[i].name);
    }
    srv_log("match: weapons on the map and in hands: %s\n", out[0] ? out : "none");
}
/* asked for each weapon the map would place (gen patch 72, sub_0015D060): its number in the game's weapon list, -1 none;
 * the answer lies there. A banned weapon's place goes to the first allowed one of its row: the same kind, mostly the
 * other side's (the pairs the game's own Human and Covenant sets swap), then others as strong. */
uint32_t h2_server_weapon_place(uint32_t i)
{
    static const signed char next[17][7] = {
        { 6, 1, 7, 9, 8, 3, 10 }, { 7, 8, 9, 0, 6, 3, 10 }, { 14, 12, 3, 10, 1, 7, -1 },    /* magnum, SMG, shotgun */
        { 10, 1, 7, 9, 0, 6, 8 }, { 13, 3, 10, 12, 1, 7, -1 }, { 12, 2, 14, 4, 13, 3, 10 }, /* battle rifle, sniper, rockets */
        { 0, 1, 7, 9, 8, 3, 10 }, { 1, 8, 9, 6, 0, 10, 3 }, { 7, 1, 9, 6, 0, 10, 3 },       /* plasma pistol, plasma rifle, brute's */
        { 1, 7, 8, 0, 6, 10, 3 }, { 3, 9, 7, 1, 6, 0, 8 }, { -1, -1, -1, -1, -1, -1, -1 },  /* needler, carbine */
        { 5, 2, 14, 3, 10, 1, 7 }, { 4, 10, 3, 12, 1, 7, -1 }, { 2, 12, 3, 10, 1, 7, -1 },  /* brute shot, beam rifle, sword */
        { 12, 2, 14, 4, 13, 3, 10 }, { 13, 4, 7, 1, 10, 3, -1 } };                          /* rockets again, sentinel beam */
    uint32_t ban = (uint32_t)s_ban_now;
    int k, to = s_ban_replace;
    if (i >= 17 || !(ban >> i & 1) || to == BAN_EMPTY) return i < 32 && (ban >> i & 1) ? 0xFFFFFFFFu : i;
    if (to >= 0 && !(ban >> to & 1)) return (uint32_t)to;
    for (k = 0; k < 7; k++) if ((to = next[i][k]) >= 0 && !(ban >> to & 1)) return (uint32_t)to;
    return 0xFFFFFFFFu;
}
static void ban_replace_set(const char *v)
{
    int i, k;
    s_ban_replace = weap_same(v, "none") || weap_same(v, "empty") ? BAN_EMPTY : BAN_AUTO;
    for (i = 0; i < N_WEAP; i++)
        if (s_weap[i].bits && weap_same(v, s_weap[i].name)) for (k = 0; k < 17; k++) if (s_weap[i].bits >> k & 1) { s_ban_replace = k; return; }
}
static const char *ban_replace_name(void)
{
    int i;
    for (i = 0; s_ban_replace >= 0 && i < N_WEAP; i++) if (s_weap[i].bits >> s_ban_replace & 1) return s_weap[i].name;
    return s_ban_replace == BAN_EMPTY ? "None" : "Auto";
}
static SrvEntry s_voted_e;
static void entry_now(SrvEntry *e)
{
    EnterCriticalSection(&s_list_cs);
    *e = s_voted ? s_voted_e : s_list[s_list_at % (s_list_n ? s_list_n : 1)];
    LeaveCriticalSection(&s_list_cs);
}
static int vote_clamp(int v) { return v <= 0 ? 0 : v < 5 ? 5 : v > 60 ? 60 : v; }
static void srv_reshuffle(int avoid)
{
    int i, n = s_list_n;
    for (i = 0; i < n; i++) s_order[i] = i;
    for (i = n - 1; i > 0; i--) { int j = (int)(srv_rand() % (unsigned)(i + 1)), t = s_order[i]; s_order[i] = s_order[j]; s_order[j] = t; }
    if (n > 1 && s_order[0] == avoid) { int t = s_order[0]; s_order[0] = s_order[1]; s_order[1] = t; }
    s_order_n = n; s_order_i = 0;
}
/* the entry after the one just played */
static int srv_next_entry(void)
{
    if (!s_shuffle || s_list_n < 2) return s_list_at + 1;
    if (s_order_n != s_list_n || s_order_i + 1 >= s_order_n) srv_reshuffle(s_list_at % s_list_n);
    else s_order_i++;
    return s_order[s_order_i];
}
static int s_join;           /* [server] join=1: a client with bots, not a host */
static int s_join_team = -1; /* [server] join_team=red|blue: with join=1, this PC's players go to that team in the lobby
                              * (the host only evens out its own bots, and joined players start on red); -1: left alone */
static int s_trace_player;   /* dev: [server] trace_player=1 */
static volatile LONG s_team_game;   /* the playlist entry is a team game (variant flags +0x48 bit 0) */
static int s_bots;           /* [server] bots=0..4: bot players on this PC (pads 2-4; 4 = the server's own player too) */
static int s_bot_limit = 16; /* [server] bot_limit=2..16: bots fill the lobby up to this many players and leave to make
                              * room for people (the server's own player counts; one seat is always kept free) */
static int s_ini_diff;        /* [server] bot_difficulty as server.ini holds it (the levels' bits): a new value from
                               * H2_BOT_DIFFICULTY_FILE is written there too (h2_server_frame) */

/* ---- log: the game log ([SERVER] lines) and data\logs\server.log ---- */
static CRITICAL_SECTION s_log_cs;
static void log_init(void) { static int done; if (!done) { done = 1; InitializeCriticalSection(&s_log_cs); } }
static void srv_log(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    SYSTEMTIME t;
    int o;
    FILE *f;
    char p[MAX_PATH];
    GetLocalTime(&t);
    o = snprintf(line, sizeof line, "%02u:%02u:%02u ", t.wHour, t.wMinute, t.wSecond);
    va_start(ap, fmt);
    if (vsnprintf(line + o, sizeof line - o, fmt, ap) >= (int)sizeof line - o)
        line[sizeof line - 2] = '\n';            /* a cut line keeps its end */
    va_end(ap);
    fprintf(stderr, "[SERVER] %s", line + o);
    EnterCriticalSection(&s_log_cs);
    snprintf(p, sizeof p, "%s\\%s\\logs\\server.log", s_dir, h2_data_name());
    if ((f = fopen(p, "a")) != NULL) { fputs(line, f); fclose(f); }
    LeaveCriticalSection(&s_log_cs);
}

/* ---- the traces (stage 0), kept for diagnosis ---- */
static void srv_log_hex(const char *what, uint32_t a, uint32_t n)
{
    uint32_t i, j;
    char line[200];
    if (!a) return;
    for (i = 0; i < n; i += 32) {
        int o = snprintf(line, sizeof line, "[SERVER] %s +%03X:", what, i);
        for (j = i; j < i + 32 && j < n; j++)
            o += snprintf(line + o, sizeof line - o, "%s%02X", (j & 3) ? "" : " ", MEM8(a + j));
        fprintf(stderr, "%s\n", line);
    }
}
void h2_server_trace_map(uint32_t map_id, uint32_t arg, uint32_t caller)
{
    fprintf(stderr, "[SERVER] lobby map: id %d arg %d (caller %06X)\n", (int)map_id, (int)arg, caller);
}
void h2_server_trace_variant(uint32_t variant, uint32_t caller)
{
    fprintf(stderr, "[SERVER] lobby game type: variant %08X (caller %06X)\n", variant, caller);
    if (getenv("RECOMP_SERVER_HEX")) srv_log_hex("variant", variant, 0x130);
}
void h2_server_trace_countdown(uint32_t ecx_, uint32_t edx_, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t caller)
{
    uint32_t s = MEM32(0x535F34);
    fprintf(stderr, "[SERVER] countdown: ecx %X edx %X args %X %X %X (caller %06X) session %08X state %u\n",
            ecx_, edx_, a1, a2, a3, caller, s, s ? MEM32(s + 0x741C) : 0);
}

/* ---- tables ---- */
static void wide_to_ascii(uint32_t a, int max, char *out, int outn)
{
    int i, o = 0;
    for (i = 0; i < max && o < outn - 1; i++) {
        uint16_t c = MEM16(a + i * 2);
        if (!c) break;
        if (c >= 32 && c < 127) out[o++] = (char)c;
    }
    while (o && out[o - 1] == ' ') o--;
    out[o] = 0;
}
static void path_leaf(uint32_t a, char *out, int outn)
{
    char p[96];
    int i;
    const char *leaf;
    for (i = 0; i < (int)sizeof p - 1 && MEM8(a + i); i++) p[i] = (char)MEM8(a + i);
    p[i] = 0;
    leaf = strrchr(p, '\\');
    snprintf(out, outn, "%s", leaf ? leaf + 1 : p);
}
/* the map id for a name ("Lockout") or scenario leaf ("lockout"); -1 if none */
static int find_map(const char *want, char *name_out, int name_n)
{
    uint32_t ui = MEM32(0x4ECC1C), t, n, e, k;
    if (!ui || !(t = MEM32(ui + 0x17C))) return -1;
    n = MEM32(t + 0x10); e = MEM32(t + 0x14);
    if (n > 200 || !e) return -1;
    for (k = 0; k < n; k++) {
        uint32_t m = e + k * 0xC64;
        char nm[64], leaf[64];
        int id = (int)MEM32(m);
        if (id < 0) continue;
        wide_to_ascii(m + 8, 32, nm, sizeof nm);
        path_leaf(m + 0xB4C, leaf, sizeof leaf);
        if (!_stricmp(nm, want) || !_stricmp(leaf, want)) {
            snprintf(name_out, name_n, "%s", nm);
            return id;
        }
    }
    return -1;
}
/* a map's file name ("lockout"), from its name there */
static void map_file(const char *want, char *out, int outn)
{
    uint32_t ui = MEM32(0x4ECC1C), t, n, e, k;
    char nm[64];
    out[0] = 0;
    if (!ui || !(t = MEM32(ui + 0x17C))) return;
    n = MEM32(t + 0x10); e = MEM32(t + 0x14);
    for (k = 0; k < n && n <= 200 && e; k++) {
        if ((int)MEM32(e + k * 0xC64) < 0) continue;
        wide_to_ascii(e + k * 0xC64 + 8, 32, nm, sizeof nm);
        if (!_stricmp(nm, want)) { path_leaf(e + k * 0xC64 + 0xB4C, out, outn); return; }
    }
}
/* the guest address of a built-in or saved game type by name ("Team Slayer"); 0 if none */
static uint32_t find_type(const char *want)
{
    uint32_t t = MEM32(0x52D4A4), n, k;
    if (!t) return 0;
    n = MEM32(t);
    if (n > 200) return 0;
    for (k = 0; k < n; k++) {
        uint32_t v = t + 4 + k * 0x1E4 + 4;
        char nm[64];
        wide_to_ascii(v + 4, 32, nm, sizeof nm);
        if (nm[0] && !_stricmp(nm, want)) return v;
    }
    return 0;
}
static void list_tables(void)
{
    uint32_t ui = MEM32(0x4ECC1C), t, n, e, k;
    char line[1600];
    int o;
    if (ui && (t = MEM32(ui + 0x17C)) != 0) {
        n = MEM32(t + 0x10); e = MEM32(t + 0x14);
        o = snprintf(line, sizeof line, "maps:");
        for (k = 0; k < n && k < 200; k++) {
            char nm[64];
            if ((int)MEM32(e + k * 0xC64) < 0) continue;
            wide_to_ascii(e + k * 0xC64 + 8, 32, nm, sizeof nm);
            o += snprintf(line + o, sizeof line - o, " %s,", nm);
        }
        srv_log("%s\n", line);
    }
    if ((t = MEM32(0x52D4A4)) != 0) {
        n = MEM32(t);
        o = snprintf(line, sizeof line, "game types:");
        for (k = 0; k < n && k < 200; k++) {
            char nm[64];
            wide_to_ascii(t + 4 + k * 0x1E4 + 8, 32, nm, sizeof nm);
            if (nm[0]) o += snprintf(line + o, sizeof line - o, " %s%s,", nm, (MEM32(t + 4 + k * 0x1E4 + 4 + 0x48) & 1) ? " (teams)" : "");
        }
        srv_log("%s\n", line);
        /* each one's rounds, score to win and time limit (a round's): option 0 (+0x4C, the playlist's o0=N), +0x50 and
         * +0x54 (seconds). 2026-12-28: a Neutral Bomb match went on to a second round after the first was won. */
        o = 0;
        for (k = 0; k < n && k < 200; k++) {      /* a line every eight (srv_log cuts long lines) */
            uint32_t v = t + 4 + k * 0x1E4 + 4;
            char nm[64];
            wide_to_ascii(v + 4, 32, nm, sizeof nm);
            if (!nm[0]) continue;
            if (!o) o = snprintf(line, sizeof line, "game types' rounds/score/time (min):");
            o += snprintf(line + o, sizeof line - o, " %s %d/%d/%d,", nm, (int)MEM32(v + 0x4C), (int)MEM32(v + 0x50),
                          (int)MEM32(v + 0x54) / 60);
            if (k % 8 == 7) { srv_log("%s\n", line); o = 0; }
        }
        if (o) srv_log("%s\n", line);
    }
}

/* ---- config ---- */
static void trim(char *s)
{
    char *a = s, *z;
    while (*a == ' ' || *a == '\t') a++;
    memmove(s, a, strlen(a) + 1);
    z = s + strlen(s);
    while (z > s && (z[-1] == ' ' || z[-1] == '\t' || z[-1] == '\r' || z[-1] == '\n')) *--z = 0;
}
/* ---- server.ini as a filled-in template (user, 2026-12-14: "they just need to enter the fields") ----
 * Every setting is in the file with a comment and its value (default when it was not set), so nobody has to look
 * a name up. Done once per file, at the start (marker: the first line); after that the console and the web page
 * change single keys, which keeps these comments. A file from before: its values, the playlist and any key or
 * section this list does not know are kept as they were. */
#define SRV_INI_MARK "; Halo 2 Recomp dedicated server settings"
extern volatile int g_h2_bot_difficulty;   /* h2_bot.c: [server] bot_difficulty (the levels' bits; 0 = auto) */
int h2_bot_difficulty_parse(const char *v);
void h2_bot_difficulty_text(int mask, char *out, size_t n);
const char *h2_bot_difficulty_file(void);
int h2_bot_difficulty_follow(int now);
void h2_bot_difficulty_set(int mask);
/* said wherever a server's bots leave auto (the user, 2026-12-29) */
#define SRV_DIFF_NOTE "On a fixed level the bots stop learning to fight: their skill does not grow until this is auto again. What they have learned is kept."
typedef struct { const char *sec, *key, *def, *help; } SrvIniKey;
static const SrvIniKey s_ini_keys[] = {
    { "server", "enabled", "1", "1: this install is a dedicated server. Leave it at 1." },
    { "server", "name", "", "The server's name in the System Link game list (empty: asked on the first start,\n"
                            "; or the H2_SERVER_NAME setting)." },
    { "server", "min_players", "1", "Players from other machines needed before a match starts (1-15)." },
    { "server", "min_with_bots", "0", "1: the bots in the lobby count for min_players too, with at least one person in it." },
    { "server", "start_delay", "15", "Seconds in the lobby, once enough players are in, before the countdown." },
    { "server", "countdown", "10", "The start countdown, in seconds (3 or more)." },
    { "server", "host", "spectator", "The server's own player: spectator (never spawns) or bot (then it has one of the\n"
                                     "; bots' names, and name stays the game's name in the System Link game list)." },
    { "server", "bots", "0", "Bot players on this machine, 0-4 (with 4 the server's own player is a bot too)." },
    { "server", "bot_limit", "16", "Bots fill up to this many players, the server's own one counted, and leave as people\n"
                                  "; join, in the lobby and during a match (2-16)." },
    { "server", "bot_difficulty", "auto", "The bots' skill: auto (each PC's level goes up while humans out-score the bots\n"
                                          "; and down slowly while the bots win), easy, normal, heroic, legendary, mythic\n"
                                          "; (past what a person can do: faster reactions and turns), mixed (easy to\n"
                                          "; mythic), or a list such as heroic,legendary,mythic: each bot draws one of\n"
                                          "; the listed levels at every match start, and again at once when this changes\n"
                                          "; NOTE: on anything but auto the bots stop learning to fight. Their skill does\n"
                                          "; not grow until this is auto again. What they have learned is kept.\n"
                                          "; (the console's set bot_difficulty, the web page). H2_BOT_DIFFICULTY_FILE\n"
                                          "; shares it with the game and other servers on this PC: that file wins." },
    { "server", "shuffle", "0", "1: play the playlist in a random order." },
    { "server", "vote", "15", "After a match the players vote between three maps of the playlist for this many seconds\n"
                              "; (5-60). 0: no vote, the playlist goes on by itself. Players need 1.2.7 or later to vote." },
    { "server", "vote_from", "playlist", "What the vote offers. playlist: entries of the playlist. any: any map with any game\n"
                                         "; type. teams: any map with any team game type. Or game types, comma-separated (Slayer,\n"
                                         "; Team Slayer): any map with one of them." },
    { "server", "even_teams", "0", "1: in team games each player who joins goes to the smaller of the red and blue teams, and\n"
                                   "; the teams are evened out in the lobby. Nobody is moved during a match. 0: players start\n"
                                   "; on red and pick their own team." },
    { "server", "start_weapon", "", "The weapon players start with, on every map of the playlist: Battle Rifle, Magnum, SMG,\n"
                                    "; Shotgun, Sniper Rifle, Rocket Launcher, Plasma Pistol, Plasma Rifle, Brute Plasma\n"
                                    "; Rifle, Needler, Carbine, Beam Rifle, Brute Shot, Energy Sword, Sentinel Beam, Random or\n"
                                    "; Map Default. Empty: the game type's own. One map: start=SMG in its playlist line." },
    { "server", "second_weapon", "", "The second weapon, the same names, or None. One map: second=." },
    { "server", "map_weapons", "", "The game's own weapon sets: Map Default, None, Rockets, Shotguns, Swords, Brute Shots,\n"
                                   "; Halo Classic, New Classic, Heavy Weapons, All Duals, No Duals, Rifles, Sniping,\n"
                                   "; No Sniping, Pistols, Plasma, Human, Covenant, Random Set. One map: weapons=." },
    { "server", "ban_weapons", "", "Weapons that never lie on the map, comma-separated (Rocket Launcher, Energy Sword). One\n"
                                   "; map: ban=, and ban= with nothing after it allows them all there." },
    { "server", "ban_replace", "auto", "What lies in a banned weapon's place. auto: the nearest allowed weapon (Carbine for a\n"
                                       "; Battle Rifle, Beam Rifle for a Sniper Rifle). A weapon's name: always that. none: nothing." },
    { "server", "score", "-1", "Score to win, for playlist entries without score= (-1: the game type's own)." },
    { "server", "time", "-1", "Time limit in minutes, for entries without time= (-1: the game type's own, 0: none)." },
    { "server", "join_team", "", "With join=1 (this PC joins another server's lobby with its bots instead of hosting):\n"
                                 "; red or blue puts this PC's players on that team in team games. Empty: left alone." },
    { "server", "peers", "", "Players' addresses over a VPN (Tailscale, ZeroTier, NetBird), which does not carry\n"
                             "; the LAN broadcast: host or host:port, comma-separated. Empty: only the LAN and\n"
                             "; players heard from." },
    { "server", "consoles", "0", "Real Xbox consoles on this LAN (Linux): 1 (the LAN card of the default route) or an\n"
                                "; interface name (eth0): System Link frames go to and come from the LAN card itself,\n"
                                "; with the retail System Link key from data/Identity (titlekeys.bin, or a 16-byte\n"
                                "; lankey.bin). Needs raw sockets (Docker: cap_add NET_RAW, host network). Recomp\n"
                                "; players then need System Link set to Xbox consoles and xemu too. 0: off." },
    { "web", "enabled", "1", "1: the web page (kick, ban, playlist, options) is on. 0: off." },
    { "web", "port", "8080", "Its port: http://<this machine>:8080/" },
    { "web", "password", "", "Its password. Empty: the page asks you to create one the first time you open it. (H2_WEB_PASSWORD overrides it.)" },
};
static int srv_ini_known(const char *sec, const char *key, size_t kn)
{
    int i;
    for (i = 0; i < (int)(sizeof s_ini_keys / sizeof s_ini_keys[0]); i++)
        if (!_stricmp(s_ini_keys[i].sec, sec) && strlen(s_ini_keys[i].key) == kn && !_strnicmp(s_ini_keys[i].key, key, kn))
            return 1;
    return 0;
}
static void srv_sb_add(char **b, size_t *n, size_t *cap, const char *t)
{
    size_t l = strlen(t);
    if (*n + l + 1 > *cap) { *cap = (*n + l + 1) * 2; *b = (char *)realloc(*b, *cap); }
    memcpy(*b + *n, t, l + 1);
    *n += l;
}
static void srv_ini_template(void)
{
#if defined(_WIN32)
#define SRV_NL "\r\n"
#else
#define SRV_NL "\n"
#endif
    FILE *f;
    char *old = NULL, *o = NULL, *xs = NULL, *xw = NULL, *pl = NULL, *other = NULL, *p, sec[64] = "";
    size_t on = 0, oc = 0, xsn = 0, xsc = 0, xwn = 0, xwc = 0, pn = 0, pc = 0, otn = 0, otc = 0;
    long len = 0;
    int i;
    if ((f = fopen(s_ini, "rb")) != NULL) {
        fseek(f, 0, SEEK_END); len = ftell(f); fseek(f, 0, SEEK_SET);
        old = (char *)calloc(1, (size_t)len + 1);
        if (old) len = (long)fread(old, 1, (size_t)len, f);
        fclose(f);
        if (old && !strncmp(old, SRV_INI_MARK, strlen(SRV_INI_MARK))) { free(old); return; }
    }
    /* sort the old file's lines: unknown [server] / [web] keys, the playlist, other sections */
    for (p = old; p && *p; ) {
        char *e = strchr(p, '\n'), line[1100], *q;
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l >= sizeof line) l = sizeof line - 1;
        memcpy(line, p, l); line[l] = 0;
        while (l && (line[l - 1] == '\r' || line[l - 1] == ' ' || line[l - 1] == '\t')) line[--l] = 0;
        p = e ? e + 1 : NULL;
        for (q = line; *q == ' ' || *q == '\t'; q++) ;
        if (*q == '[') {
            char *c = strchr(q, ']');
            snprintf(sec, sizeof sec, "%.*s", c ? (int)(c - q - 1) : 0, q + 1);
            if (_stricmp(sec, "server") && _stricmp(sec, "web") && _stricmp(sec, "playlist")) {
                srv_sb_add(&other, &otn, &otc, line); srv_sb_add(&other, &otn, &otc, SRV_NL);
            }
            continue;
        }
        if (!*q) continue;
        if (!_stricmp(sec, "playlist")) { srv_sb_add(&pl, &pn, &pc, line); srv_sb_add(&pl, &pn, &pc, SRV_NL); continue; }
        if (!_stricmp(sec, "server") || !_stricmp(sec, "web")) {
            char *eq = strchr(q, '=');
            size_t kn;
            if (*q == ';' || *q == '#' || !eq) continue;          /* old comments: the template has its own */
            for (kn = (size_t)(eq - q); kn && (q[kn - 1] == ' ' || q[kn - 1] == '\t'); kn--) ;
            if (srv_ini_known(sec, q, kn)) continue;
            if (!_stricmp(sec, "server")) { srv_sb_add(&xs, &xsn, &xsc, q); srv_sb_add(&xs, &xsn, &xsc, SRV_NL); }
            else { srv_sb_add(&xw, &xwn, &xwc, q); srv_sb_add(&xw, &xwn, &xwc, SRV_NL); }
            continue;
        }
        srv_sb_add(&other, &otn, &otc, line); srv_sb_add(&other, &otn, &otc, SRV_NL);
    }
    srv_sb_add(&o, &on, &oc, SRV_INI_MARK SRV_NL
        "; Fill in the values after the = signs and restart the server. Lines starting with ; are notes." SRV_NL
        "; The console (h2server console, or the server window) and the web page change these too." SRV_NL);
    for (i = 0; i < (int)(sizeof s_ini_keys / sizeof s_ini_keys[0]); i++) {
        const SrvIniKey *k = &s_ini_keys[i];
        char v[1024], t[1400];
        if (i == 0 || strcmp(k->sec, s_ini_keys[i - 1].sec)) {
            if (i) {
                if (!strcmp(s_ini_keys[i - 1].sec, "server") && xs) srv_sb_add(&o, &on, &oc, xs);
                if (!strcmp(s_ini_keys[i - 1].sec, "web") && xw) srv_sb_add(&o, &on, &oc, xw);
            }
            snprintf(t, sizeof t, SRV_NL "[%s]" SRV_NL, k->sec);
            srv_sb_add(&o, &on, &oc, t);
        }
        GetPrivateProfileStringA(k->sec, k->key, k->def, v, sizeof v, s_ini);
        snprintf(t, sizeof t, "; %s" SRV_NL "%s=%s" SRV_NL, k->help, k->key, v);
#if defined(_WIN32)
        {   /* the help's own line breaks: CRLF on Windows */
            char u[1500]; int a, b2 = 0;
            for (a = 0; t[a] && b2 < (int)sizeof u - 2; a++) {
                if (t[a] == '\n' && (a == 0 || t[a - 1] != '\r')) u[b2++] = '\r';
                u[b2++] = t[a];
            }
            u[b2] = 0;
            srv_sb_add(&o, &on, &oc, u);
        }
#else
        srv_sb_add(&o, &on, &oc, t);
#endif
    }
    if (xw) srv_sb_add(&o, &on, &oc, xw);
    srv_sb_add(&o, &on, &oc, SRV_NL
        "; The matches, played in order: <n>=<game type> | <map>, then any of" SRV_NL
        ";   bot or spectator (the server's own player), score=N, time=M (minutes), o<option>=<value>" SRV_NL
        "; Examples:" SRV_NL
        ";   1=Slayer | Lockout" SRV_NL
        ";   2=Team Slayer | Midship | score=50 | time=10" SRV_NL
        ";   3=Oddball | Ivory Tower | bot" SRV_NL
        "; No entries: Slayer on every map without vehicles. The web page edits this list too." SRV_NL
        "[playlist]" SRV_NL);
    if (pl) srv_sb_add(&o, &on, &oc, pl);
    if (other) { srv_sb_add(&o, &on, &oc, SRV_NL); srv_sb_add(&o, &on, &oc, other); }
    if ((f = fopen(s_ini, "wb")) != NULL) { fwrite(o, 1, on, f); fclose(f); }
    srv_log(old ? "server.ini: filled in as a template (every setting with a note; values kept)\n"
                : "server.ini: made, with every setting and a note on each\n");
    free(old); free(o); free(xs); free(xw); free(pl); free(other);
#undef SRV_NL
}
static void load_config(void)
{
    static char buf[65536];
    char *p;
    GetPrivateProfileStringA("server", "host", "spectator", s_host_default, sizeof s_host_default, s_ini);
    s_min_players = GetPrivateProfileIntA("server", "min_players", 1, s_ini);
    s_shuffle = GetPrivateProfileIntA("server", "shuffle", 0, s_ini) ? 1 : 0;
    s_start_delay = GetPrivateProfileIntA("server", "start_delay", 15, s_ini);
    s_vote_secs = vote_clamp(GetPrivateProfileIntA("server", "vote", 15, s_ini));
    {
        char v[sizeof s_vote_from];
        GetPrivateProfileStringA("server", "vote_from", "playlist", v, sizeof v, s_ini);
        EnterCriticalSection(&s_list_cs);
        vote_from_set(v);
        LeaveCriticalSection(&s_list_cs);
    }
    s_even_teams = GetPrivateProfileIntA("server", "even_teams", 0, s_ini) ? 1 : 0;
    s_countdown = GetPrivateProfileIntA("server", "countdown", 10, s_ini);
    s_score_default = GetPrivateProfileIntA("server", "score", -1, s_ini);
    s_minutes_default = GetPrivateProfileIntA("server", "time", -1, s_ini);
    s_trace_player = GetPrivateProfileIntA("server", "trace_player", 0, s_ini);
    /* [server] join=1 (dev, 2026-12-08: the user's Origin bots play on the Unraid server): this PC joins the first
     * System Link game listed instead of hosting; its bots (bots=4: its own player too) play there. H2_TEST_JOIN=1 too. */
    s_join = GetPrivateProfileIntA("server", "join", 0, s_ini) || getenv("H2_TEST_JOIN");
    {   /* [server] join_team=red|blue (or 0|1): this PC's players ask for that team in the host's lobby */
        char v[16];
        GetPrivateProfileStringA("server", "join_team", "", v, sizeof v, s_ini);
        s_join_team = !_stricmp(v, "red") || !strcmp(v, "0") ? 0 : !_stricmp(v, "blue") || !strcmp(v, "1") ? 1 : -1;
    }
    s_bots = GetPrivateProfileIntA("server", "bots", 0, s_ini);
    if (s_bots < 0) s_bots = 0;
    if (s_bots > 4) s_bots = 4;
    s_bot_limit = GetPrivateProfileIntA("server", "bot_limit", 16, s_ini);
    s_min_with_bots = GetPrivateProfileIntA("server", "min_with_bots", 0, s_ini) ? 1 : 0;
    if (s_bot_limit < 2) s_bot_limit = 2;
    if (s_bot_limit > 16) s_bot_limit = 16;
    {   /* [server] bot_difficulty: h2_bot.c picks each bot's level from it at every match start. At the start the
         * shared file (H2_BOT_DIFFICULTY_FILE) wins when there is one; at a reload a value edited in server.ini wins
         * and goes to the shared file too */
        static int loaded, diff_said;
        char v[64];
        int ini;
        GetPrivateProfileStringA("server", "bot_difficulty", "auto", v, sizeof v, s_ini);
        ini = h2_bot_difficulty_parse(v);
        if (loaded && ini != s_ini_diff) h2_bot_difficulty_set(ini);
        else if (!loaded) { g_h2_bot_difficulty = ini; h2_bot_difficulty_follow(1); }
        s_ini_diff = ini;
        if (g_h2_bot_difficulty && diff_said != g_h2_bot_difficulty) srv_log("bot difficulty is not auto. " SRV_DIFF_NOTE "\n");
        diff_said = g_h2_bot_difficulty;
        loaded = 1;
    }
    if (s_min_players < 1) s_min_players = 1;
    if (s_countdown < 3) s_countdown = 3;
    {   /* the whole playlist's weapons */
        char v[400];
        GetPrivateProfileStringA("server", "start_weapon", "", v, sizeof v, s_ini);
        s_def_start = v[0] ? weap_start(v) : -1;
        GetPrivateProfileStringA("server", "second_weapon", "", v, sizeof v, s_ini);
        s_def_second = v[0] ? weap_start(v) : -1;
        GetPrivateProfileStringA("server", "map_weapons", "", v, sizeof v, s_ini);
        s_def_set = v[0] ? weap_set(v) : -1;
        GetPrivateProfileStringA("server", "ban_weapons", "", v, sizeof v, s_ini);
        s_def_ban = weap_ban(v);
        GetPrivateProfileStringA("server", "ban_replace", "auto", v, sizeof v, s_ini);
        ban_replace_set(v);
    }
    EnterCriticalSection(&s_list_cs);
    s_list_n = 0;
    /* [playlist]: "<n>=<game type> | <map> [| bot|spectator]", in key order */
    GetPrivateProfileSectionA("playlist", buf, sizeof buf, s_ini);
    for (p = buf; *p && s_list_n < SRV_MAX_LIST; p += strlen(p) + 1) {
        char line[1024], *v, *f[64] = { 0 };
        int nf = 0, k;
        SrvEntry *e = &s_list[s_list_n];
        if (*p == ';') continue;
        snprintf(line, sizeof line, "%s", p);
        v = strchr(line, '=');
        v = v ? v + 1 : line;
        while (v && nf < 64) { f[nf++] = v; v = strchr(v, '|'); if (v) *v++ = 0; }
        if (nf < 2) continue;
        for (k = 0; k < nf; k++) trim(f[k]);
        memset(e, 0, sizeof *e);
        snprintf(e->type, sizeof e->type, "%s", f[0]);
        snprintf(e->map, sizeof e->map, "%s", f[1]);
        snprintf(e->host, sizeof e->host, "%s", s_host_default);
        e->score = s_score_default; e->minutes = s_minutes_default;
        /* the rest, any order: bot | spectator | score=N | time=M (minutes, 0 = no limit) | o<setting>=<value> */
        for (k = 2; k < nf; k++) {
            if (!_strnicmp(f[k], "score=", 6)) e->score = atoi(f[k] + 6);
            else if (!_strnicmp(f[k], "time=", 5)) e->minutes = atoi(f[k] + 5);
            else if ((f[k][0] == 'o' || f[k][0] == 'O') && f[k][1] >= '0' && f[k][1] <= '9' && strchr(f[k], '=')) {
                int idx = atoi(f[k] + 1);
                if (idx >= 0 && idx < 0x70 && e->opt_n < SRV_MAX_OPTS) {
                    e->opt_idx[e->opt_n] = (short)idx;
                    e->opt_val[e->opt_n] = atoi(strchr(f[k], '=') + 1);
                    e->opt_n++;
                }
            }
            else if (!_strnicmp(f[k], "ban=", 4)) { e->ban_set = 1; e->ban = weap_ban(f[k] + 4); }
            else if (!_strnicmp(f[k], "start=", 6) || !_strnicmp(f[k], "second=", 7) || !_strnicmp(f[k], "weapons=", 8)) {
                const char *w = strchr(f[k], '=') + 1;
                int set = (f[k][0] | 32) == 'w', val = set ? weap_set(w) : weap_start(w);
                if (val < 0) srv_log("playlist: \"%s\" is not known: left out\n", f[k]);
                else if (e->opt_n < SRV_MAX_OPTS) {
                    e->opt_idx[e->opt_n] = set ? OPT_MAP_WEAPONS : (f[k][1] | 32) == 't' ? OPT_START_WEAPON : OPT_SECOND_WEAPON;
                    e->opt_val[e->opt_n++] = val;
                }
            }
            else if (f[k][0]) snprintf(e->host, sizeof e->host, "%s", f[k]);
        }
        s_list_n++;
    }
    if (!s_list_n) {
        /* no [playlist]: Slayer with the game's own score, time and weapons on every map without vehicles (user,
         * 2026-12-08). Counted in Slayer matches on a test server: 0 vehicles on these; Foundation and Sanctuary
         * have only fixed machine-gun turrets. Out: Ascension (Banshee), Turf (Warthog) and the vehicle maps. The
         * Map Pack ones are skipped on a server without the Map Pack (do_setup). Only the game disc and the Map
         * Pack disc (user, 2026-12-13): Desolation and Tombstone were Xbox Live downloads, not on either disc. */
        static const char *maps[] = { "Lockout", "Midship", "Beaver Creek", "Ivory Tower", "Colossus", "Foundation",
                                      "Warlock", "Sanctuary", "Backwash", "Elongation", "Gemini" };
        int k;
        for (k = 0; k < (int)(sizeof maps / sizeof maps[0]) && k < SRV_MAX_LIST; k++) {
            SrvEntry *e = &s_list[k];
            memset(e, 0, sizeof *e);
            snprintf(e->type, sizeof e->type, "Slayer");
            snprintf(e->map, sizeof e->map, "%s", maps[k]);
            snprintf(e->host, sizeof e->host, "%s", s_host_default);
            e->score = s_score_default; e->minutes = s_minutes_default;
        }
        s_list_n = k;
    }
    if (s_list_at >= s_list_n) s_list_at = 0;
    {   /* shuffle: the first match of the run is a random entry too */
        static int first = 1;
        if (first && s_shuffle && s_list_n > 1) { srv_reshuffle(-1); s_list_at = s_order[0]; }
        first = 0;
    }
    LeaveCriticalSection(&s_list_cs);
}

int h2_server_on(void)
{
    if (s_on < 0) {
        char *sl;
        GetModuleFileNameA(NULL, s_dir, sizeof s_dir);
        if ((sl = strrchr(s_dir, '\\')) != NULL) *sl = 0;
        snprintf(s_ini, sizeof s_ini, "%s\\%s\\server.ini", s_dir, h2_data_name());
#if defined(H2_APP)
        s_on = 0;           /* the Android app is the game, never the server */
#elif defined(H2_LINUX_SERVER)
        s_on = GetPrivateProfileIntA("server", "enabled", 0, s_ini) ? 1 : 0;
#else
        /* Windows: only with -server (h2server.exe, the server shortcut), never from a setting, so the game
         * started from the same install as usual stays the game. Its folder is <install>\server (h2_layout.h). */
        s_on = h2_server_mode();
        if (s_on) {
            char d[MAX_PATH];
            snprintf(d, sizeof d, "%s\\server", s_dir);
            CreateDirectoryA(d, NULL);
            if (!GetPrivateProfileIntA("server", "enabled", 0, s_ini)) WritePrivateProfileStringA("server", "enabled", "1", s_ini);
        }
#endif
    }
    return s_on;
}

/* ---- names (2026-12-07): [server] name= is the server's own profile, the name players see in the game list;
 * bot1..bot3= name the bot profiles (h2_bot.c, 0000B0700001..3). The frame process writes the profiles before it
 * starts the game (h2_server_profiles_apply), so the game lists them with the new names; a change from the web page
 * or the console is saved to server.ini and used at the next start. The server's profile is its own folder, made from
 * a copy of another saved profile, so no player's own profile is ever renamed. */
#define SRV_PROFILE "00005E700001"
#define SRV_NAME_MAX 15
/* Server mode keeps its own profiles (user, 2026-12-08): the kernel's UDATA is data\ServerData\UDATA (main.c and
 * server_main.c call xbox_path_set_udata_dir), so the normal game started from the same install never lists the
 * server's and the bots' profiles. TDATA (the Map Pack) stays shared. */
void h2_server_save_root(char *out, size_t n)
{
    h2_server_on();
    snprintf(out, n, "%s\\%s\\ServerData", s_dir, h2_data_name());
}
static void srv_udata(char *out, size_t n)
{
    h2_server_on();
    snprintf(out, n, "%s\\%s\\ServerData\\UDATA\\4d530064", s_dir, h2_data_name());
}
static void mkdirs(const char *path)
{
    char d[MAX_PATH], *s;
    snprintf(d, sizeof d, "%s", path);
    for (s = d + 1; *s; s++)
        if ((*s == '\\' || *s == '/') && s[-1] != ':') { char c = *s; *s = 0; CreateDirectoryA(d, NULL); *s = c; }
    CreateDirectoryA(d, NULL);
}
/* printable ASCII, trimmed, at most 15 characters (the game's profile names) */
static void name_clean(const char *in, char *out, int n)
{
    int o = 0;
    while (*in == ' ') in++;
    for (; *in && o < SRV_NAME_MAX && o < n - 1; in++)
        if ((unsigned char)*in >= 32 && (unsigned char)*in < 127 && *in != '|' && *in != '"') out[o++] = *in;
    while (o && out[o - 1] == ' ') o--;
    out[o] = 0;
}
static void srv_name_get(const char *key, char *out, int n)
{
    char t[64];
    GetPrivateProfileStringA("server", key, "", t, sizeof t, s_ini);
    name_clean(t, out, n);
}
/* The server's own player a bot (host=bot, or bots=4): one of the bots' built-in names (h2_bot.c) instead of name, so
 * it looks like the other bots, and the bots on other PCs know it for a bot (they know those names).
 * Never one this PC's bots have. Picked once a run; the one the profile already has is kept from one run to the next. */
const char *h2_bot_builtin_name(int i);
static int profile_name(const char *fold, char *out, int n);
static void host_bot_name(char *out, int n)
{
    static SRWLOCK lock = SRWLOCK_INIT;
    static char pick[20];
    static int done;
    char h[16];
    out[0] = 0;
    GetPrivateProfileStringA("server", "host", "spectator", h, sizeof h, s_ini);
    if (_stricmp(h, "bot") && GetPrivateProfileIntA("server", "bots", 0, s_ini) < 4) return;
    AcquireSRWLockExclusive(&lock);
    if (!done) {
        char dir[MAX_PATH], pat[MAX_PATH], fold[MAX_PATH], cur[20], used[16][20];
        unsigned r = (unsigned)GetTickCount() * 2654435761u ^ (unsigned)GetCurrentProcessId() ^ 0x9E3779B9u;
        int nu = 0, i, k, free_n = 0;
        const char *c;
        WIN32_FIND_DATAA fd;
        HANDLE fh;
        done = 1;
        for (k = 1; k <= 3; k++) {   /* bot1-bot3 (each gets a profile at the start) */
            char key[8];
            snprintf(key, sizeof key, "bot%d", k);
            srv_name_get(key, used[nu], sizeof used[nu]);
            if (used[nu][0]) nu++;
        }
        srv_udata(dir, sizeof dir);
        snprintf(pat, sizeof pat, "%s\\*", dir);
        if ((fh = FindFirstFileA(pat, &fd)) != INVALID_HANDLE_VALUE) {   /* this PC's bot profiles (0000B07...) */
            do {
                if (nu >= 16 || !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || strncmp(fd.cFileName, "0000B07", 7)) continue;
                snprintf(fold, sizeof fold, "%s\\%s", dir, fd.cFileName);
                if (profile_name(fold, used[nu], sizeof used[nu]) && used[nu][0]) nu++;
            } while (FindNextFileA(fh, &fd));
            FindClose(fh);
        }
        snprintf(fold, sizeof fold, "%s\\" SRV_PROFILE, dir);
        if (!profile_name(fold, cur, sizeof cur)) cur[0] = 0;
        for (i = 0; (c = h2_bot_builtin_name(i)) != NULL; i++) {
            for (k = 0; k < nu && _stricmp(used[k], c); k++) ;
            if (k < nu) continue;                                                     /* one of this PC's bots has it */
            if (!strcmp(c, cur)) { snprintf(pick, sizeof pick, "%s", c); break; }   /* the last run's: kept */
            r ^= r << 13; r ^= r >> 17; r ^= r << 5;
            if (r % (unsigned)++free_n == 0) snprintf(pick, sizeof pick, "%s", c);   /* every free one as likely */
        }
        if (pick[0]) srv_log("names: the server's own player is a bot: it is \"%s\"\n", pick);
    }
    snprintf(out, n, "%s", pick);
    ReleaseSRWLockExclusive(&lock);
}
/* The server's own profile's name: a bot's name when that player is a bot (host_bot_name), else name. A joining
 * server's is name. The game list shows name all the same (host_name_apply). */
static int s_host_bot_named;   /* 1: this run's server player has a bot's name, and the list shows name (host_name_apply) */
static void srv_profile_name_get(char *out, int n)
{
    if (GetPrivateProfileIntA("server", "join", 0, s_ini) || getenv("H2_TEST_JOIN")) { srv_name_get("name", out, n); return; }
    host_bot_name(out, n);
    if (!out[0]) srv_name_get("name", out, n);
}
/* NULL if it can be used, else why not. k: 0 = the server, 1-3 = a bot */
static const char *srv_name_check(int k, const char *nm)
{
    int i;
    char other[20];
    if (!nm[0]) return k ? NULL : "the server needs a name";
    for (i = 0; i <= 3; i++) {
        if (i == k) continue;
        if (i == 0) srv_profile_name_get(other, sizeof other);
        else { char key[8]; snprintf(key, sizeof key, "bot%d", i); srv_name_get(key, other, sizeof other); }
        if (other[0] && !_stricmp(other, nm)) return i ? "a bot already has that name" : "the server already has that name";
    }
    return NULL;
}
/* k: 0 = the server's name, 1-3 = bot k (empty = keep the bot's own name); saved for the next start */
static const char *srv_set_name(int k, const char *raw, const char *who)
{
    char nm[20], key[8];
    const char *err;
    name_clean(raw, nm, sizeof nm);
    if ((err = srv_name_check(k, nm)) != NULL) return err;
    if (k) snprintf(key, sizeof key, "bot%d", k); else snprintf(key, sizeof key, "name");
    WritePrivateProfileStringA("server", key, nm, s_ini);
    if (k) srv_log("%s: bot %d name \"%s\" (used at the next server start)\n", who, k, nm[0] ? nm : "(its own)");
    else srv_log("%s: server name \"%s\" (used at the next server start)\n", who, nm);
    return NULL;
}
static int srv_hmac(const uint8_t *data, ULONG n, uint8_t out[20])
{
    BCRYPT_ALG_HANDLE a = NULL;
    BCRYPT_HASH_HANDLE h = NULL;
    UCHAR key[16] = { 0 };
    int ok = 0;
    if (BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA1_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0) return 0;
    if (BCryptCreateHash(a, &h, NULL, 0, key, sizeof key, 0) == 0) {
        ok = BCryptHashData(h, (PUCHAR)data, n, 0) == 0 && BCryptFinishHash(h, out, 20, 0) == 0;
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(a, 0);
    return ok;
}
/* a profile folder's name (UTF-16 at +8 of its 500-byte "profile"); 0 if it has none */
static int profile_name(const char *fold, char *out, int n)
{
    char p[MAX_PATH];
    uint8_t pr[500];
    FILE *f;
    int k, o = 0;
    snprintf(p, sizeof p, "%s\\profile", fold);
    if (!(f = fopen(p, "rb"))) return 0;
    k = (int)fread(pr, 1, sizeof pr, f);
    fclose(f);
    if (k != (int)sizeof pr) return 0;
    for (k = 0; k < 16 && o < n - 1; k++) { uint16_t c = (uint16_t)(pr[8 + k * 2] | pr[9 + k * 2] << 8); if (!c) break; out[o++] = (char)c; }
    out[o] = 0;
    return 1;
}
/* writes fold as a profile named nm: its own profile if it has one, else a copy of tmpl's (signed again) */
static int profile_write(const char *fold, const char *tmpl, const char *nm)
{
    char p[MAX_PATH], q[MAX_PATH];
    uint8_t pr[500], sig[20];
    FILE *f;
    int k;
    snprintf(p, sizeof p, "%s\\profile", fold);
    if (!(f = fopen(p, "rb"))) {
        if (!tmpl) return 0;
        snprintf(p, sizeof p, "%s\\profile", tmpl);
        if (!(f = fopen(p, "rb"))) return 0;
    }
    k = (int)fread(pr, 1, sizeof pr, f);
    fclose(f);
    if (k != (int)sizeof pr) return 0;
    memset(pr + 8, 0, 32);
    for (k = 0; nm[k] && k < 16; k++) { pr[8 + k * 2] = (uint8_t)nm[k]; pr[9 + k * 2] = 0; }
    if (!srv_hmac(pr, 0x1E0, sig)) return 0;
    memcpy(pr + 0x1E0, sig, 20);
    mkdirs(fold);   /* on a first start the UDATA\4d530064 path is not there yet (the game makes it later) */
    snprintf(p, sizeof p, "%s\\profile.new", fold);
    snprintf(q, sizeof q, "%s\\profile", fold);
    if (!(f = fopen(p, "wb"))) return 0;
    k = fwrite(pr, 1, sizeof pr, f) == sizeof pr;
    if (fclose(f) != 0 || !k || !MoveFileExA(p, q, MOVEFILE_REPLACE_EXISTING)) { DeleteFileA(p); return 0; }
    snprintf(p, sizeof p, "%s\\SaveMeta.xbx", fold);
    if ((f = fopen(p, "wb")) != NULL) {
        char meta[64];
        int len = snprintf(meta, sizeof meta, "Name=Profile: %s\r\n", nm), j;
        fputc(0xFF, f); fputc(0xFE, f);
        for (j = 0; j < len; j++) { fputc(meta[j], f); fputc(0, f); }
        fclose(f);
    }
    /* no auxilary.bin: that is the template's campaign save (a player's), and the game takes a profile without one */
    return 1;
}
/* The game's profile list (seen whole on hpvictus, 2026-12-15): Create New Profile, then every saved profile in the
 * order its folder is read -- folder name order on Windows and on Linux (the kernel sorts the listing like NTFS) --
 * then the game's own built-in "Default", and Down from the last wraps round to Create New Profile. The list opens on
 * the profile preferences.dat remembers, else on Create New Profile. srv_list_pos: where the profile named nm is
 * (0 = Create New Profile; "Default" and an unknown name are the last), and *count the list's length. The profile
 * names do not decide the order: an A-Z count picked a bot (2026-12-15). */
static int srv_list_pos(const char *nm, int *count)
{
    char dir[MAX_PATH], pat[MAX_PATH], fold[MAX_PATH], have[20];
    char names[64][16];
    WIN32_FIND_DATAA fd;
    HANDLE fh;
    int n = 0, i, j, pos = -1;
    srv_udata(dir, sizeof dir);
    snprintf(pat, sizeof pat, "%s\\*", dir);
    if ((fh = FindFirstFileA(pat, &fd)) != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.' || strlen(fd.cFileName) > 15) continue;
            snprintf(fold, sizeof fold, "%s\\%s", dir, fd.cFileName);
            if (!profile_name(fold, have, sizeof have) || n >= 64) continue;
            snprintf(names[n++], sizeof names[0], "%s", fd.cFileName);
        } while (FindNextFileA(fh, &fd));
        FindClose(fh);
    }
    for (i = 1; i < n; i++)                       /* folder name order, case ignored (FindFirstFile's is not promised) */
        for (j = i; j > 0 && _stricmp(names[j - 1], names[j]) > 0; j--) {
            char t[16]; memcpy(t, names[j], 16); memcpy(names[j], names[j - 1], 16); memcpy(names[j - 1], t, 16);
        }
    for (i = 0; i < n && pos < 0; i++) {
        snprintf(fold, sizeof fold, "%s\\%s", dir, names[i]);
        if (profile_name(fold, have, sizeof have) && !_stricmp(have, nm)) pos = 1 + i;
    }
    if (count) *count = n + 2;
    return pos < 0 ? n + 1 : pos;
}
/* the frame's look at preferences.dat, for the game process: the game holds that file while it runs (read there it
 * came back empty, so the walk took "nothing remembered" and pressed from the wrong place, 2026-12-15 hpvictus) */
static void srv_start_note(const char *remembered)
{
    char p[MAX_PATH];
    FILE *f;
    snprintf(p, sizeof p, "%s\\%s\\Cache\\server_list_start.txt", s_dir, h2_data_name());
    if ((f = fopen(p, "wb")) != NULL) { fputs(remembered, f); fclose(f); }
}
/* the files the server needs beside its data, written back from the copies built into the exe when missing: a
 * deleted server folder (2026-12-15 hpvictus) left "webui\\index.html is missing" and no profile template */
static void srv_restore_one(const char *rel, const unsigned char *data, size_t n)
{
    char p[MAX_PATH], d[MAX_PATH], *slash;
    FILE *f;
    snprintf(p, sizeof p, "%s\\%s\\%s", s_dir, h2_data_name(), rel);
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) return;
    snprintf(d, sizeof d, "%s", p);
    if ((slash = strrchr(d, '\\')) != NULL) { *slash = 0; mkdirs(d); }
    if ((f = fopen(p, "wb")) == NULL) { srv_log("files: could not write %s\n", rel); return; }
    if (fwrite(data, 1, n, f) != n) srv_log("files: could not write %s\n", rel);
    else srv_log("files: %s was missing: written from the copy in the program\n", rel);
    fclose(f);
}
static void srv_restore_files(void)
{
    srv_restore_one("webui\\index.html", h2_embed_webui, sizeof h2_embed_webui);
    srv_restore_one("profile-template\\profile", h2_embed_profile, sizeof h2_embed_profile);
}
static char s_srv_old_name[20];   /* the server profile's name before a rename at this start */
/* the frame process, before it starts the game: the server's profile and the named bots' profiles carry their names */
void h2_server_profiles_apply(void)
{
    char dir[MAX_PATH], pat[MAX_PATH], tmpl[MAX_PATH] = "", fold[MAX_PATH], nm[20], cur[20];
    WIN32_FIND_DATAA fd;
    HANDLE fh;
    int k;
    if (!h2_server_on()) return;
    log_init();
    srv_restore_files();
    srv_udata(dir, sizeof dir);
    mkdirs(dir);
    {   /* the server's and the bots' profiles from before (in the player's data\UDATA) move to the server's own folder */
        char from[MAX_PATH], src[MAX_PATH], dst[MAX_PATH];
        int moved = 0, kept = 0;
        snprintf(from, sizeof from, "%s\\%s\\UDATA\\4d530064", s_dir, h2_data_name());
        snprintf(pat, sizeof pat, "%s\\*", from);
        if ((fh = FindFirstFileA(pat, &fd)) != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.') continue;
                if (strncmp(fd.cFileName, "0000B07", 7) && _stricmp(fd.cFileName, SRV_PROFILE)) continue;
                snprintf(src, sizeof src, "%s\\%s", from, fd.cFileName);
                snprintf(dst, sizeof dst, "%s\\%s", dir, fd.cFileName);
                if (GetFileAttributesA(dst) == INVALID_FILE_ATTRIBUTES && MoveFileA(src, dst)) moved++;
                else kept++;
            } while (FindNextFileA(fh, &fd));
            FindClose(fh);
        }
        if (moved) srv_log("names: %d server and bot profile(s) moved to data\\ServerData (the normal game no longer lists them)\n", moved);
        if (kept) srv_log("names: %d server or bot profile(s) left in data\\UDATA: data\\ServerData already has one of that name\n", kept);
    }
    /* the profile the server's and the bots' are copied from: a player's (its 500-byte profile; its auxilary.bin is
     * not copied), else the image's template */
    snprintf(pat, sizeof pat, "%s\\%s\\UDATA\\4d530064\\*", s_dir, h2_data_name());
    if ((fh = FindFirstFileA(pat, &fd)) != INVALID_HANDLE_VALUE) {
        do {
            char p[MAX_PATH];
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.') continue;
            if (!strncmp(fd.cFileName, "0000B07", 7) || !_stricmp(fd.cFileName, SRV_PROFILE)) continue;
            snprintf(p, sizeof p, "%s\\%s\\UDATA\\4d530064\\%s\\profile", s_dir, h2_data_name(), fd.cFileName);
            if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
                snprintf(tmpl, sizeof tmpl, "%s\\%s\\UDATA\\4d530064\\%s", s_dir, h2_data_name(), fd.cFileName);
                break;
            }
        } while (FindNextFileA(fh, &fd));
        FindClose(fh);
    }
    if (!tmpl[0]) {   /* a fresh install (Docker / Unraid) has no player profile: data\profile-template (the image's) */
        char p[MAX_PATH];
        snprintf(p, sizeof p, "%s\\%s\\profile-template\\profile", s_dir, h2_data_name());
        if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) snprintf(tmpl, sizeof tmpl, "%s\\%s\\profile-template", s_dir, h2_data_name());
    }
    for (k = 0; k <= 3; k++) {
        char key[8];
        if (k) { snprintf(key, sizeof key, "bot%d", k); srv_name_get(key, nm, sizeof nm); }
        else srv_profile_name_get(nm, sizeof nm);
        if (!nm[0]) continue;
        if (k) snprintf(fold, sizeof fold, "%s\\0000B0700%03d", dir, k);
        else snprintf(fold, sizeof fold, "%s\\" SRV_PROFILE, dir);
        if (profile_name(fold, cur, sizeof cur) && !strcmp(cur, nm)) continue;
        if (!k && profile_name(fold, cur, sizeof cur)) snprintf(s_srv_old_name, sizeof s_srv_old_name, "%s", cur);
        if (!tmpl[0] && !profile_name(fold, cur, sizeof cur)) {
            srv_log("names: no saved profile to copy for \"%s\" (make one profile in the game first)\n", nm);
            continue;
        }
        if (profile_write(fold, tmpl[0] ? tmpl : NULL, nm)) srv_log("names: %s profile is \"%s\"\n", k ? "a bot's" : "the server's", nm);
        else srv_log("names: could not write the profile for \"%s\"\n", nm);
    }
    /* data\Cache\preferences.dat (the game's own, signed with the title's keys, so it is not edited): pad 0's
     * remembered profile at 0x20, its name UTF-16 at 0x2C. When it is another profile, the file is moved aside so the
     * game starts with none remembered and the menu walk takes the server's (the first time, the player's own file is
     * kept as preferences.dat.before-server); the game writes a new one remembering the server's profile. */
    srv_profile_name_get(nm, sizeof nm);
    snprintf(fold, sizeof fold, "%s\\" SRV_PROFILE, dir);
    srv_start_note("");
    if (nm[0] && profile_name(fold, cur, sizeof cur)) {
        char pf[MAX_PATH], bak[MAX_PATH], was[20];
        uint8_t pd[0x4C];
        FILE *f;
        int n = 0, o = 0;
        snprintf(pf, sizeof pf, "%s\\%s\\Cache\\preferences.dat", s_dir, h2_data_name());
        snprintf(bak, sizeof bak, "%s.before-server", pf);
        if ((f = fopen(pf, "rb")) != NULL) { n = (int)fread(pd, 1, sizeof pd, f); fclose(f); }
        if (n == (int)sizeof pd) {
            /* the game remembers profiles by name (the entry's first 12 bytes are 0 and a time). The server's own
             * profile under its old name (a rename just now) is kept: the bots' controllers keep theirs too */
            for (k = 0; k < 16 && o < 19; k++) { uint16_t c = (uint16_t)(pd[0x2C + k * 2] | pd[0x2D + k * 2] << 8); if (!c) break; was[o++] = (char)c; }
            was[o] = 0;
            if (s_srv_old_name[0] && !strcmp(was, s_srv_old_name)) {
                srv_log("names: the game remembers the server's profile by its old name \"%s\" (now \"%s\")\n", was, nm);
                srv_start_note(was);
            } else if (!strcmp(was, nm)) {
                srv_start_note(was);
            } else {
                int ok = GetFileAttributesA(bak) == INVALID_FILE_ATTRIBUTES ? MoveFileA(pf, bak) : DeleteFileA(pf);
                srv_log("names: the game remembered \"%s\" for the server's controller: %s, so it signs in as \"%s\"\n", was,
                        ok ? "preferences.dat moved aside" : "could not move preferences.dat", nm);
            }
        }
    }
}

/* ---- pad 0 presses (chained in front of any other filter, e.g. the bots') ---- */
typedef struct { uint8_t dig, ana; DWORD from, to; uint8_t pad; } SrvPress;
static SrvPress s_press[8];
static volatile LONG s_press_n;
static void (*s_prev_filter)(int pad, uint8_t *report);
#define B_A 0x01
#define B_B 0x02
#define D_UP 0x01
#define D_DOWN 0x02
#define D_START 0x10
/* The menu thread adds presses, the input thread reads them: one lock. It used to clear the list when everything in
 * it was done, which could wipe a press added at that moment (main menu moves went missing, 2026-12-07). Each press
 * is held 160 ms: 90 ms ones were missed in slow frames while the menu loads. */
static SRWLOCK s_press_lock = SRWLOCK_INIT;
static void press_on(int pad, uint8_t dig, uint8_t ana, DWORD delay_ms)      /* pad 1-3: this PC's bots */
{
    DWORD now = GetTickCount(), at = now + delay_ms;
    LONG i, n = 0;
    AcquireSRWLockExclusive(&s_press_lock);
    for (i = 0; i < s_press_n; i++)               /* drop the finished ones */
        if ((LONG)(now - s_press[i].to) < 0) s_press[n++] = s_press[i];
    if (n < 8) { s_press[n].dig = dig; s_press[n].ana = ana; s_press[n].pad = (uint8_t)pad; s_press[n].from = at; s_press[n].to = at + 160; n++; }
    s_press_n = n;
    ReleaseSRWLockExclusive(&s_press_lock);
}
static void press(uint8_t dig, uint8_t ana, DWORD delay_ms) { press_on(0, dig, ana, delay_ms); }
static void srv_filter(int pad, uint8_t *out)
{
    if (s_prev_filter) s_prev_filter(pad, out);
    if (s_press_n) {
        DWORD now = GetTickCount();
        LONG i;
        AcquireSRWLockShared(&s_press_lock);
        for (i = 0; i < s_press_n; i++) {
            SrvPress *p = &s_press[i];
            if (p->pad == pad && (LONG)(now - p->from) >= 0 && (LONG)(now - p->to) < 0) {
                int j;
                out[2] |= p->dig;
                for (j = 0; j < 8; j++) if (p->ana & (1u << j)) out[4 + j] = 0xFF;
            }
        }
        ReleaseSRWLockShared(&s_press_lock);
    }
}

/* ---- host slot: the pad-0 bot (dev builds with h2_bot.c) through data\bot.txt ---- */
static void set_host(const char *host)
{
    char p[MAX_PATH];
    FILE *f;
    snprintf(p, sizeof p, "%s\\%s\\bot.txt", s_dir, h2_data_name());
    if ((f = fopen(p, "w")) != NULL) {
        fputs(!_stricmp(host, "bot") ? "lead\n" : "off\n", f);
        fclose(f);
    }
}

/* ---- the lobby: work for the game thread ---- */
static volatile LONG s_want_setup, s_want_start;   /* set by the menu thread, done by h2_server_frame */
static volatile LONG s_setup_done, s_start_done;
static volatile LONG s_start_t;   /* GetTickCount when the countdown was asked for (0: none) */
static volatile LONG s_in_lobby;
static volatile LONG s_spectator;   /* this match: the server's own player never spawns */
/* the web page's commands (h2_server_web.inc), done by the menu thread */
static volatile LONG s_cmd_goto = -1;    /* play this playlist entry next (now if in the lobby, else after the match) */
static volatile LONG s_cmd_start;        /* start now, whatever min_players says */
static volatile LONG s_after_at = -1;    /* the entry after the current match (a goto during a match) */
static volatile LONG s_cur_screen = -1, s_matches, s_enough_at;   /* for the web page's status */
/* h2_interp.c: a match is being played (screen 231), the only time a headless server skips drawing its views: the
 * menus' player models need them (a crash on the split screen profile screen without) */
int h2_server_in_match(void) { return s_cur_screen == 231; }
static volatile LONG s_want_end;         /* end the match (game thread) */
static void web_moderate(void);          /* bans and lobby lock, every 100 ms on the menu thread */
static void web_frame(void);             /* the web page's game-thread work, from h2_server_frame */
static void web_start(void);             /* the web page (data\server.ini [web]) */
static int map_check(void);              /* a lobby player without the lobby's map (h2_server_web.inc) */
static int next_usable(int *all_missing);/* the next playlist entry whose map everyone in the lobby has */
int h2_server_headless(void);
static void cmd_pipe_start(void);        /* the console's commands (h2_server_ui.inc) */

static uint32_t guest_call(void (*fn)(void), uint32_t eax_, uint32_t esi_, const uint32_t *args, int nargs, uint32_t ret)
{
    uint32_t sa = g_eax, sb = g_ebx, sc = g_ecx, sd = g_edx, ss = g_esi, sdi = g_edi, sp = g_esp, sbp = g_ebp,
             sseh = g_seh_ebp, r;
    int i;
    g_eax = eax_;
    g_esi = esi_;
    for (i = nargs - 1; i >= 0; i--) PUSH32(g_esp, args[i]);
    PUSH32(g_esp, ret);
    fn();
    r = g_eax;
    g_eax = sa; g_ebx = sb; g_ecx = sc; g_edx = sd; g_esi = ss; g_edi = sdi; g_esp = sp; g_ebp = sbp; g_seh_ebp = sseh;
    return r;
}

/* a guest call with any registers set (the game's own helpers pass arguments in eax/ebx/ecx/esi/edi) */
typedef struct { uint32_t eax, ebx, ecx, edx, esi, edi; } SrvRegs;
static uint32_t regcall(void (*fn)(void), const SrvRegs *in, const uint32_t *args, int nargs, uint32_t ret)
{
    uint32_t sa = g_eax, sb = g_ebx, sc = g_ecx, sd = g_edx, ss = g_esi, sdi = g_edi, sp = g_esp, sbp = g_ebp,
             sseh = g_seh_ebp, r;
    int i;
    g_eax = in->eax; g_ebx = in->ebx; g_ecx = in->ecx; g_edx = in->edx; g_esi = in->esi; g_edi = in->edi;
    for (i = nargs - 1; i >= 0; i--) PUSH32(g_esp, args[i]);
    PUSH32(g_esp, ret);
    fn();
    r = g_eax;
    g_eax = sa; g_ebx = sb; g_ecx = sc; g_edx = sd; g_esi = ss; g_edi = sdi; g_esp = sp; g_ebp = sbp; g_seh_ebp = sseh;
    return r;
}

/* the game's option setter/getter by setting index (retail 0x2373BE / 0x2374F0; field table 0x47CF40 in TU15):
 * set: eax = index, esi = game type, ebx = value. get: eax = index, edi = game type, returns eax. */
void sub_0023DDAE(void);
void sub_0023DEE0(void);
static void option_set(uint32_t variant, int index, int value)
{
    SrvRegs r = { 0 };
    r.eax = (uint32_t)index; r.esi = variant; r.ebx = (uint32_t)value;
    regcall(sub_0023DDAE, &r, NULL, 0, 0x0014CB8Fu);
}
static int option_get(uint32_t variant, int index)
{
    SrvRegs r = { 0 };
    r.eax = (uint32_t)index; r.edi = variant;
    return (int)regcall(sub_0023DEE0, &r, NULL, 0, 0x00256CCEu);
}

/* Too few players to start (the user, 2026-12-31: players in the lobby should see that the server waits for more, and
 * how many it needs): the lobby's game type name says so, which every game shows, a real Xbox and builds from before
 * this too. The type's own name comes back once enough are in (the vote and the countdown follow), and always before a
 * start. s_wait_have/need are set by the menu thread; need 0: the type's own name. */
static volatile LONG s_wait_have, s_wait_need;
static uint32_t s_type_copy[0x130 / 4];     /* the game type as do_setup gave it to the lobby */
static int s_type_copied;
static LONG s_wait_shown;                   /* have << 8 | need in the lobby now, 0: the type's own name */
static uint32_t lobby_type_set(void)
{
    uint32_t sp = g_esp, copy = (g_esp - 0x400u) & ~15u, k, a[1], r;
    LONG need = s_wait_need, have = s_wait_have;
    for (k = 0; k < 0x130; k += 4) MEM32(copy + k) = s_type_copy[k / 4];
    if (need) {
        char t[32];
        snprintf(t, sizeof t, "Waiting: %d of %d players", (int)have, (int)need);
        for (k = 0; k < 32; k++) MEM16(copy + 4 + k * 2) = k < strlen(t) ? (uint8_t)t[k] : 0;
    }
    g_esp = copy - 0x40;
    a[0] = copy;
    r = guest_call(sub_00194F1B, 0, 0, a, 1, 0x001950A3u) & 0xFF;
    g_esp = sp;
    s_wait_shown = need ? have << 8 | need : 0;
    return r;
}

static void do_setup(void)
{
    SrvEntry ent, *e = &ent;
    char mapname[64] = "";
    int map;
    uint32_t var, a[1], r1 = 0, r2 = 0;
    int rounds = -1;
    static int listed;
    entry_now(&ent);
    map = find_map(e->map, mapname, sizeof mapname);
    {   /* a map this install doesn't have (the default playlist's Map Pack maps without the Map Pack): the next entry */
        int tries;
        for (tries = 1; map < 0 && tries < s_list_n; tries++) {
            srv_log("playlist %d/%d: no map \"%s\" here (Map Pack not installed?): skipped\n", s_list_at % s_list_n + 1,
                    s_list_n, e->map);
            EnterCriticalSection(&s_list_cs);
            s_list_at++;
            ent = s_list[s_list_at % s_list_n];
            LeaveCriticalSection(&s_list_cs);
            map = find_map(e->map, mapname, sizeof mapname);
        }
    }
    var = find_type(e->type);
    if (!listed) { listed = 1; list_tables(); }
    InterlockedExchange(&s_team_game, var && (MEM32(var + 0x48) & 1) ? 1 : 0);   /* the variant's flags, bit 0: teams */
    if (var) {
        /* the lobby copies the game type, so a changed copy can live on the guest stack for the call:
         * +0x50 score to win, +0x54 time limit in seconds (traced 2026-12-07: 25 and 480 = 8 minutes) */
        uint32_t sp = g_esp, copy = (g_esp - 0x400u) & ~15u, k;
        int o;
        for (k = 0; k < 0x130; k += 4) MEM32(copy + k) = MEM32(var + k);
        g_esp = copy - 0x40;
        if (s_def_start >= 0) option_set(copy, OPT_START_WEAPON, s_def_start);
        if (s_def_second >= 0) option_set(copy, OPT_SECOND_WEAPON, s_def_second);
        if (s_def_set >= 0) option_set(copy, OPT_MAP_WEAPONS, s_def_set);
        for (o = 0; o < e->opt_n; o++) option_set(copy, e->opt_idx[o], e->opt_val[o]);
        if (e->score >= 0) MEM32(copy + 0x50) = (uint32_t)e->score;
        if (e->minutes >= 0) MEM32(copy + 0x54) = (uint32_t)e->minutes * 60u;
        rounds = (int)MEM32(copy + 0x4C);      /* the game type's, or the entry's o0 */
        for (k = 0; k < 0x130; k += 4) s_type_copy[k / 4] = MEM32(copy + k);
        g_esp = sp;
        s_type_copied = 1;
        r1 = lobby_type_set();
    }
    if (map >= 0) { a[0] = 0xFFFFFFFFu; r2 = guest_call(sub_00194EE5, 0, (uint32_t)map, a, 1, 0x00195073u) & 0xFF; }
    EnterCriticalSection(&s_list_cs);
    snprintf(s_cur_map, sizeof s_cur_map, "%s", map >= 0 && r2 ? mapname : "");
    LeaveCriticalSection(&s_list_cs);
    s_setup_t = GetTickCount();
    InterlockedExchange(&s_ban_now, (LONG)(e->ban_set ? e->ban : s_def_ban));
    if (s_ban_now) {
        char b[400];
        weap_ban_text((uint32_t)s_ban_now, b, sizeof b);
        srv_log("weapons: not on this map: %s (in their place: %s)\n", b, s_ban_replace == BAN_AUTO ? "the nearest allowed" : s_ban_replace == BAN_EMPTY ? "nothing" : ban_replace_name());
    }
    srv_log(s_voted ? "voted (after playlist %d/%d%s): %s on %s (host %s, rounds %d, score %d, time %d min, %d option(s)): game type %s, map %s (id %d)\n" :
            "playlist %d/%d%s: %s on %s (host %s, rounds %d, score %d, time %d min, %d option(s)): game type %s, map %s (id %d)\n",
            s_list_at % s_list_n + 1, s_list_n, s_shuffle ? " (shuffle)" : "", e->type, e->map, e->host, rounds,
            e->score >= 0 ? e->score : var ? (int)MEM32(var + 0x50) : -1,
            e->minutes >= 0 ? e->minutes : var ? (int)MEM32(var + 0x54) / 60 : -1, e->opt_n,
            !var ? "NOT FOUND" : r1 ? "set" : "refused", map < 0 ? "NOT FOUND" : r2 ? "set" : "refused", map);
    {
        const char *host = s_bots >= 4 ? "bot" : e->host;   /* 4 bots: the server's own player is the 4th */
        set_host(host);
        InterlockedExchange(&s_spectator, !_stricmp(host, "spectator"));
    }
}

/* Spectator host slot: the game's "may this player spawn now" (sub_00160780, retail 0x15DD40: counts the respawn
 * timer at player +0x164 down, eax = player index, returns al) answers no for the server's own player (local user
 * 0, players globals 0x4F54F0 +0xC). The player stays in the match with no body: never seen, never scores, and the
 * game still counts it as able to spawn, so rounds don't end over it. Hooked in recomp_0034.c. */
int h2_server_hold_spawn(uint32_t player)
{
    uint32_t g, mine;
    if (s_on != 1 || !s_spectator) return 0;
    g = MEM32(0x4F54F0);
    if (!g) return 0;
    mine = MEM32(g + 0xC);
    if (mine == 0xFFFFFFFFu || (mine & 0xFFFF) != (player & 0xFFFF)) return 0;
    {
        static DWORD t;
        DWORD now = GetTickCount();
        if (now - t > 60000) { t = now; srv_log("spectator: my player %08X is held out of the match\n", player); }
    }
    return 1;
}

static void do_start(void)
{
    uint32_t a[2], r;
    a[0] = (uint32_t)s_countdown; a[1] = 3;
    r = guest_call(sub_00194F81, 0, 0, a, 2, 0x00257395u) & 0xFF;
    srv_log("start: %u s countdown %s\n", (unsigned)s_countdown, r ? "running" : "refused");
}

/* dev: [server] trace_player=1 logs every change in the host's player record (players pool 0x4F54F4, 0x21C bytes
 * each, local user 0's index at players globals 0x4F54F0 +0xC), to find the respawn timer */
static uint32_t s_prec[0x21C / 4];
static uint32_t s_prec_idx = 0xFFFFFFFFu;
static DWORD s_prec_t;
static void trace_player(void)
{
    uint32_t g = MEM32(0x4F54F0), pool = MEM32(0x4F54F4), idx, rec, i;
    int n = 0;
    DWORD now = GetTickCount();
    if (!g || !pool || now - s_prec_t < 200) return;
    s_prec_t = now;
    idx = MEM32(g + 0xC);
    if (idx == 0xFFFFFFFFu || (idx & 0xFFFF) >= 16) { s_prec_idx = 0xFFFFFFFFu; return; }
    rec = MEM32(pool + 0x44) + (idx & 0xFFFF) * 0x21C;
    if (idx != s_prec_idx) {
        for (i = 0; i < 0x21C / 4; i++) s_prec[i] = MEM32(rec + i * 4);
        s_prec_idx = idx;
        srv_log("trace: host player %08X record at %08X, unit %08X\n", idx, rec, MEM32(rec + 0x2C));
        return;
    }
    for (i = 0; i < 0x21C / 4; i++) {
        uint32_t v = MEM32(rec + i * 4);
        if (v != s_prec[i]) {
            if (n < 20) srv_log("trace: +%03X %08X -> %08X\n", i * 4, s_prec[i], v);
            n++;
            s_prec[i] = v;
        }
    }
    if (n > 20) srv_log("trace: (%d more)\n", n - 20);
}

/* the network update, every frame on the game thread */
static void balance_teams(void);
static void host_name_apply(void);
static void join_team_apply(void);
static int even_on(uint32_t s);
static void even_tick(uint32_t s);
static volatile LONG s_frames;   /* game frames so far (h2_server_frame): a slow PC's menus are slow in frames */
void h2_server_frame(void)
{
    if (s_on != 1) return;   /* h2_server_init (co-op setup) set it up */
    InterlockedIncrement(&s_frames);
    if (s_trace_player) trace_player();
    if (s_want_setup && !s_setup_done && s_in_lobby) { do_setup(); InterlockedExchange(&s_setup_done, 1); }
    if (even_on(MEM32(0x535F34))) even_tick(MEM32(0x535F34));
    if (s_in_lobby) balance_teams();
    h2_bot_difficulty_follow(0);
    if (g_h2_bot_difficulty != s_ini_diff) {   /* from the shared file (the game's menu, another server, the launcher) */
        char v[64];
        s_ini_diff = g_h2_bot_difficulty;
        h2_bot_difficulty_text(s_ini_diff, v, sizeof v);
        WritePrivateProfileStringA("server", "bot_difficulty", v, s_ini);
        srv_log("bot difficulty %s, from %s (the bots in a match draw their level again now)\n", v,
                h2_bot_difficulty_file() ? h2_bot_difficulty_file() : "the setting");
        if (s_ini_diff) srv_log(SRV_DIFF_NOTE "\n");
    }
    host_name_apply();
    if (s_in_lobby && s_join) join_team_apply();
    if (s_want_start) InterlockedExchange(&s_wait_need, 0);
    if (s_in_lobby && !s_join && s_type_copied && s_setup_done && !s_start_done &&
        s_wait_shown != (s_wait_need ? s_wait_have << 8 | s_wait_need : 0)) {
        lobby_type_set();
    } else if (s_want_start && !s_start_done && s_in_lobby) {      /* the frame after the name is back */
        do_start();
        InterlockedExchange(&s_start_t, (LONG)(GetTickCount() | 1));
        InterlockedExchange(&s_start_done, 1);
    }
    {   /* 10 s into a match: how many vehicles the map placed (object table 0x4ECBD0, type byte +3, 1 = vehicle) */
        static DWORD in_match_t;
        static int counted;
        if (s_cur_screen == 231) {
            DWORD now = GetTickCount();
            if (!in_match_t) in_match_t = now;
            if (!counted && now - in_match_t > 10000) {
                uint32_t p = MEM32(0x4ECBD0), size, hw, data, i, obj;
                int n = 0, o = 0;
                char tags[256] = "";
                counted = 1;
                if (p && (size = MEM32(p + 0x24)) && (hw = MEM32(p + 0x38)) <= 0x4000 && (data = MEM32(p + 0x44)))
                    for (i = 0; i < hw; i++)
                        if (MEM16(data + i * size) && MEM8(data + i * size + 3) == 1) {
                            n++;
                            /* the tag (low 16 bits index the map file's tag names, header +0x2C0) */
                            if ((obj = MEM32(data + i * size + 8)) != 0 && o < (int)sizeof tags - 8)
                                o += snprintf(tags + o, sizeof tags - o, " %04X", MEM32(obj) & 0xFFFF);
                        }
                srv_log("match: %d vehicle(s) on the map%s%s\n", n, n ? ", tags" : "", tags);
                if (s_ban_now || s_def_start >= 0 || s_def_second >= 0 || s_def_set >= 0) weapons_log(size, hw, data);
            }
        } else { in_match_t = 0; counted = 0; }
    }
    web_frame();
}

/* ---- the host bot's name (2026-12-29): Halo 2 lists a game under its host player's name, and the server's own player,
 * when it is a bot, has a bot's name (host_bot_name). The name a player has in the lobby and the match is the one it entered the session with (its
 * "current" properties, session + 0x1138 + k * 0x13C + 0x90): the host does not take a new requested name from a
 * player already in, so writing the local player's properties (0x4DA13C) changed only the requested name, and every
 * PC (the filler, the player's game) kept showing the old one. So the server's profile has that name
 * (srv_profile_name_get), and once the session is up its advertised name, session + 0x80 and + 0xA0 (the host's
 * name, made from the profile; the filler's and the player's games hold the same two), is name. Checked every
 * frame. The server's player keeps its name in a playlist entry that changes the host. ---- */
static void host_name_apply(void)
{
    static char said[20], name[20], me[20];
    static DWORD name_t;
    static int me_got;   /* 1: the profile's name is not name (at the start), so there is something to keep apart; -1: not */
    uint32_t s = MEM32(0x535F34);
    char have[20];
    int k, o;
    DWORD now;
    if (s_join) return;
    if (!me_got) {
        char nm[20];
        srv_profile_name_get(me, sizeof me);
        srv_name_get("name", nm, sizeof nm);
        me_got = me[0] && strcmp(me, nm) ? 1 : -1;
        s_host_bot_named = me_got > 0;
    }
    if (me_got < 0) return;
    if (!s || !MEM32(s + 0x741C)) return;   /* no session yet */
    now = GetTickCount();
    if (!name_t || now - name_t >= 1000) { srv_name_get("name", name, sizeof name); name_t = now | 1; }   /* server.ini, once a second */
    if (!name[0]) return;
    for (o = 0x80; o <= 0xA0; o += 0x20) {
        wide_to_ascii(s + o, 16, have, sizeof have);
        if (!strcmp(have, name)) continue;
        for (k = 0; k < 15 && name[k]; k++) MEM16(s + o + k * 2) = (uint16_t)(unsigned char)name[k];
        for (; k < 16; k++) MEM16(s + o + k * 2) = 0;
    }
    if (strcmp(said, name)) {
        snprintf(said, sizeof said, "%s", name);
        srv_log("names: the game is listed as \"%s\" (name); the server's own player is \"%s\"\n", name, me);
    }
}

/* ---- teams (2026-12-19): in a team game the lobby put every player on red, so the bots had nobody to fight.
 * Each local player's own properties (what the game sends to the session every ~2 s, sub_00066D40) are at
 * 0x4DA13C + user * 0xD0: name (UTF-16) at +0, requested team (byte, 0xFF none) at +0x7C. In a team game the
 * session's current team is the requested one (sub_00066DE0), so setting it there is what a person's own team
 * choice does, and the game sends it to every PC itself. The session's players: MEM32(0x535F34) + 0x1138 + k * 0x13C
 * (requested properties at +0, current at +0x90, team at +0x7C of each; the machine id at -0x14). People keep the
 * team they picked; the players on this PC (its bots, and its own player when it is a bot) go, one by one, to
 * whichever of red and blue has fewer. ---- */
/* A local player's requested team is set from its profile (0x55D770 + profile * 0xC74, team at +0x1FC, -1 none) each
 * time the game builds that player's properties again (sub_00192BAA, called by sub_00192CB7), which it also does in a
 * match. Setting only the properties' byte, a bot could be moved back to its profile's team (red) in the middle of a
 * match (2026-12-29: one of a joining server's four blue bots went to red in 2 of 4 test matches). So both are set.
 * The properties' slot keeps its profile's index at +0x10 of 0x4DA128 + slot * 0xD0 (sub_000658C0). */
static void own_team_set(uint32_t k, int team)
{
    uint32_t u = 0x4DA13C + k * 0xD0, p = MEM32(0x4DA138 + k * 0xD0);
    if (MEM8(u + 0x7C) != team) MEM8(u + 0x7C) = (uint8_t)team;
    if (p < 4 && MEM32(0x55D770 + p * 0xC74 + 0x1FC) != (uint32_t)team) MEM32(0x55D770 + p * 0xC74 + 0x1FC) = (uint32_t)team;
}

static volatile LONG s_bot_out;
static void balance_teams(void)
{
    static DWORD t;
    static char said[200];
    uint32_t s = MEM32(0x535F34), k, me_id;
    int cnt[2] = { 0, 0 }, o = 0;
    char line[200];
    DWORD now = GetTickCount();
    if (!s || !s_team_game || now - t < 500) return;
    t = now;
    me_id = MEM32(s + 0x1138 - 0x14);
    for (k = 0; k < 16; k++) {                    /* the people (players on other PCs) */
        uint32_t n = s + 0x1138 + k * 0x13C;
        int tm = MEM8(n + 0x90 + 0x7C);
        if (!(MEM32(s + 0x111C) >> k & 1)) continue;   /* left: the slot keeps the old name and team (player mask) */
        if (!MEM16(n) || MEM32(n - 0x14) == me_id) continue;
        if (tm == 0 || tm == 1) cnt[tm]++;
    }
    line[0] = 0;
    for (k = 0; k < 4; k++) {                     /* the players on this PC */
        uint32_t u = 0x4DA13C + k * 0xD0;
        int want;
        char nm[20];
        if (!MEM16(u)) continue;
        if (k == 0 && s_bots < 4) continue;        /* the server's own player, not a bot: left alone */
        if (s_bot_out >> k & 1) continue;          /* out: a person has its place */
        want = cnt[1] < cnt[0] ? 1 : 0;
        cnt[want]++;
        own_team_set(k, want);
        wide_to_ascii(u, 16, nm, sizeof nm);
        if (o < 180) o += snprintf(line + o, sizeof line - o, "%s%s %s", o ? ", " : "", nm, want ? "blue" : "red");
    }
    if (strcmp(line, said)) {
        snprintf(said, sizeof said, "%s", line);
        srv_log("teams: %s (red %d, blue %d in all)\n", line[0] ? line : "no bots on this PC", cnt[0], cnt[1]);
    }
}

/* ---- even teams for the people ([server] even_teams, user 2026-12-31: "fill in players correctly as they join so the
 * teams stay even", "dont balance teams mid match. only back at the lobbies and when players join") ----
 * The host works out each session player's team from the team that player asks for (sub_00066DE0); a game that never
 * picked one asks for red. gen patch 74 passes that team through h2_server_team. A player who joins gets the smaller
 * team, in the lobby and in a match. Later the server moves people only in the lobby, when a side has two more. A
 * player's own change of team counts when the teams stay even; in the lobby the last to join who has not picked goes
 * the other way for it. The players on this PC are left to balance_teams. */
static struct { uint32_t id; int used, asked, team, picked; uint32_t order; } s_ev[16];
static uint32_t s_ev_seq;
/* the last to join of a team who has not picked it (any: also one who has); -1 none */
static int even_last(int team, int any, int but)
{
    int k, b = -1;
    for (k = 0; k < 16; k++)
        if (s_ev[k].used && s_ev[k].team == team && k != but && (any || !s_ev[k].picked) && (b < 0 || s_ev[k].order > s_ev[b].order)) b = k;
    return b;
}
static void even_say(const char *why, int k, uint32_t s)
{
    char nm[20];
    int i, c[2] = { 0, 0 };
    for (i = 0; i < 16; i++) if (s_ev[i].used) c[s_ev[i].team]++;
    wide_to_ascii(s + 0x1138 + (uint32_t)k * 0x13C, 16, nm, sizeof nm);
    srv_log("teams: %s %s %s (red %d, blue %d)\n", nm, why, s_ev[k].team ? "blue" : "red", c[0], c[1]);
}
static void even_tick(uint32_t s)
{
    uint32_t mask = MEM32(s + 0x111C), me = MEM32(s + 0x1138 - 0x14);
    int k, i, c[2] = { 0, 0 }, changed = 0;
    for (k = 0; k < 16; k++) {
        uint32_t n = s + 0x1138 + (uint32_t)k * 0x13C;
        if (!(mask >> k & 1) || !MEM16(n) || MEM32(n - 0x14) == me) s_ev[k].used = 0;
        else if (s_ev[k].used && s_ev[k].id != MEM32(n - 0x14)) s_ev[k].used = 0;
        if (s_ev[k].used) c[s_ev[k].team]++;
    }
    for (k = 0; k < 16; k++) {
        uint32_t n = s + 0x1138 + (uint32_t)k * 0x13C;
        int asked = MEM8(n + 0x7C), to;
        if (!(mask >> k & 1) || !MEM16(n) || MEM32(n - 0x14) == me) continue;
        if (!s_ev[k].used) {                          /* just joined */
            s_ev[k].used = 1; s_ev[k].id = MEM32(n - 0x14); s_ev[k].asked = asked; s_ev[k].picked = 0;
            s_ev[k].order = ++s_ev_seq;
            s_ev[k].team = c[0] != c[1] ? c[1] < c[0] : asked == 1;
            c[s_ev[k].team]++; changed = 1;
            even_say("joins", k, s);
            continue;
        }
        if (asked == s_ev[k].asked) continue;
        s_ev[k].asked = asked;                         /* this player changed the team by hand */
        if (asked > 1 || asked == s_ev[k].team) continue;
        to = asked;
        if (c[to] + 1 - (c[!to] - 1) > 1) {             /* uneven with it: somebody goes the other way, in the lobby */
            i = s_in_lobby ? even_last(to, 0, k) : -1;
            if (i < 0) { srv_log("teams: a change to %s would leave the teams uneven: not made\n", to ? "blue" : "red"); continue; }
            s_ev[i].team = !to; c[to]--; c[!to]++;
            even_say("goes to", i, s);
        }
        s_ev[k].team = to; s_ev[k].picked = 1; c[to]++; c[!to]--; changed = 1;
        even_say("picks", k, s);
    }
    while (s_in_lobby && (c[0] - c[1] > 1 || c[1] - c[0] > 1)) {   /* people left: the last to join goes over */
        int from = c[1] > c[0];
        if ((i = even_last(from, 0, -1)) < 0 && (i = even_last(from, 1, -1)) < 0) break;
        s_ev[i].team = !from; s_ev[i].picked = 0; c[from]--; c[!from]++; changed = 1;
        even_say("goes to", i, s);
    }
    if (changed && MEM32(s + 0x10) < 4)                /* have the game work the players out again (its copy's version) */
        MEM32(0x4DA480 + MEM32(s + 0x10) * 4) = MEM32(s + 0x4C) - 1;
}
static int even_on(uint32_t s)
{
    return s_on == 1 && s_even_teams && !s_join && s && s == MEM32(0x535F34) && (MEM8(s + 0x4DB0 + 0x48) & 1);
}
/* gen patch 74 (sub_00066DE0, the host): the team of session player record p, who asks for (or has) this one */
uint32_t h2_server_team(uint32_t s, uint32_t p, uint32_t team)
{
    uint32_t k = (p - s - 0x1138) / 0x13C;
    if (!even_on(s) || k >= 16) return team;
    even_tick(s);
    return s_ev[k].used ? (uint32_t)s_ev[k].team : team;
}

/* join=1 with join_team=red|blue (2026-12-28): this PC's players (its bots, and its own player) ask for that team, the
 * same byte a person's own team choice sets (see above). Joined players start on red and the host evens out only
 * its own bots, so a PC that joins with four bots and join_team=blue makes 4v4 against one person plus the host's
 * three bots. In a game without teams the session gives out the teams itself and this byte does nothing. */
static void join_team_apply(void)
{
    static DWORD t;
    static int said = -2;
    uint32_t k;
    int n = 0;
    DWORD now = GetTickCount();
    if (s_join_team < 0 || now - t < 500) return;
    t = now;
    for (k = 0; k < 4; k++) {
        uint32_t u = 0x4DA13C + k * 0xD0;
        if (!MEM16(u)) continue;
        own_team_set(k, s_join_team);
        n++;
    }
    if (n * 2 + s_join_team != said) {
        said = n * 2 + s_join_team;
        srv_log("join: %d player(s) on this PC asked for the %s team\n", n, s_join_team ? "blue" : "red");
    }
}

static uint32_t lobby_players(void)
{
    uint32_t s = MEM32(0x535F34);
    if (!s) return 0;
    if (MEM32(s + 0x741C) == 0) return 0;
    return MEM32(s + 0x1118);
}
/* games in System Link's list now (the search: slots 0x4E5790, entries 0x4E5794, 0x784 bytes, used +0; a host that has
 * said nothing for 2 s is taken out by the game) */
static int games_listed(void)
{
    uint32_t i, n = MEM32(0x4E5790), list = MEM32(0x4E5794);
    int k = 0;
    if (!MEM8(0x4E5780) || !list || n > 256) return 0;
    for (i = 0; i < n; i++) k += MEM8(list + i * 0x784) != 0;
    return k;
}
/* players on this PC: the server's own and its bots (local players with a profile, 0x56B000) */
static uint32_t local_players(void)
{
    uint32_t n = MEM32(0x56B000);
    return n >= 1 && n <= 4 ? n : 1;
}
static uint32_t session_mine(void);

/* a request to the bots (h2_bot.c reads data\addbot.txt every 0.5 s, then deletes it) */
int h2_bot_add_busy(void);
void h2_bot_add_cancel(void);
static void bot_cmd(const char *fmt, int n)
{
    char ap[MAX_PATH];
    FILE *af;
    snprintf(ap, sizeof ap, "%s\\%s\\addbot.txt", s_dir, h2_data_name());
    if ((af = fopen(ap, "w")) != NULL) { fprintf(af, fmt, n); fputc('\n', af); fclose(af); }
}

/* ---- the menu walk and the lobby rules (own thread) ---- */
/* ---- the map vote ----
 * Back in the lobby after a match the next entry of the playlist is set up as always, and once enough players are there
 * they are offered three others for s_vote_secs. The start waits for it. Nobody votes (an older game, a real Xbox): the
 * entry that is set up is played. */
enum { VOTE_NO, VOTE_WAIT, VOTE_ON, VOTE_SAY };
static volatile LONG s_vote_st;
static SrvEntry s_vote_e[H2_VOTE_MAX];                  /* the choices */
static int s_vote_at[H2_VOTE_MAX];                      /* their places in the playlist, -1: not from it */
static int s_vote_n, s_vote_win = -1;                   /* s_vote_win: the choice that is set up now, -1: none */
static char s_vote_last[64];                            /* the map just played */
static DWORD s_vote_end, s_vote_sent;

static int vote_pick(void);              /* the choices (h2_server_web.inc) */
static int map_lacking(char *who, size_t n, int *known, int *all, int kick);
static int map_loading(void);
int nvlink_say(const char *text);
int nvlink_say_to(const char *text, const uint8_t (*macs)[6], int n);
static int lobby_macs(uint8_t macs[16][6]);   /* h2_server_web.inc */
/* set choice i up */
static void vote_use(int i)
{
    s_vote_win = i;
    EnterCriticalSection(&s_list_cs);
    if (s_vote_at[i] >= 0) { s_list_at = s_vote_at[i]; s_voted = 0; }
    else { s_voted_e = s_vote_e[i]; s_voted = 1; }
    LeaveCriticalSection(&s_list_cs);
    InterlockedExchange(&s_setup_done, 0); InterlockedExchange(&s_want_setup, 1);
}
/* A map the players voted for is only passed over when nobody in the lobby has it (the user, 2026-12-25; the normal rotation
 * goes round maps somebody lacks). The game starts a map for nobody while one player lacks it, so those who do are told, and leave the lobby as the countdown would start. Their game shows how to
 * add the map (h2_maps.c), and they can join again.
 * lack_tell: every pass in the lobby; lack_out: the start is due: 1 while it has to wait for them to be gone */
/* During a selected community map's transfer, gate both the start and the skip path.
 * Never wait indefinitely for a client that cannot install or has gone away. */
static DWORD s_wait_end;        /* when the server gave up waiting; 0 = it didn't for this map */
static char s_cur_leaf[48];     /* the lobby's map's file name (the game has its map list only in the menus) */
static int map_download_wait(DWORD now)
{
    static DWORD setup, since, checked;
    static int wait, valid;
    char *leaf = s_cur_leaf, who[300];
    int known, all, lacking, activity;
    if (!s_setup_done || s_vote_st == VOTE_ON || s_vote_st == VOTE_WAIT) return 0;
    if (!valid || setup != s_setup_t) {
        valid = 1;
        setup = s_setup_t;
        since = 0;
        s_wait_end = 0;
        checked = now - 500;
        map_file(s_cur_map, leaf, sizeof s_cur_leaf);
    }
    if (!leaf[0]) return 0;
    if (now - checked < 500) return wait;
    checked = now;
    activity = h2_maps_activity(leaf, now);
    if (activity < 0) return wait = 0;
    lacking = map_lacking(who, sizeof who, &known, &all, 0);
    /* a game that can't tell yet (map_loading) is asked too: a recomp looks on its own disk and starts the download */
    if (!lacking && !map_loading()) { since = 0; return wait = !known; }
    if (!since) {
        since = now ? now : 1;
        srv_log("maps: waiting for community map %s\n", leaf);
    }
    if (now - since >= 300000 || (now - since >= 20000 && !activity)) {
        if (wait) { s_wait_end = now ? now : 1; srv_log("maps: no longer waiting for %s\n", leaf); }
        return wait = 0;
    }
    h2_maps_need(s_cur_map, leaf);
    return wait = 1;
}

static void lack_tell(DWORD now)
{
    static DWORD sent, setup;
    char who[300], t[400], leaf[48];
    int known, all, n;
    if (map_download_wait(now) || s_vote_win < 0 || now - sent < 1000) return;
    sent = now;
    n = map_lacking(who, sizeof who, &known, &all, 0);
    if (!known || !n || all) return;
    map_file(s_cur_map, leaf, sizeof leaf);
    h2_maps_need(s_cur_map, leaf);
    if (setup == s_setup_t) return;
    setup = s_setup_t;
    snprintf(t, sizeof t, "%s: you need %s for the next match", who, s_cur_map);
    nvlink_say(t);
    srv_log("maps: %s: no %s: they leave the lobby when it starts\n", who, s_cur_map);
}
static int lack_out(DWORD now)
{
    static DWORD kicked;
    char who[300], t[400], leaf[48];
    int known, all, n;
    if (map_download_wait(now)) return 1;
    if (s_vote_win < 0) return s_wait_end && now - s_wait_end < 5000;   /* the map check skips this map first (it needs 3 s) */
    if (now - kicked < 2500) return 1;
    n = map_lacking(who, sizeof who, &known, &all, 0);
    if (!known) return 1;
    if (!n || all) return 0;
    kicked = now;
    map_file(s_cur_map, leaf, sizeof leaf);
    h2_maps_need(s_cur_map, leaf);
    map_lacking(who, sizeof who, &known, &all, 1);
    snprintf(t, sizeof t, "%s left the lobby: no %s", who, s_cur_map);
    nvlink_say(t);
    srv_log("maps: %s removed from the lobby: no %s\n", who, s_cur_map);
    return 1;
}
static void vote_off(const char *why)
{
    if (s_vote_st == VOTE_ON) { h2_vote_tell(-1); srv_log("vote: off (%s)\n", why); }
    InterlockedExchange(&s_vote_st, VOTE_NO);
}
/* ---- a bot out of the game while people need its place: in the lobby and in the middle of a match, once the person has been
 * in for BOT_CUSHION ---- The pad stays signed in; the game is told there is no such local user (gen patch 76, where sub_00066850
 * goes over the four), so the host takes that player out of the session by its own way for one who signs out: in the
 * lobby and in a match. Taken back, the game adds the player again. */
static volatile LONG s_bot_out;             /* bits: pads 1-3 whose bot is out */
uint32_t h2_server_user_state(uint32_t pad, uint32_t state)
{
    return s_on == 1 && pad >= 1 && pad < 4 && (s_bot_out >> pad & 1) ? 0 : state;
}
/* the session's players from this PC: a bot that is out is not one */
static uint32_t session_mine(void)
{
    uint32_t s = MEM32(0x535F34), k, n = 0, mask;
    if (s_join || !s_bot_out || !s || MEM32(s + 0x741C) == 0) return local_players();
    mask = MEM32(s + 0x111C);
    for (k = 0; k < 16; k++)
        if ((mask >> k & 1) && MEM32(s + 0x1124 + k * 0x13C) == MEM32(s + 0x1124)) n++;
    return n ? n : 1;
}
#define BOT_CUSHION 7000                    /* ms a person has to be in before a bot goes */
/* people who are really in: connected for BOT_CUSHION and heard in the last 2 s (the game keeps a player whose connection
 * broke for 17 s), and in a match with a body on the map since (one who waits for the
 * next round has none: 20 s are enough then). *all: everybody who is connected */
int nvlink_mac_ago(const uint8_t mac[6]);       /* nvnet_link.c */
static int player_heard(uint32_t slot);      /* h2_server_web.inc */
static int people_settled(DWORD now, int match, int *all)
{
    static struct { uint32_t id; DWORD since; int body, said; } w[16];
    uint32_t s = MEM32(0x535F34), mask, k, pool = MEM32(0x4F54F4), data = 0, size = 0, hw = 0;
    int n = 0;
    *all = 0;
    if (!s || MEM32(s + 0x741C) == 0) { memset(w, 0, sizeof w); return 0; }
    mask = MEM32(s + 0x111C);
    if (match && pool) { size = MEM32(pool + 0x24); hw = MEM32(pool + 0x38); data = MEM32(pool + 0x44); }
    for (k = 0; k < 16; k++) {
        uint32_t id = MEM32(s + 0x1124 + k * 0x13C);
        if (!(mask >> k & 1) || id == MEM32(s + 0x1124)) { w[k].since = 0; continue; }
        if (!w[k].since || w[k].id != id) { w[k].id = id; w[k].since = now ? now : 1; w[k].body = w[k].said = 0; }
        ++*all;
        if (data && size == 0x21C && k < hw && MEM16(data + k * size) && MEM32(data + k * size + 0x2C) != 0xFFFFFFFFu) w[k].body = 1;
        if (w[k].said || (now - w[k].since >= BOT_CUSHION && (!match || w[k].body || now - w[k].since >= 20000) && player_heard(k))) {
            w[k].said = 1;
            n++;
        }
    }
    return n;
}
/* the bot to go: in a team game one of the side with more players, else the last one. -1: none */
static int bot_to_go(void)
{
    uint32_t s = MEM32(0x535F34), mask = MEM32(s + 0x111C), k, me = MEM32(s + 0x1124);
    int c[2] = { 0, 0 }, slot[4] = { -1, -1, -1, -1 }, p, t, best = -1;
    for (k = 0; k < 16; k++) {
        if (!(mask >> k & 1)) continue;
        t = MEM8(s + 0x1138 + k * 0x13C + 0x90 + 0x7C);
        if (MEM32(s + 0x1124 + k * 0x13C) == me)
            for (p = 1; p < 4; p++) if (MEM32(s + 0x154 + MEM32(s + 0x72D8) * 0x10C + p * 4) == k) slot[p] = t;
        if (t < 2 && (k || s_bots >= 4)) c[t]++;   /* slot 0: the server's own player */
    }
    for (p = 3; p > 0; p--) {
        if (slot[p] < 0 || (s_bot_out >> p & 1)) continue;
        if (best < 0) best = p;
        else if (s_team_game && slot[p] < 2 && slot[best] < 2 && slot[p] != slot[best] && c[slot[p]] > c[slot[best]]) best = p;
    }
    return best;
}
/* srv_thread, in the lobby and in a match. Returns the players who count for the start (min_with_bots=1: the bots who stay
 * too); *wait: 1 while a person is still being checked or a bot has to go */
static int bots_room(DWORD now, int match, int *wait)
{
    static DWORD gone_t, steady;
    static int last = -1;
    int all, people = people_settled(now, match, &all), have = (int)session_mine() - 1, most = s_bots > 3 ? 3 : s_bots;
    int want = s_bot_limit - 1 - people, after = s_bot_limit - 1 - all, p;
    if (want > 14 - people) want = 14 - people;     /* one seat stays free for the next person */
    if (after > 14 - all) after = 14 - all;
    want = want < 0 ? 0 : want > most ? most : want;
    after = after < 0 ? 0 : after > most ? most : after;
    if (all != last) { last = all; steady = now; }
    *wait = have > after;
    if (have > want && now - gone_t > 1000 && !h2_bot_add_busy() && (p = bot_to_go()) > 0) {
        InterlockedOr(&s_bot_out, 1 << p);
        gone_t = now;
        srv_log("bots: %d %s in the %s, bot limit %d: bot %d leaves to make room\n", people, people == 1 ? "person" : "people",
                match ? "match" : "lobby", s_bot_limit, p);
    } else if (!match && have < want && s_bot_out && now - steady > 8000 && now - gone_t > 2000) {
        for (p = 1; p < 4 && !(s_bot_out >> p & 1); p++) ;
        InterlockedAnd(&s_bot_out, ~(1 << p));
        gone_t = now;
        srv_log("bots: %d %s in the lobby, bot limit %d: room for %d bot(s), bot %d is back\n", people,
                people == 1 ? "person" : "people", s_bot_limit, want, p);
    }
    return all + (s_min_with_bots && all ? have < after ? have : after : 0);
}

/* srv_thread, in the lobby: too few players: the lobby says so (s_wait_need above), and a line on the screens of those in
 * it when the count changes and every 30 s (not to the machines that only list the server) */
static void wait_tell(DWORD now, int people)
{
    static DWORD said;
    static int said_people;
    int need = s_min_players;
    if (people < 1 || people >= need) { InterlockedExchange(&s_wait_need, 0); said_people = 0; return; }
    InterlockedExchange(&s_wait_have, people);
    InterlockedExchange(&s_wait_need, need);
    if (people == said_people ? now - said < 30000 : said_people && now - said < 2000) return;
    {
        uint8_t macs[16][6];
        char t[160];
        int n = lobby_macs(macs);
        snprintf(t, sizeof t, "Waiting for more players: %d of %d here. The match starts once %d %s joined.", people, need, need - people,
                 need - people == 1 ? "more has" : "more have");
        n = nvlink_say_to(t, (const uint8_t (*)[6])macs, n);
        if (people != said_people) srv_log("waiting for players: %d of %d (told %d machine(s))\n", people, need, n);
        said = now; said_people = people;
    }
}
/* srv_thread, in the lobby: 1 while the start has to wait for the vote; *since: when enough players were in (reset when a
 * new entry is set up, so that the players' map check has the time it needs) */
static int vote_tick(DWORD now, int people, DWORD *since)
{
    int v[H2_VOTE_MAX], in, all;
    if (s_vote_st == VOTE_WAIT) {
        if (people < s_min_players || people < 1) return 0;
        if (!s_vote_secs || !(s_vote_n = vote_pick())) { InterlockedExchange(&s_vote_st, VOTE_NO); return 0; }
        s_vote_end = now + (DWORD)s_vote_secs * 1000u;
        s_vote_sent = now - 1000;
        InterlockedExchange(&s_vote_st, VOTE_ON);
        srv_log("vote: %d s for the next map\n", s_vote_secs);
    }
    if (s_vote_st == VOTE_SAY) {                /* the result, for a second and a half (datagrams get lost) */
        if (now - s_vote_sent >= 500) { s_vote_sent = now; h2_vote_tell(s_vote_win); }
        if ((LONG)(now - s_vote_end) >= 1500) InterlockedExchange(&s_vote_st, VOTE_NO);
        return 0;
    }
    if (s_vote_st != VOTE_ON) return 0;
    in = h2_vote_count(&all);
    if (all && in >= all && (LONG)(s_vote_end - now) > 3000) s_vote_end = now + 3000;    /* everybody has: 3 s to change it */
    if ((LONG)(now - s_vote_end) < 0) {
        if (now - s_vote_sent >= 500) { s_vote_sent = now; h2_vote_send((int)((s_vote_end - now + 999) / 1000)); }
        return 1;
    }
    s_vote_win = h2_vote_result(srv_rand(), v);
    h2_vote_tell(s_vote_win);
    s_vote_sent = s_vote_end = now;
    InterlockedExchange(&s_vote_st, VOTE_SAY);
    if (s_vote_win < 0) srv_log("vote: nobody voted: the playlist goes on\n");
    else {
        srv_log("vote: %d %d %d: %s on %s is next\n", v[0], v[1], v[2], s_vote_e[s_vote_win].type, s_vote_e[s_vote_win].map);
        vote_use(s_vote_win);
    }
    /* the vote was the wait; 8 s stay for the map check */
    *since = now - (DWORD)(s_start_delay > 8 ? s_start_delay - 8 : 0) * 1000u;
    return 1;
}

static DWORD WINAPI srv_thread(void *arg)
{
    /* cur: the screen we believe is on top. The game only reports screens as they open, so after a B that closes
     * one, cur is set back to the screen under it by hand. prev: the one before cur. */
    LONG seen_seq = -1, cur = -1, prev = -1;
    /* The timers start from now, not 0: the tick count is the time since the PC started, and past 24.8 days of
     * uptime (LONG)(now - 0) is negative, so no press ever came due and the server sat on the intro and the title
     * (Unraid server up 33 days, 2026-12-08). */
    DWORD screen_since = GetTickCount(), last_press = screen_since, enough_since = 0, last_status = screen_since - 60001;
    int cursor = 0;            /* main menu: 0 Campaign, 1 Xbox Live, 2 Split Screen, 3 System Link, 4 Settings */
    int join_in = 0, join_wait = 0;   /* join=1: with players from other PCs; waiting for a game in the list */
    DWORD alone_t = 0, listed_t = 0;  /* listed_t: when the list last went from no game to a game */
    LONG listed_f = 0;                /* ...and the game frame then */
    int join_left = 0;                 /* the host went away (or never came): leaving the lobby */
    int matches = 0, ever_lobby = 0, on_boxes = 0;   /* on_boxes: on the four boxes (a bot's profile list may be over them) */
    /* the server's own profile (names above). The profile list starts on the profile the game remembers for pad 0
     * (data\Cache\preferences.dat); with none remembered (the frame moves the file aside when it remembers another one)
     * it starts on Create New Profile, whose A opens the name keyboard (167): then B and, next time, Down (pick) before
     * A takes the first saved profile, the server's (its folder 00005E7... comes first). The game remembers it from then
     * on. The main menu logs who signed in (2026-12-07 hpvictus). */
    int name_done = 0, pick = 0, ever_menu = 0;
    /* signed in as another profile (the list's order is not the folders' or the names': a bot's sorted first and a
     * "Default" sat after the server's, 2026-12-15 hpvictus): B back to the list and one Down more, up to 4 tries.
     * Once it signs in as itself the game remembers that in preferences.dat, and the next start opens the list on
     * it: A alone. (Deleting the server's checkpoint files made the game write a blank preferences.dat at boot, so
     * nothing was remembered: not done.) */
    int pick_used = 0, name_tries = 0, name_fixing = 0;
    DWORD name_fix_t = 0;
    uint32_t last_players = 0;
    /* bots make room for people (bot_limit): lobby_add while a bot joins from the lobby (its profile list is over it) */
    int lobby_add = 0, add_had = 0, add_fails = 0, bal_people = -1;
    DWORD lobby_add_t = 0, bal_t = screen_since, bal_since = 0;
    /* a match with nobody from another PC in it is ended (empty_*, below the screen walk) */
    DWORD empty_since = 0;
    int empty_ended = 0, empty_back = 0;
    (void)arg;
    {   /* no preferences.dat (the frame moved it aside, or a new install): the list starts on Create New Profile, so
         * go straight to Down, A instead of finding out through the name keyboard */
        char pf[MAX_PATH], nm[20];
        snprintf(pf, sizeof pf, "%s\\%s\\Cache\\preferences.dat", s_dir, h2_data_name());
        srv_profile_name_get(nm, sizeof nm);
        char was[20] = "";
        FILE *f;
        snprintf(pf, sizeof pf, "%s\\%s\\Cache\\server_list_start.txt", s_dir, h2_data_name());
        if ((f = fopen(pf, "rb")) != NULL) {       /* what the frame found in preferences.dat before the game started */
            if (!fgets(was, sizeof was, f)) was[0] = 0;
            fclose(f);
        }
        if (nm[0] && !was[0]) {
            /* no file, or the one the game makes at boot when there is none (no names in it): nothing remembered.
             * A profile new here: its main menu starts on Campaign (cursor 0) */
            pick = srv_list_pos(nm, NULL);
            srv_log("names: no remembered profile: the profile list starts on Create New Profile, so %d Down(s), then A\n", pick);
        } else if (nm[0] && was[0] && strcmp(was, nm)) {
            /* it remembers the server's profile by an old name (a rename): no profile has that name now, so the list
             * starts on Create New Profile too (2026-12-07 hpvictus); the main menu still remembers System Link */
            pick = srv_list_pos(nm, NULL); cursor = 3;
            srv_log("names: the game remembers \"%s\", not \"%s\": the profile list starts on Create New Profile, so %d Down(s), then A\n", was, nm, pick);
        } else if (nm[0] && was[0]) {
            /* a profile the game remembers has been here before: its main menu starts on the item it took last,
             * System Link (3 Downs from there wrapped round to Xbox Live, 2026-12-07 hpvictus). A wrong guess is
             * caught below by the screen that opens. */
            cursor = 3;
            srv_log("names: the game remembers \"%s\": the profile list starts on it, so A\n", nm);
        }
    }
    Sleep(3000);
    srv_log("server on: %d playlist entries, min_players %d, start_delay %d s, countdown %d s, host %s, bots %d\n",
            s_list_n, s_min_players, s_start_delay, s_countdown, s_host_default, s_bots);
    for (;;) {
        DWORD now = GetTickCount();
        LONG seq = g_h2_screen_seq;
        if (seq != seen_seq) {
            LONG id = g_h2_screen_id, before = g_h2_screen_prev;
            /* more than one since the last look (a busy PC, 2026-12-31: Available Games was there and gone, the lobby
             * after it was not known for System Link's, and the server sat in it with no map for good) */
            int missed = cur >= 0 && seq - seen_seq > 1;
            seen_seq = seq; screen_since = now;
            prev = missed ? before : cur; cur = id;
            srv_log("screen %ld (after %ld)\n", id, prev);
            if (id == 6 || id == 13 || id == 14) on_boxes = 0;   /* off the four boxes */
            /* A match is on, whoever started it: a countdown given up below (30 s in the lobby) that ended in a match
             * after all left it unmarked, so nothing pressed B after it, and the server stayed on its results for 32
             * hours, each player who joined told to wait (USA West Slayer, 2026-12-25). */
            if (id == 231 && ever_lobby && !s_join) {
                InterlockedExchange(&s_want_start, 0); InterlockedExchange(&s_start_done, 1);
            }
            if (prev == 6 && id != 30) {
                /* A on the wrong main menu item: which one it was tells where the cursor is */
                cursor = id == 20 ? 1 : id == 19 ? 4 : 0;
                srv_log("main menu: opened %ld instead of System Link: the cursor was on item %d\n", id, cursor);
            }
            if (id == 14 && prev == 30) {
                /* Split Screen's lobby (System Link's comes after Available Games): back to the main menu */
                srv_log("split screen lobby by mistake: backing out\n");
                press(0, B_B, 1500); press(0, B_B, 4000);
                cur = 6; prev = -1; cursor = 2; last_press = now + 9000; screen_since = now + 9000;
            } else if (id == 14 && s_join && !lobby_add) {
                /* join=1: in someone's lobby. The host sets the game up; this PC's own player is a bot with bots=4 */
                if (!ever_lobby) {
                    set_host(s_bots >= 4 ? "bot" : "off");
                }
                ever_lobby = 1;
            } else if (id == 14 && !lobby_add && !s_join && (prev == 13 || s_start_done || ever_lobby)) {
                /* System Link's lobby (first time, or back from a match): set up the next entry */
                if (s_start_done) {
                    snprintf(s_vote_last, sizeof s_vote_last, "%s", s_cur_map);
                    s_vote_win = -1;
                    s_voted = 0;
                    InterlockedExchange(&s_vote_st, s_vote_secs && s_after_at < 0 ? VOTE_WAIT : VOTE_NO);   /* not over a map picked by hand */
                    if (s_after_at >= 0) { s_list_at = s_after_at; InterlockedExchange(&s_after_at, -1); }
                    else s_list_at = next_usable(NULL);
                    matches++;
                }
                ever_lobby = 1;
                InterlockedExchange(&s_setup_done, 0); InterlockedExchange(&s_start_done, 0); InterlockedExchange(&s_start_t, 0);
                InterlockedExchange(&s_want_start, 0); InterlockedExchange(&s_want_setup, 1);
                enough_since = 0;
            }
        }
        InterlockedExchange(&s_in_lobby, cur == 14);
        s_cur_screen = cur; s_matches = matches;
        if (s_cmd_goto >= 0) {
            LONG want = InterlockedExchange(&s_cmd_goto, -1);
            vote_off("a map was chosen by hand");
            if (cur == 14 && ever_lobby && !s_start_done && !s_want_start) {
                /* in the lobby: set the chosen entry up now */
                s_list_at = want;
                s_voted = 0; s_vote_win = -1;
                InterlockedExchange(&s_setup_done, 0); InterlockedExchange(&s_want_setup, 1);
                enough_since = 0;
                srv_log("web: playlist entry %ld next\n", want + 1);
            } else {
                InterlockedExchange(&s_after_at, want);
                srv_log("web: playlist entry %ld after this match\n", want + 1);
            }
        }
        if (s_cmd_start) {
            InterlockedExchange(&s_cmd_start, 0);
            if (s_vote_st == VOTE_ON) { s_vote_end = now; srv_log("web: start now: the vote ends\n"); }
            else if (cur == 14 && s_setup_done && !s_want_start && lack_out(now)) InterlockedExchange(&s_cmd_start, 1);
            else if (cur == 14 && s_setup_done && !s_want_start) {
                srv_log("web: start now (%u player(s) in the lobby)\n", lobby_players());
                InterlockedExchange(&s_want_start, 1);
            }
        }
        web_moderate();
        if (lobby_add && (LONG)(now - lobby_add_t) > 3000 && !h2_bot_add_busy()) {
            /* the bot's profile list closed: the screen id stays on it (10), so back to the lobby by hand. The walk
             * stays off meanwhile: its A on the list (screen 10) reached the lobby and started a match (2026-12-08) */
            int have = (int)local_players() - 1;
            lobby_add = 0;
            if (have > add_had) add_fails = 0;
            else { add_fails++; srv_log("bots: the bot did not join (%d time(s); see " SRV_DIR_TXT "logs\\bot-*.log)\n", add_fails); }
            bal_t = now + (have > add_had ? 1000 : 30000);
            if (cur != 14) { cur = 14; prev = -1; screen_since = now; }
        }
        {   /* the Android relaunch hunt: when the movie flag (0x52BEA4) and handle (0x52BEA8) change */
            static uint32_t s_mv = 0xFFFFFFFF;
            uint32_t mv = (uint32_t)MEM8(0x52BEA4) | (MEM32(0x52BEA8) ? 2u : 0u);
            if (mv != s_mv) { srv_log("movie: flag %u handle %s (screen %d)\n", mv & 1, (mv & 2) ? "set" : "none", cur); s_mv = mv; }
        }
        if (!lobby_add && (LONG)(now - last_press) > 0 && (LONG)(now - screen_since) >= 0) {
            DWORD on = now - screen_since;
            switch (cur) {
            case 0:                                                                              /* boot: the intro */
                /* 0x52BEA4: the boot movie is playing; its skip (A or Start) relaunches the title (0x0021B2AC ->
                 * XLaunchNewImage, launch data type 1), which a slow PC (the Android tablet, 2026-12-10) reaches.
                 * On Linux the relaunch now keeps its launch data (kernel_bridge.c launch_handoff), so the next start
                 * goes on to the title. */
                if (on > 2000) { srv_log("boot: Start\n"); press(D_START, 0, 0); last_press = now + 2000; }
                break;
            case 5: case 9:                                                                      /* title */
                if (on > 1500) { press(D_START, 0, 0); last_press = now + 3000; }
                break;
            case 10:                                                                             /* remembered profile */
                /* opened from the four boxes, it is a bot's profile list (the add-bot below): when it closes the
                 * screen id stays 10, so carry on there; A here moved the game past the boxes (2026-12-07 hpvictus) */
                if (on_boxes) goto four_boxes;
                if (on > 1500) {
                    if (pick > 0) {
                        int k;
                        for (k = 0; k < pick && k < 12; k++) press(D_DOWN, 0, (DWORD)k * 1200);
                        press(0, B_A, (DWORD)k * 1200);
                        last_press = now + (DWORD)k * 1200 + 4000;
                        srv_log("names: profile list: %d down, then A\n", pick);
                        pick_used = pick;
                    } else { press(0, B_A, 0); last_press = now + 4000; }
                }
                break;
            case 20:                                                                             /* sign in to Live */
                if (prev == 6) {
                    /* A on Xbox Live by mistake: cancel */
                    if (on > 2000) {
                        press(0, B_B, 0);
                        cur = 6; prev = -1; screen_since = now + 3000; last_press = now + 3000;
                    }
                } else if (on > 1500) { press(0, B_A, 0); last_press = now + 4000; }            /* Don't Sign In */
                break;
            case 6:                                                                              /* main menu */
                if (on > 2500 && !name_done) {
                    char want[20], have[20], fold[MAX_PATH];
                    srv_profile_name_get(want, sizeof want);
                    wide_to_ascii(0x51DB4Cu, 16, have, sizeof have);
                    srv_udata(fold, sizeof fold);
                    strncat(fold, "\\" SRV_PROFILE, sizeof fold - strlen(fold) - 1);
                    name_done = 1; pick = 0;
                    if (want[0] && _stricmp(have, want) && GetFileAttributesA(fold) != INVALID_FILE_ATTRIBUTES) {
                        if (name_fixing && (LONG)(name_fix_t - screen_since) >= 0) {   /* the same main menu as the B: it stayed */
                            name_fixing = 0;            /* B left nothing: the main menu stayed */
                            srv_log("names: B did not leave the main menu: it plays as \"%s\" this time\n", have);
                        } else if (name_tries < 4) {
                            name_tries++;
                            {   /* after B and the sign-out the list opens on the profile it signed in with */
                                int cnt, from = srv_list_pos(have, &cnt), to = srv_list_pos(want, NULL);
                                pick = ((to - from) % cnt + cnt) % cnt;
                                if (!pick) pick = pick_used % 4 + 1;   /* the same place: the guess was off, try the next */
                            }
                            name_done = 0; name_fixing = 1; name_fix_t = now;
                            press(0, B_B, 0); last_press = now + 4000;
                            srv_log("names: signed in as \"%s\", not the server's profile \"%s\": B, then %d Down(s) (try %d)\n",
                                    have, want, pick, name_tries + 1);
                            break;
                        } else
                            srv_log("names: signed in as \"%s\", not the server's profile \"%s\": it plays as \"%s\" this time\n", have, want, have);
                    } else srv_log("names: signed in as \"%s\"\n", have);
                    if (name_done) name_fixing = 0;
                }
                if (on > (cursor == 3 ? 2500u : 4000u)) {
                    /* System Link is the 4th item. Not sooner: at 2.5 s the moves were dropped, and the first time
                     * after the skipped intro (screen 0 above) only the moves from 6.4 s on took (2026-12-07).
                     * Presses 1.2 s apart: closer ones were dropped (2026-12-07). */
                    int k, n = 3 - cursor;
                    DWORD t = 0;
                    ever_menu = 1;
                    for (k = 0; k < n && k < 4; k++, t += 1200) press(D_DOWN, 0, t);
                    for (k = 0; k < -n && k < 4; k++, t += 1200) press(D_UP, 0, t);
                    press(0, B_A, t + 800);
                    srv_log("main menu: cursor %d, %d move(s), then A\n", cursor, n);
                    cursor = 3;
                    last_press = now + t + 6000;
                }
                break;
            case 30:                                                                             /* 4 boxes */
            four_boxes:
                on_boxes = 1;
                if (on > 1500) {
                    /* the bots first: each extra pad joins with a bot profile (h2_bot.c add-bot, through
                     * data\addbot.txt), one at a time; then A continues */
                    /* one add at a time: the bot tries up to 8 places in its profile list (about 70 s at worst),
                     * so the next request waits until this one joined or ran out of time; 2 requests per bot */
                    /* the next bot is asked for as soon as one joins (h2_bot.c queues it until the last one has
                     * finished), and the walk goes on 4 s after the last one, once it has checked its profile */
                    static int tries, asked_have = -1;
                    static DWORD asked_t, all_t;
                    int want = s_bots > 3 ? 3 : s_bots, have = (int)local_players() - 1;
                    if (want > s_bot_limit - 1) want = s_bot_limit - 1;   /* the server's own player counts */
                    if (asked_have >= 0 && have == asked_have && now - asked_t < 75000) { last_press = now + 1000; break; }
                    if (MEM32(0x56B000) >= 1 && have < want && tries < want * 2) {
                        char ap[MAX_PATH];
                        FILE *af;
                        snprintf(ap, sizeof ap, "%s\\%s\\addbot.txt", s_dir, h2_data_name());
                        if ((af = fopen(ap, "w")) != NULL) { fprintf(af, "add %d\n", want); fclose(af); }
                        tries++;
                        asked_have = have; asked_t = now;
                        srv_log("bots: adding bot %d of %d (player %d)\n", have + 1, want, have + 2);
                        last_press = now + 1500;
                        break;
                    }
                    if (want && asked_have >= 0) {
                        if (!all_t) all_t = now + 4000;
                        if ((LONG)(now - all_t) < 0) { last_press = now + 500; break; }
                        /* a bot still trying places in its profile list: its Down/A presses would land in the
                         * lobby after this A, and a pad's A there started a match with nobody joined (2026-12-08,
                         * the Docker test: player 4 retried 10 s after the lobby opened). Wait for it, 90 s at most */
                        if (h2_bot_add_busy()) {
                            if ((LONG)(now - all_t) < 150000) { last_press = now + 500; break; }
                            h2_bot_add_cancel();
                            last_press = now + 1500;    /* let a press already held run out first */
                            break;
                        }
                    }
                    if (want && have < want) srv_log("bots: only %d of %d joined (see " SRV_DIR_TXT "logs\\bot-*.log)\n", have, want);
                    press(0, B_A, 0); last_press = now + 4000;
                    on_boxes = 0;
                }
                break;
            case 13:                                                                             /* Create New Game */
                /* join=1: A on an empty list is Create New Game, so a server started before its host sat in a lobby of
                 * its own for good (PR #82). Wait here until the list has a game. */
                if (join_left) {                                  /* first the bots again, who left with it */
                    if (on > 2000) { join_left = join_in = 0; press(0, B_B, 0); last_press = now + 4000; }
                    break;
                }
                if (s_join && !games_listed()) {
                    if (on > 3000 && !join_wait) { join_wait = 1; srv_log("join: no game listed yet: waiting for a host\n"); }
                    listed_t = 0;
                    break;
                }
                /* join=1: the search finds a game a moment before the menu's list shows it. Down at once did nothing
                 * then, and A was Create New Game (2026-12-29: both servers started together, the joining one sat in
                 * a lobby of its own). The game has to be listed for 3 s and 90 game frames first (the menu is drawn
                 * once a frame, so a slow PC waits longer); if A still makes a game, case 14 leaves it. */
                if (s_join && !listed_t) { listed_t = now | 1; listed_f = s_frames; }
                if (s_join && (now - listed_t < 3000 || s_frames - listed_f < 90)) break;
                if (on > 2000) {
                    /* join=1: the first game listed under Create New Game instead */
                    if (s_join) { press(D_DOWN, 0, 0); press(0, B_A, 1500); join_wait = 0; srv_log("join: Down, A (the first game listed)\n"); last_press = now + 15000; }
                    else { press(0, B_A, 0); last_press = now + 5000; }
                }
                break;
            case 14:
                listed_t = 0;                                     /* in a lobby: back at the list, the wait starts again (case 13) */
                if (s_join && lobby_players() > local_players()) {
                    if (!join_in)
                        srv_log("join: in the host's lobby (%u player(s)); my own player is %s\n", lobby_players(),
                                s_bots >= 4 ? "a bot" : "idle");
                    join_in = 1; join_left = 0; alone_t = now;
                } else if (s_join && on > 10000 && (!join_in || now - alone_t > 10000)) {   /* on: not the moment a match ends */
                    /* the host is gone and left this PC the lobby, or there never was one: A was Create New Game after
                     * all, and no host joins a joining server's game. Everyone here backs out of it (B takes out the
                     * player who pressed it; the last one is asked), and it waits at the list for a host again */
                    if (!join_left)
                        srv_log(join_in ? "join: the host is gone: leaving its lobby\n"
                                        : "join: this lobby has only this PC's players (A was Create New Game): "
                                          "leaving it\n");
                    join_left = 1;
                    if (local_players() > 1) {
                        int k;
                        for (k = 1; k < 4; k++) press_on(k, 0, B_B, (DWORD)(k - 1) * 1200);
                    } else press(0, B_B, 0);
                    last_press = now + 5000;
                }
                break;
            default:
                /* on the four boxes while a bot picks its profile: its list, the name keyboard (167) or a sign-out
                 * question; the screen id stays on the last one opened. B here left the boxes (2026-12-07 hpvictus) */
                if (on_boxes) goto four_boxes;
                /* "Sign out?" after B on the main menu (a wrong profile, above): Up to the sign-out choice, A */
                if (name_fixing && !ever_lobby && cur == 7 && on > 1500) {
                    press(D_UP, 0, 0); press(0, B_A, 1200); last_press = now + 5000;
                    srv_log("names: sign-out question: Up, A\n");
                    break;
                }
                /* the name keyboard from the profile list at the start: A was on Create New Profile (names above) */
                if (cur == 167 && !name_done && !ever_lobby && on > 2000) {
                    {   /* back on the list, on Create New Profile: the server's place in it */
                        char want[20];
                        srv_profile_name_get(want, sizeof want);
                        pick = srv_list_pos(want, NULL);
                    }
                    press(0, B_B, 0); last_press = now + 4000;
                    srv_log("names: Create New Profile was selected: back, then %d down\n", pick);
                    cur = 10; prev = -1; screen_since = now + 3000;
                    break;
                }
                if (join_left && cur == 7) {                       /* "leave this game lobby?" stands on Cancel */
                    if (on > 1500) { press(D_UP, 0, 0); press(0, B_A, 1200); last_press = now + 5000; }
                    break;
                }
                /* before the first lobby, a screen the walk opened by mistake: back out after 20 s */
                if (!ever_lobby && (on > 20000 || (prev == 6 && on > 2500))) {
                    press(0, B_B, 0); last_press = now + 5000;
                    srv_log("screen %ld: B\n", cur);
                    cur = prev; prev = -1; screen_since = now + 3000;
                }
                /* after a match: the carnage report (or any screen over the game): B takes the host back to
                 * the pregame lobby (2026-12-07 on Origin), which sets up the next playlist entry */
                else if (ever_lobby && (s_start_done || empty_back) && cur != 231 && on > 10000) {
                    press(0, B_B, 0); last_press = now + 6000;
                    srv_log("after the match: screen %ld, B to the lobby\n", cur);
                }
                /* join=1: the host takes everyone back to its lobby after a match (postgame 16 -> 14 in about 10 s);
                 * a screen that stays (the host went away: a message box) is closed, which leads back to the game
                 * list, and the walk joins again */
                else if (s_join && ever_lobby && cur != 231 && on > (cur == 16 ? 60000u : 20000u)) {
                    press(0, B_B, 0); last_press = now + 6000;
                    srv_log("join: screen %ld for a while: B\n", cur);
                }
                break;
            }
        }
        /* a countdown that never became a match (2026-12-11, Tower: the game cancelled it because a player lacked
         * Tombstone, or it refused to start): the lobby screen never changed, so nothing cleared the start and the
         * server sat in its lobby for good. Still in the lobby 20 s after the countdown should have ended: count the
         * players again and start again (the map check skips a map someone lacks). */
        if (cur == 14 && !s_join && ever_lobby && s_start_done && s_start_t &&
            now - (DWORD)s_start_t > (DWORD)(s_countdown + 20) * 1000u) {
            srv_log("start: still in the lobby %d s after the countdown: trying again\n", s_countdown + 20);
            InterlockedExchange(&s_start_t, 0);
            InterlockedExchange(&s_start_done, 0); InterlockedExchange(&s_want_start, 0);
            enough_since = 0; last_players = 0xFFFFFFFFu;
        }
        /* a match on a community map: whoever joins now without the map waits in the lobby and was told nothing until the
         * next one (2026-12-28), so it is offered to them all the time. The players in the match pay no attention. */
        if (cur == 231 && ever_lobby && !s_join) {
            static DWORD offered;
            if (now - offered >= 1000 && s_cur_leaf[0] && h2_maps_activity(s_cur_leaf, now) >= 0) {
                offered = now;
                h2_maps_need(s_cur_map, s_cur_leaf);
            }
        }
        if (cur == 14 && s_setup_done && !s_want_start) {
            uint32_t pl = lobby_players(), mine = session_mine(), others = pl > mine ? pl - mine : 0;
            int bot_wait = 0, count = bots_room(now, 0, &bot_wait);   /* the players who count for min_players */
            if (s_vote_st != VOTE_ON) lack_tell(now);
            wait_tell(now, count);
            if (pl != last_players) { srv_log("lobby: %u player(s), %u joined, %u on this PC\n", pl, others, mine); last_players = pl; }
            s_enough_at = enough_since ? (LONG)(enough_since + s_start_delay * 1000 - now) : -1;
            if (vote_tick(now, count, &enough_since)) s_enough_at = (LONG)(s_vote_end - now) + 8000;
            else if (count >= s_min_players) {
                if (!enough_since) { enough_since = now; srv_log("enough players: starting in %d s\n", s_start_delay); }
                else if ((LONG)(now - enough_since) >= s_start_delay * 1000 && !bot_wait && !lack_out(now)) InterlockedExchange(&s_want_start, 1);
            } else if (enough_since) { enough_since = 0; srv_log("not enough players any more: waiting\n"); }
        }
        /* a player in the lobby without this map (no Map Pack, 2026-12-08: the user asked for maps players don't
         * have to be skipped): the game won't start it for anyone, so on to the next entry everyone has. The maps a
         * player lacks are remembered while they stay (h2_server_web.inc), so the playlist goes round them. A map they
         * voted for stays while anybody has it (lack_out). */
        if (ever_lobby && cur == 14 && !lobby_add && s_setup_done && !s_want_start && !s_start_done && !map_download_wait(now) && map_check()) {
            int all_missing = 0, nx = next_usable(&all_missing);
            if (all_missing) srv_log("maps: no playlist map that everyone in the lobby has: staying on this one\n");
            else {
                s_voted = 0; s_vote_win = -1;
                s_list_at = nx;
                InterlockedExchange(&s_setup_done, 0); InterlockedExchange(&s_want_setup, 1);
                enough_since = 0;
            }
        }
        if (ever_lobby && cur == 14 && !lobby_add && s_setup_done && !s_want_start && !s_start_done &&
            (LONG)(now - bal_t) >= 0) {
            /* bots make room for people: with N people in the lobby the bots (pads 2-4) fill it up to bot_limit
             * players, the server's own player counted, and one seat always stays free for the next person (16 at
             * most). bots_room takes them out and back; here only those who never signed in join. */
            uint32_t pl = lobby_players(), mine = session_mine();
            int people = pl > mine ? (int)(pl - mine) : 0, have = (int)local_players() - 1;
            int want = s_bots > 3 ? 3 : s_bots, fit = s_bot_limit - 1 - people, seat = 16 - 2 - people;
            if (fit > seat) fit = seat;
            if (want > fit) want = fit;
            if (want < 0) want = 0;
            if (people != bal_people) { bal_people = people; bal_since = now; add_fails = 0; }
            if (pl && !h2_bot_add_busy()) {
                if (have < want && now - bal_since > 8000 && add_fails < 3) {
                    bot_cmd("lobbyadd %d", want);
                    srv_log("bots: %d %s in the lobby, bot limit %d: room for %d bot(s), bot %d joins\n", people,
                            people == 1 ? "person" : "people", s_bot_limit, want, have + 1);
                    lobby_add = 1; lobby_add_t = now; add_had = have;
                }
            }
        }
        if (cur == 231 && ever_lobby && !s_join) { int w; bots_room(now, 1, &w); }   /* people who join a match get a bot's place */
        /* no bots-only matches (2026-12-08): a match with nobody from another PC in it (everyone left, or a press
         * on the server's own PC started one with nobody joined: 01:57 on hpvictus) is ended after 30 s with the
         * host's End Game, and the server goes back to the lobby to wait for people (min_players starts the next) */
        /* testing only: H2_KEEP_EMPTY=1 in the environment lets bots play a match on their own */
        if (cur == 231 && ever_lobby && !s_join && !(getenv("H2_KEEP_EMPTY") && atoi(getenv("H2_KEEP_EMPTY")) == 1)) {
            if (lobby_players() > session_mine()) empty_since = 0;
            else if (!empty_since) {
                empty_since = now;
                if (!empty_ended) srv_log("match: nobody from another PC is in it: ending it in 30 s\n");
            } else if (!empty_ended && (LONG)(now - empty_since) >= 30000) {
                InterlockedExchange(&s_want_end, 1);
                empty_ended = empty_back = 1;
                srv_log("match: still nobody from another PC: ending it; the server waits in the lobby\n");
            }
        } else {
            empty_since = 0;
            empty_ended = 0;
            if (cur == 14) empty_back = 0;
        }
        if ((LONG)(now - last_status) > 60000) {
            last_status = now;
            srv_log("status: screen %ld, playlist %d/%d, matches %d, lobby players %u\n", cur, s_list_at % s_list_n + 1,
                    s_list_n, matches, lobby_players());
        }
        Sleep(100);
    }
}

void h2_server_init(void)
{
    static int done;
    if (done || !h2_server_on()) return;
    done = 1;
    log_init();
    InitializeCriticalSection(&s_list_cs);
    srv_ini_template();
    load_config();
    if (h2_server_headless()) FreeConsole();   /* a console build: the frame's terminal goes away (h2_server_ui.inc) */
    s_prev_filter = g_usb_gamepad_report_filter;
    g_usb_gamepad_report_filter = srv_filter;
    CreateThread(NULL, 0, srv_thread, NULL, 0, NULL);
    web_start();
    cmd_pipe_start();
}

/* ---- headless ([server] headless=1, the default with the server on) ----
 * The game process skips its draws (d3d11_backend.c asks h2_server_headless); the frame process (h2_frame.c) keeps
 * its window hidden and puts an icon in the notification area (h2_server_ui.inc): Open UI, Console, Quit. */
int h2_server_headless(void)
{
    static int v = -1;
    if (v < 0) v = h2_server_on() && GetPrivateProfileIntA("server", "headless", 1, s_ini) ? 1 : 0;
    return v;
}

#include "h2_server_web.inc"
#include "h2_server_ui.inc"   /* the tray icon, the console window and its commands */
