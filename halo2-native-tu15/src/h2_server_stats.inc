/* h2_server_stats.inc: the dedicated server's history for the web page's Statistics view (2026-12-17). Included at the
 * end of h2_server_web.inc.
 *
 * The user: "a history / stats screen. So I can see the users that joined, how many, game played, etc. a full
 * statistics page so I can monitor all usage of the server", "a general ping of each user", "how long a user waited
 * in a lobby waiting for a match".
 *
 * Once a second on the game thread (stats_frame) the lobby's people (the server's own player and its bots left out)
 * and the screen are compared with the last second's, and what changed is added to data\server_stats.txt, one event
 * per line, fields split by tabs (names can't hold a tab or a line break: wide_to_utf8 drops control characters):
 *   S  time  version                                         the server started (a session still open before it ended
 *                                                            then: the page closes it at its last T)
 *   J  time  machine  name                                   someone joined the lobby
 *   L  time  machine  name  seconds  matches  waited  ping  ping_max  waiting   they left: time on the server, matches
 *                                                            played, seconds waited in the lobby for a match in all, their
 *                                                            average and highest ping (ms, -1 unknown), and how long they
 *                                                            had been waiting when they left (0: not waiting)
 *   M  time  seconds  type  map  people  others              a match ended (time = its start): people from other PCs,
 *                                                            others = the server's own player and bots
 *   m  time  machine  name  team  score  ping  wait          one player of that match (machine "" = server/bot), its
 *                                                            final score, average ping in it and the wait before it
 *   T  time  people                                          every minute while anyone is on (a crash ends sessions here)
 * Times are Unix seconds. machine = the 36-byte network address the lobby keeps (hex), the id bans use; bytes 10..15
 * are the machine's Ethernet address, which the network link pings (nvlink_peer_ping, every 2 s; builds before 1.2.4
 * don't answer, so their ping is -1). The file is moved to server_stats.old.txt past 32 MB.
 * GET /api/stats?days=N gives the events of the last N days (0: all) as arrays of strings, the page adds them up. */

#define ST_MAX 32
typedef struct {
    char id[80], name[48];
    int64_t joined, wait_from;          /* wait_from: waiting in the lobby since (0: in a match) */
    int matches, waited, gone;          /* gone: seconds missing from the lobby (5 = left) */
    int ping_last, ping_loss;           /* -1: no answer */
    long long ping_sum; int ping_n, ping_max;
    long long mping_sum; int mping_n;   /* this match */
    int last_wait;                      /* the wait before this match */
    uint8_t mac[6]; int has_mac;
} StPlayer;
static StPlayer s_st[ST_MAX];
static int s_st_n;
static CRITICAL_SECTION s_st_cs;
static volatile LONG s_st_ready;
/* the running match */
typedef struct { char id[80], name[48]; int team, score, self, wait; long long ping_sum; int ping_n; } StMatchPl;
static struct { int64_t start; char type[48], map[48]; StMatchPl pl[16]; int n; } s_stm;
static int s_st_in_match;

#include "version.h"
int nvlink_peer_ping(const uint8_t mac[6], int *last_ms, int *avg_ms, int *loss_pct);   /* nvnet_link.c */
void nvlink_ping_enable(int on);
static void stats_path(char *p, int n, int old)
{
    snprintf(p, n, "%s\\%s\\%s", s_dir, h2_data_name(), old ? "server_stats.old.txt" : "server_stats.txt");
}
static void stats_write(const char *fmt, ...)
{
    char p[MAX_PATH];
    FILE *f;
    va_list ap;
    stats_path(p, sizeof p, 0);
    if ((f = fopen(p, "a")) == NULL) return;
    va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    if (ftell(f) > 32 * 1024 * 1024) {
        char o[MAX_PATH];
        fclose(f);
        stats_path(o, sizeof o, 1);
        remove(o);
        rename(p, o);
        return;
    }
    fclose(f);
}
static int hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }
static int id_mac(const char *id, uint8_t mac[6])
{
    int i;
    if (strlen(id) < 32) return 0;
    for (i = 0; i < 6; i++) {
        int a = hexv(id[20 + i * 2]), b = hexv(id[21 + i * 2]);
        if (a < 0 || b < 0) return 0;
        mac[i] = (uint8_t)(a * 16 + b);
    }
    return mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5] ? 1 : 0;
}
static int st_ping_avg(const StPlayer *p) { return p->ping_n ? (int)(p->ping_sum / p->ping_n) : -1; }

static void stats_start(void)
{
    InitializeCriticalSection(&s_st_cs);
    InterlockedExchange(&s_st_ready, 1);
    nvlink_ping_enable(1);
    stats_write("S\t%lld\t%s\n", (long long)_time64(NULL), H2N_VERSION);
}

