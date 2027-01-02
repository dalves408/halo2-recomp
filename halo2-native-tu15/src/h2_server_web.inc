/* h2_server_web.inc: the dedicated server's web page (dev, 2026-12-07). Included at the end of h2_server.c, so it
 * uses that file's state (playlist, screens, guest calls).
 *
 * data\server.ini [web]: enabled (1), port (8080), password. No password yet (a new headless server; the user,
 * 2026-12-15): the page still runs and its first visit asks for a new one (POST /api/setup, from this machine or a
 * private network address only), which is saved in server.ini; nothing else answers until then.
 * Reachable from the LAN. Login sets an HttpOnly SameSite=Strict cookie; every POST also needs the header X-H2: 1.
 * Five wrong passwords from one address lock it out for a minute, then 2, 4, 8 ... 60; 30 wrong from all addresses
 * within 10 minutes pause sign-in for 10 minutes (web_fail). Behind an HTTPS proxy on the same machine, the visitor's
 * address comes from X-Forwarded-For (serve).
 *
 * The page itself is data\webui\index.html. The API (JSON out, form-encoded in):
 *   POST /api/login password=        POST /api/logout
 *   POST /api/setup password=        the first password, only while there is none
 *   GET  /api/state                  status, lobby players, match players, playlist, bans
 *   GET  /api/tables                 maps and game types
 *   GET  /api/catalog                the game's option catalog (setting index, name, values), read in the lobby
 *   GET  /api/values?type=Slayer     a game type's own option values
 *   POST /api/playlist list=         playlist lines, "Type | Map | host | score=N | time=M | o<setting>=<value>"
 *   POST /api/weapons start= second= set= ban= replace=   the whole playlist's weapons (-1: the game type's own)
 *   POST /api/server                 min_players, start_delay, countdown, host
 *   POST /api/goto i=  /api/skip  /api/start  /api/end
 *   POST /api/kick slot=  /api/ban slot=  /api/unban i=  /api/lock on= /api/shuffle on= /api/even on= /api/vote secs= from=
 *   POST /api/say text=              a message on every player's screen (nvlink_say)
 *   GET  /api/log                    the last lines of data\logs\server.log
 *   GET  /api/stats?days=N           the server's history (h2_server_stats.inc), the last N days (0: all)
 *   GET  /api/debug                  raw session player records (dev)
 *
 * Game functions (TU15):
 *   sub_00065470  kick: ecx = session player index, returns al (retail 0x643F0, network_session_interface_ban_player:
 *                 boots the player's machine; the lobby's own kick)
 *   sub_001949AB  end the game for everyone (the host's pause menu End Game, sub_002396DC)
 *   sub_0023D46F  the game variant settings tag; sub_001A9D90 string: eax = string list, edi = id, push out (ret 4)
 * Session (MEM32(0x535F34)): player mask +0x111C, players +0x1120 (0x13C each: member +0xC, properties +0x18),
 * members +0x58 (0x10C each, identity = first 0x24 bytes). */
#include <winsock2.h>
#include <ws2tcpip.h>
#if !defined(_WIN32)
#include <ifaddrs.h>
#endif
#include <ntsecapi.h>
#include <time.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "advapi32.lib")

void sub_00065470(void);
void sub_001949AB(void);
void sub_0023D46F(void);
void sub_001A9D90(void);

/* ---- growing string ---- */
typedef struct { char *p; size_t n, cap; } Sb;
static void sb_add(Sb *b, const char *s, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap : 4096;
        char *q;
        while (c < b->n + n + 1) c *= 2;
        q = (char *)realloc(b->p, c);
        if (!q) return;
        b->p = q; b->cap = c;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}
static void sb_s(Sb *b, const char *s) { sb_add(b, s, strlen(s)); }
static void sb_f(Sb *b, const char *fmt, ...)
{
    char tmp[2048];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0) sb_add(b, tmp, n < (int)sizeof tmp ? (size_t)n : sizeof tmp - 1);
}
static void sb_j(Sb *b, const char *s)   /* a JSON string */
{
    sb_add(b, "\"", 1);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { char e[2] = { '\\', (char)c }; sb_add(b, e, 2); }
        else if (c < 32) sb_f(b, "\\u%04x", c);
        else sb_add(b, s, 1);
    }
    sb_add(b, "\"", 1);
}
static void sb_free(Sb *b) { free(b->p); b->p = NULL; b->n = b->cap = 0; }

/* guest wide string -> UTF-8 */
static void wide_to_utf8(uint32_t a, int max, char *out, int outn)
{
    /* the game's text is UTF-16; encoded here rather than through wchar_t + WideCharToMultiByte, because wchar_t is
     * 4 bytes on Linux and the shim read the names as one letter (2026-12-08, Docker test) */
    uint16_t w[128];
    int i, n = 0;
    if (max > 127) max = 127;
    int o = 0;
    for (i = 0; i < max; i++) {
        uint16_t ch = MEM16(a + i * 2);
        if (!ch) break;
        if (ch >= 32 && ch != 0x7F && (ch < 0xE000 || ch > 0xF8FF)) w[o++] = ch;   /* no control or private glyphs */
    }
    while (o > 0 && (w[o - 1] == L' ' || w[o - 1] == 0xA0 || w[o - 1] == 0x3000)) o--;
    for (i = 0; i < o; i++) {
        uint32_t c = w[i];
        char b[4];
        int k;
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < o && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF)
            c = 0x10000 + ((c - 0xD800) << 10) + (w[++i] - 0xDC00);
        else if (c >= 0xD800 && c <= 0xDFFF) c = 0xFFFD;
        if (c < 0x80) { b[0] = (char)c; k = 1; }
        else if (c < 0x800) { b[0] = (char)(0xC0 | (c >> 6)); b[1] = (char)(0x80 | (c & 0x3F)); k = 2; }
        else if (c < 0x10000) { b[0] = (char)(0xE0 | (c >> 12)); b[1] = (char)(0x80 | ((c >> 6) & 0x3F)); b[2] = (char)(0x80 | (c & 0x3F)); k = 3; }
        else { b[0] = (char)(0xF0 | (c >> 18)); b[1] = (char)(0x80 | ((c >> 12) & 0x3F)); b[2] = (char)(0x80 | ((c >> 6) & 0x3F)); b[3] = (char)(0x80 | (c & 0x3F)); k = 4; }
        if (n + k >= outn) break;
        memcpy(out + n, b, k); n += k;
    }
    if (outn > 0) out[n < outn ? n : outn - 1] = 0;
}

/* ---- settings ---- */
static int s_web_on, s_web_port = 8080, s_web_thread_up;   /* s_web_thread_up: the listener runs (h2_server_web_set_password) */
static char s_web_pw[128];

/* ---- moderation state ---- */
#define WEB_MAX_BANS 256
typedef struct { char name[48], id[80]; } WebBan;
static WebBan s_bans[WEB_MAX_BANS];
static int s_ban_n;
static CRITICAL_SECTION s_mod_cs;
static volatile LONG s_locked;
static char s_lock_ids[16][80];
static int s_lock_n;
static volatile LONG s_kick_mask;   /* session player slots to kick (game thread) */
static volatile LONG s_mod_ready;

/* ---- lobby players (session) ---- */
typedef struct { int slot, member, self; char name[48], id[80]; } WebLobbyPlayer;
static int lobby_list(WebLobbyPlayer *out, int max)
{
    uint32_t s = MEM32(0x535F34), mask, self_member;
    int i, n = 0;
    if (!s || !MEM32(s + 0x741C)) return 0;
    mask = MEM32(s + 0x111C);
    self_member = MEM32(s + 0x50);
    for (i = 0; i < 16 && n < max; i++) {
        uint32_t p, member, m, k;
        int o = 0;
        if (!(mask & (1u << i))) continue;
        p = s + 0x1120 + i * 0x13C;
        member = MEM32(p + 0xC);
        out[n].slot = i;
        out[n].member = (int)member;
        out[n].self = member == self_member;
        wide_to_utf8(p + 0x18, 16, out[n].name, sizeof out[n].name);
        out[n].id[0] = 0;
        if (member < 16) {
            m = s + 0x58 + member * 0x10C;
            for (k = 0; k < 0x24 && o < 76; k++) o += snprintf(out[n].id + o, sizeof out[n].id - o, "%02X", MEM8(m + k));
        }
        n++;
    }
    return n;
}

static DWORD WINAPI web_restart_thread(void *arg);   /* Restart Server: below */
static void bans_path(char *p, int n) { snprintf(p, n, "%s\\%s\\server_bans.txt", s_dir, h2_data_name()); }
static void bans_load(void)
{
    char p[MAX_PATH], line[256];
    FILE *f;
    bans_path(p, sizeof p);
    s_ban_n = 0;
    if ((f = fopen(p, "r")) == NULL) return;
    while (fgets(line, sizeof line, f) && s_ban_n < WEB_MAX_BANS) {
        char *tab = strchr(line, '\t');
        trim(line);
        if (!line[0] || line[0] == ';') continue;
        tab = strchr(line, '\t');
        if (tab) *tab++ = 0;
        snprintf(s_bans[s_ban_n].name, sizeof s_bans[s_ban_n].name, "%s", line);
        snprintf(s_bans[s_ban_n].id, sizeof s_bans[s_ban_n].id, "%s", tab ? tab : "");
        trim(s_bans[s_ban_n].name); trim(s_bans[s_ban_n].id);
        s_ban_n++;
    }
    fclose(f);
}
static void bans_save(void)
{
    char p[MAX_PATH];
    FILE *f;
    int i;
    bans_path(p, sizeof p);
    if ((f = fopen(p, "w")) == NULL) return;
    fputs("; banned players: name <tab> machine id (either one matches). Edited by the server's web page.\n", f);
    for (i = 0; i < s_ban_n; i++) fprintf(f, "%s\t%s\n", s_bans[i].name, s_bans[i].id);
    fclose(f);
}
static int is_banned(const WebLobbyPlayer *pl)
{
    int i;
    for (i = 0; i < s_ban_n; i++) {
        if (s_bans[i].id[0] && pl->id[0] && !strcmp(s_bans[i].id, pl->id)) return 1;
        if (s_bans[i].name[0] && pl->name[0] && !_stricmp(s_bans[i].name, pl->name)) return 1;
    }
    return 0;
}

/* menu thread, every 100 ms: kick banned players, and anyone new while the lobby is locked */
static void web_moderate(void)
{
    static DWORD last, warned[16];
    WebLobbyPlayer pl[16];
    int n, i, k;
    DWORD now = GetTickCount();
    if (!s_mod_ready || now - last < 1000) return;
    last = now;
    n = lobby_list(pl, 16);
    EnterCriticalSection(&s_mod_cs);
    for (i = 0; i < n; i++) {
        const char *why = NULL;
        if (pl[i].self) continue;
        if (is_banned(&pl[i])) why = "banned";
        else if (s_locked) {
            for (k = 0; k < s_lock_n; k++) if (!strcmp(s_lock_ids[k], pl[i].id)) break;
            if (k == s_lock_n) why = "the lobby is locked";
        }
        if (why) {
            InterlockedOr(&s_kick_mask, 1 << pl[i].slot);
            if (now - warned[pl[i].slot] > 10000) {
                warned[pl[i].slot] = now;
                srv_log("moderation: kicking %s (%s)\n", pl[i].name[0] ? pl[i].name : "?", why);
            }
        }
    }
    LeaveCriticalSection(&s_mod_cs);
}

/* ---- maps a lobby player doesn't have ----
 * Each machine in the session reports its status for the lobby's map: member +0x88 (members +0x58, 0x10C each),
 * 3 = has it (+0x8C = 100), 1 = doesn't (+0x8C = 0) (2026-12-08 WSL: a client without the Map Pack on Sanctuary
 * = 1, on Lockout = 3; Start Game was refused on Sanctuary). The game's own data, so it works for every client
 * (recomp, xemu, Xbox). Held 3 s (the status changes a moment after the map does), then remembered by the
 * player's identity for as long as they stay in the lobby; the playlist skips the maps someone there lacks; a map the
 * players voted for stays (h2_server.c lack_out). */
#define MISS_MAX 32
#define MISS_MAPS 32
typedef struct { char id[80], name[48]; char map[MISS_MAPS][32]; int n; } WebMiss;
static WebMiss s_miss[MISS_MAX];
static int s_miss_n;                                   /* s_mod_cs */
static const char *const s_pack_maps[] = { "Containment", "Warlock", "Sanctuary", "Turf", "Backwash", "Elongation",
                                           "Gemini", "Relic", "Terminal", "Desolation", "Tombstone",
                                           "Uplift", "District" };   /* these two from the Vista disc */
