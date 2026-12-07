/* h2_server_web.inc: the dedicated server's web page (dev, 2026-12-07). Included at the end of h2_server.c, so it
 * uses that file's state (playlist, screens, guest calls).
 *
 * data\server.ini [web]: enabled (1), port (8080), password (required: no password, no web page).
 * Reachable from the LAN. Login sets an HttpOnly SameSite=Strict cookie; every POST also needs the header X-H2: 1.
 * Five wrong passwords from one address lock it out for a minute.
 *
 * The page itself is data\webui\index.html. The API (JSON out, form-encoded in):
 *   POST /api/login password=        POST /api/logout
 *   GET  /api/state                  status, lobby players, match players, playlist, bans
 *   GET  /api/tables                 maps and game types
 *   GET  /api/catalog                the game's option catalog (setting index, name, values), read in the lobby
 *   GET  /api/values?type=Slayer     a game type's own option values
 *   POST /api/playlist list=         playlist lines, "Type | Map | host | score=N | time=M | o<setting>=<value>"
 *   POST /api/server                 min_players, start_delay, countdown, host
 *   POST /api/goto i=  /api/skip  /api/start  /api/end
 *   POST /api/kick slot=  /api/ban slot=  /api/unban i=  /api/lock on=
 *   GET  /api/log                    the last lines of data\logs\server.log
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
#include <ntsecapi.h>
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
    wchar_t w[128];
    int i;
    if (max > 127) max = 127;
    int o = 0;
    for (i = 0; i < max; i++) {
        wchar_t ch = (wchar_t)MEM16(a + i * 2);
        if (!ch) break;
        if (ch >= 32 && ch != 0x7F && (ch < 0xE000 || ch > 0xF8FF)) w[o++] = ch;   /* no control or private glyphs */
    }
    while (o > 0 && (w[o - 1] == L' ' || w[o - 1] == 0xA0 || w[o - 1] == 0x3000)) o--;
    w[o] = 0;
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, outn, NULL, NULL)) out[0] = 0;
}

/* ---- settings ---- */
static int s_web_on, s_web_port = 8080;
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

static void bans_path(char *p, int n) { snprintf(p, n, "%s\\data\\server_bans.txt", s_dir); }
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
static void web_frame(void)
{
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
typedef struct { char method[8], path[256], query[512], cookie[512]; int xh2; char *body; int body_n; uint32_t ip; } WebReq;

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
                      code == 404 ? "Not Found" : code == 429 ? "Too Many Requests" : "Error",
                      type, (unsigned)n, extra ? extra : "");
    send_all(s, h, hn);
    if (n) send_all(s, body, (int)n);
}
static void reply_json(SOCKET s, int code, const char *json) { reply(s, code, "application/json; charset=utf-8", json, strlen(json), NULL); }

/* sessions and login limits */
typedef struct { char tok[33]; DWORD t; } WebTok;
static WebTok s_toks[16];
typedef struct { uint32_t ip; int fails; DWORD until; } WebFail;
static WebFail s_fails[32];