/* the match's players from the game's player table and scoreboard (as /api/state reads them) */
static void stats_match_sample(const WebLobbyPlayer *pl, int n)
{
    uint32_t pool = MEM32(0x4F54F4), sb = MEM32(0x52D898), data;
    int i, k;
    if (!pool || !(data = MEM32(pool + 0x44))) return;
    for (i = 0; i < 16; i++) {
        uint32_t e = data + i * 0x21C;
        char nm[48];
        StMatchPl *m = NULL;
        int score = 0;
        if (!MEM16(e)) continue;
        wide_to_utf8(e + 0x44, 16, nm, sizeof nm);
        if (sb >= 0x80000000u) { score = (int)MEM32(sb + 0x20C + i * 0x1C); if (score < -999 || score > 9999) score = 0; }
        for (k = 0; k < s_stm.n; k++) if (!strcmp(s_stm.pl[k].name, nm)) { m = &s_stm.pl[k]; break; }
        if (!m) {
            if (s_stm.n >= 16) continue;
            m = &s_stm.pl[s_stm.n++];
            memset(m, 0, sizeof *m);
            snprintf(m->name, sizeof m->name, "%s", nm);
            m->self = 1;                       /* until a lobby person of that name is found */
            for (k = 0; k < n; k++)
                if (!strcmp(pl[k].name, nm)) { m->self = pl[k].self; if (!pl[k].self) snprintf(m->id, sizeof m->id, "%s", pl[k].id); break; }
            if (!m->self)
                for (k = 0; k < s_st_n; k++) if (!strcmp(s_st[k].id, m->id)) { m->wait = s_st[k].last_wait; break; }
        }
        m->team = (int)(int8_t)MEM8(e + 0xC0);
        m->score = score;
    }
}

static void stats_frame(void)
{
    static DWORD last_tick;
    static int64_t last_t;
    WebLobbyPlayer pl[16];
    DWORD tick = GetTickCount();
    int64_t now;
    int n, i, k, humans = 0, in_match;
    if (!s_st_ready || (last_tick && tick - last_tick < 1000)) return;
    last_tick = tick ? tick : 1;
    now = _time64(NULL);
    n = lobby_list(pl, 16);
    in_match = s_cur_screen == 231;
    EnterCriticalSection(&s_st_cs);
    if (n > 0) {   /* no session at all (between screens): nothing is known this second */
        for (i = 0; i < n; i++) {
            StPlayer *p = NULL;
            if (pl[i].self) continue;
            humans++;
            for (k = 0; k < s_st_n; k++)
                if (!strcmp(s_st[k].id, pl[i].id) && (pl[i].id[0] || !strcmp(s_st[k].name, pl[i].name))) { p = &s_st[k]; break; }
            if (!p) {
                if (s_st_n >= ST_MAX) continue;
                p = &s_st[s_st_n++];
                memset(p, 0, sizeof *p);
                snprintf(p->id, sizeof p->id, "%s", pl[i].id);
                snprintf(p->name, sizeof p->name, "%s", pl[i].name);
                p->joined = now;
                p->wait_from = in_match ? 0 : now;
                p->ping_last = p->ping_loss = -1; p->ping_max = -1;
                p->has_mac = id_mac(p->id, p->mac);
                stats_write("J\t%lld\t%s\t%s\n", (long long)now, p->id, p->name);
                if (in_match && s_st_in_match) {   /* joined a running match */
                    for (k = 0; k < s_stm.n; k++) if (!strcmp(s_stm.pl[k].name, p->name)) { snprintf(s_stm.pl[k].id, sizeof s_stm.pl[k].id, "%s", p->id); s_stm.pl[k].self = 0; }
                }
            }
            if (strcmp(p->name, pl[i].name)) snprintf(p->name, sizeof p->name, "%s", pl[i].name);
            p->gone = -1;   /* seen this second */
        }
        for (k = 0; k < s_st_n; k++) {
            StPlayer *p = &s_st[k];
            if (p->gone < 0) { p->gone = 0; continue; }
            if (++p->gone < 5) continue;
            {   /* left */
                int waiting = p->wait_from ? (int)(now - p->wait_from) : 0;
                stats_write("L\t%lld\t%s\t%s\t%lld\t%d\t%d\t%d\t%d\t%d\n", (long long)now, p->id, p->name,
                            (long long)(now - p->joined), p->matches, p->waited + waiting, st_ping_avg(p), p->ping_max, waiting);
                s_st[k] = s_st[--s_st_n];
                k--;
            }
        }
    } else humans = s_st_n;
    /* pings */
    for (k = 0; k < s_st_n; k++) {
        StPlayer *p = &s_st[k];
        int last, avg, loss;
        if (p->has_mac && nvlink_peer_ping(p->mac, &last, &avg, &loss)) {
            p->ping_last = last; p->ping_loss = loss;
            p->ping_sum += last; p->ping_n++;
            if (last > p->ping_max) p->ping_max = last;
            if (in_match) { p->mping_sum += last; p->mping_n++; }
        } else p->ping_last = -1;
    }
    /* matches */
    if (in_match && !s_st_in_match) {
        s_st_in_match = 1;
        memset(&s_stm, 0, sizeof s_stm);
        s_stm.start = now;
        EnterCriticalSection(&s_list_cs);
        if (s_list_n) {
            const SrvEntry *e = s_voted ? &s_voted_e : &s_list[s_list_at % s_list_n];
            snprintf(s_stm.type, sizeof s_stm.type, "%s", e->type);
            snprintf(s_stm.map, sizeof s_stm.map, "%s", e->map);
        }
        LeaveCriticalSection(&s_list_cs);
        for (k = 0; k < s_st_n; k++) {
            StPlayer *p = &s_st[k];
            p->last_wait = p->wait_from ? (int)(now - p->wait_from) : 0;
            p->waited += p->last_wait;
            p->wait_from = 0;
            p->matches++;
            p->mping_sum = 0; p->mping_n = 0;
        }
    }
    if (in_match) stats_match_sample(pl, n);
    if (!in_match && s_st_in_match) {
        int people = 0, others = 0;
        s_st_in_match = 0;
        for (i = 0; i < s_stm.n; i++) { if (s_stm.pl[i].self) others++; else people++; }
        stats_write("M\t%lld\t%lld\t%s\t%s\t%d\t%d\n", (long long)s_stm.start, (long long)(now - s_stm.start), s_stm.type,
                    s_stm.map, people, others);
        for (i = 0; i < s_stm.n; i++) {
            const StMatchPl *m = &s_stm.pl[i];
            int ping = -1;
            for (k = 0; k < s_st_n; k++)
                if (!m->self && !strcmp(s_st[k].id, m->id)) { ping = s_st[k].mping_n ? (int)(s_st[k].mping_sum / s_st[k].mping_n) : -1; break; }
            stats_write("m\t%lld\t%s\t%s\t%d\t%d\t%d\t%d\n", (long long)s_stm.start, m->self ? "" : m->id, m->name, m->team,
                        m->score, ping, m->self ? 0 : m->wait);
        }
        for (k = 0; k < s_st_n; k++) s_st[k].wait_from = now;   /* waiting for the next one */
    }
    LeaveCriticalSection(&s_st_cs);
    if (humans && (!last_t || now - last_t >= 60)) { last_t = now; stats_write("T\t%lld\t%d\n", (long long)now, humans); }
    if (!humans) last_t = 0;
}