static int is_pack_map(const char *nm)
{
    int i;
    for (i = 0; i < (int)(sizeof s_pack_maps / sizeof s_pack_maps[0]); i++) if (!_stricmp(nm, s_pack_maps[i])) return 1;
    return 0;
}
static WebMiss *miss_of(const char *id)
{
    int i;
    for (i = 0; i < s_miss_n; i++) if (!strcmp(s_miss[i].id, id)) return &s_miss[i];
    return NULL;
}
static int miss_has(const WebMiss *m, const char *map)
{
    int k;
    for (k = 0; m && k < m->n; k++) if (!_stricmp(m->map[k], map)) return 1;
    return 0;
}
/* drop the records of players who have left (only when the table is full: a player who steps out and back keeps
 * theirs) */
static void miss_prune(const WebLobbyPlayer *pl, int n)
{
    int i, k;
    for (i = 0; i < s_miss_n;) {
        for (k = 0; k < n; k++) if (!pl[k].self && !strcmp(pl[k].id, s_miss[i].id)) break;
        if (k == n) s_miss[i] = s_miss[--s_miss_n];
        else i++;
    }
}
/* menu thread, in the lobby with a map set: 1 when a player was found without it (just now), and for a voted map nobody there has it */
static int map_missing(const char *want, const WebLobbyPlayer *pl, int n, int nobody);
static int map_check(void)
{
    static DWORD since[16];
    WebLobbyPlayer pl[16];
    uint32_t s = MEM32(0x535F34);
    DWORD now = GetTickCount();
    char cur[64];
    int n, i, hit = 0;
    EnterCriticalSection(&s_list_cs);
    snprintf(cur, sizeof cur, "%s", s_cur_map);
    LeaveCriticalSection(&s_list_cs);
    if (!cur[0] || !s || !s_mod_ready || now - s_setup_t < 3000) { memset(since, 0, sizeof since); return 0; }
    n = lobby_list(pl, 16);
    for (i = 0; i < n; i++) {
        uint32_t st;
        WebMiss *m;
        if (pl[i].self || pl[i].member < 0 || pl[i].member >= 16 || !pl[i].id[0]) continue;
        st = MEM32(s + 0x58 + (uint32_t)pl[i].member * 0x10C + 0x88);
        if (st != 1) { since[pl[i].slot] = 0; continue; }
        if (!since[pl[i].slot]) { since[pl[i].slot] = now; continue; }
        if (now - since[pl[i].slot] < 3000) continue;
        since[pl[i].slot] = 0;
        EnterCriticalSection(&s_mod_cs);
        if (!(m = miss_of(pl[i].id))) {
            if (s_miss_n == MISS_MAX) miss_prune(pl, n);
            if (s_miss_n == MISS_MAX) s_miss_n--;      /* still full: the last one makes room */
            m = &s_miss[s_miss_n++];
            memset(m, 0, sizeof *m);
            snprintf(m->id, sizeof m->id, "%s", pl[i].id);
        }
        snprintf(m->name, sizeof m->name, "%s", pl[i].name);
        if (!miss_has(m, cur) && m->n < MISS_MAPS) {
            snprintf(m->map[m->n++], sizeof m->map[0], "%s", cur);
            srv_log("maps: %s doesn't have %s%s\n", pl[i].name[0] ? pl[i].name : "a player",
                    cur, is_pack_map(cur) ? " (Map Pack)" : "");
            hit = 1;
        }
        LeaveCriticalSection(&s_mod_cs);
    }
    return hit && map_missing(cur, pl, n, s_vote_win >= 0);     /* a voted map stays while anybody has it */
}
/* menu thread: how many players' games can't tell yet whether they have the map (0, or 2 = to be
 * loaded: a game started a moment ago said 2 for a map it didn't have until a countdown had failed, 2026-12-28) */
static int map_loading(void)
{
    WebLobbyPlayer pl[16];
    uint32_t s = MEM32(0x535F34), st;
    int k = lobby_list(pl, 16), i, c = 0;
    for (i = 0; s && i < k; i++) {
        if (pl[i].self || pl[i].member < 0 || pl[i].member >= 16 || pl[i].member == (int)MEM32(s + 0x50)) continue;
        st = MEM32(s + 0x58 + (uint32_t)pl[i].member * 0x10C + 0x88);
        c += st == 0 || st == 2;
    }
    return c;
}
/* menu thread: how many players in the lobby don't have the map that is set up, by the game's own status (above); their
 * names; kick: out with them. *known = 0 while a status is not in yet; *all: none of them has it. */
static int map_lacking(char *who, size_t n, int *known, int *all, int kick)
{
    WebLobbyPlayer pl[16];
    uint32_t s = MEM32(0x535F34), st;
    int k = lobby_list(pl, 16), i, c = 0, people = 0;
    who[0] = 0;
    *known = GetTickCount() - s_setup_t >= 4000;
    for (i = 0; s && i < k; i++) {
        if (pl[i].self || pl[i].member < 0 || pl[i].member >= 16) continue;
        if (pl[i].member == (int)MEM32(s + 0x50)) continue;     /* this machine's bots */
        people++;
        st = MEM32(s + 0x58 + (uint32_t)pl[i].member * 0x10C + 0x88);
        if (st != 1) continue;
        c++;
        if (strlen(who) + 60 < n) snprintf(who + strlen(who), n - strlen(who), "%s%s", who[0] ? ", " : "", pl[i].name[0] ? pl[i].name : "a player");
        if (kick) InterlockedOr(&s_kick_mask, 1 << pl[i].slot);
    }
    *all = people && c == people;
    return c;
}
/* is it a map somebody in the lobby lacks (nobody = 0) or nobody there has (nobody = 1), as far as map_check has seen */
static int map_missing(const char *want, const WebLobbyPlayer *pl, int n, int nobody)
{
    char nm[64];
    int k, r = 0;
    if (find_map(want, nm, sizeof nm) < 0) snprintf(nm, sizeof nm, "%s", want);
    EnterCriticalSection(&s_mod_cs);
    for (k = 0; k < n; k++) {
        if (pl[k].self || pl[k].member == (int)MEM32(MEM32(0x535F34) + 0x50)) continue;
        r = miss_has(miss_of(pl[k].id), nm);
        if (r != nobody) break;             /* nobody: one who has it settles it; else one who lacks it */
    }
    LeaveCriticalSection(&s_mod_cs);
    return r;
}
static int entry_missing(int i, const WebLobbyPlayer *pl, int n)
{
    char want[48];
    EnterCriticalSection(&s_list_cs);
    snprintf(want, sizeof want, "%s", s_list[i % s_list_n].map);
    LeaveCriticalSection(&s_list_cs);
    return map_missing(want, pl, n, 0);
}
/* the entry to play after the current one, going round maps someone in the lobby lacks (shuffle order kept);
 * none: the plain next one, and *all_missing = 1 */
static int next_usable(int *all_missing)
{
    WebLobbyPlayer pl[16];
    int n = s_mod_ready ? lobby_list(pl, 16) : 0, save = s_list_at, k, first = -1, cand;
    if (all_missing) *all_missing = 0;
    if (s_list_n < 1) return s_list_at + 1;
    for (k = 0; k < s_list_n; k++) {
        cand = srv_next_entry();
        if (first < 0) first = cand;
        if (!entry_missing(cand, pl, n)) { s_list_at = save; return cand; }
        srv_log("playlist %d/%d: %s skipped: someone in the lobby doesn't have it\n", cand % s_list_n + 1, s_list_n, s_list[cand % s_list_n].map);
        s_list_at = cand;
    }
    s_list_at = save;
    if (all_missing) *all_missing = 1;
    return first;
}

/* is it in the comma-separated list? */
static int in_names(const char *list, const char *nm)
{
    size_t n = strlen(nm);
    while (*list) {
        const char *e;
        size_t l;
        while (*list == ' ' || *list == ',') list++;
        for (e = list; *e && *e != ','; e++) ;
        for (l = (size_t)(e - list); l && list[l - 1] == ' '; l--) ;
        if (l == n && !_strnicmp(list, nm, n)) return 1;
        list = e;
    }
    return 0;
}
/* The choices: up to three with different maps, not the one just played, none this server lacks, or nobody in the lobby has.
 * [server] vote_from: playlist = its entries; any = any map with any game type; teams = any map with any team game type; else game types: any map with one of them. */
static int vote_pick(void)
{
    WebLobbyPlayer pl[16];
    char type[H2_VOTE_MAX][48], map[H2_VOTE_MAX][48], leaf[H2_VOTE_MAX][48], from[sizeof s_vote_from], nm[64];
    int ord[200], n = 0, i, k, m = 0, np = lobby_list(pl, 16), any, teams, nt = 0;
    uint32_t t = 0, e = 0, ty = MEM32(0x52D4A4), ntab = 0, types[200];
    SrvEntry c;
    EnterCriticalSection(&s_list_cs);
    snprintf(from, sizeof from, "%s", s_vote_from);
    LeaveCriticalSection(&s_list_cs);
    any = !_stricmp(from, "any"); teams = !_stricmp(from, "teams");
    if (_stricmp(from, "playlist") && ty && (ntab = MEM32(ty)) <= 200)
        for (i = 0; i < (int)ntab; i++) {
            uint32_t a = ty + 4 + (uint32_t)i * 0x1E4 + 8;
            wide_to_ascii(a, 32, nm, sizeof nm);
            if (nm[0] && strlen(nm) < sizeof c.type && (teams ? MEM32(a + 0x44) & 1 : any || in_names(from, nm))) types[nt++] = a;
        }
    if (nt && (t = MEM32(0x4ECC1C)) != 0 && (t = MEM32(t + 0x17C)) != 0 && MEM32(t + 0x10) <= 200) { n = (int)MEM32(t + 0x10); e = MEM32(t + 0x14); }
    if (!e) {
        if (_stricmp(from, "playlist")) srv_log("vote: none of the game types in vote_from is known here: from the playlist instead\n");
        nt = 0; n = s_list_n;
    }
    for (i = 0; i < n; i++) ord[i] = i;
    for (i = n - 1; i > 0; i--) { int j = (int)(srv_rand() % (unsigned)(i + 1)), x = ord[i]; ord[i] = ord[j]; ord[j] = x; }
    for (i = 0; i < n && m < H2_VOTE_MAX; i++) {
        if (nt) {
            uint32_t a = e + (uint32_t)ord[i] * 0xC64;
            if ((int)MEM32(a) < 0) continue;
            memset(&c, 0, sizeof c);
            wide_to_ascii(a + 8, 32, nm, sizeof nm);
            snprintf(c.map, sizeof c.map, "%.47s", nm);
            for (int t2 = 0; t2 < 8; t2++) {            /* another game type on each card, when there are some */
                wide_to_ascii(types[srv_rand() % (unsigned)nt], 32, nm, sizeof nm);
                snprintf(c.type, sizeof c.type, "%.47s", nm);
                for (k = 0; k < m; k++) if (!_stricmp(type[k], c.type)) break;
                if (k == m) break;
            }
            snprintf(c.host, sizeof c.host, "%s", s_host_default);
            c.score = s_score_default; c.minutes = s_minutes_default;
        } else {
            EnterCriticalSection(&s_list_cs);
            c = s_list[ord[i] % s_list_n];
            LeaveCriticalSection(&s_list_cs);
        }
        if (find_map(c.map, nm, sizeof nm) < 0) continue;       /* nm: the game's own name for it */
        for (k = 0; k < m; k++) if (!_stricmp(map[k], nm)) break;
        if (k < m || !_stricmp(nm, s_vote_last) || map_missing(c.map, pl, np, 1)) continue;
        snprintf(type[m], sizeof type[m], "%s", c.type);
        snprintf(map[m], sizeof map[m], "%.47s", nm);
        map_file(nm, leaf[m], sizeof leaf[m]);
        s_vote_at[m] = nt ? -1 : ord[i];
        s_vote_e[m++] = c;
    }
    if (m < 2) return 0;
    h2_vote_open(m, type, map, leaf);
    for (i = 0; i < m; i++) srv_log("vote: %d: %s on %s\n", i + 1, type[i], map[i]);
    return m;
}
/* ---- moderation and settings, shared by the web page and the console (who = "web" / "console") ---- */
/* kick (ban = 0) or ban + kick session player slot; NULL on success, else why not */
static const char *mod_kick(int slot, int ban, const char *who, char *name_out, int name_n)
{
    WebLobbyPlayer pl[16];
    int n = lobby_list(pl, 16), i;
    for (i = 0; i < n; i++) if (pl[i].slot == slot) break;
    if (i == n) return "no such player";
    if (pl[i].self) return "that is the server itself";
    if (name_out) snprintf(name_out, name_n, "%s", pl[i].name);
    if (ban) {
        EnterCriticalSection(&s_mod_cs);
        if (s_ban_n < WEB_MAX_BANS) {
            snprintf(s_bans[s_ban_n].name, sizeof s_bans[s_ban_n].name, "%s", pl[i].name);
            snprintf(s_bans[s_ban_n].id, sizeof s_bans[s_ban_n].id, "%s", pl[i].id);
            s_ban_n++;
            bans_save();
        }
        LeaveCriticalSection(&s_mod_cs);
        srv_log("%s: banned %s\n", who, pl[i].name);
    } else srv_log("%s: kick %s\n", who, pl[i].name);
    InterlockedOr(&s_kick_mask, 1 << slot);
    return NULL;
}
static int mod_unban(int i, const char *who)
{
    int ok = 0;
    EnterCriticalSection(&s_mod_cs);
    if (i >= 0 && i < s_ban_n) {
        srv_log("%s: unbanned %s\n", who, s_bans[i].name);
        memmove(&s_bans[i], &s_bans[i + 1], (s_ban_n - i - 1) * sizeof s_bans[0]);
        s_ban_n--;
        bans_save();
        ok = 1;
    }
    LeaveCriticalSection(&s_mod_cs);
    return ok;
}
static void mod_lock(int on, const char *who)
{
    EnterCriticalSection(&s_mod_cs);
    if (on) {
        WebLobbyPlayer pl[16];
        int n = lobby_list(pl, 16), i;
        s_lock_n = 0;
        for (i = 0; i < n && s_lock_n < 16; i++) snprintf(s_lock_ids[s_lock_n++], sizeof s_lock_ids[0], "%s", pl[i].id);
    }
    InterlockedExchange(&s_locked, on ? 1 : 0);
    LeaveCriticalSection(&s_mod_cs);
    srv_log("%s: lobby %s\n", who, on ? "locked (new players are kicked)" : "open");
}
/* any value < -1000 keeps the current one; host NULL keeps it */
/* bots on this PC (0-4): saved now; the extra players join at the next start, on the Choose Profile screen */
static void srv_set_bots(int n, const char *who)
{
    char v[8];
    if (n < 0) n = 0;
    if (n > 4) n = 4;
    s_bots = n;
    snprintf(v, sizeof v, "%d", n);
    WritePrivateProfileStringA("server", "bots", v, s_ini);
    srv_log("%s: bots %d (bots join or leave in the lobby, between matches; 4 = the server's own player too, from the next match)\n", who, n);
}
/* bots fill the lobby up to this many players (2-16), and leave to make room for people */
static void srv_set_bot_limit(int n, const char *who)
{
    char v[8];
    if (n < 2) n = 2;
    if (n > 16) n = 16;
    s_bot_limit = n;
    snprintf(v, sizeof v, "%d", n);
    WritePrivateProfileStringA("server", "bot_limit", v, s_ini);
    srv_log("%s: bot limit %d (bots never fill the lobby past %d players and leave to make room for people)\n", who, n, n);
}
/* the bots' difficulty (h2_bot.c): auto, a level, mixed or a list; saved to [server] bot_difficulty and the shared file
 * (H2_BOT_DIFFICULTY_FILE). Bots in a match draw their level again at once. NULL, or what is wrong with it */
