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
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <wchar.h>
#include <stdarg.h>
#include "gen/recomp_types.h"

extern volatile LONG g_h2_screen_id, g_h2_screen_seq;   /* h2_diag.c */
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
} SrvEntry;
static CRITICAL_SECTION s_list_cs;   /* s_list: the web page can replace it while the game thread reads it */

static int s_on = -1;
static char s_ini[MAX_PATH], s_dir[MAX_PATH];
static int s_min_players = 1, s_start_delay = 15, s_countdown = 10, s_score_default = -1, s_minutes_default = -1;
static char s_host_default[16] = "spectator";
static SrvEntry s_list[SRV_MAX_LIST];
static int s_list_n, s_list_at;
static int s_trace_player;   /* dev: [server] trace_player=1 */

/* ---- log: the game log ([SERVER] lines) and data\logs\server.log ---- */
static CRITICAL_SECTION s_log_cs;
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
    vsnprintf(line + o, sizeof line - o, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[SERVER] %s", line + o);
    EnterCriticalSection(&s_log_cs);
    snprintf(p, sizeof p, "%s\\data\\logs\\server.log", s_dir);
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
            if (nm[0]) o += snprintf(line + o, sizeof line - o, " %s,", nm);
        }
        srv_log("%s\n", line);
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
static void load_config(void)
{
    static char buf[65536];
    char *p;
    GetPrivateProfileStringA("server", "host", "spectator", s_host_default, sizeof s_host_default, s_ini);
    s_min_players = GetPrivateProfileIntA("server", "min_players", 1, s_ini);
    s_start_delay = GetPrivateProfileIntA("server", "start_delay", 15, s_ini);
    s_countdown = GetPrivateProfileIntA("server", "countdown", 10, s_ini);
    s_score_default = GetPrivateProfileIntA("server", "score", -1, s_ini);
    s_minutes_default = GetPrivateProfileIntA("server", "time", -1, s_ini);
    s_trace_player = GetPrivateProfileIntA("server", "trace_player", 0, s_ini);
    if (s_min_players < 1) s_min_players = 1;
    if (s_countdown < 3) s_countdown = 3;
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
            else if (f[k][0]) snprintf(e->host, sizeof e->host, "%s", f[k]);
        }
        s_list_n++;
    }
    if (!s_list_n) {
        memset(&s_list[0], 0, sizeof s_list[0]);
        snprintf(s_list[0].type, sizeof s_list[0].type, "Slayer");
        snprintf(s_list[0].map, sizeof s_list[0].map, "Lockout");
        snprintf(s_list[0].host, sizeof s_list[0].host, "%s", s_host_default);
        s_list[0].score = s_score_default; s_list[0].minutes = s_minutes_default;
        s_list_n = 1;
    }
    if (s_list_at >= s_list_n) s_list_at = 0;
    LeaveCriticalSection(&s_list_cs);
}

int h2_server_on(void)
{
    if (s_on < 0) {
        char *sl;
        GetModuleFileNameA(NULL, s_dir, sizeof s_dir);
        if ((sl = strrchr(s_dir, '\\')) != NULL) *sl = 0;
        snprintf(s_ini, sizeof s_ini, "%s\\data\\server.ini", s_dir);
        s_on = GetPrivateProfileIntA("server", "enabled", 0, s_ini) ? 1 : 0;
    }
    return s_on;
}

/* ---- pad 0 presses (chained in front of any other filter, e.g. the bots') ---- */
typedef struct { uint8_t dig, ana; DWORD from, to; } SrvPress;
static SrvPress s_press[8];
static volatile LONG s_press_n;
static void (*s_prev_filter)(int pad, uint8_t *report);
#define B_A 0x01
#define B_B 0x02
#define D_UP 0x01
#define D_DOWN 0x02
#define D_START 0x10
static void press(uint8_t dig, uint8_t ana, DWORD delay_ms)
{
    LONG n = s_press_n;
    DWORD at = GetTickCount() + delay_ms;
    if (n >= 8) return;
    s_press[n].dig = dig; s_press[n].ana = ana; s_press[n].from = at; s_press[n].to = at + 90;
    InterlockedExchange(&s_press_n, n + 1);
}
static void srv_filter(int pad, uint8_t *out)
{
    if (s_prev_filter) s_prev_filter(pad, out);
    if (pad == 0 && s_press_n) {
        DWORD now = GetTickCount();
        LONG n = s_press_n, i, live = 0;
        for (i = 0; i < n; i++) {
            SrvPress *p = &s_press[i];
            if ((LONG)(now - p->from) >= 0 && (LONG)(now - p->to) < 0) {
                int j;
                out[2] |= p->dig;
                for (j = 0; j < 8; j++) if (p->ana & (1u << j)) out[4 + j] = 0xFF;
            }
            if ((LONG)(now - p->to) < 0) live = 1;
        }
        if (!live) InterlockedExchange(&s_press_n, 0);
    }
}