static int token_ok(const char *cookie)
{
    const char *p = strstr(cookie, "h2srv=");
    int i;
    char tok[33];
    if (!p) return 0;
    p += 6;
    for (i = 0; i < 32 && p[i] && p[i] != ';' && p[i] != ' '; i++) tok[i] = p[i];
    tok[i] = 0;
    if (i != 32) return 0;
    for (i = 0; i < 16; i++)
        if (s_toks[i].tok[0] && !strcmp(s_toks[i].tok, tok)) {
            if (GetTickCount() - s_toks[i].t > 12u * 3600u * 1000u) { s_toks[i].tok[0] = 0; return 0; }
            return 1;
        }
    return 0;
}
static void token_new(char *out)
{
    unsigned char r[16];
    int i, slot = 0;
    DWORD oldest = 0;
    if (!RtlGenRandom(r, sizeof r)) for (i = 0; i < 16; i++) r[i] = (unsigned char)(GetTickCount() * 2654435761u >> (i & 24));
    for (i = 0; i < 16; i++) sprintf(out + i * 2, "%02x", r[i]);
    for (i = 0; i < 16; i++) {
        if (!s_toks[i].tok[0]) { slot = i; break; }
        if (GetTickCount() - s_toks[i].t > oldest) { oldest = GetTickCount() - s_toks[i].t; slot = i; }
    }
    snprintf(s_toks[slot].tok, sizeof s_toks[slot].tok, "%s", out);
    s_toks[slot].t = GetTickCount();
}
static WebFail *fail_slot(uint32_t ip)
{
    int i, free_i = -1;
    for (i = 0; i < 32; i++) {
        if (s_fails[i].ip == ip) return &s_fails[i];
        if (free_i < 0 && (!s_fails[i].ip || (LONG)(GetTickCount() - s_fails[i].until) > 600000)) free_i = i;
    }
    if (free_i < 0) free_i = (int)(GetTickCount() % 32);
    memset(&s_fails[free_i], 0, sizeof s_fails[free_i]);
    s_fails[free_i].ip = ip;
    return &s_fails[free_i];
}
static int pw_equal(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b), i;
    unsigned d = (unsigned)(la ^ lb);
    for (i = 0; i < la; i++) d |= (unsigned char)a[i] ^ (unsigned char)b[i % (lb ? lb : 1)];
    return d == 0 && la == lb;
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
}
static void api_state(Sb *b)
{
    WebLobbyPlayer pl[16];
    int n = lobby_list(pl, 16), i;
    uint32_t pool = MEM32(0x4F54F4), sb = MEM32(0x52D898);
    sb_f(b, "{\"screen\":%ld,\"phase\":\"%s\",\"entry\":%d,\"matches\":%ld,\"locked\":%s,\"after\":%ld,\"start_in\":%ld,",
         s_cur_screen, phase_name(s_cur_screen), s_list_n ? s_list_at % s_list_n : 0, s_matches,
         s_locked ? "true" : "false", s_after_at, s_cur_screen == 14 && !s_start_done ? s_enough_at : -1);
    sb_f(b, "\"min_players\":%d,\"start_delay\":%d,\"countdown\":%d,\"host\":", s_min_players, s_start_delay, s_countdown);
    sb_j(b, s_host_default);
    sb_s(b, ",\"lobby\":[");
    EnterCriticalSection(&s_mod_cs);
    for (i = 0; i < n; i++) {
        sb_f(b, "%s{\"slot\":%d,\"self\":%s,\"banned\":%s,\"name\":", i ? "," : "", pl[i].slot, pl[i].self ? "true" : "false",
             is_banned(&pl[i]) ? "true" : "false");
        sb_j(b, pl[i].name);
        sb_s(b, ",\"id\":"); sb_j(b, pl[i].id);
        sb_s(b, "}");
    }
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
    sb_s(b, "{\"maps\":[");
    if (ui && (t = MEM32(ui + 0x17C)) != 0) {
        n = MEM32(t + 0x10); e = MEM32(t + 0x14);
        for (k = 0; e && k < n && k < 200; k++) {
            char nm[64];
            if ((int)MEM32(e + k * 0xC64) < 0) continue;
            wide_to_ascii(e + k * 0xC64 + 8, 32, nm, sizeof nm);
            if (!nm[0]) continue;
            if (!first) sb_s(b, ",");
            sb_j(b, nm); first = 0;
        }
    }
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
    snprintf(p, sizeof p, "%s\\data\\logs\\server.log", s_dir);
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
    if (!strcmp(q->method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
        char p[MAX_PATH];
        FILE *f;
        snprintf(p, sizeof p, "%s\\data\\webui\\index.html", s_dir);
        if ((f = fopen(p, "rb")) != NULL) {
            char buf[8192];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0) sb_add(&b, buf, n);
            fclose(f);
            reply(c, 200, "text/html; charset=utf-8", b.p, b.n,
                  "Content-Security-Policy: default-src 'self'; style-src 'self' 'unsafe-inline'; script-src 'self' 'unsafe-inline'\r\n");
        } else reply(c, 404, "text/plain", "data\\webui\\index.html is missing", 33, NULL);
        sb_free(&b);
        return;
    }
    if (strncmp(path, "/api/", 5)) { reply(c, 404, "text/plain", "not found", 9, NULL); return; }
    if (!strcmp(q->method, "POST") && !q->xh2) { reply_json(c, 403, "{\"error\":\"missing X-H2 header\"}"); return; }
    if (!strcmp(path, "/api/login") && !strcmp(q->method, "POST")) {
        WebFail *f = fail_slot(q->ip);
        char pw[160], tok[40], ck[160];
        if (f->fails >= 5 && (LONG)(GetTickCount() - f->until) < 0) { reply_json(c, 429, "{\"error\":\"too many tries: wait a minute\"}"); return; }
        form_get(q->body ? q->body : "", "password", pw, sizeof pw);
        if (!pw_equal(pw, s_web_pw)) {
            f->fails++;
            if (f->fails >= 5) { f->until = GetTickCount() + 60000; srv_log("web: 5 wrong passwords from %u.%u.%u.%u: locked for a minute\n",
                q->ip & 255, (q->ip >> 8) & 255, (q->ip >> 16) & 255, q->ip >> 24); }
            Sleep(400);
            reply_json(c, 401, "{\"error\":\"wrong password\"}");
            return;
        }
        f->fails = 0;
        token_new(tok);
        snprintf(ck, sizeof ck, "Set-Cookie: h2srv=%s; HttpOnly; SameSite=Strict; Path=/; Max-Age=43200\r\n", tok);
        reply(c, 200, "application/json", "{\"ok\":true}", 11, ck);
        srv_log("web: login from %u.%u.%u.%u\n", q->ip & 255, (q->ip >> 8) & 255, (q->ip >> 16) & 255, q->ip >> 24);
        return;
    }
    if (!token_ok(q->cookie)) { reply_json(c, 401, "{\"error\":\"login\"}"); return; }
    if (!strcmp(path, "/api/logout")) {
        int i;
        for (i = 0; i < 16; i++) if (s_toks[i].tok[0] && strstr(q->cookie, s_toks[i].tok)) s_toks[i].tok[0] = 0;
        reply_json(c, 200, "{\"ok\":true}");
        return;
    }
    if (!strcmp(q->method, "GET")) {
        if (!strcmp(path, "/api/state")) api_state(&b);
        else if (!strcmp(path, "/api/tables")) api_tables(&b);
        else if (!strcmp(path, "/api/log")) api_log(&b);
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
        reply(c, 200, "application/json; charset=utf-8", b.p ? b.p : "{}", b.p ? b.n : 2, NULL);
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
        } else if (!strcmp(path, "/api/server")) {
            char v[32], host[16];
            int mp = form_int(body, "min_players", s_min_players), sd = form_int(body, "start_delay", s_start_delay),
                cd = form_int(body, "countdown", s_countdown);
            if (mp < 1) mp = 1; if (mp > 15) mp = 15;
            if (sd < 0) sd = 0; if (sd > 600) sd = 600;
            if (cd < 3) cd = 3; if (cd > 60) cd = 60;
            s_min_players = mp; s_start_delay = sd; s_countdown = cd;
            snprintf(v, sizeof v, "%d", mp); WritePrivateProfileStringA("server", "min_players", v, s_ini);
            snprintf(v, sizeof v, "%d", sd); WritePrivateProfileStringA("server", "start_delay", v, s_ini);
            snprintf(v, sizeof v, "%d", cd); WritePrivateProfileStringA("server", "countdown", v, s_ini);
            if (form_get(body, "host", host, sizeof host) && (!_stricmp(host, "spectator") || !_stricmp(host, "bot"))) {
                snprintf(s_host_default, sizeof s_host_default, "%s", host);
                WritePrivateProfileStringA("server", "host", host, s_ini);
            }
            srv_log("web: server settings: min_players %d, start_delay %d s, countdown %d s, host %s\n", mp, sd, cd, s_host_default);
        } else if (!strcmp(path, "/api/goto") || !strcmp(path, "/api/skip")) {
            int i = !strcmp(path, "/api/skip") ? (s_list_at + 1) % (s_list_n ? s_list_n : 1) : form_int(body, "i", -1);
            if (i < 0 || i >= s_list_n) { reply_json(c, 400, "{\"error\":\"no such entry\"}"); return; }
            InterlockedExchange(&s_cmd_goto, i);
        } else if (!strcmp(path, "/api/start")) {
            InterlockedExchange(&s_cmd_start, 1);
        } else if (!strcmp(path, "/api/end")) {
            if (s_cur_screen != 231) { reply_json(c, 400, "{\"error\":\"no match is running\"}"); return; }
            InterlockedExchange(&s_want_end, 1);
        } else if (!strcmp(path, "/api/kick") || !strcmp(path, "/api/ban")) {
            WebLobbyPlayer pl[16];
            int n = lobby_list(pl, 16), slot = form_int(body, "slot", -1), i;
            for (i = 0; i < n; i++) if (pl[i].slot == slot) break;
            if (i == n) { reply_json(c, 400, "{\"error\":\"no such player\"}"); return; }
            if (pl[i].self) { reply_json(c, 400, "{\"error\":\"that is the server itself\"}"); return; }
            if (!strcmp(path, "/api/ban")) {
                EnterCriticalSection(&s_mod_cs);
                if (s_ban_n < WEB_MAX_BANS) {
                    snprintf(s_bans[s_ban_n].name, sizeof s_bans[s_ban_n].name, "%s", pl[i].name);
                    snprintf(s_bans[s_ban_n].id, sizeof s_bans[s_ban_n].id, "%s", pl[i].id);
                    s_ban_n++;
                    bans_save();
                }
                LeaveCriticalSection(&s_mod_cs);
                srv_log("web: banned %s\n", pl[i].name);
            } else srv_log("web: kick %s\n", pl[i].name);
            InterlockedOr(&s_kick_mask, 1 << slot);
        } else if (!strcmp(path, "/api/unban")) {
            int i = form_int(body, "i", -1);
            EnterCriticalSection(&s_mod_cs);
            if (i >= 0 && i < s_ban_n) {
                srv_log("web: unbanned %s\n", s_bans[i].name);
                memmove(&s_bans[i], &s_bans[i + 1], (s_ban_n - i - 1) * sizeof s_bans[0]);
                s_ban_n--;
                bans_save();
            }
            LeaveCriticalSection(&s_mod_cs);
        } else if (!strcmp(path, "/api/lock")) {
            int on = form_int(body, "on", 0);
            EnterCriticalSection(&s_mod_cs);
            if (on) {
                WebLobbyPlayer pl[16];
                int n = lobby_list(pl, 16), i;
                s_lock_n = 0;
                for (i = 0; i < n && s_lock_n < 16; i++) snprintf(s_lock_ids[s_lock_n++], sizeof s_lock_ids[0], "%s", pl[i].id);
            }
            InterlockedExchange(&s_locked, on ? 1 : 0);
            LeaveCriticalSection(&s_mod_cs);
            srv_log("web: lobby %s\n", on ? "locked (new players are kicked)" : "open");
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
        }
        buf[need] = 0;
        q.body = buf + hdr_end;
        q.body_n = need - hdr_end;
    }
    handle(c, &q);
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
        srv_log("web: port %d is taken: no web page (set [web] port= in data\\server.ini)\n", s_web_port);
        closesocket(ls);
        return 0;
    }
    {   /* the addresses to open */
        char host[256];
        struct addrinfo hints, *res = NULL, *r;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET;
        if (!gethostname(host, sizeof host) && !getaddrinfo(host, NULL, &hints, &res)) {
            for (r = res; r; r = r->ai_next) {
                struct sockaddr_in *sa = (struct sockaddr_in *)r->ai_addr;
                unsigned char *ip = (unsigned char *)&sa->sin_addr;
                srv_log("web: open http://%u.%u.%u.%u:%d/ (password in data\\server.ini [web])\n", ip[0], ip[1], ip[2], ip[3], s_web_port);
            }
            freeaddrinfo(res);
        }
    }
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
    bans_load();
    InterlockedExchange(&s_mod_ready, 1);   /* bans apply with or without the web page */
    if (!s_web_on) return;
    if (!s_web_pw[0]) {
        srv_log("web: off: set a password in data\\server.ini ([web] password=...) to manage the server from a browser\n");
        return;
    }
    CreateThread(NULL, 0, web_thread, NULL, 0, NULL);
}