static const char *srv_set_bot_difficulty(const char *v, const char *who)
{
    char words[64];
    int mask = h2_bot_difficulty_parse(v);
    if (!mask && _stricmp(v, "auto")) return "not a difficulty: auto, easy, normal, heroic, legendary, mythic, mixed, or levels with commas between";
    h2_bot_difficulty_set(mask);
    h2_bot_difficulty_text(mask, words, sizeof words);
    s_ini_diff = mask;
    WritePrivateProfileStringA("server", "bot_difficulty", words, s_ini);
    srv_log("%s: bot difficulty %s (the bots in a match draw their level again now)\n", who, words);
    if (mask) srv_log(SRV_DIFF_NOTE "\n");
    return NULL;
}
/* even teams on/off (h2_server.c, even_tick), saved to [server] even_teams */
static void srv_set_even(int on, const char *who)
{
    on = on ? 1 : 0;
    if (on == s_even_teams) return;
    s_even_teams = on;
    WritePrivateProfileStringA("server", "even_teams", on ? "1" : "0", s_ini);
    srv_log("%s: even teams %s\n", who, on ? "on: in team games who joins goes to the smaller team" : "off: players pick their own team");
}
/* the bots count for min_players or not (h2_server.c, bots_room), saved to [server] min_with_bots */
static void srv_set_min_bots(int on, const char *who)
{
    on = on ? 1 : 0;
    if (on == s_min_with_bots) return;
    s_min_with_bots = on;
    WritePrivateProfileStringA("server", "min_with_bots", on ? "1" : "0", s_ini);
    srv_log("%s: bots %s for the players needed to start\n", who, on ? "count" : "do not count");
}
/* playlist shuffle on/off (from the next match on), saved to [server] shuffle */
static void srv_set_shuffle(int on, const char *who)
{
    on = on ? 1 : 0;
    if (on == s_shuffle) return;
    s_shuffle = on; s_order_n = 0;
    WritePrivateProfileStringA("server", "shuffle", on ? "1" : "0", s_ini);
    srv_log("%s: playlist shuffle %s\n", who, on ? "on: random order from the next match, every entry once before a new order"
                                                 : "off: top to bottom from the next match");
}
/* the map vote after a match: seconds, 0 off, and what it offers (NULL: as it is); saved to [server] vote, vote_from */
static void srv_set_vote(int secs, const char *from, const char *who)
{
    char v[16];
    secs = vote_clamp(secs);
    if (secs != s_vote_secs) {
        s_vote_secs = secs;
        snprintf(v, sizeof v, "%d", secs);
        WritePrivateProfileStringA("server", "vote", v, s_ini);
        if (secs) srv_log("%s: map vote on, %d s after each match\n", who, secs);
        else srv_log("%s: map vote off\n", who);
    }
    if (from && strcmp(from, s_vote_from)) {
        EnterCriticalSection(&s_list_cs);
        vote_from_set(from);
        LeaveCriticalSection(&s_list_cs);
        WritePrivateProfileStringA("server", "vote_from", s_vote_from, s_ini);
        srv_log("%s: the map vote offers: %s\n", who, !_stricmp(s_vote_from, "playlist") ? "entries of the playlist"
                : !_stricmp(s_vote_from, "any") ? "any map, any game type"
                : !_stricmp(s_vote_from, "teams") ? "any map, any team game type" : s_vote_from);
    }
}
/* the whole playlist's weapons (-1: the game type's own); saved to [server], used from the next match on */
static void srv_set_weapons(int start, int second, int set, const char *ban, const char *replace, const char *who)
{
    char t[400];
    s_def_start = weap_start_name(start)[0] ? start : -1;
    s_def_second = weap_start_name(second)[0] ? second : -1;
    s_def_set = set >= 0 && set < N_WSET && s_wset[set] ? set : -1;
    s_def_ban = weap_ban(ban);
    WritePrivateProfileStringA("server", "start_weapon", weap_start_name(s_def_start), s_ini);
    WritePrivateProfileStringA("server", "second_weapon", weap_start_name(s_def_second), s_ini);
    WritePrivateProfileStringA("server", "map_weapons", s_def_set >= 0 ? s_wset[s_def_set] : "", s_ini);
    weap_ban_text(s_def_ban, t, sizeof t);
    WritePrivateProfileStringA("server", "ban_weapons", t, s_ini);
    if (replace[0]) { ban_replace_set(replace); WritePrivateProfileStringA("server", "ban_replace", ban_replace_name(), s_ini); }
    srv_log("%s: weapons for the playlist: start %s, second %s, on the map %s, banned: %s (in their place: %s)\n", who,
            s_def_start >= 0 ? weap_start_name(s_def_start) : "the game type's own", s_def_second >= 0 ? weap_start_name(s_def_second) : "the game type's own",
            s_def_set >= 0 ? s_wset[s_def_set] : "the game type's own", t[0] ? t : "none", ban_replace_name());
}
static void srv_settings(int mp, int sd, int cd, const char *host, const char *who)
{
    char v[32];
    if (mp < -1000) mp = s_min_players; if (sd < -1000) sd = s_start_delay; if (cd < -1000) cd = s_countdown;
    if (mp < 1) mp = 1; if (mp > 15) mp = 15;
    if (sd < 0) sd = 0; if (sd > 600) sd = 600;
    if (cd < 3) cd = 3; if (cd > 60) cd = 60;
    s_min_players = mp; s_start_delay = sd; s_countdown = cd;
    snprintf(v, sizeof v, "%d", mp); WritePrivateProfileStringA("server", "min_players", v, s_ini);
    snprintf(v, sizeof v, "%d", sd); WritePrivateProfileStringA("server", "start_delay", v, s_ini);
    snprintf(v, sizeof v, "%d", cd); WritePrivateProfileStringA("server", "countdown", v, s_ini);
    if (host && (!_stricmp(host, "spectator") || !_stricmp(host, "bot"))) {
        snprintf(s_host_default, sizeof s_host_default, "%s", host);
        _strlwr(s_host_default);
        WritePrivateProfileStringA("server", "host", s_host_default, s_ini);
    }
    srv_log("%s: server settings: min_players %d, start_delay %d s, countdown %d s, host %s\n", who, mp, sd, cd, s_host_default);
}

/* ---- the game thread's part ---- */
enum { JOB_NONE, JOB_CATALOG, JOB_VALUES };
static volatile LONG s_job;
static char s_job_type[64];
static Sb s_job_out;
static HANDLE s_job_done;
static Sb s_catalog;            /* built once, in the lobby */

static uint32_t tag_data(uint32_t idx)
{
    uint32_t t = MEM32(0x4F0414);
    if (!t || idx == 0xFFFFFFFFu) return 0;
    return MEM32(t + (idx & 0xFFFF) * 16 + 8);
}
static void game_string(uint32_t list, uint32_t id, char *out, int outn)
{
    uint32_t sp = g_esp, buf = (g_esp - 0xA00u) & ~15u, a[1], ok;
    SrvRegs r = { 0 };
    out[0] = 0;
    if (list == 0xFFFFFFFFu || id == 0xFFFFFFFFu) return;
    MEM16(buf) = 0;
    g_esp = buf - 0x40;
    r.eax = list; r.edi = id; a[0] = buf;
    ok = regcall(sub_001A9D90, &r, a, 1, 0x00256CEAu) & 0xFF;
    g_esp = sp;
    if (ok) wide_to_utf8(buf, 127, out, outn);
}
static void build_catalog(Sb *b)
{
    SrvRegs r = { 0 };
    uint32_t tbl = regcall(sub_0023D46F, &r, NULL, 0, 0x0023D3B4u), n, cats, i, j, k;
    sb_s(b, "{\"categories\":[");
    if (tbl && (n = MEM32(tbl + 0x18)) < 64 && (cats = MEM32(tbl + 0x1C)) != 0) {
        for (i = 0; i < n; i++) {
            uint32_t c = cats + i * 0x18, cnt = MEM32(c + 8), refs = MEM32(c + 0xC);
            if (i) sb_s(b, ",");
            sb_f(b, "{\"id\":%d,\"settings\":[", (int)MEM32(c));
            for (j = 0; refs && cnt < 64 && j < cnt; j++) {
                uint32_t def = tag_data(MEM32(refs + j * 8 + 4)), list, oc, opts;
                char name[256], title[256], desc[256];
                if (j) sb_s(b, ",");
                if (!def) { sb_s(b, "null"); continue; }
                list = MEM32(def + 0xC);
                game_string(list, MEM32(def + 0x10), name, sizeof name);
                game_string(list, MEM32(def + 0x14), title, sizeof title);
                game_string(list, MEM32(def + 0x18), desc, sizeof desc);
                sb_f(b, "{\"i\":%d,\"name\":", (int)MEM32(def));
                sb_j(b, name);
                sb_s(b, ",\"title\":"); sb_j(b, title);
                sb_s(b, ",\"desc\":"); sb_j(b, desc);
                sb_s(b, ",\"opts\":[");
                oc = MEM32(def + 0x1C); opts = MEM32(def + 0x20);
                for (k = 0; opts && oc < 128 && k < oc; k++) {
                    char on[256];
                    game_string(list, MEM32(opts + k * 0xC + 8), on, sizeof on);
                    if (k) sb_s(b, ",");
                    sb_f(b, "[%d,", (int)MEM32(opts + k * 0xC + 4));
                    sb_j(b, on);
                    sb_s(b, "]");
                }
                sb_s(b, "]}");
            }
            sb_s(b, "]}");
        }
    }
    sb_s(b, "]}");
}
static void build_values(Sb *b, const char *type)
{
    uint32_t var = find_type(type);
    int i;
    if (!var) { sb_s(b, "{\"error\":\"no such game type\"}"); return; }
    sb_f(b, "{\"type\":"); sb_j(b, type);
    sb_f(b, ",\"score\":%d,\"time\":%d,\"values\":{", (int)MEM32(var + 0x50), (int)MEM32(var + 0x54) / 60);
    for (i = 0; i < 0x70; i++) sb_f(b, "%s\"%d\":%d", i ? "," : "", i, option_get(var, i));
    sb_s(b, "}}");
}
static void stats_frame(void);   /* h2_server_stats.inc */
static void stats_start(void);
static void stats_live(const char *id, const char *name, Sb *b);
static void api_stats(Sb *b, int days);
/* the playlist's maps for the players who lack them (h2_maps.c): "leaf\0name\0" each, once a map */
static void maps_frame(void)
{
    static DWORD last;
    char out[2400], nm[64], leaf[64], want[64][64], got[64 * 162 + 1], one[70];
    int fresh;
    uint32_t ui = MEM32(0x4ECC1C), t, n, e, k;
    static DWORD back;                      /* the lobby went to another map for a moment: when it comes back */
    static int again;                       /* the lobby's own map was downloaded: to do that */
    int i, w = 0, o = 0;
    DWORD now = GetTickCount();
    if (back && (LONG)(now - back) >= 0) {
        back = 0;
        if (s_cur_screen == 14) { InterlockedExchange(&s_setup_done, 0); InterlockedExchange(&s_want_setup, 1); }
    }
    /* a game looks for the lobby's map only when the lobby's map changes: to another one and back */
    if (again && !back && s_cur_screen == 14 && s_setup_done && !s_want_start && !s_start_done) {
        char other[64];
        uint32_t a1 = 0xFFFFFFFFu;
        int id = find_map(_stricmp(s_cur_map, "Lockout") ? "lockout" : "midship", other, sizeof other);
        again = 0;
        if (id >= 0) {
            guest_call(sub_00194EE5, 0, (uint32_t)id, &a1, 1, 0x00195073u);
            s_setup_t = now;
            back = (now + 2500) | 1u;
        }
    }
    if (now - last < 5000) return;
    last = now;
    if (!ui || !(t = MEM32(ui + 0x17C))) return;
    n = MEM32(t + 0x10); e = MEM32(t + 0x14);
    if (n > 200 || !e) return;
    fresh = h2_maps_installed(got, sizeof got);
    EnterCriticalSection(&s_list_cs);
    for (i = 0; i < s_list_n && w < 64; i++) snprintf(want[w++], sizeof want[0], "%.63s", s_list[i].map);
    LeaveCriticalSection(&s_list_cs);
    for (k = 0; k < n; k++) {
        uint32_t m = e + k * 0xC64;
        if ((int)MEM32(m) < 0) continue;
        wide_to_ascii(m + 8, 32, nm, sizeof nm);
        path_leaf(m + 0xB4C, leaf, sizeof leaf);
        snprintf(one, sizeof one, " %s ", leaf);
        if (fresh && strstr(got, one)) {        /* downloaded: no longer missing (someone still without it is found again) */
            int a, b;
            EnterCriticalSection(&s_mod_cs);
            for (a = 0; a < s_miss_n; a++)
                for (b = 0; b < s_miss[a].n; b++)
                    if (!_stricmp(s_miss[a].map[b], nm)) { memmove(s_miss[a].map[b], s_miss[a].map[b + 1], (size_t)(--s_miss[a].n - b) * sizeof s_miss[a].map[0]); b--; }
            LeaveCriticalSection(&s_mod_cs);
            srv_log("maps: a player downloaded %s: back in the rotation\n", nm);
            if (!_stricmp(nm, s_cur_map)) again = 1;
        }
        for (i = 0; i < w && _stricmp(want[i], nm) && _stricmp(want[i], leaf); i++) {}
        if (i == w || o + strlen(leaf) + strlen(nm) + 2 > sizeof out) continue;
        o += snprintf(out + o, sizeof out - (size_t)o, "%s", leaf) + 1;
        o += snprintf(out + o, sizeof out - (size_t)o, "%s", nm) + 1;
    }
    h2_maps_playlist(out, o);
}