/* ---- host slot: the pad-0 bot (dev builds with h2_bot.c) through data\bot.txt ---- */
static void set_host(const char *host)
{
    char p[MAX_PATH];
    FILE *f;
    snprintf(p, sizeof p, "%s\\data\\bot.txt", s_dir);
    if ((f = fopen(p, "w")) != NULL) {
        fputs(!_stricmp(host, "bot") ? "lead\n" : "off\n", f);
        fclose(f);
    }
}

/* ---- the lobby: work for the game thread ---- */
static volatile LONG s_want_setup, s_want_start;   /* set by the menu thread, done by h2_server_frame */
static volatile LONG s_setup_done, s_start_done;
static volatile LONG s_in_lobby;
static volatile LONG s_spectator;   /* this match: the server's own player never spawns */
/* the web page's commands (h2_server_web.inc), done by the menu thread */
static volatile LONG s_cmd_goto = -1;    /* play this playlist entry next (now if in the lobby, else after the match) */
static volatile LONG s_cmd_start;        /* start now, whatever min_players says */
static volatile LONG s_after_at = -1;    /* the entry after the current match (a goto during a match) */
static volatile LONG s_cur_screen = -1, s_matches, s_enough_at;   /* for the web page's status */
static volatile LONG s_want_end;         /* end the match (game thread) */
static void web_moderate(void);          /* bans and lobby lock, every 100 ms on the menu thread */
static void web_frame(void);             /* the web page's game-thread work, from h2_server_frame */
static void web_start(void);             /* the web page (data\server.ini [web]) */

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