/* a lobby person's live numbers for /api/state: ping (ms, -1 unknown), loss (%), waiting (s, -1 in a match), on (s) */
static void stats_live(const char *id, const char *name, Sb *b)
{
    int64_t now = _time64(NULL);
    int k;
    if (!s_st_ready) return;
    EnterCriticalSection(&s_st_cs);
    for (k = 0; k < s_st_n; k++)
        if (!strcmp(s_st[k].id, id) && (id[0] || !strcmp(s_st[k].name, name))) {
            const StPlayer *p = &s_st[k];
            sb_f(b, ",\"ping\":%d,\"loss\":%d,\"ping_avg\":%d,\"waiting\":%lld,\"on\":%lld,\"matches\":%d", p->ping_last,
                 p->ping_loss, st_ping_avg(p), p->wait_from ? (long long)(now - p->wait_from) : -1LL,
                 (long long)(now - p->joined), p->matches);
            break;
        }
    LeaveCriticalSection(&s_st_cs);
}

static void api_stats(Sb *b, int days)
{
    char p[MAX_PATH], line[512];
    int64_t now = _time64(NULL), since = days > 0 ? now - (int64_t)days * 86400 : 0;
    int first = 1, old;
    sb_f(b, "{\"now\":%lld,\"days\":%d,\"events\":[", (long long)now, days);
    for (old = 1; old >= 0; old--) {
        FILE *f;
        stats_path(p, sizeof p, old);
        if ((f = fopen(p, "r")) == NULL) continue;
        while (fgets(line, sizeof line, f)) {
            char *fld[12], *s = line;
            int nf = 0, i;
            trim(line);
            if (!line[0]) continue;
            while (nf < 12) { fld[nf++] = s; s = strchr(s, '\t'); if (!s) break; *s++ = 0; }
            if (nf < 2 || (int64_t)strtoll(fld[1], NULL, 10) < since) continue;
            sb_s(b, first ? "[" : ",[");
            first = 0;
            for (i = 0; i < nf; i++) { if (i) sb_s(b, ","); sb_j(b, fld[i]); }
            sb_s(b, "]");
        }
        fclose(f);
    }
    sb_s(b, "]}");
}