static void web_frame(void)
{
    stats_frame();
    maps_frame();
    LONG k = s_job;
    if (k) {
        s_job_out.n = 0;
        if (k == JOB_CATALOG) build_catalog(&s_job_out);
        else if (k == JOB_VALUES) build_values(&s_job_out, s_job_type);
        InterlockedExchange(&s_job, 0);
        SetEvent(s_job_done);
    }
    if (s_kick_mask) {
        LONG m = InterlockedExchange(&s_kick_mask, 0);
        int i;
        for (i = 0; i < 16; i++) if (m & (1 << i)) {
            SrvRegs r = { 0 };
            uint32_t ok;
            r.ecx = (uint32_t)i;
            ok = regcall(sub_00065470, &r, NULL, 0, 0x001949EBu) & 0xFF;
            srv_log("kick: lobby slot %d %s\n", i, ok ? "booted" : "refused by the game");
        }
    }
    if (s_want_end) {
        SrvRegs r = { 0 };
        uint32_t ok;
        InterlockedExchange(&s_want_end, 0);
        ok = regcall(sub_001949AB, &r, NULL, 0, 0x002396E1u) & 0xFF;
        srv_log("web: end the match: %s\n", ok ? "ending" : "refused by the game");
    }
}
/* runs a job on the game thread; the result is copied to out. 0 if the game thread didn't answer in time. */
static int run_job(int kind, const char *type, Sb *out)
{
    DWORD t0 = GetTickCount();
    while (s_job && GetTickCount() - t0 < 5000) Sleep(20);   /* an earlier job that timed out */
    if (s_job) return 0;
    snprintf(s_job_type, sizeof s_job_type, "%s", type ? type : "");
    ResetEvent(s_job_done);
    InterlockedExchange(&s_job, kind);
    if (WaitForSingleObject(s_job_done, 5000) != WAIT_OBJECT_0) return 0;
    sb_add(out, s_job_out.p ? s_job_out.p : "", s_job_out.n);
    return 1;
}

/* ---- HTTP ---- */
typedef struct { char method[8], path[256], query[512], cookie[512], ua[256]; int xh2; char *body; int body_n; uint32_t ip; } WebReq;

static void url_decode(const char *s, int n, char *out, int outn)
{
    int i, o = 0;
    for (i = 0; i < n && o < outn - 1; i++) {
        char c = s[i];
        if (c == '+') c = ' ';
        else if (c == '%' && i + 2 < n) {
            char h[3] = { s[i + 1], s[i + 2], 0 };
            c = (char)strtol(h, NULL, 16);
            i += 2;
        }
        out[o++] = c;
    }
    out[o] = 0;
}
int nvlink_say(const char *text);   /* nvnet_link.c: a message on every player's screen */

/* a field of a form body or query string; 0 if missing */
static int form_get(const char *src, const char *key, char *out, int outn)
{
    size_t kl = strlen(key);
    const char *p = src;
    out[0] = 0;
    while (p && *p) {
        const char *amp = strchr(p, '&'), *end = amp ? amp : p + strlen(p);
        if ((size_t)(end - p) > kl && !strncmp(p, key, kl) && p[kl] == '=') {
            url_decode(p + kl + 1, (int)(end - p - kl - 1), out, outn);
            return 1;
        }
        p = amp ? amp + 1 : NULL;
    }
    return 0;
}
static int form_int(const char *src, const char *key, int def)
{
    char v[32];
    return form_get(src, key, v, sizeof v) && v[0] ? atoi(v) : def;
}

static void send_all(SOCKET s, const char *p, int n)
{
    while (n > 0) { int k = send(s, p, n, 0); if (k <= 0) return; p += k; n -= k; }
}
static void reply(SOCKET s, int code, const char *type, const char *body, size_t n, const char *extra)
{
    char h[768];
    int hn = snprintf(h, sizeof h,
                      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\nCache-Control: no-store\r\n"
                      "X-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\nConnection: close\r\n%s\r\n",
                      code, code == 200 ? "OK" : code == 401 ? "Unauthorized" : code == 403 ? "Forbidden" :
                      code == 404 ? "Not Found" : code == 303 ? "See Other" : code == 429 ? "Too Many Requests" : "Error",
                      type, (unsigned)n, extra ? extra : "");
    send_all(s, h, hn);
    if (n) send_all(s, body, (int)n);
}
static void reply_json(SOCKET s, int code, const char *json) { reply(s, code, "application/json; charset=utf-8", json, strlen(json), NULL); }
/* the sign-in page's hints (no secrets): tray = the Windows server has a tray icon with the sign-in QR Code (the
 * Linux / Docker server has none); pw = where the password is set ("container": the H2_WEB_PASSWORD setting of a
 * Docker or Unraid template, "ini": data\server.ini [web] password) */
static int s_web_pw_env;
#ifdef _WIN32
static int web_has_tray(void) { return 1; }
#else
static int web_has_tray(void) { return 0; }
#endif
static int h2_server_web_set_password_from(const char *pw, const char *where);
static void dev_new(uint32_t ip, const char *ua, const char *how, char *ck, int ckn);
static const char *web_pw_where(void)
{
    return !s_web_pw[0] ? "no password yet: create it on the page" : s_web_pw_env ? "password in the container's settings"
                                                                    : "password in " SRV_INI_TXT " [web]";
}
static const char *web_login_hint(void)
{
    if (!s_web_pw[0]) return "{\"error\":\"login\",\"setup\":1}";   /* no password yet: the page offers to create one */
#ifdef _WIN32
    return s_web_pw_env ? "{\"error\":\"login\",\"tray\":1,\"pw\":\"container\"}" : "{\"error\":\"login\",\"tray\":1,\"pw\":\"ini\"}";
#else
    return s_web_pw_env ? "{\"error\":\"login\",\"tray\":0,\"pw\":\"container\"}" : "{\"error\":\"login\",\"tray\":0,\"pw\":\"ini\"}";
#endif
}

/* ---- signed-in devices and login limits ----
 * The user, 2026-12-07: no password every time. Passkeys need HTTPS on a domain name (not http://<LAN IP>), so:
 * a device signs in once (password, or a one-time code from the tray's QR window / Open UI) and stays signed in.
 * Kept in data\web_devices.txt (portable install), one per line: token made seen ip name. The tokens are as secret
 * as data\server.ini's password, which sits next to them. Unused for 180 days: dropped. */
typedef struct { char tok[33]; char name[48]; uint32_t ip; int64_t made, seen, saved_seen, cookie_at; } WebDev;
#define WEB_DEVS 32
static WebDev s_devs[WEB_DEVS];
static int s_dev_n;
static CRITICAL_SECTION s_dev_cs;
#define WEB_DEV_IDLE (180LL * 86400)
#define WEB_COOKIE_AGE 34560000                     /* 400 days: browsers' longest */
typedef struct { char code[25]; DWORD t; } WebCode; /* one-time sign-in codes (QR, Open UI): 3 minutes, used once */
static WebCode s_codes[8];
static char s_code_used[8][25], s_code_used_by[8][48];
static int s_code_used_at;
typedef struct { uint32_t ip; int fails, locks; DWORD until; } WebFail;
static WebFail s_fails[32];

/* Wrong passwords and sign-in codes (the user, 2026-12-17: a server open to the internet). One address: 5 wrong ->
 * locked 1 minute, and each further lock doubles (2, 4, 8 ... up to 60 minutes) until it gets one right. All
 * addresses together (a botnet has many): 30 wrong within 10 minutes -> password and code sign-in paused for
 * everyone for 10 minutes. Devices already signed in keep working. */
#define WEB_FAIL_MAX 5
#define WEB_GLOBAL_MAX 30
#define WEB_GLOBAL_WINDOW 600000
#define WEB_GLOBAL_PAUSE 600000
static volatile LONG s_g_fails;
static volatile DWORD s_g_start, s_g_until;
static volatile int s_g_paused;

static int web_locked(const WebFail *f)
{
    if (s_g_paused && (LONG)(GetTickCount() - s_g_until) < 0) return 1;
    return f->fails >= WEB_FAIL_MAX && (LONG)(GetTickCount() - f->until) < 0;
}
static void web_fail(WebFail *f, const char *what)
{
    DWORD now = GetTickCount();
    if (++f->fails >= WEB_FAIL_MAX) {
        int sh = f->locks < 6 ? f->locks : 6;
        DWORD ms = 60000u << sh;
        if (ms > 3600000u) ms = 3600000u;
        f->until = now + ms;
        f->locks++;                      /* fails stays >= 5: the next wrong one after the lock locks again, longer */
        srv_log("web: %s from %u.%u.%u.%u: locked for %lu minute(s)\n", what,
                f->ip & 255, (f->ip >> 8) & 255, (f->ip >> 16) & 255, f->ip >> 24, (unsigned long)(ms / 60000));
    }
    if ((LONG)(now - s_g_start) > WEB_GLOBAL_WINDOW) { s_g_start = now; s_g_fails = 0; }
    if (InterlockedIncrement(&s_g_fails) >= WEB_GLOBAL_MAX && !(s_g_paused && (LONG)(now - s_g_until) < 0)) {
        s_g_until = now + WEB_GLOBAL_PAUSE;
        s_g_paused = 1;
        s_g_fails = 0;
        srv_log("web: %d wrong passwords or codes within 10 minutes from all addresses: sign-in paused for 10 minutes "
                "(signed-in devices still work)\n", WEB_GLOBAL_MAX);
    }
}
static void web_ok(WebFail *f) { f->fails = 0; f->locks = 0; }