static void do_setup(void)
{
    SrvEntry ent, *e = &ent;
    char mapname[64] = "";
    int map;
    uint32_t var, a[1], r1 = 0, r2 = 0;
    static int listed;
    EnterCriticalSection(&s_list_cs);
    ent = s_list[s_list_at % s_list_n];
    LeaveCriticalSection(&s_list_cs);
    map = find_map(e->map, mapname, sizeof mapname);
    var = find_type(e->type);
    if (!listed) { listed = 1; list_tables(); }
    if (var) {
        /* the lobby copies the game type, so a changed copy can live on the guest stack for the call:
         * +0x50 score to win, +0x54 time limit in seconds (traced 2026-12-07: 25 and 480 = 8 minutes) */
        uint32_t sp = g_esp, copy = (g_esp - 0x400u) & ~15u, k;
        int o;
        for (k = 0; k < 0x130; k += 4) MEM32(copy + k) = MEM32(var + k);
        g_esp = copy - 0x40;
        for (o = 0; o < e->opt_n; o++) option_set(copy, e->opt_idx[o], e->opt_val[o]);
        if (e->score >= 0) MEM32(copy + 0x50) = (uint32_t)e->score;
        if (e->minutes >= 0) MEM32(copy + 0x54) = (uint32_t)e->minutes * 60u;
        a[0] = copy;
        r1 = guest_call(sub_00194F1B, 0, 0, a, 1, 0x001950A3u) & 0xFF;
        g_esp = sp;
    }
    if (map >= 0) { a[0] = 0xFFFFFFFFu; r2 = guest_call(sub_00194EE5, 0, (uint32_t)map, a, 1, 0x00195073u) & 0xFF; }
    srv_log("playlist %d/%d: %s on %s (host %s, score %d, time %d min, %d option(s)): game type %s, map %s (id %d)\n",
            s_list_at % s_list_n + 1, s_list_n, e->type, e->map, e->host,
            e->score >= 0 ? e->score : var ? (int)MEM32(var + 0x50) : -1,
            e->minutes >= 0 ? e->minutes : var ? (int)MEM32(var + 0x54) / 60 : -1, e->opt_n,
            !var ? "NOT FOUND" : r1 ? "set" : "refused", map < 0 ? "NOT FOUND" : r2 ? "set" : "refused", map);
    set_host(e->host);
    InterlockedExchange(&s_spectator, !_stricmp(e->host, "spectator"));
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
void h2_server_frame(void)
{
    if (s_on != 1) return;   /* h2_server_init (co-op setup) set it up */
    if (s_trace_player) trace_player();
    if (s_want_setup && !s_setup_done && s_in_lobby) { do_setup(); InterlockedExchange(&s_setup_done, 1); }
    if (s_want_start && !s_start_done && s_in_lobby) { do_start(); InterlockedExchange(&s_start_done, 1); }
    web_frame();
}

static uint32_t lobby_players(void)
{
    uint32_t s = MEM32(0x535F34);
    if (!s) return 0;
    if (MEM32(s + 0x741C) == 0) return 0;
    return MEM32(s + 0x1118);
}

/* ---- the menu walk and the lobby rules (own thread) ---- */
static DWORD WINAPI srv_thread(void *arg)
{
    /* cur: the screen we believe is on top. The game only reports screens as they open, so after a B that closes
     * one, cur is set back to the screen under it by hand. prev: the one before cur. */
    LONG seen_seq = -1, cur = -1, prev = -1;
    DWORD screen_since = GetTickCount(), last_press = 0, enough_since = 0, last_status = 0;
    int cursor = 0;            /* main menu: 0 Campaign, 1 Xbox Live, 2 Split Screen, 3 System Link, 4 Settings */
    int matches = 0, ever_lobby = 0;
    uint32_t last_players = 0;
    (void)arg;
    Sleep(3000);
    srv_log("server on: %d playlist entries, min_players %d, start_delay %d s, countdown %d s, host %s\n",
            s_list_n, s_min_players, s_start_delay, s_countdown, s_host_default);
    for (;;) {
        DWORD now = GetTickCount();
        LONG seq = g_h2_screen_seq;
        if (seq != seen_seq) {
            LONG id = g_h2_screen_id;
            seen_seq = seq; screen_since = now;
            prev = cur; cur = id;
            srv_log("screen %ld (after %ld)\n", id, prev);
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
            } else if (id == 14 && (prev == 13 || s_start_done || ever_lobby)) {
                /* System Link's lobby (first time, or back from a match): set up the next entry */
                if (s_start_done) {
                    if (s_after_at >= 0) { s_list_at = s_after_at; InterlockedExchange(&s_after_at, -1); }
                    else s_list_at++;
                    matches++;
                }
                ever_lobby = 1;
                InterlockedExchange(&s_setup_done, 0); InterlockedExchange(&s_start_done, 0);
                InterlockedExchange(&s_want_start, 0); InterlockedExchange(&s_want_setup, 1);
                enough_since = 0;
            }
        }
        InterlockedExchange(&s_in_lobby, cur == 14);
        s_cur_screen = cur; s_matches = matches;
        if (s_cmd_goto >= 0) {
            LONG want = InterlockedExchange(&s_cmd_goto, -1);
            if (cur == 14 && ever_lobby && !s_start_done && !s_want_start) {
                /* in the lobby: set the chosen entry up now */
                s_list_at = want;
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
            if (cur == 14 && s_setup_done && !s_want_start) {
                srv_log("web: start now (%u player(s) in the lobby)\n", lobby_players());
                InterlockedExchange(&s_want_start, 1);
            }
        }
        web_moderate();
        if ((LONG)(now - last_press) > 0 && (LONG)(now - screen_since) >= 0) {
            DWORD on = now - screen_since;
            switch (cur) {
            case 5: case 9:                                                                      /* title */
                if (on > 3000) { press(D_START, 0, 0); last_press = now + 3000; }
                break;
            case 10:                                                                             /* remembered profile */
                if (on > 2500) { press(0, B_A, 0); last_press = now + 4000; }
                break;
            case 20:                                                                             /* sign in to Live */
                if (prev == 6) {
                    /* A on Xbox Live by mistake: cancel */
                    if (on > 2000) {
                        press(0, B_B, 0);
                        cur = 6; prev = -1; screen_since = now + 3000; last_press = now + 3000;
                    }
                } else if (on > 2500) { press(0, B_A, 0); last_press = now + 4000; }            /* Don't Sign In */
                break;
            case 6:                                                                              /* main menu */
                if (on > 4000) {
                    /* System Link is the 4th item. Presses 1.2 s apart: closer ones were dropped (2026-12-07). */
                    int k, n = 3 - cursor;
                    DWORD t = 0;
                    for (k = 0; k < n && k < 4; k++, t += 1200) press(D_DOWN, 0, t);
                    for (k = 0; k < -n && k < 4; k++, t += 1200) press(D_UP, 0, t);
                    press(0, B_A, t + 800);
                    srv_log("main menu: cursor %d, %d move(s), then A\n", cursor, n);
                    cursor = 3;
                    last_press = now + t + 6000;
                }
                break;
            case 30:                                                                             /* 4 boxes: continue */
                if (on > 2500) { press(0, B_A, 0); last_press = now + 4000; }
                break;
            case 13:                                                                             /* Create New Game */
                if (on > 3000) { press(0, B_A, 0); last_press = now + 5000; }
                break;
            case 14:
                break;
            default:
                /* before the first lobby, a screen the walk opened by mistake: back out after 20 s */
                if (!ever_lobby && (on > 20000 || (prev == 6 && on > 2500))) {
                    press(0, B_B, 0); last_press = now + 5000;
                    srv_log("screen %ld: B\n", cur);
                    cur = prev; prev = -1; screen_since = now + 3000;
                }
                /* after a match: the carnage report (or any screen over the game): B takes the host back to
                 * the pregame lobby (2026-12-07 on Origin), which sets up the next playlist entry */
                else if (ever_lobby && s_start_done && cur != 231 && on > 10000) {
                    press(0, B_B, 0); last_press = now + 6000;
                    srv_log("after the match: screen %ld, B to the lobby\n", cur);
                }
                break;
            }
        }
        if (cur == 14 && s_setup_done && !s_want_start) {
            uint32_t pl = lobby_players(), others = pl ? pl - 1 : 0;
            if (pl != last_players) { srv_log("lobby: %u player(s), %u joined\n", pl, others); last_players = pl; }
            s_enough_at = enough_since ? (LONG)(enough_since + s_start_delay * 1000 - now) : -1;
            if ((int)others >= s_min_players) {
                if (!enough_since) { enough_since = now; srv_log("enough players: starting in %d s\n", s_start_delay); }
                else if ((LONG)(now - enough_since) >= s_start_delay * 1000) InterlockedExchange(&s_want_start, 1);
            } else if (enough_since) { enough_since = 0; srv_log("not enough players any more: waiting\n"); }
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
    InitializeCriticalSection(&s_log_cs);
    InitializeCriticalSection(&s_list_cs);
    load_config();
    s_prev_filter = g_usb_gamepad_report_filter;
    g_usb_gamepad_report_filter = srv_filter;
    CreateThread(NULL, 0, srv_thread, NULL, 0, NULL);
    web_start();
}

/* ---- headless ([server] headless=1, the default with the server on) ----
 * The game process skips its draws (d3d11_backend.c asks h2_server_headless); the frame process (h2_frame.c) keeps
 * its window hidden and shows a console with data\logs\server.log as it grows. Closing the console closes the game. */
int h2_server_headless(void)
{
    static int v = -1;
    if (v < 0) v = h2_server_on() && GetPrivateProfileIntA("server", "headless", 1, s_ini) ? 1 : 0;
    return v;
}

static HWND s_console_frame;
static long s_console_at;
static BOOL WINAPI console_ctrl(DWORD type)
{
    (void)type;
    if (s_console_frame) PostMessageA(s_console_frame, WM_CLOSE, 0, 0);
    return TRUE;
}
void h2_server_console_open(HWND frame)
{
    char p[MAX_PATH];
    FILE *f;
    s_console_frame = frame;
    AllocConsole();
    SetConsoleTitleA("Halo 2 Recomp - System Link server");
    SetConsoleCtrlHandler(console_ctrl, TRUE);
    {
        static const char hello[] = "Halo 2 Recomp dedicated server. Settings and playlist: data\\server.ini. Close this window to stop.\r\n\r\n";
        DWORD w;
        WriteConsoleA(GetStdHandle(STD_OUTPUT_HANDLE), hello, (DWORD)(sizeof hello - 1), &w, NULL);
    }
    snprintf(p, sizeof p, "%s\\data\\logs\\server.log", s_dir);
    if ((f = fopen(p, "rb")) != NULL) { fseek(f, 0, SEEK_END); s_console_at = ftell(f); fclose(f); }
}
void h2_server_console_tick(void)
{
    char p[MAX_PATH], buf[4096];
    FILE *f;
    size_t n;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD w;
    snprintf(p, sizeof p, "%s\\data\\logs\\server.log", s_dir);
    if ((f = fopen(p, "rb")) == NULL) return;
    fseek(f, 0, SEEK_END);
    if (ftell(f) < s_console_at) s_console_at = 0;           /* a new log */
    fseek(f, s_console_at, SEEK_SET);
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) { WriteConsoleA(out, buf, (DWORD)n, &w, NULL); s_console_at += (long)n; }
    fclose(f);
}

#include "h2_server_web.inc"