static int pw_equal(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b), i;
    unsigned d = (unsigned)(la ^ lb);
    for (i = 0; i < la; i++) d |= (unsigned char)a[i] ^ (unsigned char)b[i % (lb ? lb : 1)];
    return d == 0 && la == lb;
}
static int64_t web_now(void) { return (int64_t)_time64(NULL); }
static void web_random_hex(char *out, int bytes)
{
    unsigned char r[32];
    int i;
    if (bytes > 32) bytes = 32;
    if (!RtlGenRandom(r, bytes)) for (i = 0; i < bytes; i++) r[i] = (unsigned char)((GetTickCount() + i * 7919u) * 2654435761u >> 13);
    for (i = 0; i < bytes; i++) sprintf(out + i * 2, "%02x", r[i]);
    out[bytes * 2] = 0;
}
static void devs_save(void)            /* caller holds s_dev_cs */
{
    char p[MAX_PATH], tmp[MAX_PATH];
    FILE *f;
    int i;
    snprintf(p, sizeof p, "%s\\%s\\web_devices.txt", s_dir, h2_data_name());
    snprintf(tmp, sizeof tmp, "%s.new", p);
    if ((f = fopen(tmp, "w")) == NULL) return;
    fputs("# Devices signed in to the server's web page (token made seen ip name). Delete a line to sign it out.\n", f);
    for (i = 0; i < s_dev_n; i++) {
        fprintf(f, "%s %lld %lld %u %s\n", s_devs[i].tok, s_devs[i].made, s_devs[i].seen, s_devs[i].ip, s_devs[i].name);
        s_devs[i].saved_seen = s_devs[i].seen;
    }
    fclose(f);
    MoveFileExA(tmp, p, MOVEFILE_REPLACE_EXISTING);
}
static void devs_load(void)
{
    char p[MAX_PATH], line[256];
    FILE *f;
    int64_t now = web_now();
    InitializeCriticalSection(&s_dev_cs);
    snprintf(p, sizeof p, "%s\\%s\\web_devices.txt", s_dir, h2_data_name());
    if ((f = fopen(p, "r")) == NULL) return;
    while (fgets(line, sizeof line, f) && s_dev_n < WEB_DEVS) {
        WebDev d;
        int at = 0;
        memset(&d, 0, sizeof d);
        if (line[0] == '#') continue;
        if (sscanf(line, "%32s %lld %lld %u %n", d.tok, &d.made, &d.seen, &d.ip, &at) < 4 || strlen(d.tok) != 32) continue;
        snprintf(d.name, sizeof d.name, "%s", line + at);
        trim(d.name);
        if (now - d.seen > WEB_DEV_IDLE) continue;
        d.saved_seen = d.seen;
        s_devs[s_dev_n++] = d;
    }
    fclose(f);
}
/* "Phone · Safari" and the like, from the User-Agent */
static void dev_name(const char *ua, const char *how, char *out, int n)
{
    const char *os = strstr(ua, "iPhone") ? "iPhone" : strstr(ua, "iPad") ? "iPad" : strstr(ua, "Android") ? "Android" :
                     strstr(ua, "Windows") ? "Windows" : strstr(ua, "Mac OS") ? "Mac" : strstr(ua, "CrOS") ? "Chromebook" :
                     strstr(ua, "Linux") ? "Linux" : "Device";
    const char *br = strstr(ua, "Edg/") ? "Edge" : strstr(ua, "OPR/") ? "Opera" : strstr(ua, "SamsungBrowser") ? "Samsung Internet" :
                     strstr(ua, "Firefox") || strstr(ua, "FxiOS") ? "Firefox" : strstr(ua, "CriOS") || strstr(ua, "Chrome") ? "Chrome" :
                     strstr(ua, "Safari") ? "Safari" : "browser";
    snprintf(out, n, "%s %s (%s)", os, br, how);
}
/* the device a request's cookie belongs to, or -1; caller holds s_dev_cs */
static int dev_find(const char *cookie)
{
    const char *p = strstr(cookie, "h2srv=");
    int i;
    char tok[33];
    if (!p) return -1;
    p += 6;
    for (i = 0; i < 32 && p[i] && p[i] != ';' && p[i] != ' '; i++) tok[i] = p[i];
    tok[i] = 0;
    if (i != 32) return -1;
    for (i = 0; i < s_dev_n; i++)
        if (pw_equal(s_devs[i].tok, tok)) return i;
    return -1;
}
static void dev_drop(int i)            /* caller holds s_dev_cs */
{
    if (i < 0 || i >= s_dev_n) return;
    memmove(&s_devs[i], &s_devs[i + 1], (s_dev_n - i - 1) * sizeof s_devs[0]);
    s_dev_n--;
    devs_save();
}
/* a new signed-in device; writes its Set-Cookie header to ck */
static void dev_new(uint32_t ip, const char *ua, const char *how, char *ck, int ckn)
{
    WebDev d;
    int i, old = 0;
    memset(&d, 0, sizeof d);
    web_random_hex(d.tok, 16);
    dev_name(ua, how, d.name, sizeof d.name);
    d.ip = ip;
    d.made = d.seen = d.cookie_at = web_now();
    EnterCriticalSection(&s_dev_cs);
    if (s_dev_n == WEB_DEVS) {                       /* full: the longest unused one goes */
        for (i = 1; i < s_dev_n; i++) if (s_devs[i].seen < s_devs[old].seen) old = i;
        memmove(&s_devs[old], &s_devs[old + 1], (s_dev_n - old - 1) * sizeof s_devs[0]);
        s_dev_n--;
    }
    s_devs[s_dev_n++] = d;
    devs_save();
    LeaveCriticalSection(&s_dev_cs);
    snprintf(ck, ckn, "Set-Cookie: h2srv=%s; HttpOnly; SameSite=Lax; Path=/; Max-Age=%d\r\n", d.tok, WEB_COOKIE_AGE);
    srv_log("web: signed in: %s from %u.%u.%u.%u\n", d.name, ip & 255, (ip >> 8) & 255, (ip >> 16) & 255, ip >> 24);
}
/* a one-time sign-in code (the frame process asks over the pipe: "signcode") */
static void code_new(char *out)
{
    int i, slot = 0;
    DWORD now = GetTickCount();
    web_random_hex(out, 12);
    EnterCriticalSection(&s_dev_cs);
    for (i = 0; i < 8; i++) {
        if (!s_codes[i].code[0] || now - s_codes[i].t > 180000) { slot = i; break; }
        if (now - s_codes[i].t > now - s_codes[slot].t) slot = i;
    }
    snprintf(s_codes[slot].code, sizeof s_codes[slot].code, "%s", out);
    s_codes[slot].t = now;
    LeaveCriticalSection(&s_dev_cs);
}
/* use a code: 1 if it was good (and now gone) */
static int code_use(const char *code, const char *who)
{
    int i, ok = 0;
    DWORD now = GetTickCount();
    if (strlen(code) != 24) return 0;
    EnterCriticalSection(&s_dev_cs);
    for (i = 0; i < 8; i++)
        if (s_codes[i].code[0] && pw_equal(s_codes[i].code, code)) {
            ok = now - s_codes[i].t <= 180000;
            snprintf(s_code_used[s_code_used_at], 25, "%s", s_codes[i].code);
            snprintf(s_code_used_by[s_code_used_at], 48, "%s", who);
            s_code_used_at = (s_code_used_at + 1) % 8;
            s_codes[i].code[0] = 0;
        }
    LeaveCriticalSection(&s_dev_cs);
    return ok;
}
/* has this code been used? (the QR window asks, to show a fresh one): "used <name>", "waiting" or "gone" */
static void code_state(const char *code, Sb *o)
{
    int i;
    DWORD now = GetTickCount();
    EnterCriticalSection(&s_dev_cs);
    for (i = 0; i < 8; i++)
        if (s_code_used[i][0] && !strcmp(s_code_used[i], code)) { sb_f(o, "used %s", s_code_used_by[i]); LeaveCriticalSection(&s_dev_cs); return; }
    for (i = 0; i < 8; i++)
        if (s_codes[i].code[0] && !strcmp(s_codes[i].code, code)) {
            sb_s(o, now - s_codes[i].t <= 180000 ? "waiting" : "gone");
            LeaveCriticalSection(&s_dev_cs);
            return;
        }
    LeaveCriticalSection(&s_dev_cs);
    sb_s(o, "gone");
}
static WebFail *fail_slot(uint32_t ip)
{
    int i, free_i = -1;
    for (i = 0; i < 32; i++) {
        if (s_fails[i].ip == ip) return &s_fails[i];
        if (free_i < 0 && (!s_fails[i].ip
                || (LONG)(GetTickCount() - s_fails[i].until) > (s_fails[i].locks ? 86400000 : 600000))) free_i = i;
    }
    if (free_i < 0) free_i = (int)(GetTickCount() % 32);
    memset(&s_fails[free_i], 0, sizeof s_fails[free_i]);
    s_fails[free_i].ip = ip;
    return &s_fails[free_i];
}

/* ---- API ---- */
static const char *phase_name(LONG scr)
{
    if (scr == 14) return "lobby";
    if (scr == 231) return "match";
    if (scr == 16) return "postgame";
    return "starting";
}
static void entry_line(const SrvEntry *e, char *out, int n)
{
    int o = snprintf(out, n, "%s | %s | %s", e->type, e->map, e->host), k;
    if (e->score >= 0) o += snprintf(out + o, n - o, " | score=%d", e->score);
    if (e->minutes >= 0) o += snprintf(out + o, n - o, " | time=%d", e->minutes);
    for (k = 0; k < e->opt_n && o < n - 16; k++) o += snprintf(out + o, n - o, " | o%d=%d", e->opt_idx[k], e->opt_val[k]);
    if (e->ban_set && o < n - 16) {
        char b[400];
        weap_ban_text(e->ban, b, sizeof b);
        snprintf(out + o, n - o, " | ban=%s", b);
    }
}
static void api_state(Sb *b)
{
    WebLobbyPlayer pl[16];
    int n = lobby_list(pl, 16), i, selves;
    uint32_t pool = MEM32(0x4F54F4), sb = MEM32(0x52D898);
    sb_f(b, "{\"screen\":%ld,\"phase\":\"%s\",\"entry\":%d,\"matches\":%ld,\"locked\":%s,\"after\":%ld,\"start_in\":%ld,",
         /* long: LONG is 32 bits on Linux too, and %ld then read whatever stood in the upper half
          * ("starting in 278107722351 s" on the ARM server, 2026-12-22) */
         (long)s_cur_screen, phase_name(s_cur_screen), s_list_n ? s_list_at % s_list_n : 0, (long)s_matches,
         s_locked ? "true" : "false", (long)s_after_at, (long)(s_cur_screen == 14 && !s_start_done ? s_enough_at : -1));
    sb_f(b, "\"vote\":%d,\"voting\":%d,\"vote_from\":", s_vote_secs, s_vote_st == VOTE_ON);
    sb_j(b, s_vote_from);
    {   /* the whole playlist's weapons, and the names to choose from */
        char t[400];
        int k;
        weap_ban_text(s_def_ban, t, sizeof t);
        sb_f(b, ",\"weapons\":{\"start\":%d,\"second\":%d,\"set\":%d,\"ban\":", s_def_start, s_def_second, s_def_set);
        sb_j(b, t);
        sb_s(b, ",\"replace\":"); sb_j(b, ban_replace_name());
        sb_s(b, "},\"weapon_names\":[");
        for (k = 0; k < N_WEAP; k++) { sb_f(b, "%s[%d,%d,", k ? "," : "", s_weap[k].start, s_weap[k].bits != 0); sb_j(b, s_weap[k].name); sb_s(b, "]"); }
        sb_s(b, "],\"weapon_sets\":[");
        for (k = 0; k < N_WSET; k++) if (s_wset[k]) { sb_f(b, "%s[%d,", k ? "," : "", k); sb_j(b, s_wset[k]); sb_s(b, "]"); }
        sb_s(b, "]");
    }
    sb_s(b, ",");
    if (s_voted) {                              /* the vote chose something that is not in the playlist */
        SrvEntry e;
        entry_now(&e);
        sb_s(b, "\"now\":{\"type\":"); sb_j(b, e.type);
        sb_s(b, ",\"map\":"); sb_j(b, e.map); sb_s(b, "},");
    }
    {
        char diff[64];
        h2_bot_difficulty_text(g_h2_bot_difficulty, diff, sizeof diff);
        sb_s(b, "\"bot_difficulty\":"); sb_j(b, diff);
        sb_f(b, ",\"bot_difficulty_shared\":%d,", h2_bot_difficulty_file() ? 1 : 0);
    }
    sb_f(b, "\"tray\":%d,\"shuffle\":%d,\"even_teams\":%d,\"min_players\":%d,\"min_with_bots\":%d,\"start_delay\":%d,\"countdown\":%d,\"bots\":%d,\"bot_limit\":%d,\"bots_now\":%u,\"host\":",
         web_has_tray(), s_shuffle, s_even_teams, s_min_players, s_min_with_bots, s_start_delay, s_countdown, s_bots, s_bot_limit, session_mine() - 1);
    sb_j(b, s_host_default);
    {
        /* names: saved ones (used at the next start) and the one the server plays as now */
        char nm[20], key[8];
        int k;
        srv_name_get("name", nm, sizeof nm);
        sb_s(b, ",\"name\":"); sb_j(b, nm);
        wide_to_ascii(0x51DB4Cu, 16, nm, sizeof nm);
        sb_s(b, ",\"name_now\":"); sb_j(b, nm);
        sb_f(b, ",\"name_bot\":%d", s_host_bot_named);   /* the server's own player has a bot's name; the list shows name */
        sb_s(b, ",\"bot_names\":[");
        for (k = 1; k <= 3; k++) {
            snprintf(key, sizeof key, "bot%d", k);
            srv_name_get(key, nm, sizeof nm);
            sb_s(b, k > 1 ? "," : ""); sb_j(b, nm);
        }
        sb_s(b, "]");
    }
    sb_s(b, ",\"lobby\":[");
    EnterCriticalSection(&s_mod_cs);
    for (i = 0, selves = 0; i < n; i++) {
        sb_f(b, "%s{\"slot\":%d,\"self\":%s,\"bot\":%s,\"banned\":%s,\"name\":", i ? "," : "", pl[i].slot, pl[i].self ? "true" : "false",
             pl[i].self && selves++ ? "true" : "false", is_banned(&pl[i]) ? "true" : "false");
        sb_j(b, pl[i].name);
        sb_s(b, ",\"id\":"); sb_j(b, pl[i].id);
        if (!pl[i].self) stats_live(pl[i].id, pl[i].name, b);
        sb_s(b, ",\"missing\":[");
        if (!pl[i].self) {
            const WebMiss *m = miss_of(pl[i].id);
            int k;
            for (k = 0; m && k < m->n; k++) { if (k) sb_s(b, ","); sb_j(b, m->map[k]); }
        }
        sb_s(b, "]}");
    }
    sb_s(b, "],\"community\":[");           /* community maps offered to players (h2_maps.c) */
    for (i = 0; i < h2_maps_offered(); i++) {
        char ti[64], au[64], mp[160];
        unsigned mb = 0, sent = 0;
        h2_maps_describe(i, ti, sizeof ti, au, sizeof au, mp, sizeof mp, &mb, &sent);
        sb_s(b, i ? ",{\"title\":" : "{\"title\":"); sb_j(b, ti);
        sb_s(b, ",\"author\":"); sb_j(b, au);
        sb_s(b, ",\"maps\":"); sb_j(b, mp);
        sb_f(b, ",\"mb\":%u,\"sent\":%u}", mb, sent);
    }
    sb_s(b, "],\"pack_maps\":[");
    for (i = 0; i < (int)(sizeof s_pack_maps / sizeof s_pack_maps[0]); i++) { if (i) sb_s(b, ","); sb_j(b, s_pack_maps[i]); }
    sb_s(b, "],\"bans\":[");
    for (i = 0; i < s_ban_n; i++) {
        sb_s(b, i ? ",{\"name\":" : "{\"name\":"); sb_j(b, s_bans[i].name);
        sb_s(b, ",\"id\":"); sb_j(b, s_bans[i].id); sb_s(b, "}");
    }
    LeaveCriticalSection(&s_mod_cs);
    sb_s(b, "],\"game\":[");
    if (s_cur_screen == 231 && pool && MEM32(pool + 0x44)) {
        uint32_t data = MEM32(pool + 0x44);
        int first = 1;
        for (i = 0; i < 16; i++) {
            uint32_t e = data + i * 0x21C;
            char nm[48];
            int score = -1;
            if (!MEM16(e)) continue;
            wide_to_utf8(e + 0x44, 16, nm, sizeof nm);
            if (sb >= 0x80000000u) { score = (int)MEM32(sb + 0x20C + i * 0x1C); if (score < -999 || score > 9999) score = -1; }
            sb_f(b, "%s{\"name\":", first ? "" : ",");
            sb_j(b, nm);
            sb_f(b, ",\"team\":%d,\"score\":%d,\"alive\":%s}", (int)(int8_t)MEM8(e + 0xC0), score,
                 MEM32(e + 0x2C) != 0xFFFFFFFFu ? "true" : "false");
            first = 0;
        }
    }
    sb_s(b, "],\"playlist\":[");
    EnterCriticalSection(&s_list_cs);
    for (i = 0; i < s_list_n; i++) {
        char line[1200];
        entry_line(&s_list[i], line, sizeof line);
        if (i) sb_s(b, ",");
        sb_j(b, line);
    }
    LeaveCriticalSection(&s_list_cs);
    sb_s(b, "]}");
}
static void api_tables(Sb *b)
{
    uint32_t ui = MEM32(0x4ECC1C), t, n, e, k;
    int first = 1;
    /* the menus' map list is gone while a match runs: the last one seen stands in for it (a page opened during a match
     * showed every map as "not found", 2026-12-22). The web thread alone comes here. */
    static char maps[200][64];
    static int maps_n;
    int got = 0;
    sb_s(b, "{\"maps\":[");
    if (ui && (t = MEM32(ui + 0x17C)) != 0) {
        n = MEM32(t + 0x10); e = MEM32(t + 0x14);
        for (k = 0; e && k < n && k < 200; k++) {
            char nm[64];
            if ((int)MEM32(e + k * 0xC64) < 0) continue;
            wide_to_ascii(e + k * 0xC64 + 8, 32, nm, sizeof nm);
            if (!nm[0]) continue;
            memcpy(maps[got++], nm, sizeof nm);
        }
        if (got) maps_n = got;
    }
    for (k = 0; k < (uint32_t)maps_n; k++) { if (k) sb_s(b, ","); sb_j(b, maps[k]); }
    sb_s(b, "],\"types\":[");
    first = 1;
    if ((t = MEM32(0x52D4A4)) != 0) {
        n = MEM32(t);
        for (k = 0; k < n && k < 200; k++) {
            char nm[64];
            wide_to_ascii(t + 4 + k * 0x1E4 + 8, 32, nm, sizeof nm);
            if (!nm[0] || MEM32(t + 4 + k * 0x1E4 + 4 + 0x44) == 0) continue;
            if (!first) sb_s(b, ",");
            sb_f(b, "{\"name\":");
            sb_j(b, nm);
            sb_f(b, ",\"engine\":%d}", (int)MEM32(t + 4 + k * 0x1E4 + 4 + 0x44));
            first = 0;
        }
    }
    sb_s(b, "]}");
}
static void api_log(Sb *b)
{
    char p[MAX_PATH];
    FILE *f;
    long size, from;
    char *buf;
    snprintf(p, sizeof p, "%s\\%s\\logs\\server.log", s_dir, h2_data_name());
    sb_s(b, "{\"lines\":");
    if ((f = fopen(p, "rb")) == NULL) { sb_s(b, "\"\"}"); return; }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    from = size > 16384 ? size - 16384 : 0;
    fseek(f, from, SEEK_SET);
    buf = (char *)malloc(size - from + 1);
    if (buf) {
        size_t n = fread(buf, 1, size - from, f);
        char *start = buf;
        buf[n] = 0;
        if (from) { char *nl = strchr(buf, '\n'); if (nl) start = nl + 1; }
        sb_j(b, start);
        free(buf);
    } else sb_s(b, "\"\"");
    fclose(f);
    sb_s(b, "}");
}
static void api_debug(Sb *b)
{
    uint32_t s = MEM32(0x535F34), i, k;
    sb_f(b, "{\"session\":\"%08X\",\"state\":%u,\"members\":%u,\"players\":%u,\"mask\":\"%08X\",\"self_member\":%u,\"rows\":[",
         s, s ? MEM32(s + 0x741C) : 0, s ? MEM32(s + 0x54) : 0, s ? MEM32(s + 0x1118) : 0, s ? MEM32(s + 0x111C) : 0,
         s ? MEM32(s + 0x50) : 0);
    for (i = 0; s && i < 16; i++) {
        uint32_t p = s + 0x1120 + i * 0x13C;
        Sb h = { 0 };
        if (!(MEM32(s + 0x111C) & (1u << i))) continue;
        for (k = 0; k < 0x13C; k++) sb_f(&h, "%02X%s", MEM8(p + k), (k & 15) == 15 ? " " : "");
        sb_f(b, "%s{\"slot\":%u,\"hex\":", b->p[b->n - 1] == '[' ? "" : ",", i);
        sb_j(b, h.p ? h.p : "");
        sb_s(b, "}");
        sb_free(&h);
    }
    sb_s(b, "],\"members\":[");
    for (i = 0; s && i < 17; i++) {
        uint32_t m = s + 0x58 + i * 0x10C;
        Sb h = { 0 };
        int any = 0;
        for (k = 0; k < 0x24; k++) any |= MEM8(m + k);
        if (!any) continue;
        for (k = 0; k < 0x10C; k++) sb_f(&h, "%02X%s", MEM8(m + k), (k & 15) == 15 ? " " : "");
        sb_f(b, "%s{\"member\":%u,\"hex\":", b->p[b->n - 1] == '[' ? "" : ",", i);
        sb_j(b, h.p ? h.p : "");
        sb_s(b, "}");
        sb_free(&h);
    }
    sb_s(b, "]}");
}

static int save_playlist(const char *list)
{
    /* one entry per line; written to [playlist] as 1=..., 2=... and read back like at start */
    static char sec[65536];
    int o = 0, n = 0;
    const char *p = list;
    while (*p && n < SRV_MAX_LIST) {
        const char *nl = strchr(p, '\n'), *end = nl ? nl : p + strlen(p);
        char line[1100];
        int len = (int)(end - p);
        if (len > (int)sizeof line - 1) len = sizeof line - 1;
        memcpy(line, p, len); line[len] = 0;
        trim(line);
        if (line[0] && strchr(line, '|')) {
            /* "=" may appear (score=), but not before the first "|" (it would read as an ini key) */
            const char *bar = strchr(line, '|'), *eq = strchr(line, '=');
            if (!(eq && eq < bar) && o < (int)sizeof sec - 1200) {
                o += snprintf(sec + o, sizeof sec - o, "%d=%s", n + 1, line);
                sec[o++] = 0;
                n++;
            }
        }
        p = nl ? nl + 1 : end;
    }
    if (!n) return 0;
    sec[o++] = 0;
    if (!WritePrivateProfileSectionA("playlist", sec, s_ini)) return 0;
    load_config();
    return n;
}

static void handle(SOCKET c, WebReq *q)
{
    Sb b = { 0 };
    const char *path = q->path;
    char renew[160] = "";
    int me = -1;
    if (!strcmp(q->method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
        char p[MAX_PATH];
        FILE *f;
        snprintf(p, sizeof p, "%s\\%s\\webui\\index.html", s_dir, h2_data_name());
        if ((f = fopen(p, "rb")) == NULL) {   /* a Windows install: the page ships in server\webui, older ones in data */
            snprintf(p, sizeof p, "%s\\data\\webui\\index.html", s_dir);
            f = fopen(p, "rb");
        }
        if (f != NULL) {
            char buf[8192];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0) sb_add(&b, buf, n);
            fclose(f);
            reply(c, 200, "text/html; charset=utf-8", b.p, b.n,
                  "Content-Security-Policy: default-src 'self'; style-src 'self' 'unsafe-inline'; script-src 'self' 'unsafe-inline'\r\n");
        } else   /* the file is gone: the copy built into the program */
            reply(c, 200, "text/html; charset=utf-8", (const char *)h2_embed_webui, sizeof h2_embed_webui,
                  "Content-Security-Policy: default-src 'self'; style-src 'self' 'unsafe-inline'; script-src 'self' 'unsafe-inline'\r\n");
        sb_free(&b);
        return;
    }
    if (!strcmp(q->method, "GET") && !strncmp(path, "/k/", 3)) {
        /* a one-time sign-in link (the tray's QR code or Open UI): sign this browser in, then the page */
        WebFail *f = fail_slot(q->ip);
        char ck[160] = "", name[48], loc[256];
        if (web_locked(f)) { reply(c, 429, "text/plain", "too many tries: wait and try again later", 40, NULL); return; }
        dev_name(q->ua, "QR code", name, sizeof name);
        if (code_use(path + 3, name)) {
            web_ok(f);
            dev_new(q->ip, q->ua, "QR code", ck, sizeof ck);
        } else {
            web_fail(f, "wrong sign-in codes");
            srv_log("web: an old or wrong sign-in code from %u.%u.%u.%u\n", q->ip & 255, (q->ip >> 8) & 255, (q->ip >> 16) & 255, q->ip >> 24);
        }
        /* to the page (it asks for the password if the code was no good) */
        snprintf(loc, sizeof loc, "%sLocation: /%s\r\n", ck, ck[0] ? "" : "#code");
        reply(c, 303, "text/plain", "", 0, loc);
        return;
    }
    if (strncmp(path, "/api/", 5)) { reply(c, 404, "text/plain", "not found", 9, NULL); return; }
    if (!strcmp(q->method, "POST") && !q->xh2) { reply_json(c, 403, "{\"error\":\"missing X-H2 header\"}"); return; }
    if (!strcmp(path, "/api/setup") && !strcmp(q->method, "POST")) {
        /* the first password, from the page (a headless server: no tray, no desktop). Only while there is none, and
         * only from this machine or a private network (10/8, 172.16/12, 192.168/16, 100.64/10 Tailscale/VPN,
         * 169.254/16, 127/8): a port forwarded to the internet cannot be claimed from outside. */
        static volatile LONG s_setup_busy;
        unsigned a0 = q->ip & 255, a1 = (q->ip >> 8) & 255;
        int lan = a0 == 10 || a0 == 127 || (a0 == 172 && a1 >= 16 && a1 < 32) || (a0 == 192 && a1 == 168)
               || (a0 == 100 && a1 >= 64 && a1 < 128) || (a0 == 169 && a1 == 254);
        char pw[160], ck[160] = "";
        form_get(q->body ? q->body : "", "password", pw, sizeof pw);
        if (s_web_pw[0]) { reply_json(c, 409, "{\"error\":\"a password is already set: log in with it\"}"); return; }
        if (!lan) { reply_json(c, 403, "{\"error\":\"create the password from a device on the server's own network\"}"); return; }
        if (strlen(pw) < 6) { reply_json(c, 400, "{\"error\":\"use at least 6 characters\"}"); return; }
        if (InterlockedCompareExchange(&s_setup_busy, 1, 0) != 0) { reply_json(c, 409, "{\"error\":\"try again\"}"); return; }
        if (s_web_pw[0] || h2_server_web_set_password_from(pw, "the web page")) {
            InterlockedExchange(&s_setup_busy, 0);
            reply_json(c, 400, "{\"error\":\"that password cannot be used: try another one\"}");
            return;
        }
        InterlockedExchange(&s_setup_busy, 0);
        srv_log("web: the password was created from %u.%u.%u.%u\n", a0, a1, (q->ip >> 16) & 255, q->ip >> 24);
        dev_new(q->ip, q->ua, "password", ck, sizeof ck);
        reply(c, 200, "application/json", "{\"ok\":true}", 11, ck);
        return;
    }
    if (!strcmp(path, "/api/login") && !strcmp(q->method, "POST")) {
        WebFail *f = fail_slot(q->ip);
        char pw[160], tok[40], ck[160];
        if (web_locked(f)) { reply_json(c, 429, "{\"error\":\"too many tries: wait and try again later\"}"); return; }
        form_get(q->body ? q->body : "", "password", pw, sizeof pw);
        if (!s_web_pw[0]) { reply_json(c, 401, web_login_hint()); return; }   /* none yet: create one (/api/setup) */
        if (!pw_equal(pw, s_web_pw)) {
            web_fail(f, "wrong passwords");
            Sleep(400);
            reply_json(c, 401, "{\"error\":\"wrong password\"}");
            return;
        }
        web_ok(f);
        (void)tok;
        dev_new(q->ip, q->ua, "password", ck, sizeof ck);
        reply(c, 200, "application/json", "{\"ok\":true}", 11, ck);
        return;
    }
    if (!strcmp(path, "/api/info") && !strcmp(q->method, "GET")) {
        /* for players, no sign-in: the server's name, what's on, how many are in, and the playlist's maps with the
         * Map Pack ones marked (they need the pack; without it they're skipped while you're in the lobby) */
        Sb inf = { 0 };
        char nm[20];
        uint32_t pl = lobby_players(), mine = session_mine();
        int i;
        wide_to_ascii(0x51DB4Cu, 16, nm, sizeof nm);
        sb_s(&inf, "{\"name\":"); sb_j(&inf, nm);
        sb_f(&inf, ",\"phase\":\"%s\",\"people\":%u,\"shuffle\":%d,\"entry\":%d,\"list\":[", phase_name(s_cur_screen),
             pl > mine ? pl - mine : 0, s_shuffle, s_list_n ? s_list_at % s_list_n : 0);
        EnterCriticalSection(&s_list_cs);
        for (i = 0; i < s_list_n; i++) {
            sb_s(&inf, i ? ",{\"type\":" : "{\"type\":"); sb_j(&inf, s_list[i].type);
            sb_s(&inf, ",\"map\":"); sb_j(&inf, s_list[i].map);
            sb_f(&inf, ",\"pack\":%s}", is_pack_map(s_list[i].map) ? "true" : "false");
        }
        LeaveCriticalSection(&s_list_cs);
        sb_s(&inf, "]}");
        reply(c, 200, "application/json", inf.p ? inf.p : "{}", inf.p ? inf.n : 2, NULL);
        sb_free(&inf);
        return;
    }
    {   /* signed in? (the device's last visit is saved at most hourly; its cookie renewed daily) */
        int d;
        int64_t now = web_now();
        EnterCriticalSection(&s_dev_cs);
        d = dev_find(q->cookie);
        if (d >= 0) {
            WebDev *v = &s_devs[d];
            v->seen = now;
            v->ip = q->ip;
            if (now - v->saved_seen > 3600) devs_save();
            if (now - v->cookie_at > 86400) {
                v->cookie_at = now;
                snprintf(renew, sizeof renew, "Set-Cookie: h2srv=%s; HttpOnly; SameSite=Lax; Path=/; Max-Age=%d\r\n", v->tok, WEB_COOKIE_AGE);
            }
        }
        LeaveCriticalSection(&s_dev_cs);
        if (d < 0 || !s_web_pw[0]) { reply_json(c, 401, web_login_hint()); return; }   /* no password: nobody is in */
        me = d;
    }
    if (!strcmp(path, "/api/logout")) {
        EnterCriticalSection(&s_dev_cs);
        me = dev_find(q->cookie);
        if (me >= 0) { srv_log("web: signed out: %s\n", s_devs[me].name); dev_drop(me); }
        LeaveCriticalSection(&s_dev_cs);
        reply(c, 200, "application/json", "{\"ok\":true}", 11, "Set-Cookie: h2srv=; Path=/; Max-Age=0\r\n");
        return;
    }
    if (!strcmp(q->method, "GET")) {
        if (!strcmp(path, "/api/state")) api_state(&b);
        else if (!strcmp(path, "/api/devices")) {
            int i;
            EnterCriticalSection(&s_dev_cs);
            me = dev_find(q->cookie);
            sb_s(&b, "{\"devices\":[");
            for (i = 0; i < s_dev_n; i++) {
                sb_f(&b, "%s{\"i\":%d,\"name\":", i ? "," : "", i);
                sb_j(&b, s_devs[i].name);
                sb_f(&b, ",\"ip\":\"%u.%u.%u.%u\",\"made\":%lld,\"seen\":%lld,\"me\":%s}", s_devs[i].ip & 255, (s_devs[i].ip >> 8) & 255,
                     (s_devs[i].ip >> 16) & 255, s_devs[i].ip >> 24, s_devs[i].made, s_devs[i].seen, i == me ? "true" : "false");
            }
            sb_s(&b, "]}");
            LeaveCriticalSection(&s_dev_cs);
        }
        else if (!strcmp(path, "/api/tables")) api_tables(&b);
        else if (!strcmp(path, "/api/log")) api_log(&b);
        else if (!strcmp(path, "/api/stats")) api_stats(&b, form_int(q->query, "days", 30));
        else if (!strcmp(path, "/api/debug")) api_debug(&b);
        else if (!strcmp(path, "/api/catalog")) {
            if (!s_catalog.n) {
                if (s_cur_screen != 14) { reply_json(c, 200, "{\"categories\":[],\"wait\":\"the option list is read in the lobby\"}"); return; }
                if (!run_job(JOB_CATALOG, NULL, &s_catalog)) { reply_json(c, 500, "{\"error\":\"the game did not answer\"}"); return; }
                if (s_catalog.n < 40) s_catalog.n = 0;   /* nothing in it: try again later */
                srv_log("web: option catalog read (%u bytes)\n", (unsigned)s_catalog.n);
            }
            sb_add(&b, s_catalog.p ? s_catalog.p : "{}", s_catalog.p ? s_catalog.n : 2);
        } else if (!strcmp(path, "/api/values")) {
            char type[64];
            form_get(q->query, "type", type, sizeof type);
            if (!run_job(JOB_VALUES, type, &b)) { reply_json(c, 500, "{\"error\":\"the game did not answer\"}"); return; }
        } else { reply_json(c, 404, "{\"error\":\"no such call\"}"); return; }
        reply(c, 200, "application/json; charset=utf-8", b.p ? b.p : "{}", b.p ? b.n : 2, renew[0] ? renew : NULL);
        sb_free(&b);
        return;
    }
    if (strcmp(q->method, "POST")) { reply_json(c, 404, "{\"error\":\"no such call\"}"); return; }
    {
        const char *body = q->body ? q->body : "";
        char msg[256] = "{\"ok\":true}";
        if (!strcmp(path, "/api/playlist")) {
            static char list[65536];
            int n;
            form_get(body, "list", list, sizeof list);
            n = save_playlist(list);
            if (!n) { reply_json(c, 400, "{\"error\":\"no valid entries (each line: Type | Map ...)\"}"); return; }
            srv_log("web: playlist saved (%d entries)\n", n);
            snprintf(msg, sizeof msg, "{\"ok\":true,\"entries\":%d}", n);
        } else if (!strcmp(path, "/api/weapons")) {
            char ban[400], rep[48];
            form_get(body, "ban", ban, sizeof ban);
            if (!form_get(body, "replace", rep, sizeof rep)) rep[0] = 0;
            srv_set_weapons(form_int(body, "start", -1), form_int(body, "second", -1), form_int(body, "set", -1), ban, rep, "web");
        } else if (!strcmp(path, "/api/server")) {
            char host[16];
            srv_settings(form_int(body, "min_players", s_min_players), form_int(body, "start_delay", s_start_delay),
                         form_int(body, "countdown", s_countdown), form_get(body, "host", host, sizeof host) ? host : NULL, "web");
            if (form_int(body, "bots", -1) >= 0 && form_int(body, "bots", -1) != s_bots) srv_set_bots(form_int(body, "bots", 0), "web");
            if (form_int(body, "min_with_bots", -1) >= 0) srv_set_min_bots(form_int(body, "min_with_bots", 0), "web");
            if (form_int(body, "bot_limit", -1) >= 0 && form_int(body, "bot_limit", -1) != s_bot_limit)
                srv_set_bot_limit(form_int(body, "bot_limit", 16), "web");
            {
                /* names: name=, bot1..bot3= (empty bot name = the bot keeps its own); saved for the next start */
                static const char *keys[] = { "name", "bot1", "bot2", "bot3" };
                char nm[64], old[20];
                int k;
                for (k = 0; k < 4; k++) {
                    const char *err;
                    if (!form_get(body, keys[k], nm, sizeof nm)) continue;
                    srv_name_get(keys[k], old, sizeof old);
                    {
                        char clean[20];
                        name_clean(nm, clean, sizeof clean);
                        if (!strcmp(clean, old)) continue;
                    }
                    if ((err = srv_set_name(k, nm, "web")) != NULL) {
                        char e[160];
                        snprintf(e, sizeof e, "{\"error\":\"%s: %s\"}", k ? "bot name" : "server name", err);
                        reply_json(c, 400, e);
                        return;
                    }
                }
            }
        } else if (!strcmp(path, "/api/goto") || !strcmp(path, "/api/skip")) {
            int i = !strcmp(path, "/api/skip") ? (s_list_at + 1) % (s_list_n ? s_list_n : 1) : form_int(body, "i", -1);
            if (i < 0 || i >= s_list_n) { reply_json(c, 400, "{\"error\":\"no such entry\"}"); return; }
            InterlockedExchange(&s_cmd_goto, i);
        } else if (!strcmp(path, "/api/restart")) {
            /* the whole server again (settings re-read, a fresh game): the reply goes out first */
            srv_log("web: restart asked for: the server starts again in a moment\n");
            CreateThread(NULL, 0, web_restart_thread, NULL, 0, NULL);
        } else if (!strcmp(path, "/api/start")) {
            InterlockedExchange(&s_cmd_start, 1);
        } else if (!strcmp(path, "/api/end")) {
            if (s_cur_screen != 231) { reply_json(c, 400, "{\"error\":\"no match is running\"}"); return; }
            InterlockedExchange(&s_want_end, 1);
        } else if (!strcmp(path, "/api/kick") || !strcmp(path, "/api/ban")) {
            const char *err = mod_kick(form_int(body, "slot", -1), !strcmp(path, "/api/ban"), "web", NULL, 0);
            if (err) { snprintf(msg, sizeof msg, "{\"error\":\"%s\"}", err); reply_json(c, 400, msg); return; }
        } else if (!strcmp(path, "/api/unban")) {
            mod_unban(form_int(body, "i", -1), "web");
        } else if (!strcmp(path, "/api/lock")) {
            mod_lock(form_int(body, "on", 0), "web");
        } else if (!strcmp(path, "/api/say")) {
            char text[400];
            int n;
            form_get(body, "text", text, sizeof text);
            while (text[0] == ' ') memmove(text, text + 1, strlen(text));
            if (!text[0]) { reply_json(c, 400, "{\"error\":\"the message is empty\"}"); return; }
            if (strlen(text) > 160) {         /* UTF-8: cut on a character */
                n = 160;
                while (n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80) n--;
                text[n] = 0;
            }
            n = nvlink_say(text);
            srv_log("web: message to %d machine(s): %s\n", n, text);
            snprintf(msg, sizeof msg, "{\"ok\":true,\"sent\":%d}", n);
        } else if (!strcmp(path, "/api/bot_difficulty")) {
            /* level= auto, easy .. mythic, mixed, or levels with commas between */
            char lv[64], e[200];
            const char *err;
            form_get(body, "level", lv, sizeof lv);
            if ((err = srv_set_bot_difficulty(lv, "web")) != NULL) {
                snprintf(e, sizeof e, "{\"error\":\"%s\"}", err);
                reply_json(c, 400, e);
                return;
            }
        } else if (!strcmp(path, "/api/shuffle")) {
            /* on=1: the playlist in a random order (from the next match on); on=0: top to bottom */
            srv_set_shuffle(form_int(body, "on", 0), "web");
        } else if (!strcmp(path, "/api/even")) {
            srv_set_even(form_int(body, "on", 0), "web");
        } else if (!strcmp(path, "/api/vote")) {
            char from[sizeof s_vote_from];
            form_get(body, "from", from, sizeof from);
            srv_set_vote(form_int(body, "secs", s_vote_secs), from[0] ? from : NULL, "web");
        } else if (!strcmp(path, "/api/signout")) {
            /* i= one device, others=1 every device but this one */
            int i = form_int(body, "i", -1), n = 0;
            EnterCriticalSection(&s_dev_cs);
            me = dev_find(q->cookie);
            if (form_int(body, "others", 0)) {
                for (i = s_dev_n - 1; i >= 0; i--) if (i != me) { n++; memmove(&s_devs[i], &s_devs[i + 1], (s_dev_n - i - 1) * sizeof s_devs[0]); s_dev_n--; if (i < me) me--; }
                devs_save();
                srv_log("web: signed out %d other device(s)\n", n);
            } else if (i >= 0 && i < s_dev_n) {
                srv_log("web: signed out: %s\n", s_devs[i].name);
                dev_drop(i);
            }
            LeaveCriticalSection(&s_dev_cs);
        } else { reply_json(c, 404, "{\"error\":\"no such call\"}"); return; }
        reply_json(c, 200, msg);
    }
}

static void serve(SOCKET c, uint32_t ip)
{
    static char buf[300000];
    int n = 0, hdr_end = -1, need = -1;
    WebReq q;
    DWORD tmo = 5000;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
    memset(&q, 0, sizeof q);
    q.ip = ip;
    for (;;) {
        int k = recv(c, buf + n, (int)sizeof buf - 1 - n, 0);
        if (k <= 0) return;
        n += k;
        buf[n] = 0;
        if (hdr_end < 0) {
            char *e = strstr(buf, "\r\n\r\n");
            if (e) {
                char *cl;
                hdr_end = (int)(e - buf) + 4;
                cl = strstr(buf, "Content-Length:");
                if (!cl) cl = strstr(buf, "content-length:");
                need = hdr_end + (cl && cl < e ? atoi(cl + 15) : 0);
                if (need > (int)sizeof buf - 1) { reply_json(c, 400, "{\"error\":\"too big\"}"); return; }
            } else if (n > 32768) return;
        }
        if (hdr_end >= 0 && n >= need) break;
        if (n >= (int)sizeof buf - 1) return;
    }
    {
        char *sp1 = strchr(buf, ' '), *sp2, *qm, *line, *e = buf + hdr_end - 4;
        if (!sp1) return;
        snprintf(q.method, sizeof q.method, "%.*s", (int)(sp1 - buf), buf);
        sp2 = strchr(sp1 + 1, ' ');
        if (!sp2) return;
        *sp2 = 0;
        qm = strchr(sp1 + 1, '?');
        if (qm) { *qm = 0; snprintf(q.query, sizeof q.query, "%s", qm + 1); }
        snprintf(q.path, sizeof q.path, "%s", sp1 + 1);
        for (line = strstr(sp2 + 1, "\r\n"); line && line < e; line = strstr(line + 2, "\r\n")) {
            char *h = line + 2, *eol = strstr(h, "\r\n");
            int len = eol ? (int)(eol - h) : 0;
            if (!_strnicmp(h, "Cookie:", 7)) snprintf(q.cookie, sizeof q.cookie, "%.*s", len - 7, h + 7);
            else if (!_strnicmp(h, "X-H2:", 5)) q.xh2 = 1;
            else if (!_strnicmp(h, "User-Agent:", 11)) snprintf(q.ua, sizeof q.ua, "%.*s", len - 11, h + 11);
            else if (!_strnicmp(h, "X-Forwarded-For:", 16) && (ip & 255) == 127 && len > 16) {
                /* an HTTPS proxy on this machine (Caddy, nginx: the user, 2026-12-17) connects from 127.0.0.1 and
                 * names the real visitor last in X-Forwarded-For. Believed only from this machine (anyone else could
                 * write the header), so the lockouts and /api/setup's network check see the real address. */
                char xf[64], *last;
                unsigned a, b, c4, d;
                snprintf(xf, sizeof xf, "%.*s", len - 16 < 63 ? len - 16 : 63, h + 16);
                last = strrchr(xf, ',');
                last = last ? last + 1 : xf;
                while (*last == ' ') last++;
                if (sscanf(last, "%u.%u.%u.%u", &a, &b, &c4, &d) == 4 && a < 256 && b < 256 && c4 < 256 && d < 256)
                    q.ip = a | (b << 8) | (c4 << 16) | ((uint32_t)d << 24);
            }
        }
        buf[need] = 0;
        q.body = buf + hdr_end;
        q.body_n = need - hdr_end;
    }
    handle(c, &q);
}

/* Restart Server (the web page's button): Linux re-runs this program in place (server_main.c: the same
 * process, so an AppImage stays mounted); Windows asks the frame process (the tray) to start a new copy and
 * close: the new copy waits for this one to end before it takes the ports (main.c, H2_RESTART_WAIT). */
#ifdef H2_LINUX_SERVER
void h2_server_restart(void);
#else
#define UI_RESTART_MSG (WM_APP + 0x63)    /* h2_server_ui.inc */
#endif
static DWORD WINAPI web_restart_thread(void *arg)
{
    (void)arg;
    Sleep(700);                            /* the page has its answer */
#ifdef H2_LINUX_SERVER
    h2_server_restart();
#else
    {
        const char *fh = getenv("H2_FRAME_HWND");
        HWND frame = fh ? (HWND)(ULONG_PTR)_strtoui64(fh, NULL, 10) : NULL;
        if (!frame || !PostMessageA(frame, UI_RESTART_MSG, 0, 0))
            srv_log("web: restart: no server window to ask (stop and start the server yourself)\n");
    }
#endif
    return 0;
}
static DWORD WINAPI web_thread(void *arg)
{
    WSADATA wd;
    SOCKET ls;
    struct sockaddr_in a;
    int yes = 1;
    (void)arg;
    if (WSAStartup(MAKEWORD(2, 2), &wd)) { srv_log("web: no sockets\n"); return 0; }
    ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&yes, sizeof yes);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)s_web_port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 16)) {
        srv_log("web: port %d is taken: no web page (set [web] port= in " SRV_INI_TXT ")\n", s_web_port);
        closesocket(ls);
        return 0;
    }
#if !defined(_WIN32)
    {   /* the addresses to open: on Linux the host name resolves to 127.0.1.1 (/etc/hosts), so list the
         * interfaces instead, without loopback */
        struct ifaddrs *ifs = NULL, *f;
        int shown = 0;
        if (!getifaddrs(&ifs)) {
            for (f = ifs; f; f = f->ifa_next) {
                unsigned char *ip;
                if (!f->ifa_addr || f->ifa_addr->sa_family != AF_INET) continue;
                ip = (unsigned char *)&((struct sockaddr_in *)f->ifa_addr)->sin_addr;
                if (ip[0] == 127) continue;
                srv_log("web: open http://%u.%u.%u.%u:%d/ (%s)\n", ip[0], ip[1], ip[2], ip[3], s_web_port, web_pw_where());
                shown++;
            }
            freeifaddrs(ifs);
        }
        if (!shown) srv_log("web: open http://<this machine's address>:%d/ (%s)\n", s_web_port, web_pw_where());
    }
#else
    {   /* the addresses to open */
        char host[256];
        struct addrinfo hints, *res = NULL, *r;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET;
        if (!gethostname(host, sizeof host) && !getaddrinfo(host, NULL, &hints, &res)) {
            for (r = res; r; r = r->ai_next) {
                struct sockaddr_in *sa = (struct sockaddr_in *)r->ai_addr;
                unsigned char *ip = (unsigned char *)&sa->sin_addr;
                srv_log("web: open http://%u.%u.%u.%u:%d/ (%s)\n", ip[0], ip[1], ip[2], ip[3], s_web_port, web_pw_where());
            }
            freeaddrinfo(res);
        }
    }
#endif
    for (;;) {
        struct sockaddr_in from;
        int fl = sizeof from;
        SOCKET c = accept(ls, (struct sockaddr *)&from, &fl);
        if (c == INVALID_SOCKET) { Sleep(100); continue; }
        serve(c, from.sin_addr.s_addr);
        shutdown(c, SD_SEND);
        closesocket(c);
    }
}

static void web_start(void)
{
    InitializeCriticalSection(&s_mod_cs);
    s_job_done = CreateEventA(NULL, TRUE, FALSE, NULL);
    s_web_on = GetPrivateProfileIntA("web", "enabled", 1, s_ini);
    s_web_port = GetPrivateProfileIntA("web", "port", 8080, s_ini);
    GetPrivateProfileStringA("web", "password", "", s_web_pw, sizeof s_web_pw, s_ini);
    {   /* container settings (Docker / Unraid templates) win over server.ini; the password is not written anywhere */
        const char *e = getenv("H2_WEB_PORT");
        if (e && atoi(e) > 0 && atoi(e) < 65536) { s_web_port = atoi(e); s_web_on = 1; }
        e = getenv("H2_WEB_PASSWORD");
        if (e && *e) { snprintf(s_web_pw, sizeof s_web_pw, "%s", e); s_web_on = 1; s_web_pw_env = 1; }
    }
    bans_load();
    devs_load();
    stats_start();
    InterlockedExchange(&s_mod_ready, 1);   /* bans apply with or without the web page */
    if (!s_web_on) return;
    if (!s_web_pw[0])
        srv_log("web: no password yet: open the page below in a browser on your network and create one there "
                "(or set [web] password= in " SRV_INI_TXT ")\n");
    s_web_thread_up = 1;
    CreateThread(NULL, 0, web_thread, NULL, 0, NULL);
}
/* the tray's "Open UI (Create Password to Enable)" (tray_linux.c, 2026-12-09): save the password in data\server.ini
 * ([web] enabled=1, password=...) and turn the page on now, without a restart. 0 = done; -1 = not a usable
 * password (empty, too long, or a line break: one ini line). */
static int h2_server_web_set_password_from(const char *pw, const char *where)
{
    size_t n = pw ? strlen(pw) : 0;
    if (!n || n >= sizeof s_web_pw || strpbrk(pw, "\r\n")) return -1;
    WritePrivateProfileStringA("web", "enabled", "1", s_ini);
    WritePrivateProfileStringA("web", "password", pw, s_ini);
    snprintf(s_web_pw, sizeof s_web_pw, "%s", pw);
    s_web_on = 1;
    srv_log("web: a password was set from %s: the web page is on (port %d)\n", where, s_web_port);
    if (!s_web_thread_up) {
        s_web_thread_up = 1;
        CreateThread(NULL, 0, web_thread, NULL, 0, NULL);
    }
    return 0;
}
int h2_server_web_set_password(const char *pw) { return h2_server_web_set_password_from(pw, "the tray"); }
#include "h2_server_stats.inc"   /* the history behind the Statistics view */
/* the machines of the people in the lobby (wait_tell) */
/* the machine of session player `slot` sent something in the last 2 s (an unknown one: yes) */
static int player_heard(uint32_t slot)
{
    WebLobbyPlayer pl[16];
    int k = lobby_list(pl, 16), i;
    uint8_t mac[6];
    for (i = 0; i < k; i++)
        if (pl[i].slot == (int)slot) return !id_mac(pl[i].id, mac) || nvlink_mac_ago(mac) < 2000;
    return 0;
}
static int lobby_macs(uint8_t macs[16][6])
{
    WebLobbyPlayer pl[16];
    int k = lobby_list(pl, 16), i, n = 0;
    for (i = 0; i < k; i++) if (!pl[i].self && id_mac(pl[i].id, macs[n])) n++;
    return n;
}
