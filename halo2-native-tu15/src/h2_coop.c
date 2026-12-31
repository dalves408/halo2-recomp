/* h2_coop.c - campaign co-op over System Link through the game's own lockstep mode (experimental).
 *
 * Player builds (H2_RELEASE, 1.1.3 on): on unless settings.ini [network] systemlink_coop=0; the co-op log
 * (data\logs\coop-*.log) is written only during System Link co-op. The development switches described below
 * (RECOMP_COOP_SYNC, the flag files, the template rewrite, the forced world type) exist only in dev builds.
 *
 * Halo 2 still ships a complete "synchronous" (lockstep) network mode next to the replication mode
 * multiplayer uses (reports/coop-systemlink/FEASIBILITY.md). The retail game never enters it: the only
 * code that picks a networked world type is the host/client switch (sub_0006C590 become host,
 * sub_0006C4D0 become client), and that keeps lockstep only when the world is lockstep already.
 *
 * Off unless RECOMP_COOP_SYNC=1 (release builds drop RECOMP_* switches, so players never get it):
 *   - h2_coop_world_type: the host/client switch takes the lockstep branch (network mode 3 / 2).
 *   - h2_coop_options (entry of sub_0013A780, every new map's game options):
 *       a local campaign start (game mode 1, network mode 1) is saved as data\coop_template.bin;
 *       a networked multiplayer start (game mode 2, network mode 2..5) is turned into that campaign
 *       start, keeping its own network mode (as lockstep) and random seed.
 *   RECOMP_COOP_DUMP=1 also writes every options block to data\logs\coop_opts_NN.bin.
 *
 * Game options (0x1118 bytes, copied to *(0x4F3218) + 8): +0 game mode (1 campaign, 2 multiplayer),
 * +4 network mode byte (1 local, 2/3 lockstep client/host, 4/5 multiplayer client/host), +0x10 random
 * seed, +0x18 campaign level id, +0x1C scenario path (0x104), +0x120 map index (16-bit).
 */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stddef.h>

#include "h2_layout.h"
#include "gen/recomp_types.h"
#include <math.h>
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <xmmintrin.h>
#endif
#ifdef H2_LINUX_SERVER
#include <sys/statvfs.h>
#endif
#ifndef _WIN32
#include <strings.h>
#include <unistd.h>
#endif

/* Co-op log: every [COOP] line goes to the game log (stderr) and, while co-op is on, also to its own file,
 * data\logs\coop-YYYYMMDD-HHMMSS.log, each line stamped with the wall clock and flushed at once, so a crash or a
 * closed window still leaves the whole story. */
/* Only while System Link co-op is in play (a co-op lobby with another PC in it, or a lockstep game): before that
 * the lines wait in memory (the last 300), and go into the file as context when co-op starts. Each co-op session
 * gets its own file; a solo, split-screen or multiplayer game ends it. */
#define COOP_PRE_LINES 300
static FILE *s_coop_file;
/* The object, step and call traces of the desync hunt (h2_coop_phase, h2_coop_ostep, h2_ctrace_ret): 60% of the game
 * thread on an Android tablet (2026-12-22, 12 fps). Off for players; on in the Windows development build, or anywhere
 * with data\coop_deep.flag. The seed check, the state hashes, the fingerprints and the auto resync do not need them. */
static int s_deep;
static int s_coop_active;
static CRITICAL_SECTION s_coop_cs;
static int s_coop_cs_ready;
static char s_pre[COOP_PRE_LINES][240];
static int s_pre_n, s_pre_head;
static void coop_data_path(char *out, size_t n, const char *name);
static void coop_dump_prune(void);
static void coop_write_line(const char *line)
{
#ifndef H2_RELEASE
    fputs(line, stderr);   /* player builds keep the game log clean: co-op lines go only to the co-op log */
#endif
    if (s_coop_file) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        fprintf(s_coop_file, "%02u:%02u:%02u.%03u %s", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, line);
        fflush(s_coop_file);
    }
}
static void coop_log(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (!s_coop_cs_ready) { InitializeCriticalSection(&s_coop_cs); s_coop_cs_ready = 1; }
    EnterCriticalSection(&s_coop_cs);
    if (s_coop_active) {
        coop_write_line(line);
    } else {
        SYSTEMTIME st;
        GetLocalTime(&st);
        snprintf(s_pre[(s_pre_head + s_pre_n) % COOP_PRE_LINES], sizeof s_pre[0], "%02u:%02u:%02u.%03u %s", st.wHour,
                 st.wMinute, st.wSecond, st.wMilliseconds, line);
        if (s_pre_n < COOP_PRE_LINES) s_pre_n++; else s_pre_head = (s_pre_head + 1) % COOP_PRE_LINES;
    }
    LeaveCriticalSection(&s_coop_cs);
}
/* Cloth solver (sub_00119E70, retail 0x117790) hand hook: a link still longer than 2 after a reset makes it reset and
 * run the pass again with no limit, so a cloth whose pinned markers sit far from its object (seen after skipping the
 * Gravemind intro) froze the game. The solver now stops resetting after a few tries in one call; this notes it. */
void h2_cloth_reset_capped(uint32_t index)
{
    static int s_count;
    if (s_count < 8) coop_log("[CLOTH] cloth %08X still stretched after resets, stopped retrying\n", index);
    s_count++;
}
/* System Link co-op starts (on = 1: open a new co-op log with the waiting lines) or ends (on = 0: close it) */
static void coop_set_active(int on, const char *why)
{
    if (on == s_coop_active) return;
    if (on) {
        SYSTEMTIME st;
        char name[64], p[MAX_PATH];
        int i;
        GetLocalTime(&st);
        snprintf(name, sizeof name, "logs\\coop-%04u%02u%02u-%02u%02u%02u.log", st.wYear, st.wMonth, st.wDay,
                 st.wHour, st.wMinute, st.wSecond);
        coop_data_path(p, sizeof p, "logs");
        CreateDirectoryA(p, NULL);
        coop_data_path(p, sizeof p, name);
        if (!s_coop_cs_ready) { InitializeCriticalSection(&s_coop_cs); s_coop_cs_ready = 1; }
        EnterCriticalSection(&s_coop_cs);
        s_coop_file = fopen(p, "w");
        if (s_coop_file) {
            fprintf(s_coop_file, "[COOP] System Link co-op log (%s), build %s %s\n", why, __DATE__, __TIME__);
            fprintf(s_coop_file, "[COOP] ---- the %d lines before co-op started ----\n", s_pre_n);
            for (i = 0; i < s_pre_n; i++) fputs(s_pre[(s_pre_head + i) % COOP_PRE_LINES], s_coop_file);
            fprintf(s_coop_file, "[COOP] ---- co-op ----\n");
            fflush(s_coop_file);
        }
        s_pre_n = s_pre_head = 0;
        s_coop_active = 1;
        LeaveCriticalSection(&s_coop_cs);
        coop_log("[COOP] System Link co-op on (%s); log %s\n", why, s_coop_file ? p : "(could not be opened)");
        coop_dump_prune();
    } else {
        coop_log("[COOP] System Link co-op over (%s)\n", why);
        EnterCriticalSection(&s_coop_cs);
        s_coop_active = 0;
        if (s_coop_file) { fclose(s_coop_file); s_coop_file = NULL; }
        LeaveCriticalSection(&s_coop_cs);
    }
}

#define OPTS_SIZE 0x1118u

static int32_t s_md_after;          /* memdump_tick: dump the whole memory at this update (3 after a lockstep revert) */
static int s_init, s_on, s_dump, s_dumps;
static uint8_t s_tmpl[OPTS_SIZE];
static int s_have_tmpl, s_tmpl_rewrite, s_force_client, s_hold, s_frame_gate;
static void run_deferred_start(void);
static int s_sync_n, s_sync_done, s_remote_active, s_tick_lines;
static void coop_dump_history(const char *why);
extern int s_rs_left;
static void ring_reset(void);

/* On-screen notices for the player who is left: the other PC left, or the two games went out of sync. The same
 * text is not repeated within 15 s (a lost link closes its channels one by one). */
void halo2_overlay_notice(const char *text, int ms);
static int s_note_desync;       /* this map's game went out of sync (the leave that follows says so) */
static void coop_notice(const char *text)
{
    static char last[160];
    static DWORD at;
    DWORD now = GetTickCount();
    if (!strcmp(last, text) && now - at < 15000) return;
    snprintf(last, sizeof last, "%s", text);
    at = now;
    coop_log("[COOP] notice: %s\n", text);
    halo2_overlay_notice(text, 9000);
}
static int coop_role(void)      /* 2 host, 3 joined, 0 neither */
{
    uint32_t world = MEM32(0x4DC04C);
    return world ? (int)MEM32(world + 8) : 0;
}

static void rs_init(void);
int s_rs_on_now(void);
static int rs_client_hold(void);
static void rs_client_after_revert(void);
static void rs_host_frame(void);
static int rs_in_progress(void);
static int rs_can_start(void);
static void hks_tick_begin(void);
static int hks_client_hold(int32_t tick);
static int32_t s_hks_cap_tick = -1;   /* host: capture the physics memory at the start of this update tick */
/* diagnostics hooks (lobby life-cycle state changes, simulation aborts): what, two values, the guest caller */
void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret)
{
    static int n;
    if (!s_init || !s_on) return;
    /* the events that end a co-op game: write the tick history right after (once per map) */
    if (!strncmp(what, "desync: ", 8) && rs_in_progress()) return;   /* every update until the resync: said once */
    if (!strncmp(what, "desync: update seed", 19) || !strncmp(what, "simulation abort", 16)) {
        coop_log("[COOP] %s: %u -> %u (called from %08X) t=%lu\n", what, a, b, ret, (unsigned long)GetTickCount());
        coop_dump_history(what);
        if (what[0] == 'd') {
            s_note_desync = 1;
            coop_notice(coop_role() == 2 ? "Co-op: the games went out of sync. The other player will drop out"
                        : rs_can_start() ? "Co-op: lost sync with the host. Getting the host's last checkpoint"
                                         : "Co-op: lost sync with the host. Returning to the main menu");
        }
        return;
    }
    if (n >= 100000) return;
    if (!strncmp(what, "receive decode failed", 21)) return;   /* every packet ends with one: noise */
    if (!strncmp(what, "sync update check", 17)) { static int sc; if (++sc > 200) return; }   /* every tick: first 200 */
    n++;
    coop_log("[COOP] %s: %u -> %u (called from %08X) t=%lu\n", what, a, b, ret, (unsigned long)GetTickCount());
}

static void data_path(char *out, size_t n, const char *name)
{
    char exe[MAX_PATH], *slash;
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    slash = strrchr(exe, '\\');
    if (slash) slash[1] = 0;
    snprintf(out, n, "%s%s\\%s", exe, h2_data_name(), name);
}
static void coop_data_path(char *out, size_t n, const char *name) { data_path(out, n, name); }
/* disk guard for the diagnostic dumps (2026-12-06: Origin's C: filled up, 97.6 GB of logs\coop-*.bin from ~1 GB per
 * session end, and the game froze with 8 MB free). Oldest coop-*.bin first, until the dumps total under 20 GB and the
 * drive has 20 GB free. Text logs are never removed. */
typedef struct { FILETIME t; ULONGLONG size; char name[MAX_PATH]; } DumpFile;
static int dump_cmp(const void *a, const void *b)
{
    return CompareFileTime(&((const DumpFile *)a)->t, &((const DumpFile *)b)->t);
}
static void coop_dump_prune(void)
{
    enum { DUMP_MAX = 8192 };
    static DumpFile *list;
    /* players: none are written any more (s_deep), and what 1.1.3 to 1.2.5 left behind goes, unless this is a
     * development PC (data\coop_sync.flag or coop_dump.flag) */
    ULONGLONG cap = 20ull << 30, want_free = 20ull << 30;
    char dir[MAX_PATH], pat[MAX_PATH], p[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    ULONGLONG total = 0, freeb = 0, gone = 0;
    ULARGE_INTEGER fa, ft, ff;
    int n = 0, i, removed = 0;
    if (!list && !(list = (DumpFile *)malloc(sizeof(DumpFile) * DUMP_MAX))) return;
    if (!s_deep) {
        coop_data_path(p, sizeof p, "coop_sync.flag");
        if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) {
            coop_data_path(p, sizeof p, "coop_dump.flag");
            if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) cap = 0;
        }
        if (!cap) { coop_data_path(p, sizeof p, "logs\\coop-imp.txt"); DeleteFileA(p); }
    }
    coop_data_path(dir, sizeof dir, "logs");
    snprintf(pat, sizeof pat, "%s\\coop-*.bin", dir);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY || n >= DUMP_MAX) continue;
        list[n].t = fd.ftLastWriteTime;
        list[n].size = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        snprintf(list[n].name, MAX_PATH, "%s", fd.cFileName);
        total += list[n].size; n++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#ifndef H2_LINUX_SERVER
    if (GetDiskFreeSpaceExA(dir, &fa, &ft, &ff)) freeb = fa.QuadPart;
#else
    (void)ft; (void)ff; fa.QuadPart = 0;
    { struct statvfs v; char d[MAX_PATH]; int k; snprintf(d, sizeof d, "%s", dir); for (k = 0; d[k]; k++) if (d[k] == '\\') d[k] = '/';
      if (!statvfs(d, &v)) freeb = (ULONGLONG)v.f_bavail * v.f_frsize; }
#endif
    if (total <= cap && freeb >= want_free) return;
    qsort(list, (size_t)n, sizeof *list, dump_cmp);
    for (i = 0; i < n && (total > cap || freeb < want_free); i++) {
        snprintf(p, sizeof p, "%s\\%s", dir, list[i].name);
        if (DeleteFileA(p)) { total -= list[i].size; freeb += list[i].size; gone += list[i].size; removed++; }
    }
    coop_log("[COOP] dumps: removed the %d oldest (%.1f GB); now %.1f GB of dumps, %.1f GB free\n",
             removed, gone / 1073741824.0, total / 1073741824.0, freeb / 1073741824.0);
}


static void coop_init(void)
{
    const char *e;
    char p[MAX_PATH];
    FILE *f;
    if (s_init) return;
    s_init = 1;
#ifdef H2_RELEASE
    /* Player builds: on unless settings.ini [network] systemlink_coop=0 (1.1.3 to 1.1.7, off in 1.1.8 and 1.1.9, back
     * for the next release, the user 2026-12-09). None of the development switches below exist here; the bots, the
     * dedicated server, the CRT math rule and the auto resync after them are the same as in development builds.
     * (Before: the player-build path returned early, so h2_server_init never ran there and the bots crashed.) */
    {
        extern void halo2_settings_ini_path(char *buf, size_t n);
        halo2_settings_ini_path(p, sizeof p);
        s_on = GetPrivateProfileIntA("network", "systemlink_coop", 1, p) != 0;
        coop_log("[COOP] System Link co-op %s (settings.ini [network] systemlink_coop)\n", s_on ? "on" : "off");
        (void)e;
    }
#else
#ifndef _WIN32
    {   /* the Linux game and the Android app: on, as in the Windows player builds, unless settings.txt has
         * systemlink_coop=0 (-1: not there). The dedicated server has no app_menu.c and stays off: it hosts
         * multiplayer only. */
        extern int app_menu_value(const char *name) __attribute__((weak));
        s_on = app_menu_value && app_menu_value("systemlink_coop") != 0;
    }
#endif
    e = getenv("RECOMP_COOP_SYNC");  if (e) s_on = e[0] == '1';
    e = getenv("RECOMP_COOP_DUMP");  s_dump = e && e[0] == '1';
    {
        char w[16] = "";
        DWORD n = GetEnvironmentVariableA("RECOMP_COOP_SYNC", w, sizeof w);
        coop_log("[COOP] hook reached (sync %d, dump %d; crt \"%s\", win %lu \"%s\", pad %s)\n", s_on, s_dump,
                getenv("RECOMP_COOP_SYNC") ? getenv("RECOMP_COOP_SYNC") : "(none)", (unsigned long)n, w,
                getenv("RECOMP_PAD_LIVE") ? "set" : "(none)");
        if (!s_on && n && w[0] == '1') s_on = 1;
        if (!s_dump && GetEnvironmentVariableA("RECOMP_COOP_DUMP", w, sizeof w) && w[0] == '1') s_dump = 1;
    }
    /* flag files work too (data\coop_sync.flag, data\coop_dump.flag) */
    data_path(p, sizeof p, "coop_sync.flag");
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) s_on = 1;
    data_path(p, sizeof p, "coop_dump.flag");
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) s_dump = 1;
    /* the first experiment (a multiplayer start turned into the saved campaign start) only with
     * data\coop_template.flag: the lobby's own co-op game is the way now */
    data_path(p, sizeof p, "coop_template.flag");
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) s_tmpl_rewrite = 1;
    data_path(p, sizeof p, "coop_hold.flag");
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) s_hold = 1;
#endif
    {
        extern void h2_bot_init(void);
        h2_bot_init();   /* companion bot: idle unless data\bot.txt exists */
        {
            extern void h2_server_init(void);
            h2_server_init();   /* dedicated server: idle unless data\server.ini enables it */
        }
    }
#ifndef H2_RELEASE
    data_path(p, sizeof p, "coop_gate.flag");
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) s_frame_gate = 1;
    data_path(p, sizeof p, "coop_client.flag");
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) s_force_client = 1;
#endif
    if (!s_on && !s_dump) return;
#if defined(_M_X64)
    /* The CRT picks FMA3 versions of sin/cos/atan2/log2/exp... by CPU; lockstep needs the same bits on every PC */
    if (s_on) { _set_FMA3_enable(0); coop_log("[COOP] CRT math: FMA3 paths off (the same results on every CPU)\n"); }
#endif
#if defined(_WIN32) && !defined(H2_RELEASE)
    s_deep = 1;
#endif
    data_path(p, sizeof p, "coop_deep.flag");
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) s_deep = 1;
    if (s_on && s_deep) coop_log("[COOP] deep trace on: every object hashed 30 times an update (slow)\n");
#ifdef H2_COREMATH
    if (s_on) coop_log("[COOP] game math: CORE-MATH (the same results on Windows, Linux and Android)\n");
#else
    if (s_on) coop_log("[COOP] game math: this system's own library (co-op with another system may split)\n");
#endif
    data_path(p, sizeof p, "coop_template.bin");
    f = fopen(p, "rb");
    if (f) {
        s_have_tmpl = fread(s_tmpl, 1, OPTS_SIZE, f) == OPTS_SIZE;
        fclose(f);
    }
    coop_log("[COOP] lockstep co-op %s, dump %s, campaign template %s\n", s_on ? "on" : "off",
            s_dump ? "on" : "off", s_have_tmpl ? "loaded" : "none yet (start a campaign level once)");
    if (s_on) rs_init();
}

static void read_opts(uint32_t va, uint8_t *out)
{
    uint32_t i;
    for (i = 0; i < OPTS_SIZE; i++) out[i] = MEM8(va + i);
}

static void write_opts(uint32_t va, const uint8_t *in)
{
    uint32_t i;
    for (i = 0; i < OPTS_SIZE; i++) MEM8(va + i) = in[i];
}

static void describe(const char *what, const uint8_t *o)
{
    char path[0x105];
    uint32_t mode, seed, level;
    int16_t map;
    memcpy(&mode, o, 4); memcpy(&seed, o + 0x10, 4); memcpy(&level, o + 0x18, 4); memcpy(&map, o + 0x120, 2);
    memcpy(path, o + 0x1C, 0x104); path[0x104] = 0;
    coop_log("[COOP] %s: game mode %u, network mode %u, seed %08X, level %08X, map %d, %s\n", what, mode,
            o[4], seed, level, map, path[0] ? path : "(no path)");
}

uint32_t h2_coop_world_type(uint32_t type, int becoming_host)
{
    uint32_t forced;
    coop_init();
#ifdef H2_RELEASE
    return type;   /* the first experiment only: the co-op lobby picks lockstep itself, and a multiplayer host
                    * change must keep its own world type */
#endif
    if (!s_on) return type;
    /* sub_0006C590 takes the lockstep branch when the world type is 3, sub_0006C4D0 when it is 2 */
    forced = becoming_host ? 3u : 2u;
    coop_log("[COOP] %s: world type %u, taking the lockstep branch\n",
            becoming_host ? "becoming host" : "becoming client", type);
    return forced;
}

/* a line in the game log in every build: the [GAME] lines' way (the stderr handle itself); the CRT's stderr is not
 * always that in player builds */
static void game_log_line(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    DWORD w;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
#ifdef _WIN32
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), line, (DWORD)strlen(line), &w, NULL);
#else
    (void)w;
    fputs(line, stderr);
    fflush(stderr);
#endif
}

/* sub_00194ABC's result (its common exit, hook 20c): the lobby's start status. Bots play multiplayer only in player
 * builds (user, 2026-12-09), and the co-op check above is skipped when every player is on this PC (a human and a
 * bot started co-op Outskirts on hpvictus), so here: ready (9, 0xA) in a campaign lobby with a local bot -> 7, the
 * game's own "co-op requires 2 players" status, which keeps START GAME from starting. Called every frame in a lobby. */
#define COOP_LOBBY_MAP 0x541C98u   /* the lobby's scenario path (h2_diag.c GAME_LOBBY_MAP) */
uint32_t h2_coop_start_status(uint32_t status)
{
    extern int h2_bot_local_bots(void);
    static DWORD told;
    static int was;
    const char *map;
    int gate, bots, campaign;
#ifdef H2_RELEASE
    gate = 1;
#else
    {
        const char *ge = getenv("RECOMP_NO_COOP_BOTS");   /* development builds: the player-build rule, to test it */
        gate = ge && ge[0] == '1';
    }
#endif
    map = (const char *)XBOX_PTR(COOP_LOBBY_MAP);
    campaign = !_strnicmp(map, "scenarios\\solo\\", 15);
    {   /* every change of the status in a campaign lobby, in every build (what START GAME saw) */
        static uint32_t last = 0xFFFFFFFFu;
        if (campaign && status != last) {
            game_log_line("[COOP] co-op lobby start status %u (9/10 ready, 7 needs 2 players), %d local bot(s)\n", status,
                          h2_bot_local_bots());
        }
        last = campaign ? status : 0xFFFFFFFFu;
    }
    if (!gate || (status != 9 && status != 0xA)) { was = 0; return status; }
    bots = campaign ? h2_bot_local_bots() : 0;
    if (!bots) { was = 0; return status; }
    if (!was || GetTickCount() - told > 20000) {
        told = GetTickCount();
        halo2_overlay_notice("Bots play multiplayer games only. For co-op, go back to Choose Profile and remove them with X", 6000);
        if (!was) game_log_line("[COOP] co-op lobby with %d local bot(s): START GAME held (bots play multiplayer only)\n", bots);
    }
    was = 1;
    return 7;
}

/* The lobby's status text (sub_0025620D, hook 20d) asks sub_00194ABC too: status 7 reads "Playing a co-op campaign
 * requires 2 players on a single Xbox console". With System Link co-op on that is wrong (user, 2026-12-09), so in a
 * campaign lobby the text uses 9 ("Waiting for you to start the game"). Only the text: START GAME asks the check
 * itself, and with bots the notice says why it does not start. */
uint32_t h2_coop_lobby_text_status(uint32_t status)
{
    const char *map;
    if (status != 7) return status;
    coop_init();
    if (!s_on) return status;
    map = (const char *)XBOX_PTR(COOP_LOBBY_MAP);
    if (_strnicmp(map, "scenarios\\solo\\", 15)) return status;
    return 9;
}

/* sub_00194ABC's co-op start check (exactly 2 players, all on this machine): with the switch on, 2 players
 * on any machines pass; 1 = allowed, 0 = the game's own rule, -1 = refused (bots, player builds). Called every frame in a co-op lobby; logs only changes. */
/* the last co-op lobby's players: all on this PC (a human and local bots) means no PC will join, so the lockstep
 * host does not wait for one (hpvictus 2026-12-11: two 90 s waits before Cairo Station started) */
static uint32_t s_lobby_total, s_lobby_local;
static int no_remote_pc(const char *what)
{
    static int said;
    if (!s_lobby_total || s_lobby_local < s_lobby_total) return 0;
    if (said < 2) { said++; coop_log("[COOP] lockstep host: all %u players are on this PC, %s without waiting for a joining PC\n", s_lobby_total, what); }
    return 1;
}
int h2_coop_allow_players(uint32_t total, uint32_t local)
{
    static int last = -1;
    int ok;
    s_lobby_total = total; s_lobby_local = local;
    {   /* -1 = refused: in player builds bots play multiplayer only (user, 2026-12-09: "coop bots is for our own
         * testing not release yet"). The game then shows its own "requires 2 players" status; the notice says why */
        extern int h2_bot_local_bots(void);
        static DWORD told;
#ifdef H2_RELEASE
        const int gate = 1;
#else
        const char *ge = getenv("RECOMP_NO_COOP_BOTS");   /* development builds: the player-build rule, to test it */
        const int gate = ge && ge[0] == '1';
#endif
        if (gate && local >= 1 && h2_bot_local_bots() > 0) {
            DWORD now = GetTickCount();
            if (!told || now - told > 8000) {
                told = now;
                halo2_overlay_notice("Bots play multiplayer games only. For co-op, go back to Choose Profile and remove them with X", 6000);
                game_log_line("[COOP] co-op start refused: %d of the %u local players is a bot (bots play multiplayer only)\n",
                        h2_bot_local_bots(), local);
            }
            return -1;
        }
    }
    coop_init();
    ok = s_on && total == 2 && local < 2;
    if (ok) coop_set_active(1, "co-op lobby with another PC");
    if (s_on && (int)(total * 16 + local) != last) {
        last = (int)(total * 16 + local);
        coop_log("[COOP] co-op lobby: %u players, %u on this machine -> %s\n", total, local,
                ok ? "allowed (lockstep co-op)" : "game's own rule");
    }
    return ok;
}

/* sub_00087200's gate for the network game's per-frame simulation work: open it every frame for a lockstep host
 * world (type 2, [[game+4]+8]) so it sends synchronous updates and lets clients join */
int h2_coop_tick_gate(uint32_t game)
{
    static int said;
    uint32_t world;
    if (!s_init || !s_on || !s_frame_gate || !game) return 0;   /* off: the game tick sends each update */
    world = MEM32(game + 4);
    if (!world || MEM32(world + 8) != 2) return 0;
    if (!said) { said = 1; coop_log("[COOP] lockstep host: per-frame simulation work on (t=%lu)\n", (unsigned long)GetTickCount()); }
    return 1;
}

/* sub_0006ABB0, the lockstep host's tick budget: with no ready remote view it allows unlimited ticks, so the host
 * runs ahead before the joining PC's view is active and its first synchronous update is not tick 0 -- the client
 * (world tick -1) rejects it and drops out. Hold the host at 0 ticks until a remote view is ready (90 s limit). */
/* A lockstep host builds one synchronous update per tick (sub_000698D0, esi = the update, 0x4048 bytes, word 0 = its
 * tick) and sends it only to views in state 5 (sub_00089DD0). Right after the map load the host runs a burst of
 * ticks before the joining PC's view is active, so those updates never reach it and the client (which wants tick 0
 * first) drops out. Keep a copy of every update until then and send the missed ones, in order, the first time the
 * view is active. */
#define SYNC_SIZE 0x4048u
#define SYNC_KEEP 64
void sub_00089DD0(void);
static uint8_t *s_sync_copy[SYNC_KEEP];
static int s_sync_replaying;
void h2_coop_sim_update(uint32_t update)
{
    uint32_t world = MEM32(0x4DC04C);
    uint32_t i;
    if (!s_init || !s_on || s_sync_done || !update || !world || MEM32(world + 8) != 2) return;
    if (s_sync_n >= SYNC_KEEP) return;
    if (!s_sync_copy[s_sync_n] && !(s_sync_copy[s_sync_n] = (uint8_t *)malloc(SYNC_SIZE))) return;
    for (i = 0; i < SYNC_SIZE; i++) s_sync_copy[s_sync_n][i] = MEM8(update + i);
    if (s_sync_n < 3 || s_sync_n + 1 == SYNC_KEEP)
        coop_log("[COOP] lockstep host: kept update tick %d (%d kept)\n", (int)MEM32(update), s_sync_n + 1);
    s_sync_n++;
}
void h2_coop_sync_build(uint32_t view, uint32_t update)
{
    uint32_t world = MEM32(0x4DC04C), i, now;
    uint8_t *cur;
    int k, sent = 0;
    if (!s_init || !s_on || s_sync_done || s_sync_replaying || !view || !update) return;
    if (!world || MEM32(world + 8) != 2 || (int16_t)MEM16(view + 2) != 2 || MEM32(view + 0x2c) != 5) return;
    s_sync_done = 1;
    now = MEM32(update);
    cur = (uint8_t *)malloc(SYNC_SIZE);
    if (!cur) return;
    for (i = 0; i < SYNC_SIZE; i++) cur[i] = MEM8(update + i);
    s_sync_replaying = 1;
    for (k = 0; k < s_sync_n; k++) {
        uint32_t t;
        memcpy(&t, s_sync_copy[k], 4);
        if ((int32_t)t >= (int32_t)now) continue;
        {
            uint32_t sa = g_eax, sb = g_ebx, sc = g_ecx, sd = g_edx, ss = g_esi, sdi = g_edi, sp = g_esp, sbp = g_ebp,
                     sseh = g_seh_ebp;
            for (i = 0; i < SYNC_SIZE; i++) MEM8(update + i) = s_sync_copy[k][i];
            g_ebx = view; g_ecx = update;
            PUSH32(g_esp, 0x0006ACDBu);
            sub_00089DD0();
            g_eax = sa; g_ebx = sb; g_ecx = sc; g_edx = sd; g_esi = ss; g_edi = sdi; g_esp = sp; g_ebp = sbp; g_seh_ebp = sseh;
        }
        sent++;
    }
    s_sync_replaying = 0;
    for (i = 0; i < SYNC_SIZE; i++) MEM8(update + i) = cur[i];
    free(cur);
    coop_log("[COOP] lockstep host: joining PC's view active at update tick %d, sent the %d missed updates first (t=%lu)\n",
            (int)now, sent, (unsigned long)GetTickCount());
}

/* The synchronous-update encoder (sub_0008BB00) sends the tick, players, events, game time and seed but not the
 * update's simulate flag (+4): the receiving PC's copy always says "don't simulate", so it never advances and the
 * desync check stops it the first tick the host simulates. Carry the flag in bit 30 of the 32-bit tick. */
#define SYNC_FLAG_BIT 0x40000000u
/* Restart and revert from the pause menu (main_globals.reset_map 0x556DFE, revert 0x556DFF) are set by one PC's
 * menu, outside any game tick, and the main loop acts on them at the top of the next frame, before that frame's
 * ticks. On the host the first update built after it is marked (bit 29 restart, bit 28 revert); the joining PC,
 * once that update is its next tick, holds its ticks, sets the same flag, lets its own main loop act on it, and
 * then runs the tick: both worlds restart between the same two ticks. Flags a game tick sets (the revert after
 * every player died, a script's restart) are set on both PCs by the simulation itself and pass through. The joining
 * PC's own pause-menu restart / revert is dropped: only the host decides. */
#define SYNC_RESTART_BIT 0x20000000u
#define SYNC_REVERT_BIT  0x10000000u
/* the host's revert kind (main_globals 0x556E04 / 0x556E05, as the pause menu sets both and the after-death revert
 * only the first) goes with the mark, so both PCs' revert runs the same load callbacks */
#define SYNC_REVERT_E04  0x08000000u
#define SYNC_REVERT_E05  0x04000000u
#define SYNC_ACTION_BITS (SYNC_RESTART_BIT | SYNC_REVERT_BIT | SYNC_REVERT_E04 | SYNC_REVERT_E05)
#define SYNC_TICK_MASK   0x03FFFFFFu
static const uint32_t s_action_flag[2] = { 0x556DFE, 0x556DFF };   /* restart, revert */
static uint8_t s_flag_at_tick[2];        /* the flag as a game tick began */
static int s_flag_from_tick[2];          /* a game tick set it: the simulation's own request, on both PCs */
static int32_t s_mark_tick = -1;          /* host: the update tick to mark, and with what */
static uint32_t s_mark_bits;
static int32_t s_pend_tick = -1;          /* client: the marked update tick still to act on */
static uint32_t s_pend_bits;
static int s_pend_set;                    /* client: flag set for the pending tick, waiting for the main loop */
static int s_pend_done[2];                /* client: the main loop acted on it */
static void action_tick_begin(void)
{
    int k;
    for (k = 0; k < 2; k++) s_flag_at_tick[k] = MEM8(s_action_flag[k]);
}
static void action_tick_end(void)
{
    int k;
    for (k = 0; k < 2; k++)
        if (!s_flag_at_tick[k] && MEM8(s_action_flag[k])) s_flag_from_tick[k] = 1;
}
/* set when the game restarts or reverts to a checkpoint between two ticks: the load rewrites every object, so the
 * next tick start must not put drawing's leaks back (leak_check). 2026-12-05 auto15: after a checkpoint revert the
 * put-back wrote pre-revert words (+0x1C list link among them) into the reloaded objects and the game hung for good in
 * sub_000BD980's walk of the 0x4EABC4 object list. */
static volatile LONG s_world_reload;
static int main_action(int k);
static void voice_seed_reset(const char *why);
/* sub_0012E5A0 (k 0, about to restart) / sub_0012E540 (k 1, about to revert): 1 = drop the request */
int h2_coop_main_action(int k)
{
    int r = main_action(k);
    if (!r && s_init && s_on) {
        uint32_t world = MEM32(0x4DC04C);
        InterlockedExchange(&s_world_reload, 1);
        /* both PCs restart or revert between the same two ticks: start the voice seed over on both */
        if (world && (MEM32(world + 8) == 2 || MEM32(world + 8) == 3)) voice_seed_reset(k ? "revert" : "restart");
    }
    return r;
}
static int main_action(int k)
{
    uint32_t world = MEM32(0x4DC04C), type;
    const char *what = k ? "revert" : "restart";
    if (!s_init || !s_on || !world || k < 0 || k > 1) return 0;
    type = MEM32(world + 8);
    if (type != 2 && type != 3) return 0;
    if (s_flag_from_tick[k] && type == 3 && rs_in_progress()) {
        s_flag_from_tick[k] = 0;
        coop_log("[COOP] resync: this PC's own %s dropped (out of sync, waiting for the host's checkpoint)\n", what);
        return 1;
    }
    if (s_flag_from_tick[k]) {
        s_flag_from_tick[k] = 0;
        coop_log("[COOP] %s requested by the game (both PCs), next update tick %d\n", what, (int)MEM32(world + 0x28));
        return 0;
    }
    if (type == 2) {
        s_mark_tick = (int32_t)MEM32(world + 0x28);
        s_mark_bits = k ? (SYNC_REVERT_BIT | (MEM8(0x556E04) ? SYNC_REVERT_E04 : 0) | (MEM8(0x556E05) ? SYNC_REVERT_E05 : 0))
                        : SYNC_RESTART_BIT;
        coop_log("[COOP] host: %s from the pause menu, marking update tick %d for the joining PC\n", what, (int)s_mark_tick);
        if (k) s_md_after = s_mark_tick + 3;   /* whole-memory dump 3 updates after the revert (both PCs) */
        if (k) s_hks_cap_tick = s_mark_tick;   /* the joining PC takes this PC's physics memory at that tick */
        return 0;
    }
    if (s_pend_set && (s_pend_bits & (k ? SYNC_REVERT_BIT : SYNC_RESTART_BIT))) {
        s_pend_done[k] = 1;
        coop_log("[COOP] client: %s with the host before update tick %d\n", what, (int)s_pend_tick);
        if (k) s_md_after = s_pend_tick + 3;
        return 0;
    }
    coop_log("[COOP] client: %s from this PC's pause menu dropped (only the host can %s)\n", what, what);
    return 1;
}
/* client, from the ticks-available query: 1 = no ticks this frame */
static int client_action_hold(uint32_t world)
{
    int k;
    if (s_pend_tick < 0 || (int32_t)MEM32(world + 0x28) != s_pend_tick) return 0;
    if ((s_pend_bits & SYNC_REVERT_BIT) && !s_pend_set && rs_client_hold()) return 1;   /* auto resync: the host's checkpoint first */
    if (!s_pend_set) {
        s_pend_set = 1;
        s_pend_done[0] = s_pend_done[1] = 0;
        if (s_pend_bits & SYNC_RESTART_BIT) MEM8(s_action_flag[0]) = 1;
        if (s_pend_bits & SYNC_REVERT_BIT) {
            MEM8(0x556E04) = (s_pend_bits & SYNC_REVERT_E04) ? 1 : 0;
            MEM8(0x556E05) = (s_pend_bits & SYNC_REVERT_E05) ? 1 : 0;
            MEM8(s_action_flag[1]) = 1;
        }
        coop_log("[COOP] client: holding update tick %d for the host's %s\n", (int)s_pend_tick,
                 (s_pend_bits & SYNC_RESTART_BIT) ? "restart" : "revert");
        return 1;
    }
    for (k = 0; k < 2; k++)
        if ((s_pend_bits & (k ? SYNC_REVERT_BIT : SYNC_RESTART_BIT)) && !s_pend_done[k]) return 1;
    if ((s_pend_bits & SYNC_REVERT_BIT) && hks_client_hold(s_pend_tick)) return 1;   /* the host's physics memory first */
    coop_log("[COOP] client: update tick %d released\n", (int)s_pend_tick);
    s_pend_tick = -1; s_pend_bits = 0; s_pend_set = 0;
    rs_client_after_revert();
    return 0;
}
void h2_coop_sync_encode(uint32_t update)
{
    if (!s_init || !s_on || !update) return;
    if (MEM8(update + 4)) MEM32(update) |= SYNC_FLAG_BIT;
    if (s_mark_tick >= 0 && (int32_t)(MEM32(update) & SYNC_TICK_MASK) == s_mark_tick) MEM32(update) |= s_mark_bits;
}
void h2_coop_sync_decode(uint32_t update)
{
    static int said;
    uint32_t t;
    if (!s_init || !s_on || !update) return;
    t = MEM32(update);
    if (t & (SYNC_RESTART_BIT | SYNC_REVERT_BIT)) {
        uint32_t bits = t & SYNC_ACTION_BITS;
        t &= ~SYNC_ACTION_BITS;
        MEM32(update) = t;
        if (s_pend_tick != (int32_t)(t & SYNC_TICK_MASK)) {
            s_pend_tick = (int32_t)(t & SYNC_TICK_MASK); s_pend_bits = bits; s_pend_set = 0;
            coop_log("[COOP] client: the host's %s comes before update tick %d\n",
                     (bits & SYNC_RESTART_BIT) ? "restart" : "revert", (int)s_pend_tick);
        }
    }
    {   /* test: data\coop_desync.trig on the joining PC flips a bit of its random seed once (a real desync) */
        static uint32_t n;
        if (++n % 60 == 0) {
            char p[MAX_PATH];
            data_path(p, sizeof p, "coop_desync.trig");
            if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES && DeleteFileA(p) && MEM32(0x4F3CD8)) {
                MEM32(MEM32(0x4F3CD8)) ^= 1u;
                coop_log("[COOP] test: flipped this PC's random seed (data\\coop_desync.trig)\n");
            }
        }
    }
    if (t & SYNC_FLAG_BIT) {
        MEM32(update) = t & ~SYNC_FLAG_BIT;
        MEM8(update + 4) = 1;
        if (!said) { said = 1; coop_log("[COOP] synchronous update: first simulated tick %d from the host\n", (int)(t & ~SYNC_FLAG_BIT)); }
    }
}

/* Desync history. Lockstep co-op needs both PCs to draw the same random numbers in the same game ticks; the game's
 * desync check (sub_000696D0) only notices once the seed already differs. So every game tick of a lockstep world
 * (sub_0013AAC0) is recorded in a ring: update tick, simulate flag, game time, the seed before and after, and every
 * write to the seed during the tick (a hardware write breakpoint: the host code address and the guest caller).
 * On a desync, a simulation abort or a lost peer, both PCs dump the ring to the co-op log; the first tick whose
 * "after" seed differs between the host's and the client's dump, and its list of writers, shows what ran
 * differently. Seed writes outside any game tick are logged as they happen (first 40 per map). */
#define TICK_RING 600
#define TICK_WRITES 48
#define TICK_EFFECTS 24
typedef struct {
    int32_t tick;
    uint32_t flag, gtime, seed0, seed1, nw;
    uint32_t lseed1;             /* the local seed (+4) at the tick end: both PCs compute the same one inside ticks */
    uint32_t objh, acth, plyh;   /* state checksums after the tick: objects, actors, players */
    uint32_t scrh;               /* script threads + script globals */
    uint32_t deeph;              /* objects' whole bodies (kind 6) and node matrices (kind 5) */
    uint64_t rip[TICK_WRITES];
    uint32_t caller[TICK_WRITES];
    uint32_t ne;                 /* effects created this tick (effect_new_from_parameters): tag, guest caller, where */
    uint32_t etag[TICK_EFFECTS], ecall[TICK_EFFECTS];
    float ex[TICK_EFFECTS], ey[TICK_EFFECTS], ez[TICK_EFFECTS];
} TickRec;
static TickRec s_ring[TICK_RING];
static volatile LONG s_ring_pos;            /* records started */
static TickRec *volatile s_cur;
static volatile int s_in_tick, s_seed_armed, s_ring_dumped;
static volatile LONG s_seed_logs;
static uintptr_t s_seed_host;
static HANDLE s_game_thread;

static uint32_t guest_caller(void)
{
    uint32_t i, sp = g_esp;
    for (i = 0; i < 0x40; i += 4) {
        uint32_t v = MEM32(sp + i);
        if (v >= 0x11000 && v < 0x3E0000) return v;
    }
    return 0;
}
#ifndef H2_LINUX_SERVER
/* host code address -> "sub_XXXXXXXX+0xNN" (dbghelp, loaded on first use; the .pdb sits next to the exe) */
static const char *host_sym(uint64_t rip, char *out, size_t n)
{
    static HMODULE dh;
    static int tried;
    static BOOL (WINAPI *symfrom)(HANDLE, DWORD64, PDWORD64, void *);
    DWORD64 symbuf[48] = {0};
    DWORD64 disp = 0;
    DWORD *si = (DWORD *)symbuf;
    if (!tried) {
        BOOL (WINAPI *syminit)(HANDLE, PCSTR, BOOL);
        tried = 1;
        if ((dh = LoadLibraryA("dbghelp.dll")) != NULL) {
            syminit = (BOOL (WINAPI *)(HANDLE, PCSTR, BOOL))GetProcAddress(dh, "SymInitialize");
            symfrom = (BOOL (WINAPI *)(HANDLE, DWORD64, PDWORD64, void *))GetProcAddress(dh, "SymFromAddr");
            if (syminit) syminit(GetCurrentProcess(), NULL, TRUE);
        }
    }
    si[0] = 88;              /* SYMBOL_INFO.SizeOfStruct */
    si[20] = 48 * 8 - 88;    /* MaxNameLen */
    if (symfrom && symfrom(GetCurrentProcess(), (DWORD64)rip, &disp, symbuf))
        snprintf(out, n, "%s+0x%llX", (const char *)symbuf + 84, (unsigned long long)disp);
    else
        snprintf(out, n, "exe+0x%llX", (unsigned long long)(rip - (uint64_t)(uintptr_t)GetModuleHandleA(NULL)));
    return out;
}
#else
/* Linux server: no symbol lookup (the co-op debug watches below are Windows only) */
static const char *host_sym(uint64_t rip, char *out, size_t n) { snprintf(out, n, "0x%llX", (unsigned long long)rip); return out; }
#endif


/* sub_00069AD0 (simulation_machine_is_ready, see patch 26): in a lockstep world a machine in the session's machine
 * table (players globals [0x4F54F0]: mask +0x2C, 6-byte addresses from +0x30) is ready on both PCs, so the players
 * become active and spawn in the same tick everywhere. 1 = ready, 0 = the game's own answer. */
int h2_coop_machine_ready(uint32_t address)
{
    static int said;
    uint32_t world = MEM32(0x4DC04C), table, mask, i, j;
    if (!s_init || !s_on || !address || !world || (MEM32(world + 8) != 2 && MEM32(world + 8) != 3)) return 0;
    if (!(table = MEM32(0x4F54F0))) return 0;
    mask = MEM32(table + 0x2C);
    for (i = 0; i < 16; i++) {
        if (!(mask & (1u << i))) continue;
        for (j = 0; j < 6 && MEM8(address + j) == MEM8(table + 0x30 + i * 6 + j); j++) {}
        if (j == 6) {
            if (said < 4) { said++; coop_log("[COOP] machine %u counts as ready (lockstep, machine mask %X)\n", i, mask); }
            return 1;
        }
    }
    return 0;
}

/* Field watch (debug): hardware write breakpoints DR1/DR2 on two 4-byte guest fields, so both PCs log every write
 * with its tick and writer and the first write that differs names the code that runs differently. The fields come
 * from data\coop_watch.txt, one per line, "<player|actor|object> <index> <hex offset>" (an object's offset is into
 * the object itself); without the file players 0 and 1's first dword is watched. Armed when a lockstep world starts
 * and again at a tick whenever the element's address is new (an actor made later). */
typedef struct { int kind, index, rw, from, to; uint32_t off, guest; uintptr_t host; } Watch;   /* from..to: log every hit in those ticks */   /* rw: watch reads too */   /* kind 0 player, 1 actor, 2 object */
static Watch s_watch[2];
static int s_watch_n;
static volatile LONG s_watch_logs;
static void watch_load(void)
{
    char p[MAX_PATH], line[128], kind[16];
    FILE *f;
    int n = 0;
    s_watch_n = 0;
    coop_data_path(p, sizeof p, "coop_watch.txt");
    if ((f = fopen(p, "r"))) {
        while (n < 2 && fgets(line, sizeof line, f)) {
            int idx; unsigned off;
            char mode[8] = "";
            int from = -1, to = -1;
            if (sscanf(line, "%15s %d %x %7s %d %d", kind, &idx, &off, mode, &from, &to) < 3) continue;
            s_watch[n].from = from; s_watch[n].to = to;
            s_watch[n].kind = !strcmp(kind, "actor") ? 1 : !strcmp(kind, "object") ? 2 : !strcmp(kind, "localseed") ? 3 :
                              !strcmp(kind, "pglobals") ? 4 : 0;
            s_watch[n].rw = !strcmp(mode, "rw");
            s_watch[n].index = idx; s_watch[n].off = off; s_watch[n].guest = 0;
            n++;
        }
        fclose(f);
    }
    if (!n) { s_watch[0].kind = s_watch[1].kind = 0; s_watch[0].index = 0; s_watch[1].index = 1;
              s_watch[0].off = s_watch[1].off = 0; s_watch[0].guest = s_watch[1].guest = 0; n = 2; }
    s_watch_n = n;
}
static uint32_t watch_target(const Watch *w)
{
    uint32_t pool = MEM32(w->kind == 1 ? 0x5020C8 : w->kind == 2 ? 0x4ECBD0 : 0x4F54F4), data, size, e;
    if (w->kind == 3) return MEM32(0x4F3CD8) ? MEM32(0x4F3CD8) + 4 : 0;   /* the second (local, time-seeded) seed */
    if (w->kind == 4) return MEM32(0x4F54F0) ? MEM32(0x4F54F0) + w->off : 0;   /* the players globals */
    if (!pool || !(data = MEM32(pool + 0x44))) return 0;
    size = MEM32(pool + 0x24);
    if ((uint32_t)w->index >= MEM32(pool + 0x20)) return 0;
    e = data + (uint32_t)w->index * size;
    if (w->kind == 0) return e + w->off;          /* players exist from the start: watch even while free */
    if (!MEM16(e)) return 0;
    if (w->kind == 2) { e = MEM32(e + 8); if (!e) return 0; }
    return e + w->off;
}
#ifndef H2_LINUX_SERVER
static LONG CALLBACK watch_veh(PEXCEPTION_POINTERS ep)
{
    int k;
    DWORD64 d6;
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    d6 = ep->ContextRecord->Dr6;
    if (!(d6 & 6)) return EXCEPTION_CONTINUE_SEARCH;
    ep->ContextRecord->Dr6 = d6 & ~(DWORD64)6;
    for (k = 0; k < 2; k++) {
        if (!(d6 & (2u << k)) || !s_watch[k].guest) continue;
        if (s_watch[k].from >= 0 && s_cur && s_in_tick && (int)s_cur->tick >= s_watch[k].from && (int)s_cur->tick <= s_watch[k].to) {
            /* inside the tick window: every hit */
        } else if (s_watch[k].kind == 3 || s_watch[k].rw) {   /* each code address inside a game tick, once */
            static DWORD64 seen[256];
            static int nseen;
            int i;
            DWORD64 rip = ep->ContextRecord->Rip;
            if (!s_in_tick) continue;
            for (i = 0; i < nseen && seen[i] != rip; i++) {}
            if (i < nseen || nseen >= 256) continue;
            seen[nseen++] = rip;
        }
        if (InterlockedIncrement(&s_watch_logs) <= 5000) {
            char nm[160];
            uint32_t world = MEM32(0x4DC04C);
            coop_log("[COOP] watch %d tick %d value %08X by %s caller %08X\n", k,
                     s_cur ? (int)s_cur->tick : (world ? (int)MEM32(world + 0x28) : -1), s_watch[k].rw ? 0 : MEM32(s_watch[k].guest),   /* a read watch would fire again on its own read */
                     host_sym(ep->ContextRecord->Rip, nm, sizeof nm), guest_caller());
        }
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}
static DWORD WINAPI watch_arm_thread(LPVOID p)
{
    CONTEXT c;
    HANDLE t = (HANDLE)p;
    if (SuspendThread(t) == (DWORD)-1) return 1;
    memset(&c, 0, sizeof c);
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext(t, &c)) {
        DWORD64 d7 = c.Dr7 & ~(DWORD64)0xFF0000C;
        c.Dr1 = s_watch[0].host;
        c.Dr2 = s_watch[1].host;
        if (s_watch[0].host) d7 |= 4 | ((s_watch[0].rw ? 0xFu : 0xDu) << 20);    /* L1, write (or read/write), 4 bytes */
        if (s_watch[1].host) d7 |= 16 | ((s_watch[1].rw ? 0xFu : 0xDu) << 24);   /* L2 */
        c.Dr7 = d7;
        SetThreadContext(t, &c);
    }
    ResumeThread(t);
    return 0;
}
/* (re)arm on the calling (game) thread when a watched field's address is new; cheap when nothing changed */
static void watch_arm(void)
{
    static int veh;
    int k, changed = 0;
    HANDLE me, t;
    if (!s_watch_n) return;
    for (k = 0; k < s_watch_n; k++) {
        uint32_t g = watch_target(&s_watch[k]);
        if (g != s_watch[k].guest) {
            s_watch[k].guest = g; s_watch[k].host = g ? XBOX_PTR(g) : 0; changed = 1;
            coop_log("[COOP] watch %d: %s %d +0x%X at %08X (now %08X)\n", k,
                     s_watch[k].kind == 1 ? "actor" : s_watch[k].kind == 2 ? "object" : "player", s_watch[k].index,
                     s_watch[k].off, g, g ? MEM32(g) : 0);
        }
    }
    if (!changed) return;
    if (!veh) { veh = 1; AddVectoredExceptionHandler(1, watch_veh); }
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &me, 0, FALSE, DUPLICATE_SAME_ACCESS);
    t = CreateThread(NULL, 0, watch_arm_thread, me, 0, NULL);
    if (t) { WaitForSingleObject(t, 2000); CloseHandle(t); }
    CloseHandle(me);
}
#else
/* Linux server: the hardware watches (x64 debug registers) are a Windows co-op tool */
static void watch_arm(void) {}
#endif


#ifndef H2_LINUX_SERVER
static LONG CALLBACK seed_veh(PEXCEPTION_POINTERS ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(ep->ContextRecord->Dr6 & 1)) return EXCEPTION_CONTINUE_SEARCH;
    ep->ContextRecord->Dr6 = 0;
    if (s_in_tick && s_cur) {
        TickRec *r = s_cur;
        if (r->nw < TICK_WRITES) { r->rip[r->nw] = ep->ContextRecord->Rip; r->caller[r->nw] = guest_caller(); }
        r->nw++;
    } else if (InterlockedIncrement(&s_seed_logs) <= 40) {
        char nm[160];
        coop_log("[COOP] seed written outside a game tick: %08X by %s, guest caller %08X\n", MEM32(MEM32(0x4F3CD8)),
                 host_sym(ep->ContextRecord->Rip, nm, sizeof nm), guest_caller());
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}
static DWORD WINAPI seed_arm_thread(LPVOID p)
{
    CONTEXT c;
    (void)p;
    if (SuspendThread(s_game_thread) == (DWORD)-1) return 1;
    memset(&c, 0, sizeof c);
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext(s_game_thread, &c)) {
        c.Dr0 = s_seed_host;
        c.Dr7 = (c.Dr7 & ~(DWORD64)0xF0003) | 1 | (1u << 16) | (3u << 18);   /* L0, write, 4 bytes */
        SetThreadContext(s_game_thread, &c);
    }
    ResumeThread(s_game_thread);
    return 0;
}
/* (re)arm on the game thread whenever the seed's address is new (first tick, or a new map moved it) */
static void seed_arm(void)
{
    HANDLE t;
    uintptr_t want;
    if (!MEM32(0x4F3CD8)) return;
    want = XBOX_PTR(MEM32(0x4F3CD8));
    if (s_seed_armed && want == s_seed_host) return;
    s_seed_host = want;
    if (!s_seed_armed) {
        AddVectoredExceptionHandler(1, seed_veh);
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &s_game_thread, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);
    }
    s_seed_armed = 1;
    t = CreateThread(NULL, 0, seed_arm_thread, NULL, 0, NULL);
    if (t) { WaitForSingleObject(t, 2000); CloseHandle(t); }
    coop_log("[COOP] seed watch armed on guest %08X\n", MEM32(0x4F3CD8));
}
/* a world that is not lockstep: clear the breakpoint so later solo or multiplayer games run without it (the next
 * lockstep tick arms it again) */
static DWORD WINAPI seed_disarm_thread(LPVOID p)
{
    CONTEXT c;
    (void)p;
    if (SuspendThread(s_game_thread) == (DWORD)-1) return 1;
    memset(&c, 0, sizeof c);
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext(s_game_thread, &c)) {
        c.Dr0 = 0;
        c.Dr7 &= ~(DWORD64)0xF0003;
        SetThreadContext(s_game_thread, &c);
    }
    ResumeThread(s_game_thread);
    return 0;
}
static void seed_disarm(void)
{
    HANDLE t;
    if (!s_seed_armed || !s_seed_host) return;
    s_seed_host = 0;   /* seed_arm sees a new address and arms again */
    t = CreateThread(NULL, 0, seed_disarm_thread, NULL, 0, NULL);
    if (t) { WaitForSingleObject(t, 2000); CloseHandle(t); }
    coop_log("[COOP] seed watch off (not a lockstep world)\n");
}
#else
static void seed_arm(void) {}
static void seed_disarm(void) {}
#endif

static int lockstep_world(void)
{
    uint32_t world = MEM32(0x4DC04C);
    return world && (MEM32(world + 8) == 2 || MEM32(world + 8) == 3);
}
/* Impulse sound start (sub_0018CAC0, retail 0x189cd0) hand hook: it returns the line's length to scripts (e.g. a
 * dialogue line on an object, script function 361, whose result a script sleeps on), but sets it to 0 when this PC's
 * sound system could not start the sound. That is per-machine: after the host skipped the Regret intro its line did
 * not start, its script slept 0 ticks instead of 208 and drew a random number early (seed desync). In a lockstep
 * world the length from the tag data is kept. Returns 1 = keep the length. */
int h2_coop_keep_line_length(void)
{
    static int said;
    if (!s_init || !s_on || !lockstep_world()) return 0;
    if (said < 8) { said++; coop_log("[COOP] sound did not start on this PC: its length is kept for the script\n"); }
    return 1;
}
/* Patch 37: effect distance gate (sub_001790A0, retail 0x176210), called with the effect parameters. Retail spawns an
 * effect that has a distance range only when one of this PC's local players is within it, and then only when its
 * source cluster was visible in this PC's last frame. Each PC of a lockstep world has a different local player and
 * view, and an effect marked deterministic draws from the main seed, so an effect ran on one PC only and the seed
 * split (Outskirts, update 23268). Here every player's unit counts and visibility does not. Returns 1 = spawn,
 * 0 = skip, -1 = not a lockstep world (retail code runs). */
int h2_coop_effect_gate(uint32_t prm)
{
    static int said;
    uint32_t tag, src, tags, def, p, size, hw, data, i;
    float lower, upper, best = 3.4028235e38f;
    if (!s_init || !s_on || !lockstep_world()) return -1;
    if (!said) { said = 1; coop_log("[COOP] effect distance gate: every player counts, visibility ignored (lockstep)\n"); }
    tag = MEM32(prm + 4);
    src = MEM32(prm + 0x5C);
    if (tag == 0xFFFFFFFFu || !src || MEM16(src + 0x20) == 0xFFFF) return 1;
    if (MEM32(0x51DF50) && MEM8(MEM32(0x51DF50) + 5)) return 1;
    tags = MEM32(0x4F0414);
    def = tags ? MEM32(tags + ((tag & 0xFFFF) << 4) + 8) : 0;
    if (!def) return 1;
    lower = MEMF(def + 0x28);
    upper = MEMF(def + 0x2C);
    if (lower == 0.0f || upper == 0.0f) return 1;
    p = MEM32(0x4F54F4);
    if (p) {
        size = MEM32(p + 0x24); hw = MEM32(p + 0x38); data = MEM32(p + 0x44);
        for (i = 0; data && size && i < hw && i < 16; i++) {
            uint32_t e = data + i * size, unit = MEM32(e + 0x2C), hp, hdata, obj;
            float x, y, z, d;
            if (!MEM16(e) || unit == 0xFFFFFFFFu) continue;
            hp = MEM32(0x4ECBD0);
            if (!hp || (unit & 0xFFFF) >= MEM32(hp + 0x38)) continue;
            hdata = MEM32(hp + 0x44) + (unit & 0xFFFF) * MEM32(hp + 0x24);
            if (!MEM16(hdata) || !(obj = MEM32(hdata + 8))) continue;
            x = MEMF(obj + 0x30);
            y = MEMF(obj + 0x34);
            z = MEMF(obj + 0x38);
            {
                float sx, sy, sz;
                sx = MEMF(src + 8);
                sy = MEMF(src + 0xC);
                sz = MEMF(src + 0x10);
                d = (sx - x) * (sx - x) + (sy - y) * (sy - y) + (sz - z) * (sz - z);
            }
            if (d < best) best = d;
        }
    }
    if (lower * lower > best) return 1;
    return best > upper * upper ? 0 : 1;
}
/* Patch 39: a unit with flag +0x137 bit 0 turns its head and eyes toward the first active local player's view
 * (sub_001159D0, retail 0x1132f0, from the node update 0xbd610). That player is per machine, so the two PCs posed the
 * same unit differently. In a lockstep world the target is the nearest player unit's centre (+0x30), the same on both
 * PCs; returns its guest address (0: none), or 0xFFFFFFFF outside lockstep. data\coop_nolook.flag turns it off (A/B). */
uint32_t h2_coop_look_target(uint32_t unit)
{
    static int said, off = -1;
    uint32_t p, size, hw, data, i, hp, me, best_obj = 0;
    float best = 3.4028235e38f, mx, my, mz;
    if (!s_init || !s_on || !lockstep_world()) return 0xFFFFFFFFu;
    if (off < 0) {
        char f[MAX_PATH];
        coop_data_path(f, sizeof f, "coop_nolook.flag");
        off = GetFileAttributesA(f) != INVALID_FILE_ATTRIBUTES;
    }
    if (off) return 0xFFFFFFFFu;
    if (!said) { said = 1; coop_log("[COOP] look-at target: the nearest player, not this PC's own (lockstep)\n"); }
    hp = MEM32(0x4ECBD0);
    if (!hp || (unit & 0xFFFF) >= MEM32(hp + 0x38)) return 0;
    me = MEM32(MEM32(hp + 0x44) + (unit & 0xFFFF) * MEM32(hp + 0x24) + 8);
    if (!me) return 0;
    mx = MEMF(me + 0x30); my = MEMF(me + 0x34); mz = MEMF(me + 0x38);
    p = MEM32(0x4F54F4);
    if (!p) return 0;
    size = MEM32(p + 0x24); hw = MEM32(p + 0x38); data = MEM32(p + 0x44);
    for (i = 0; data && size && i < hw && i < 16; i++) {
        uint32_t e = data + i * size, pu = MEM32(e + 0x2C), hdata, obj;
        float d;
        if (!MEM16(e) || pu == 0xFFFFFFFFu || (pu & 0xFFFF) == (unit & 0xFFFF)) continue;
        if ((pu & 0xFFFF) >= MEM32(hp + 0x38)) continue;
        hdata = MEM32(hp + 0x44) + (pu & 0xFFFF) * MEM32(hp + 0x24);
        if (!MEM16(hdata) || !(obj = MEM32(hdata + 8))) continue;
        d = (MEMF(obj + 0x30) - mx) * (MEMF(obj + 0x30) - mx) + (MEMF(obj + 0x34) - my) * (MEMF(obj + 0x34) - my) +
            (MEMF(obj + 0x38) - mz) * (MEMF(obj + 0x38) - mz);
        if (d < best) { best = d; best_obj = obj; }
    }
    return best_obj ? best_obj + 0x30 : 0;
}
/* Patch 35: opening the pause menu in a campaign (game options +8 == 1) sets the game time's paused byte
 * (0x51DF54 -> +1) in sub_00193FBA, and two other places pause the same way. Retail never had a networked campaign, so
 * it pauses there too: that PC stops ticking, the other waits for its input and the link drops. In a lockstep world
 * the game keeps running and the player who opened the menu just stands still. Returns 1 = do not pause. */
int h2_coop_no_pause(void)
{
    static int said;
    if (!s_init || !s_on || !lockstep_world()) return 0;
    if (said < 4) { said++; coop_log("[COOP] pause menu: game time keeps running (networked co-op)\n"); }
    return 1;
}
/* Patch 36: the campaign pause list's choice (items 0 resume, 1 revert, 2 restart, 3 settings, 4 save and quit).
 * Revert and Restart would act on one PC's world only; on the joining PC of a lockstep world they do nothing and the
 * menu stays open (the host's choice runs on both PCs). Returns 1 = ignore the choice. */
int h2_coop_menu_block(uint32_t item)
{
    uint32_t world = MEM32(0x4DC04C);
    if (!s_init || !s_on || !world) return 0;
    if (item == 4 && (MEM32(world + 8) == 2 || MEM32(world + 8) == 3))
        coop_log("[COOP] pause menu: Save and Quit chosen on this PC (%s)\n", MEM32(world + 8) == 2 ? "host" : "joined");
    if (MEM32(world + 8) != 3 || (item != 1 && item != 2)) return 0;
    coop_log("[COOP] pause menu: %s is the host's choice; ignored on the joined PC\n", item == 1 ? "Revert to Checkpoint" : "Restart Level");
    return 1;
}
/* Patch 28: an ai vocalization record picks its sound permutation with the second, time-seeded random seed (+4 of
 * the seed block), and the sound's length then times the actor's response, so the two PCs' actors went a tick apart
 * and the main seed split a few minutes into a level. In a lockstep world that call runs on a seed of its own that
 * starts the same on both PCs (each new world) and only that call draws from. */
#define VOICE_SEED_START 0x5EED2C0Fu
static uint32_t s_voice_seed = VOICE_SEED_START, s_voice_saved;
static int s_voice_in;
/* The voice seed is not in the checkpoint. 2026-12-05 auto22: after each auto resync the joining PC came back with
 * the voice seed its out-of-sync ticks had left, so the next vocalization timed an actor differently (actor 3, timers
 * +0x620 / +0x688 at 41 / 113 ticks on the host, 33 / 96 on the client) and the main seed split again ~900 ticks
 * later, four times in a row. Every revert or restart both PCs run together starts it over. */
/* The host's players data keeps the player of a PC that left, dead (no unit) for good. sub_00154E70 then sets
 * players_globals +5 (a player is dead) every tick, and the safe-to-save check (sub_0022CB90) refuses every checkpoint
 * for the rest of the level (2026-12-05: none after Chief left). The original game has split-screen co-op only and
 * never removes a player mid-level. Patch: sub_00154E70 skips a non-local player once the other PC has left. */
static int s_peer_left;
int h2_coop_player_gone(uint32_t player)
{
    return s_init && s_on && s_peer_left && coop_role() == 2 && player && MEM32(player + 0x24) == 0xFFFFFFFFu;
}
static void voice_seed_reset(const char *why)
{
    if (s_voice_in) return;   /* never inside the vocalization call */
    coop_log("[COOP] voice seed %08X started over (%s)\n", s_voice_seed, why);
    s_voice_seed = VOICE_SEED_START;
}
void h2_coop_voice_seed(int enter)
{
    static int said;
    uint32_t block = MEM32(0x4F3CD8);
    if (!block) return;
    if (enter) {
        if (!s_init || !s_on || !lockstep_world()) return;
        s_voice_saved = MEM32(block + 4);
        MEM32(block + 4) = s_voice_seed;
        s_voice_in = 1;
        if (!said) { said = 1; coop_log("[COOP] ai vocalizations use the shared voice seed (lockstep)\n"); }
    } else if (s_voice_in) {
        s_voice_seed = MEM32(block + 4);
        MEM32(block + 4) = s_voice_saved;
        s_voice_in = 0;
    }
}
/* Patch 27: the ai scratch buffer is handed out cleared in a lockstep world. It shares memory with the bit vector
 * pools, and the path state initializer leaves most of a location in it unset when it has none (the actor copies all
 * of it), so what those pools left there made the two PCs' actors differ. */
void h2_coop_scratch_clear(uint32_t address)
{
    static int said;
    if (!address || !s_init || !s_on || !lockstep_world()) return;
    memset(XBOX_PTR(address), 0, 0x22974);
    if (!said) { said = 1; coop_log("[COOP] ai scratch buffers are cleared when handed out (lockstep)\n"); }
}
/* The unused guest stack below the tick is cleared before each lockstep tick. Game code copies uninitialized locals
 * (padding in path steps and the like) into actors, and what the stack held there came from code that differs
 * between the host and the client (the network side), so the two PCs' actors differed in those bytes. Cleared, the
 * leftovers within a tick are the tick's own, the same on both PCs. Main guest stack only. */
extern uint32_t g_xbox_stack_base, g_xbox_stack_size;
#define TICK_STACK_CLEAR 0x40000u
static void tick_stack_clear(void)
{
    static int said;
    uint32_t sp = g_esp, lo;
    if (sp <= g_xbox_stack_base || sp > g_xbox_stack_base + g_xbox_stack_size) {
        if (!said) { said = 1; coop_log("[COOP] tick stack %08X outside the main stack: not cleared\n", sp); }
        return;
    }
    lo = sp - g_xbox_stack_base > TICK_STACK_CLEAR ? sp - TICK_STACK_CLEAR : g_xbox_stack_base;
    memset(XBOX_PTR(lo), 0, sp - lo);
    if (!said) { said = 1; coop_log("[COOP] guest stack %08X..%08X cleared before each lockstep tick\n", lo, sp); }
}
/* The guest's SSE math runs on the host's MXCSR, which the emulation assumes is the reset value 0x1F80 (no flush to
 * zero, no denormals as zero, round to nearest) but never sets. A driver or DLL that turns FTZ/DAZ on for the game
 * thread on one PC only makes near-zero values (a resting ragdoll's decaying velocity) differ between the PCs.
 * 2026-12-05 auto23: the desyncs began with a dead body (F8D3169F) moving apart from identical memory. */
static void sse_mode_reset(void)
{
    static unsigned said;
#if defined(__aarch64__)
    /* ARM64 (the Android experiment): FPCR's FZ (bit 24) and RMode (bits 22-23) are MXCSR's FTZ and RC */
    unsigned long long fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    if (!(fpcr & 0x01C00000ull)) return;
    if (said < 8) { said++; coop_log("[COOP] host FPCR was %08llX at a lockstep tick; FZ and rounding set back\n", fpcr); }
    fpcr &= ~0x01C00000ull;
    __asm__ volatile("msr fpcr, %0" : : "r"(fpcr));
    return;
#else
    unsigned csr = _mm_getcsr();
    if ((csr & ~0x3Fu) == 0x1F80u) return;
    if (said < 8) { said++; coop_log("[COOP] host MXCSR was %08X at a lockstep tick (FTZ %u DAZ %u RC %u); set back to 1F80\n",
                                     csr, (csr >> 15) & 1, (csr >> 6) & 1, (csr >> 13) & 3); }
    _mm_setcsr(0x1F80u);
#endif
}
/* The game has a second, "local" random seed ([0x4F3CD8]+4) seeded from the clock and drawn by effects and the
 * renderer between ticks, so it is different on every PC. Some game-tick code draws from it too: 2026-12-05 auto24 on
 * Metropolis, a weapon dropped at tick 2369 got a different throw velocity and spin on each PC while every other value
 * and the game seed matched, and the positions split from there. So inside each lockstep tick the local seed is one
 * both PCs compute alike (from the game seed and the update tick), and the renderer gets its own back after the tick. */
/* Patch 41 (debug): Havok's pool memory allocate/free. Inside a lockstep tick both PCs make the same calls; outside
 * one (rendering, sound, camera, the companion bot's line-of-sight tests) a call changes the free lists on one PC
 * only, and later physics objects land at other addresses. Out-of-tick calls are counted per guest caller and the
 * table goes to the log every 30 s (the first sighting of each caller at once). */
#define HK_CALLERS 64
static struct { uint32_t caller; uint32_t n[2]; uint32_t bot; } s_hk[HK_CALLERS];
static int s_hk_n;
static uint32_t s_hk_in[2], s_hk_out[2];
static volatile int s_in_bot;
/* the out-of-tick calls between two ticks, logged at the next tick's start with the update tick they followed:
 * the PCs make the same calls in total, so what matters is whether they fall between the same two ticks */
static uint32_t s_gap_n[2], s_gap_c2[4], s_gap_c2n;
static int32_t s_hk_last_tick = -1;
static int s_gap_lines;
static void hk_gap_flush(void)
{
    if (!s_gap_n[0] && !s_gap_n[1]) return;
    if (s_gap_lines < 400) {
        s_gap_lines++;
        coop_log("[COOP] havok pool between ticks: after update %d, %u allocs %u frees, from %08X %08X %08X %08X\n",
                 (int)s_hk_last_tick, s_gap_n[0], s_gap_n[1], s_gap_c2[0], s_gap_c2[1], s_gap_c2[2], s_gap_c2[3]);
    }
    s_gap_n[0] = s_gap_n[1] = 0; s_gap_c2n = 0;
    memset(s_gap_c2, 0, sizeof s_gap_c2);
}
/* every havok pool call between two update ticks (data\coop_hkrec.trig "from to"), written to logs\coop-hkrec.bin
 * once the window is over: diffed between the PCs, the first record that differs names the call that split the
 * layout. flags: bit 0 free, 1 inside a tick, 2 on the game thread, 3 from the companion bot */
typedef struct { int32_t tick; uint32_t flags, size, ptr, caller, caller2, bump, heads; } HkRec;
#define HKREC_MAX (1 << 21)   /* 2M calls, 64 MB: a whole level (about 27 calls a tick) */
static HkRec *s_hkrec;
static volatile LONG s_hkrec_n;
static int32_t s_hkrec_from = -1, s_hkrec_to = -1;
static int s_hkrec_done;
static DWORD s_game_tid;
static void hkrec_add(int op, uint32_t pool, uint32_t size, uint32_t ptr, uint32_t caller, uint32_t caller2)
{
    int32_t t = s_in_tick ? s_hk_last_tick + 1 : s_hk_last_tick;
    LONG n;
    HkRec *r;
    uint32_t h = 2166136261u;
    int k;
    /* a ring of the last HKREC_MAX calls (about 9000 ticks), written out with the other rings at a desync */
    if (!s_hkrec) return;
    n = InterlockedIncrement(&s_hkrec_n) - 1;
    r = &s_hkrec[n & (HKREC_MAX - 1)];
    for (k = 0; k < 17; k++) h = (h ^ MEM32(pool + 0x24 + k * 4)) * 16777619u;
    r->tick = t;
    r->flags = (uint32_t)op | (s_in_tick ? 2u : 0u) | (GetCurrentThreadId() == s_game_tid ? 4u : 0u) | (s_in_bot ? 8u : 0u);
    r->size = size; r->ptr = ptr; r->caller = caller; r->caller2 = caller2;
    r->bump = MEM32(pool + 0x20); r->heads = h;
}
/* every 30 ticks: a fingerprint of the havok pool's layout (the free-list heads, the bump pointer, the chunk count).
 * The PCs' logs compared show the first 30 ticks where the layouts split; the ring dump then has the calls. */
static void hkrec_tick(int32_t tick)
{
    uint32_t pool = MEM32(0x48606C), h = 2166136261u;
    int k;
    static uint32_t last_h;
    if (!s_hkrec) { s_hkrec = (HkRec *)calloc(HKREC_MAX, sizeof(HkRec)); s_hkrec_n = 0; }
    if (!pool || tick % 30) return;
    for (k = 0; k < 17; k++) h = (h ^ MEM32(pool + 0x24 + k * 4)) * 16777619u;
    h = (h ^ MEM32(pool + 0x20)) * 16777619u;
    h = (h ^ MEM32(pool + 0xF0340)) * 16777619u;
    if (h != last_h || tick % 900 == 0)
        coop_log("[COOP] havok layout at update %d: %08X (bump %08X, %u chunks, %ld calls so far)\n", (int)tick, h,
                 MEM32(pool + 0x20), MEM32(pool + 0xF0340), (long)s_hkrec_n);
    last_h = h;
}
/* each update's state checksums for the whole level (the tick ring keeps 600): written with the havok ring, so two
 * PCs' files show the first update whose objects, actors, players or scripts differ, however long before the desync */
typedef struct { int32_t tick; uint32_t objh, deeph, acth, plyh, scrh, hk; } HSum;   /* hk: Havok pool memory at the tick's end */
#define HSUM_MAX (1 << 17)
static HSum *s_hsum;
static LONG s_hsum_n;
static int s_sc_n, s_sc_act_n;   /* live state check dumps used (objects / actors only), reset when the updates restart */
static void hsum_add(int32_t tick, uint32_t objh, uint32_t deeph, uint32_t acth, uint32_t plyh, uint32_t scrh)
{
    HSum *h;
    if (!s_hsum && !(s_hsum = (HSum *)calloc(HSUM_MAX, sizeof(HSum)))) return;
    /* auto108: a new map or a resync restarts the update count: the check gets its dumps again (2026-12-06 the six
     * were used up before the first resync, so the second desync had no early rings) */
    if (s_hsum_n > 0 && s_hsum[(s_hsum_n - 1) & (HSUM_MAX - 1)].tick > tick && (s_sc_n || s_sc_act_n)) {
        s_sc_n = 0; s_sc_act_n = 0;
        coop_log("[COOP] check: the updates restarted at %d, the state check may write its rings again\n", (int)tick);
    }
    h = &s_hsum[s_hsum_n & (HSUM_MAX - 1)];
    h->tick = tick; h->objh = objh; h->deeph = deeph; h->acth = acth; h->plyh = plyh; h->scrh = scrh; h->hk = 0;
    s_hsum_n++;
}
/* Havok pool memory (the 8 KB chunks from pool +0x4340): a copy at each tick's end, compared at the next tick's start.
 * A word changed in between was written outside the simulation (drawing, frame smoothing, ...) and can make the next
 * tick's physics or hit tests differ between PCs (2026-12-05 auto37 Metropolis: a projectile hit something on one PC
 * only at update 986 with every object, node matrix and Havok pool call equal at 985). The tick-end checksum goes in
 * the hsum ring. */
#define HKMEM_MAX 0xEC000u
static uint8_t *s_hkcopy;
static uint32_t s_hkcopy_len, s_hkcopy_base;
static int32_t s_hkcopy_tick;
static int s_hkmem_lines;
static uint32_t s_hkmem_gaps, s_hkmem_words;
/* debug 2026-12-05 (Metropolis desyncs): the whole physics memory (0x01317000 to the end of the Havok pool, what the
 * resync's physics copy sends) at the end of each of the last HKP_TICKS updates, written with the other rings at a
 * resync as logs\coop-hkpool-<time>.bin, so the two PCs' physics can be compared at the update before objects split
 * (a Marine's Warthog went 2.38 on one PC and 2.58 on the other with the same inputs and objects). */
#define HKP_TICKS 128
#define HKP_SLOT 0x120000u
#define HKP_START 0x01317000u
static uint8_t *s_hkp_ring;
static int32_t s_hkp_tick[HKP_TICKS];
static uint32_t s_hkp_len[HKP_TICKS];
static void hkp_ring_add(int32_t tick)
{
    uint32_t pool = MEM32(0x48606C), len, k;
    if (pool < HKP_START || pool > HKP_START + 0x100000u) return;
    len = pool + 0xF0390u - HKP_START;
    if (len > HKP_SLOT) len = HKP_SLOT;
    if (!s_hkp_ring && !(s_hkp_ring = (uint8_t *)VirtualAlloc(NULL, (size_t)HKP_SLOT * HKP_TICKS, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))) return;
    k = (uint32_t)tick % HKP_TICKS;
    memcpy(s_hkp_ring + (size_t)k * HKP_SLOT, XBOX_PTR(HKP_START), len);
    s_hkp_tick[k] = tick; s_hkp_len[k] = len;
}
static void hkp_ring_dump(const char *stamp)
{
    if (!s_deep) return;
    char name[96], p[MAX_PATH];
    FILE *f;
    uint32_t k, start = HKP_START, n = 0;
    if (!s_hkp_ring) return;
    snprintf(name, sizeof name, "logs\\coop-hkpool-%s.bin", stamp);
    data_path(p, sizeof p, name);
    if (!(f = fopen(p, "wb"))) return;
    for (k = 0; k < HKP_TICKS; k++) {
        if (!s_hkp_len[k]) continue;
        fwrite(&s_hkp_tick[k], 4, 1, f); fwrite(&start, 4, 1, f); fwrite(&s_hkp_len[k], 4, 1, f);
        fwrite(s_hkp_ring + (size_t)k * HKP_SLOT, 1, s_hkp_len[k], f);
        n++;
    }
    fclose(f);
    coop_log("[COOP] physics memory of the last %u updates written to %s\n", n, name);
}
/* debug 2026-12-05 (Metropolis desyncs): every impact made or deleted (impacts are the havok contact records at
 * 0x01314000; the two PCs had them in different slots, and the body of a component whose impact differed split
 * first). One line each to logs\\coop-imp.txt: update, kind (1 new, 2 delete), handle, caller, and the impact's
 * fields. Called from the generated code (recomp_0055.c). */
static FILE *s_imp_f;
static int s_imp_n;
void h2_imp_trace(int kind, uint32_t h, uint32_t caller, uint32_t a, uint32_t b)
{
    if (!s_deep) return;
    uint32_t arr = MEM32(0x52D68C), e;
    int32_t tick = s_cur ? (int32_t)s_cur->tick : -1;
    if (!s_imp_f) {
        char p[MAX_PATH];
        data_path(p, sizeof p, "logs\\coop-imp.txt");
        if (!(s_imp_f = fopen(p, "w"))) return;
    }
    e = arr ? MEM32(arr + 0x44) + (h & 0xFFFF) * 0xA0 : 0;
    if (kind == 1)
        fprintf(s_imp_f, "%d new %08X from %08X comp %08X %08X\n", (int)tick, h, caller, a, b);
    else
        fprintf(s_imp_f, "%d del %08X from %08X comp %08X %08X age %d h %08X %08X %08X %08X t94 %d f2 %02X\n", (int)tick, h,
                caller, e ? MEM32(e + 0x24) : 0, e ? MEM32(e + 0x28) : 0, e ? (int)(int8_t)MEM8(e + 0xA) : 0,
                e ? MEM32(e + 0x30) : 0, e ? MEM32(e + 0x34) : 0, e ? MEM32(e + 0x38) : 0, e ? MEM32(e + 0x3C) : 0,
                e ? (int)MEM32(e + 0x94) : 0, e ? MEM8(e + 2) : 0);
    if (++s_imp_n % 64 == 0) fflush(s_imp_f);
}
/* debug 2026-12-05 auto79 (Metropolis): sub_0022FEA0 creates an impact's effect (tag E70C0597 from 0x2301F5) and the
 * host made it at updates 806/826, the client at 785/792, with the impact records the same; the effect slots then
 * differed and a later in-tick effect was restarted on one PC and created anew (drawing random numbers) on the other.
 * Every call inside a tick goes to coop-imp.txt with all of the impact's fields it reads (and a hash of the record). */
void h2_impfx_trace(uint32_t imp, uint32_t ret, float x5)
{
    if (!s_deep) return;
    uint32_t arr = MEM32(0x52D68C), base, h = 2166136261u, w;
    if (!s_init || !s_on || !s_in_tick || !s_cur || !imp) return;
    if (!s_imp_f) {
        char p[MAX_PATH];
        data_path(p, sizeof p, "logs\\coop-imp.txt");
        if (!(s_imp_f = fopen(p, "w"))) return;
    }
    base = arr ? MEM32(arr + 0x44) : 0;
    for (w = 0; w < 0xA0; w += 4) h = (h ^ MEM32(imp + w)) * 16777619u;
    fprintf(s_imp_f, "%d fx slot %d ret %08X x5 %.5f f11 %02X f18 %.5f f1c %d f1d %d f24 %08X f48 %.5f f4c %.5f t94 %d f98 %.5f f9c %04X h30 %08X %08X %08X %08X g %02X hash %08X\n",
            (int)s_cur->tick, base && imp >= base ? (int)((imp - base) / 0xA0u) : -1, ret, x5, MEM8(imp + 0x11), MEMF(imp + 0x18),
            (int)(int8_t)MEM8(imp + 0x1C), (int)(int8_t)MEM8(imp + 0x1D), MEM32(imp + 0x24), MEMF(imp + 0x48), MEMF(imp + 0x4C),
            (int)MEM32(imp + 0x94), MEMF(imp + 0x98), MEM16(imp + 0x9C), MEM32(imp + 0x30), MEM32(imp + 0x34), MEM32(imp + 0x38),
            MEM32(imp + 0x3C), MEM8(0x48B892), h);
    if (++s_imp_n % 64 == 0) fflush(s_imp_f);
}
/* the same for the object looping sounds (table at MEM32(0x4F9B5C), 0x18 each: object at +0xC, sound at +0x10), whose
 * handles impacts keep at +0x30: kind 3 new (from 0x18BD80), 4 delete (datum_delete on that table) */
void h2_ls_trace(int kind, uint32_t h, uint32_t caller, uint32_t a, uint32_t b)
{
    if (!s_deep) return;
    uint32_t arr = MEM32(0x4F9B5C), e;
    int32_t tick = s_cur ? (int32_t)s_cur->tick : -1;
    if (!s_imp_f) {
        char p[MAX_PATH];
        data_path(p, sizeof p, "logs\\coop-imp.txt");
        if (!(s_imp_f = fopen(p, "w"))) return;
    }
    e = arr ? MEM32(arr + 0x44) + (h & 0xFFFF) * 0x18 : 0;
    if (kind == 3)
        fprintf(s_imp_f, "%d ls+ %08X from %08X obj %08X snd %08X\n", (int)tick, h, caller, a, b);
    else if (kind == 5)
        fprintf(s_imp_f, "%d ls+imp %08X from %08X impact slot %d snd %08X\n", (int)tick, h, caller,
                MEM32(0x52D68C) && a >= MEM32(MEM32(0x52D68C) + 0x44) ? (int)((a - MEM32(MEM32(0x52D68C) + 0x44)) / 0xA0u) : -1, b);
    else
        fprintf(s_imp_f, "%d ls- %08X from %08X obj %08X snd %08X\n", (int)tick, h, caller,
                e ? MEM32(e + 0xC) : 0, e ? MEM32(e + 0x10) : 0);
    if (++s_imp_n % 64 == 0) fflush(s_imp_f);
}
static void hkmem_end(int32_t tick)
{
    uint32_t pool = MEM32(0x48606C), len, h = 2166136261u, i;
    const uint32_t *w;
    if (!pool) return;
    len = MEM32(pool + 0xF0340) * 0x2000u;
    if (len > HKMEM_MAX) len = HKMEM_MAX;
    if (!s_hkcopy && !(s_hkcopy = (uint8_t *)VirtualAlloc(NULL, HKMEM_MAX, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))) return;
    memcpy(s_hkcopy, XBOX_PTR(pool + 0x4340), len);
    s_hkcopy_len = len; s_hkcopy_base = pool + 0x4340; s_hkcopy_tick = tick;
    w = (const uint32_t *)s_hkcopy;
    for (i = 0; i < len / 4; i++) h = (h ^ w[i]) * 16777619u;
    hkp_ring_add(tick);
    if (s_hsum && s_hsum_n > 0 && s_hsum[(s_hsum_n - 1) & (HSUM_MAX - 1)].tick == tick)
        s_hsum[(s_hsum_n - 1) & (HSUM_MAX - 1)].hk = h;
}
static void hkmem_begin(void)
{
    uint32_t pool = MEM32(0x48606C), len, i, n = 0, first[6];
    const uint32_t *was, *now;
    if (!s_hkcopy_len || !pool || pool + 0x4340 != s_hkcopy_base) { s_hkcopy_len = 0; return; }
    len = MEM32(pool + 0xF0340) * 0x2000u;
    if (len > s_hkcopy_len) len = s_hkcopy_len;
    was = (const uint32_t *)s_hkcopy; now = (const uint32_t *)XBOX_PTR(s_hkcopy_base);
    for (i = 0; i < len / 4; i++)
        if (was[i] != now[i]) { if (n < 6) first[n] = i; n++; }
    if (n) {
        s_hkmem_gaps++; s_hkmem_words += n;
        if (s_hkmem_lines < 200) {
            char buf[400];
            size_t o = 0;
            uint32_t k;
            for (k = 0; k < n && k < 6; k++)
                o += (size_t)snprintf(buf + o, sizeof buf - o, " %08X:%08X->%08X", s_hkcopy_base + first[k] * 4, was[first[k]], now[first[k]]);
            buf[o] = 0;
            s_hkmem_lines++;
            coop_log("[COOP] havok memory changed between update %d and the next: %u words (%u gaps so far);%s\n",
                     (int)s_hkcopy_tick, n, s_hkmem_gaps, buf);
        }
    }
    s_hkcopy_len = 0;
}
static void hsum_dump(const char *stamp)
{
    if (!s_deep) return;
    char name[96], p[MAX_PATH];
    FILE *f;
    LONG n = s_hsum_n, start, cnt;
    if (!s_hsum || n <= 0) return;
    cnt = n < HSUM_MAX ? n : HSUM_MAX;
    start = n < HSUM_MAX ? 0 : (n & (HSUM_MAX - 1));
    snprintf(name, sizeof name, "logs\\coop-hsum-%s.bin", stamp);
    data_path(p, sizeof p, name);
    if (!(f = fopen(p, "wb"))) return;
    fwrite(s_hsum + start, sizeof(HSum), (size_t)(cnt - start), f);
    if (start) fwrite(s_hsum, sizeof(HSum), (size_t)start, f);
    fclose(f);
    coop_log("[COOP] state checksums of the last %ld updates written to %s\n", (long)cnt, name);
}
static void hkring_dump(const char *stamp)
{
    if (!s_deep) return;
    char name[96], p[MAX_PATH];
    FILE *f;
    LONG n = s_hkrec_n, start, cnt;
    hsum_dump(stamp);
    hkp_ring_dump(stamp);
    if (!s_hkrec || n <= 0) return;
    cnt = n < HKREC_MAX ? n : HKREC_MAX;
    start = n < HKREC_MAX ? 0 : (n & (HKREC_MAX - 1));
    snprintf(name, sizeof name, "logs\\coop-hkring-%s.bin", stamp);
    data_path(p, sizeof p, name);
    if (!(f = fopen(p, "wb"))) return;
    fwrite(s_hkrec + start, sizeof(HkRec), (size_t)(cnt - start), f);
    if (start) fwrite(s_hkrec, sizeof(HkRec), (size_t)start, f);
    fclose(f);
    coop_log("[COOP] the last %ld havok pool calls written to %s\n", (long)cnt, name);
}
/* the calls inside one tick (or one gap between ticks): at the 600th, the guest return addresses on the stack are
 * logged (a checkpoint-sized batch; what started it) */
static uint32_t s_batch_n;
static int s_batch_lines;
static void hk_batch_stack(uint32_t sp)
{
    char buf[400];
    size_t o = 0;
    int found = 0;
    uint32_t i;
    for (i = 0; i < 0x1800 && found < 32; i += 4) {
        uint32_t v = MEM32(sp + i);
        if (v >= 0x11000 && v < 0x3E0000) { o += (size_t)snprintf(buf + o, sizeof buf - o, " %08X", v); found++; }
    }
    buf[o] = 0;
    coop_log("[COOP] havok batch %s %d: 600 calls; stack:%s\n", s_in_tick ? "in update" : "between ticks after update",
             s_in_tick ? (int)s_hk_last_tick + 1 : (int)s_hk_last_tick, buf);
}
void h2_coop_hk_op(int op, uint32_t pool, uint32_t size, uint32_t ptr, uint32_t caller, uint32_t caller2, uint32_t sp)
{
    int i;
    (void)pool; (void)ptr;
    if (!s_init || !s_on || !lockstep_world() || op < 0 || op > 1) return;
    hkrec_add(op, pool, size, ptr, caller, caller2);
    if (++s_batch_n == 600 && s_batch_lines < 80 && GetCurrentThreadId() == s_game_tid) { s_batch_lines++; hk_batch_stack(sp); }
    if (s_in_tick) { s_hk_in[op]++; return; }
    s_hk_out[op]++;
    s_gap_n[op]++;
    for (i = 0; i < (int)s_gap_c2n; i++) if (s_gap_c2[i] == caller2) break;
    if (i == (int)s_gap_c2n && s_gap_c2n < 4) s_gap_c2[s_gap_c2n++] = caller2;
    caller = caller2;   /* the wrapper (0x149DBF / 0x149E35) is always the direct caller: name the one above it */
    for (i = 0; i < s_hk_n; i++) if (s_hk[i].caller == caller) break;
    if (i == s_hk_n) {
        if (s_hk_n >= HK_CALLERS) return;
        s_hk_n++; s_hk[i].caller = caller;
        coop_log("[COOP] havok pool %s outside a game tick: size %u, guest caller %08X%s\n", op ? "free" : "allocate",
                 size, caller, s_in_bot ? " (companion bot)" : "");
    }
    s_hk[i].n[op]++;
    if (s_in_bot) s_hk[i].bot++;
}
static void hk_report(void)
{
    static DWORD last;
    DWORD now = GetTickCount();
    int i;
    if (!s_init || !s_on || (last && now - last < 30000)) return;
    last = now;
    coop_log("[COOP] havok pool: in ticks %u allocs %u frees; outside ticks %u allocs %u frees (%d callers)\n",
             s_hk_in[0], s_hk_in[1], s_hk_out[0], s_hk_out[1], s_hk_n);
    for (i = 0; i < s_hk_n; i++)
        coop_log("[COOP] havok pool   caller %08X: %u allocs %u frees, %u from the bot\n", s_hk[i].caller, s_hk[i].n[0],
                 s_hk[i].n[1], s_hk[i].bot);
}
/* patch 44: weapon events of the other PC's player (see apply-gen-patches.py). In a lockstep world a weapon held by a
 * player that no local user's HUD holds gets the virtual user 0x100 | player index; sub_000F0BE0 then runs the timers
 * and body events for it as for a local player, and sub_0016B736 skips its HUD part. */
int h2_coop_lockstep_now(void) { return s_init && s_on && lockstep_world(); }
static uint32_t s_vuser_player = 0xFFFFFFFFu;
static uint32_t obj_body(uint32_t h)
{
    uint32_t hdr = MEM32(0x4ECBD0), data;
    if (h == 0xFFFFFFFFu || hdr < 0x10000u) return 0;
    data = MEM32(hdr + 0x44);
    if (data < 0x10000u || (h & 0xFFFF) >= MEM32(hdr + 0x38)) return 0;
    return MEM32(data + (h & 0xFFFF) * 12u + 8u);
}
uint32_t h2_coop_virtual_user(uint32_t weapon)
{
    static int said;
    uint32_t w, u, p;
    if (!h2_coop_lockstep_now()) return 0xFFFFFFFFu;
    if (!(w = obj_body(weapon)) || !(u = obj_body(MEM32(w + 0x154)))) return 0xFFFFFFFFu;
    p = MEM32(u + 0x13C);
    if (p == 0xFFFFFFFFu) return 0xFFFFFFFFu;
    /* only what the owner's own PC gives a user: a weapon in one of its first-person hand slots (the game's
     * sub_00169112 looks in the two first-person weapons of each local user). A holstered weapon has none there, and
     * this PC's own player keeps the game's answer. Without this the holstered weapon's events ran as the
     * "secondary" (left hand) weapon: unit requests 0x39/0x3B put it in the other-weapon slot and the first person
     * drew it as a second weapon (2026-12-06 shotgun, 2026-12-09 1.2.0 capture: the energy sword's first-person
     * model drawn next to the plasma rifle, HUD showing one weapon). */
    {
        uint32_t g = MEM32(0x4F54F0);
        int k, in_hand = 0, s;
        if (g >= 0x10000u)
            for (k = 0; k < 4; k++) {
                uint32_t q = MEM32(g + 0xC + k * 4);
                if (q != 0xFFFFFFFFu && (q & 0xFFFF) == (p & 0xFFFF)) return 0xFFFFFFFFu;   /* this PC's player */
            }
        for (k = 0; k < 2; k++) {
            s = (int8_t)MEM8(u + 0x212 + k);                  /* current weapon slot, other (dual-wield) slot */
            if (s >= 0 && s < 4 && MEM32(u + 0x218 + s * 4) == weapon) in_hand = 1;
        }
        if (!in_hand) return 0xFFFFFFFFu;
    }
    s_vuser_player = p;
    if (said < 8) {
        said++;
        coop_log("[COOP] weapon %08X of player %u: no local user, weapon event run as for a local player\n", weapon, p & 0xFFFF);
    }
    return 0x100u | (p & 0xFFu);
}
uint32_t h2_coop_user_player(uint32_t table, uint32_t user)
{
    if (user != 0xFFFFFFFFu && user >= 0x100u) return s_vuser_player;
    return MEM32(table + user * 4u + 0xCu);
}
/* patch 43: a start cluster past the end of the loaded structure bsp's clusters (one of another bsp, met while a
 * checkpoint revert switches bsps) gives no clusters instead of reading the portals of a cluster that isn't there */
int h2_cluster_out_of_range(uint32_t cluster)
{
    static int said;
    uint32_t bsp = MEM32(0x4ECC18), n;
    int16_t c = (int16_t)cluster;
    if (bsp < 0x10000u) return 1;
    n = MEM32(bsp + 0x9C);
    if (c >= 0 && (uint32_t)c < n) return 0;
    if (said < 8) {
        said++;
        coop_log("[COOP] cluster %d is not in the loaded structure bsp (%u clusters, bsp %d): skipped\n",
                 (int)c, n, (int)(int16_t)MEM16(0x474C24));
    }
    return 1;
}
/* patch 42: the joining PC's extra Havok rebuild after the host's checkpoint save (see apply-gen-patches.py) is
 * dropped in a lockstep world: both PCs keep the identical rebuild the save itself did. data\coop_reload.on keeps it
 * (to compare). */
int h2_coop_skip_reload(uint32_t sim)
{
    static int on = -1, said;
    static uint32_t n;
    if (!s_init || !s_on || !lockstep_world() || !MEM8(sim + 0x403C)) return 0;
    if (on < 0) {
        char p[MAX_PATH];
        data_path(p, sizeof p, "coop_reload.on");
        on = GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES;
    }
    {
        uint32_t world = MEM32(0x4DC04C), mode = world ? MEM32(world + 8) : 0;
        if (mode != 3 && mode != 5) return 0;      /* the callbacks would not run anyway */
        n++;
        if (said < 8) {
            said++;
            coop_log("[COOP] havok rebuild after the host's checkpoint (update %d, world mode %u): %s (%u so far)\n",
                     world ? (int)MEM32(world + 0x28) : -1, mode, on ? "kept (coop_reload.on)" : "skipped, as on the host", n);
        }
    }
    return !on;
}
static uint32_t s_lseed_render, s_lseed_at;
static void local_seed_in(void)
{
    uint32_t sp = MEM32(0x4F3CD8), w = MEM32(0x4DC04C), h;
    static int said;
    s_lseed_at = 0;
    if (!sp) return;
    h = MEM32(sp) ^ 0x9E3779B9u ^ (w ? MEM32(w + 0x28) * 0x85EBCA6Bu : 0);
    h ^= h >> 16; h *= 0x7FEB352Du; h ^= h >> 15; h *= 0x846CA68Bu; h ^= h >> 16;
    s_lseed_render = MEM32(sp + 4);
    MEM32(sp + 4) = h;
    s_lseed_at = sp;
    if (!said) { said = 1; coop_log("[COOP] local random seed: the same on both PCs inside game ticks\n"); }
}
static void local_seed_out(void)
{
    if (s_lseed_at && MEM32(0x4F3CD8) == s_lseed_at) MEM32(s_lseed_at + 4) = s_lseed_render;
    s_lseed_at = 0;
}
/* Patch 45: sub_00156840 (retail damage response, called per player inside the game tick) runs its camera shake and
 * rumble only for a player who is local to this PC, and that branch draws twice from the local seed (sub_00157920).
 * 2026-12-05 auto78: the host's player took a hit at update 2611, the host drew two local random numbers the client
 * did not, and the next in-tick draw gave the two PCs different results (a vehicle and its riders split in call 10).
 * Inside a lockstep tick both seeds are put back after the call: what it drew only feeds this PC's camera/rumble. */
/* Patch 46: the effects update's "is it seen" test (sub_0017C5C0) used this PC's camera; in a lockstep tick every
 * effect counts as seen, so effects age, end and push objects the same way on both PCs. 2026-12-05 auto83: at update
 * 4142 one PC restarted object E56D02EC's effect and the other made a new one (it had ended there, out of sight). */
static uint32_t s_fx_seen_n;
int h2_coop_fx_seen(void)
{
    if (!s_init || !s_on || !s_in_tick || !lockstep_world()) return 0;
    if (!s_fx_seen_n++) coop_log("[COOP] effects: every effect counts as seen inside the lockstep (first at update %d)\n", s_cur ? (int)s_cur->tick : -1);
    else if (!(s_fx_seen_n % 200000)) coop_log("[COOP] effects: %u visibility tests answered as seen\n", s_fx_seen_n);
    return 1;
}
/* Patch 47: a finished effect waited for its (per-PC) particle systems before it ended, so effects ended on different
 * ticks, the slots differed, and at update 1432 (auto84, 2026-12-05) the same three pushes (sub_00148E20) went to
 * objects 730/734 in another order. The first fix ended it at once, which cut its particles off: muzzle flashes,
 * tracers and impact sparks barely showed in co-op (the user, 2026-12-11; 1.2.0 had no co-op). Now a finished effect
 * stays FX_LINGER_TICKS of game time on both PCs, whatever this PC's particles do, then ends in step (its particle
 * systems end with it in sub_0017A2F0). Answers: 0 not in the lockstep (retail test), 1 end it now, 2 keep it. */
#define FX_LINGER_TICKS 90u   /* 3 s at 30 ticks a second: about as long as retail's particles last */
static uint32_t s_fxl_handle[65536], s_fxl_since[65536], s_fxl_time;
static int s_fxl_init;
static void fx_linger_clear(void) { memset(s_fxl_handle, 0xFF, sizeof s_fxl_handle); s_fxl_init = 1; }
static uint32_t s_fx_nolinger_n;
int h2_coop_fx_linger(uint32_t handle)
{
    uint32_t world, now, slot = handle & 0xFFFFu;
    if (!s_init || !s_on || !s_in_tick || !lockstep_world()) return 0;
    world = MEM32(0x4DC04C);
    now = world ? MEM32(world + 0x28) : 0;
    if (!s_fxl_init || now < s_fxl_time) fx_linger_clear();   /* a checkpoint load put game time back */
    s_fxl_time = now;
    if (s_fxl_handle[slot] != handle) {
        s_fxl_handle[slot] = handle;
        s_fxl_since[slot] = now;
    }
    if (now - s_fxl_since[slot] < FX_LINGER_TICKS) return 2;
    s_fxl_handle[slot] = 0xFFFFFFFFu;
    if (!s_fx_nolinger_n++) coop_log("[COOP] effects: a finished effect ends %u ticks after it finished, on both PCs (first at update %d)\n", FX_LINGER_TICKS, s_cur ? (int)s_cur->tick : -1);
    else if (!(s_fx_nolinger_n % 5000)) coop_log("[COOP] effects: %u finished effects ended in step\n", s_fx_nolinger_n);
    return 1;
}
/* Patch 53 (every build, not only co-op): the walk over an object's widgets (sub_000D7230: antennas, cloth and the
 * like; widget array 0x4ECBF0, 12 bytes each: +2 type, +4 owner, +8 next) stops after 256. 2026-12-11: Chief's game on
 * champ froze in co-op going round a widget list that pointed back on itself, and the host dropped him (reason 16).
 * Logs the object and the first widgets of the chain (a few objects), then the walk ends for this frame. */
int h2_widget_guard(uint32_t object, uint32_t next, uint32_t walked)
{
    static unsigned said, total;
    uint32_t arr, data, objs, body, h, i;
    char chain[400];
    int n = 0;
    if (walked <= 256) return 0;
    total++;
    if (said >= 8) { if (!(total % 1000)) game_log_line("[WIDGET] %u looping widget walks stopped so far\n", total); return 1; }
    said++;
    objs = MEM32(0x4ECBD0);
    body = objs ? MEM32(MEM32(objs + 0x44) + (object & 0xFFFFu) * 12u + 8u) : 0;
    arr = MEM32(0x4ECBF0);
    data = arr ? MEM32(arr + 0x44) : 0;
    chain[0] = 0;
    h = body ? MEM32(body + 0xDC) : 0xFFFFFFFFu;
    for (i = 0; i < 12 && h != 0xFFFFFFFFu && data && n < (int)sizeof chain - 40; i++) {
        uint32_t w = data + (h & 0xFFFFu) * 12u;
        n += snprintf(chain + n, sizeof chain - n, " %08X(t%d)", h, (int)(int16_t)MEM16(w + 2));
        h = MEM32(w + 8);
    }
    game_log_line("[WIDGET] object %08X (body word0 %08X, first widget +0xDC %08X): widget list still going after %u, walk stopped (next %08X); chain:%s%s\n",
                  object, body ? MEM32(body) : 0, body ? MEM32(body + 0xDC) : 0, walked - 1, next, chain, h != 0xFFFFFFFFu ? " ..." : "");
    if (s_init && s_on) coop_log("[COOP] widget list of object %08X loops (walk stopped, see [WIDGET] in the game log); in tick %d, update %d\n",
                                 object, s_in_tick, s_cur ? (int)s_cur->tick : -1);
    return 1;
}
/* Patch 48: "is this point near one of this PC's cameras" (sub_001755B0) is "near" inside a lockstep tick. 2026-12-05
 * auto85: impacts make their sounds and effects only near a local camera (sub_0018B1D0), so at update 673 the client
 * gave impact slot 2 a looping sound the host never made, at 4880 the host did the same for another; the impacts'
 * records and lifetimes drifted, the havok memory with them (hsum hk from 158 on), and at 6439 Evan's body went
 * ragdoll in two different poses. Effect parts far from every camera also drew the (lockstep) local seed. */
static uint32_t s_cam_near_n;
int h2_coop_cam_near(void)
{
    if (!s_init || !s_on || !s_in_tick || !lockstep_world()) return 0;
    if (!s_cam_near_n++) coop_log("[COOP] cameras: every point counts as near a camera inside the lockstep (first at update %d)\n", s_cur ? (int)s_cur->tick : -1);
    else if (!(s_cam_near_n % 100000)) coop_log("[COOP] cameras: %u range tests answered as near\n", s_cam_near_n);
    return 1;
}
/* Patch 49: "squared distance from a point to the nearest of this PC's cameras" (sub_00230F60) measures to every
 * player's body inside a lockstep tick. 2026-12-06
 * auto103: the 32-record table at 0x52D68C (made from 0022D674) keeps a stack ranked by that distance; when it is
 * full, a new record throws out the top one (sub_001DD7B0 / sub_0022DD90). At update 3571 it was full, Origin threw
 * out slot 23 and champ slot 19 (each ranked by its own camera), the new record took different slots, hsum hk
 * differed from 3571 on, objects from 3941 and actors from 3988; desync at 4069. Bodies are lockstep, cameras not. */
static uint32_t s_cam_dist_n;
int h2_coop_cam_dist2(uint32_t pt, float *out)
{
    uint32_t pp, op, psize, phw, pdata, osize, ohw, odata, i;
    float best = MEMF(0x455DC4), x, y, z, d;
    int n = 0;
    if (!s_init || !s_on || !s_in_tick || !lockstep_world() || !pt) return 0;
    pp = MEM32(0x4F54F4); op = MEM32(0x4ECBD0);
    if (!pp || !op) return 0;
    psize = MEM32(pp + 0x24); phw = MEM32(pp + 0x38); pdata = MEM32(pp + 0x44);
    osize = MEM32(op + 0x24); ohw = MEM32(op + 0x38); odata = MEM32(op + 0x44);
    if (!pdata || !odata || !psize || !osize || phw > 64 || ohw > 0x4000) return 0;
    x = MEMF(pt); y = MEMF(pt + 4); z = MEMF(pt + 8);
    for (i = 0; i < phw; i++) {
        uint32_t pe = pdata + i * psize, unit, oe, obj;
        if (!MEM16(pe)) continue;                                  /* free player slot */
        unit = MEM32(pe + 0x2C);
        if (unit == 0xFFFFFFFFu || (unit & 0xFFFF) >= ohw) continue;
        oe = odata + (unit & 0xFFFF) * osize;
        if (!MEM16(oe) || !(obj = MEM32(oe + 8))) continue;
        d = (MEMF(obj + 0x64) - x) * (MEMF(obj + 0x64) - x) + (MEMF(obj + 0x68) - y) * (MEMF(obj + 0x68) - y)
          + (MEMF(obj + 0x6C) - z) * (MEMF(obj + 0x6C) - z);
        if (d < best) best = d;
        n++;
    }
    *out = best;
    if (!s_cam_dist_n++) coop_log("[COOP] cameras: distances to a camera measure to the nearest player body inside the lockstep (first at update %d, %d bodies, %.1f)\n",
                                   s_cur ? (int)s_cur->tick : -1, n, best);
    else if (!(s_cam_dist_n % 20000)) coop_log("[COOP] cameras: %u camera distances measured to player bodies\n", s_cam_dist_n);
    return 1;
}
void sub_00156840(void);
void h2_coop_dmgresp(void)
{
    uint32_t b = MEM32(0x4F3CD8), s0 = 0, s1 = 0, player = MEM32(g_esp + 4);
    int on = b && s_init && s_on && s_in_tick && lockstep_world();
    static int said;
    if (on) { s0 = MEM32(b); s1 = MEM32(b + 4); }
    sub_00156840();
    if (on && MEM32(0x4F3CD8) == b && (MEM32(b) != s0 || MEM32(b + 4) != s1)) {
        if (said < 24) {
            said++;
            coop_log("[COOP] damage response for player %u drew random numbers at update %d (game seed %s, local seed %s): put back\n",
                     player & 0xFFFFu, s_cur ? (int)s_cur->tick : -1, MEM32(b) != s0 ? "drawn" : "same", MEM32(b + 4) != s1 ? "drawn" : "same");
        }
        MEM32(b) = s0; MEM32(b + 4) = s1;
    }
}
static void leak_check(int tick);
void h2_coop_tick_begin(void)
{
    TickRec *r;
    if (!s_init || !s_on || !lockstep_world()) return;
    tick_stack_clear();
    sse_mode_reset();
    local_seed_in();
    hk_gap_flush();
    hks_tick_begin();   /* after a revert: the host's physics memory (host captures, joining PC applies) */
    hkmem_begin();
    s_batch_n = 0;
    seed_arm();
    r = &s_ring[s_ring_pos % TICK_RING];
    memset(r, 0, offsetof(TickRec, rip)); r->ne = 0;
    r->tick = -1;
    r->seed0 = MEM32(MEM32(0x4F3CD8));
    action_tick_begin();
    if (s_ring_pos > 0) leak_check((int)s_ring[(s_ring_pos - 1) % TICK_RING].tick + 1);
    watch_arm();
    s_cur = r;
    s_game_tid = GetCurrentThreadId();
    s_in_tick = 1;
}
/* State checksums. The seed only shows a desync once a random draw differs, often long after the state did. So
 * after each tick every object (position, orientation, velocities), actor and player is hashed; the per-element
 * hashes of the last STATE_TICKS ticks are kept and written to coop-state-*.bin with the history dump, and
 * coop_state_diff.py names the first tick and element that differ between the two PCs. */
#define STATE_TICKS 64
#define STATE_MAX 8192
typedef struct { uint16_t kind, index; uint32_t tag, hash; float x, y, z; } StateRec;   /* kind 0 object, 1 actor, 2 player */
typedef struct { int32_t tick; uint32_t n; } StateHdr;
static StateRec *s_state;           /* STATE_TICKS x STATE_MAX */
static StateHdr s_state_hdr[STATE_TICKS];
static uint32_t fnv(uint32_t h, uint32_t addr, uint32_t len)
{
    uint32_t i;
    for (i = 0; i + 4 <= len; i += 4) { h ^= MEM32(addr + i); h *= 16777619u; }
    return h;
}
static float memf(uint32_t a) { uint32_t v = MEM32(a); float f; memcpy(&f, &v, 4); return f; }
/* walk one data array (guest pool pointer at `var`): element size +0x24, high water +0x38, data +0x44; an element
 * whose first short is 0 is free; objects are hashed through the header's pointer (+8) */
static uint32_t s_deeph;           /* kinds 5 + 6 of this tick, folded */
/* an object's body hash without the fields that are per machine by design: +0xB4 the Havok component handle's salt
 * (the client rebuilds the components once more on the intro skip; slots stay equal) and +0xCC the render cache
 * record (retail 0x3ddd0, render only) */
static uint32_t body_hash(uint32_t body, uint32_t len)
{
    uint32_t h = 2166136261u, i, v;
    for (i = 0; i + 4 <= len; i += 4) {
        v = MEM32(body + i);
        if (i == 0xB4) v &= 0xFFFFu;
        else if (i == 0xCC) v = 0;
        h ^= v; h *= 16777619u;
    }
    return h;
}
static void deep_add(int kind, uint32_t i, uint32_t tag, uint32_t eh, StateRec *out, uint32_t *n)
{
    s_deeph = (s_deeph ^ (i | (uint32_t)kind << 16)) * 16777619u; s_deeph = (s_deeph ^ eh) * 16777619u;
    if (out && *n < STATE_MAX) {
        StateRec *r = &out[(*n)++];
        r->kind = (uint16_t)kind; r->index = (uint16_t)i; r->hash = eh; r->tag = tag;
        r->x = r->y = r->z = 0;
    }
}
static uint32_t hash_pool(uint32_t var, int kind, uint32_t off, uint32_t len, StateRec *out, uint32_t *n)
{
    uint32_t pool = MEM32(var), h = 2166136261u, size, hw, data, i;
    if (!pool) return 0;
    size = MEM32(pool + 0x24); hw = MEM32(pool + 0x38); data = MEM32(pool + 0x44);
    if (!data || size == 0 || size > 0x4000 || hw > 0x4000) return 0;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, body = e, eh;
        if (!MEM16(e)) continue;
        if (kind == 0) { body = MEM32(e + 8); if (!body) continue; }
        eh = fnv(2166136261u, body + off, len ? len : size);
        h = (h ^ i) * 16777619u; h = (h ^ eh) * 16777619u;
        if (out && *n < STATE_MAX) {
            StateRec *r = &out[(*n)++];
            r->kind = (uint16_t)kind; r->index = (uint16_t)i; r->hash = eh;
            r->tag = kind == 0 ? MEM32(body) : MEM32(e);
            if (kind == 0) { r->x = memf(body + 0x64); r->y = memf(body + 0x68); r->z = memf(body + 0x6C); }
            else r->x = r->y = r->z = 0;
        }
        if (kind == 0) {
            /* the node block: +0x114 = size | offset << 16; the body is everything before it */
            uint32_t blk = MEM32(body + 0x114), nsz = blk & 0xFFFFu, noff = blk >> 16, tag = MEM32(body);
            if (noff >= 0x118u && noff <= 0x4000u && nsz <= 0x8000u) {
                deep_add(6, i, tag, body_hash(body, noff), out, n);
                deep_add(5, i, tag, fnv(2166136261u, body + noff, nsz), out, n);
            } else
                deep_add(6, i, tag, body_hash(body, 0x118u), out, n);
        }
    }
    return h;
}
static void state_hash(TickRec *r)
{
    uint32_t slot = (uint32_t)s_ring_pos % STATE_TICKS, n = 0;
    StateRec *out;
    if (!s_state)
        s_state = (StateRec *)VirtualAlloc(NULL, sizeof(StateRec) * STATE_TICKS * STATE_MAX, MEM_COMMIT | MEM_RESERVE,
                                           PAGE_READWRITE);
    out = s_state ? s_state + slot * STATE_MAX : NULL;
    s_deeph = 2166136261u;
    r->objh = hash_pool(0x4ECBD0, 0, 0x64, 0x3C, out, &n);    /* objects: position .. angular velocity */
    r->deeph = s_deeph;
    r->acth = hash_pool(0x5020C8, 1, 0, 0x888, out, &n);      /* actors, whole */
    r->plyh = hash_pool(0x4F54F4, 2, 0, 0x21C, out, &n);      /* players, whole */
    r->scrh = hash_pool(0x505E5C, 3, 0, 0, out, &n) ^ hash_pool(0x505E58, 4, 0, 0, out, &n);   /* script threads, globals */
    hsum_add(r->tick, r->objh, r->deeph, r->acth, r->plyh, r->scrh);
    s_state_hdr[slot].tick = r->tick;
    s_state_hdr[slot].n = n;
}
static void state_dump(void)
{
    if (!s_deep) return;
    char name[96], p[MAX_PATH];
    SYSTEMTIME st;
    FILE *f;
    LONG end = s_ring_pos, start = end > STATE_TICKS ? end - STATE_TICKS : 0, k;
    if (!s_state) return;
    GetLocalTime(&st);
    snprintf(name, sizeof name, "logs\\coop-state-%04u%02u%02u-%02u%02u%02u.bin", st.wYear, st.wMonth, st.wDay, st.wHour,
             st.wMinute, st.wSecond);
    coop_data_path(p, sizeof p, name);
    if (!(f = fopen(p, "wb"))) return;
    for (k = start; k < end; k++) {
        uint32_t slot = (uint32_t)k % STATE_TICKS;
        fwrite(&s_state_hdr[slot], sizeof(StateHdr), 1, f);
        fwrite(s_state + slot * STATE_MAX, sizeof(StateRec), s_state_hdr[slot].n, f);
    }
    fclose(f);
    coop_log("[COOP] state of the last %ld ticks written to %s\n", (long)(end - start), name);
}
/* Debug: every script function call in a lockstep tick (hand hook in sub_00211B10 at the evaluate call): function
 * index, thread and the thread's sleep_until after it. The two PCs' coop-hs-*.bin files ([tick][n][n x 3 dwords]
 * for the last TICK_RING ticks) show the first script call whose outcome differs. */
#define HS_MAX 768
static uint32_t *s_hs;          /* TICK_RING x HS_MAX x 3 */
static uint16_t s_hs_n[TICK_RING];
static LONG s_hs_own[TICK_RING];   /* ring position the slot's calls belong to */
void h2_coop_hs_call(uint32_t fn, uint32_t thread, uint32_t sleep_after)
{
    LONG pos = s_ring_pos;
    uint32_t slot = (uint32_t)pos % TICK_RING, *e;
    if (!s_in_tick || !s_cur) return;
    if (!s_hs) {
        s_hs = (uint32_t *)VirtualAlloc(NULL, sizeof(uint32_t) * 3 * HS_MAX * TICK_RING, MEM_COMMIT | MEM_RESERVE,
                                        PAGE_READWRITE);
        if (!s_hs) return;
    }
    if (s_hs_own[slot] != pos + 1) { s_hs_own[slot] = pos + 1; s_hs_n[slot] = 0; }
    if (s_hs_n[slot] >= HS_MAX) return;
    e = s_hs + ((size_t)slot * HS_MAX + s_hs_n[slot]++) * 3;
    e[0] = fn; e[1] = thread; e[2] = sleep_after;
}
static void hs_dump(void)
{
    if (!s_deep) return;
    char name[96], p[MAX_PATH];
    SYSTEMTIME st;
    FILE *f;
    LONG end = s_ring_pos, start = end > TICK_RING ? end - TICK_RING : 0, k;
    if (!s_hs) return;
    GetLocalTime(&st);
    snprintf(name, sizeof name, "logs\\coop-hs-%04u%02u%02u-%02u%02u%02u.bin", st.wYear, st.wMonth, st.wDay, st.wHour,
             st.wMinute, st.wSecond);
    coop_data_path(p, sizeof p, name);
    if (!(f = fopen(p, "wb"))) return;
    for (k = start; k < end; k++) {
        uint32_t slot = (uint32_t)k % TICK_RING, n = s_hs_own[slot] == k + 1 ? s_hs_n[slot] : 0;
        int32_t t = s_ring[slot].tick;
        fwrite(&t, 4, 1, f); fwrite(&n, 4, 1, f);
        fwrite(s_hs + (size_t)slot * HS_MAX * 3, 12, n, f);
    }
    fclose(f);
    coop_log("[COOP] script calls of the last %ld ticks written to %s\n", (long)(end - start), name);
}
/* every SNAP_EVERY ticks the elements' hashes also go to coop-snap-*.bin (one file per world), so a divergence
 * that happened long before a desync can be found by comparing the two PCs' snapshots */
#define SNAP_EVERY 300
static FILE *s_snap;
/* Debug: the raw actor pool after each of the last ACT_TICKS ticks, written to logs\coop-actraw-<time>.bin with the
 * desync history ([tick][count][count * 0x888 bytes] per tick), so the two PCs' files name the first field that
 * differs. Up to ACT_MAX actors are kept. */
#define ACT_TICKS 128
#define ACT_MAX 48
typedef struct { int32_t tick; uint32_t n; uint8_t data[ACT_MAX * 0x888]; } ActRec;
static ActRec *s_act;
static void act_record(const TickRec *r)
{
    uint32_t pool = MEM32(0x5020C8), size, hw, data, n;
    ActRec *a;
    if (!r || r->tick < 0) return;
    if (!s_act && !(s_act = (ActRec *)VirtualAlloc(NULL, sizeof(ActRec) * ACT_TICKS, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)))
        return;
    a = &s_act[(uint32_t)r->tick % ACT_TICKS];
    a->tick = r->tick; a->n = 0;
    if (!pool || !(data = MEM32(pool + 0x44)) || (size = MEM32(pool + 0x24)) != 0x888) return;
    hw = MEM32(pool + 0x38); n = hw < ACT_MAX ? hw : ACT_MAX;
    memcpy(a->data, XBOX_PTR(data), n * 0x888);
    a->n = n;
}
/* Debug: checkpoints inside the game tick (sub_0013AAC0 calls h2_coop_phase(k) after each of its update calls). At
 * each one, every object's position .. velocities (+0x64..+0x9F) and, for objects with 10 or more nodes, the node
 * matrices are hashed per object, for the last PH_TICKS ticks, written to logs\coop-phase-<time>.bin with the desync
 * history ([tick][n][n indexes][PH_N x n hashes] per tick), so the two PCs' files name the update call in which an
 * object first differs. */
#define PH_TICKS 150
#define PH_N 40
#define PH_OBJ 1024
/* data arrays hashed at every checkpoint (header + each slot's salt and first words): effects, impacts, object
 * looping sounds, and the array impacts index at +0x24. 2026-12-05 auto80: the client's effect handles carried a salt
 * one above the host's from update 345 on, so one PC had made an effect the other had not. */
#define PH_POOLS 4
static const uint32_t s_ph_pool_var[PH_POOLS] = { 0x4F720C, 0x52D68C, 0x4F9B5C, 0x52BE5C };
static uint32_t pool_hash(uint32_t var)
{
    uint32_t a = MEM32(var), data, size, hw, i, h = 2166136261u, w;
    if (!a || !(data = MEM32(a + 0x44)) || !(size = MEM32(a + 0x24)) || (hw = MEM32(a + 0x38)) > 0x4000) return 0;
    for (w = 0x20; w < 0x44; w += 4) h = (h ^ MEM32(a + w)) * 16777619u;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size;
        h = (h ^ MEM32(e)) * 16777619u;
        if (size >= 8) h = (h ^ MEM32(e + 4)) * 16777619u;
    }
    return h;
}
typedef struct { int32_t tick; uint32_t n; uint32_t idx[PH_OBJ]; uint32_t h[PH_N][PH_OBJ]; uint32_t f0[PH_OBJ]; uint32_t sd[PH_N][2]; uint32_t pl[PH_N][PH_POOLS]; } PhRec;
static PhRec *s_ph;
/* the ticks in which an object with nodes went from posed (+4 bit 30) to bit 29 alone (a dead unit turning ragdoll:
 * 2026-12-05 the dead Elite 716's pose split there, long before the dump), kept apart from the ring */
#define PH_EV 16
static PhRec *s_phev;
static uint32_t s_phev_n;
static int32_t s_ph_tick = -1;
static void ostep_event(int32_t tick);
static void ct_event(int32_t tick);
static void ct_phase(int k);
static uint32_t s_ct_body;
static int s_ct_depth;
static void ct_dump(const char *stamp);
void h2_coop_phase(int k)
{
    uint32_t hp, data, size, hw, i, n = 0;
    PhRec *r;
    if (!s_deep) return;
    if (!s_init || !s_on || !s_in_tick || !s_cur || k < 0 || k >= PH_N || !lockstep_world()) return;
    if (!s_ph && !(s_ph = (PhRec *)VirtualAlloc(NULL, sizeof(PhRec) * PH_TICKS, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)))
        return;
    ct_phase(k);
    r = &s_ph[(uint32_t)s_cur->tick % PH_TICKS];
    if (s_ph_tick != s_cur->tick || r->tick != s_cur->tick) {
        s_ph_tick = s_cur->tick;
        memset(r, 0, sizeof *r);
        r->tick = s_cur->tick;
    }
    if (MEM32(0x4F3CD8)) { r->sd[k][0] = MEM32(MEM32(0x4F3CD8)); r->sd[k][1] = MEM32(MEM32(0x4F3CD8) + 4); }
    {   /* and a pool that changed between the last checkpoint of the previous tick and this tick's start was changed
         * outside the lockstep (by this PC alone): say which */
        static uint32_t last[PH_POOLS]; static int32_t last_tick = -1; static int said;
        int q;
        for (q = 0; q < PH_POOLS; q++) {
            r->pl[k][q] = pool_hash(s_ph_pool_var[q]);
            if (k == 0 && q != 2 && last_tick == r->tick - 1 && last[q] && r->pl[k][q] != last[q] && said < 200) {
                said++;
                coop_log("[COOP] data array %08X changed between updates %d and %d (outside the lockstep)\n",
                         s_ph_pool_var[q], (int)last_tick, (int)r->tick);
            }
            last[q] = r->pl[k][q];
        }
        last_tick = r->tick;
    }
    hp = MEM32(0x4ECBD0);
    if (!hp || !(data = MEM32(hp + 0x44)) || !(size = MEM32(hp + 0x24)) || (hw = MEM32(hp + 0x38)) > 0x4000) return;
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, body, blk, noff, nlen, w, h = 2166136261u, j;
        if (!MEM16(e) || !(body = MEM32(e + 8))) continue;
        for (w = 0x64; w < 0xA0; w += 4) h = (h ^ MEM32(body + w)) * 16777619u;
        blk = MEM32(body + 0x114); noff = blk >> 16; nlen = blk & 0xFFFFu;
        if (noff >= 0x118u && noff <= 0x4000u && nlen >= 520u && nlen <= 0x8000u) {
            const uint32_t *p = (const uint32_t *)XBOX_PTR(body + noff);
            for (w = 0; w < nlen / 4; w++) h = (h ^ p[w]) * 16777619u;
        }
        /* same slot for the same object each phase: find it, or add it */
        for (j = 0; j < r->n && r->idx[j] != i; j++) {}
        if (j == r->n) { if (r->n >= PH_OBJ) continue; r->idx[r->n++] = i; r->f0[j] = MEM32(body + 4) | 1u; }
        r->h[k][j] = h;
        if (k == 29 && r->f0[j] && (r->f0[j] & 0x40000000u) && !(MEM32(body + 4) & 0x40000000u) && (MEM32(body + 4) & 0x20000000u) &&
            nlen >= 520u && (s_phev || (s_phev = (PhRec *)VirtualAlloc(NULL, sizeof(PhRec) * PH_EV, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)))) {
            PhRec *ev = &s_phev[s_phev_n % PH_EV];
            if (!s_phev_n || s_phev[(s_phev_n - 1) % PH_EV].tick != r->tick) {
                memcpy(ev, r, sizeof *r); s_phev_n++;
                ostep_event(r->tick);
                ct_event(r->tick);
                coop_log("[COOP] checkpoint event: object %u (tag %08X) went ragdoll at update %d\n", i, MEM32(body), (int)r->tick);
            }
        }
        n++;
    }
    (void)n;
}
/* Debug: the same inside one object's update (sub_000BE850 calls h2_coop_ostep(object, k) at its start, k = 0, and
 * after each of its 8 calls): objects with 10 or more nodes, their node matrices and position .. velocities hashed,
 * last OS_TICKS ticks plus the ragdoll-start ticks, written to logs/coop-ostep-<time>.bin ([tick][n][n x (index u16,
 * step u8, depth u8, hash)]). 2026-12-05: a dead Elite's pose split in the object update (call 12) as it went ragdoll. */
#define OS_TICKS 150
#define OS_ENT 4096
typedef struct { uint16_t idx; uint8_t k, depth; uint32_t h; } OsEnt;
typedef struct { int32_t tick; uint32_t n; OsEnt e[OS_ENT]; } OsRec;
static OsRec *s_os, *s_osev;
static uint32_t s_osev_n;
/* Debug: call trace of a dying unit's own update. While a dead unit that is still posed (+4 bit 30, so not ragdoll
 * yet: the update in which it goes ragdoll is one of these) runs sub_000BE850, every direct call made (recomp_types.h
 * RECOMP_ABI_CALL) records its target, eax after it, the two stack words above the return slot and the unit's pose hash.
 * Kept per tick in a ring; the ragdoll-start ticks are copied apart; written to logs/coop-ctrace-<time>.bin as
 * [tick][n][n x CtEnt]. Comparing the two PCs' files names the first call that differs. */
volatile int g_h2_ctrace;
/* p0/p1: 16 bytes at a0/a1 hashed; st: the unit's body before its node matrices, per-PC handle words left out;
 * tl: the unit's words past the node matrices (animation state); pe: 16 bytes at the returned eax (auto108) */
typedef struct { uint32_t va, eax, a0, a1, h, p0, p1, st, tl, pe; uint16_t idx, depth; } CtEnt;
#define CT_ENT 2097152
#define CT_EV 8
#define CT_EV_ENT 131072
typedef struct { int32_t tick; uint32_t n; } CtHdr;
static CtEnt *s_ct;                 /* ring of entries */
static int32_t *s_ct_tick;          /* the tick of each entry */
static uint32_t s_ct_pos;
static CtEnt *s_ctev; static CtHdr s_ctev_h[CT_EV]; static uint32_t s_ctev_n;
static uint32_t s_ct_h, s_ct_body, s_ct_noff, s_ct_nlen, s_ct_full;
static uint32_t s_ct_sd0, s_ct_sd1;   /* the seeds after the last traced call */
static int s_ct_depth;
static uint32_t ct_hash(void)
{
    uint32_t h = 2166136261u, w;
    const uint32_t *p;
    if (!s_ct_body) return 0;
    for (w = 0x64; w < 0xA0; w += 4) h = (h ^ MEM32(s_ct_body + w)) * 16777619u;
    p = (const uint32_t *)XBOX_PTR(s_ct_body + s_ct_noff);
    for (w = 0; w < s_ct_nlen / 4; w++) h = (h ^ p[w]) * 16777619u;
    return h;
}
/* 16 bytes at a guest pointer (a vector or matrix passed by address), hashed; 0 when it does not look like one */
static uint32_t ct_ptr_hash(uint32_t a)
{
    uint32_t h = 2166136261u, w;
    if (!((a >= 0x10000u && a < 0x04000000u) || (a >= 0x80000000u && a < 0x84000000u)) || (a & 3)) return 0;
    for (w = 0; w < 16; w += 4) h = (h ^ MEM32(a + w)) * 16777619u;
    return h;
}
void h2_ctrace_ret(uint32_t va)
{
    CtEnt *x;
    uint32_t sp = g_esp;
    if (!s_ct || !s_cur || GetCurrentThreadId() != s_game_tid) return;
    x = &s_ct[s_ct_pos % CT_ENT]; s_ct_tick[s_ct_pos % CT_ENT] = s_cur->tick; s_ct_pos++;
    x->va = va; x->eax = g_eax; x->a0 = MEM32(sp); x->a1 = MEM32(sp + 4); x->h = ct_hash();
    x->p0 = ct_ptr_hash(x->a0); x->p1 = ct_ptr_hash(x->a1);
    /* 2026-12-05 auto87: st is now a hash of the dying unit's first 0x2000 bytes (its whole block, the node
     * orientations at about +0x1160 included): the pose split at the ragdoll start again (object 765 at update 4849)
     * with the havok memory the same, so the first call whose writes differ names the source */
    {   /* auto108: body before the nodes without the words known to differ by design (+0xB4 Havok handle, +0xCC render
         * cache, +0x434..+0x47C per-PC handles such as an Elite's +0x468 effect), and the part past the nodes apart */
        uint32_t hb = 2166136261u, ht = 2166136261u, w, end = s_ct_noff + s_ct_nlen;
        if (s_ct_body) {
            for (w = 0; w < s_ct_noff; w += 4) {
                if (w == 0xB4 || w == 0xCC || (w >= 0x434 && w <= 0x47C)) continue;
                hb = (hb ^ MEM32(s_ct_body + w)) * 16777619u;
            }
            for (w = end; w + 4 <= s_ct_full; w += 4) ht = (ht ^ MEM32(s_ct_body + w)) * 16777619u;
        }
        x->st = hb; x->tl = ht;
    }
    x->pe = ct_ptr_hash(g_eax);
    x->idx = (uint16_t)s_ct_h; x->depth = (uint16_t)(s_ct_depth & 0x3FFF);
    {   /* a call that drew a random number: depth bit 15 the game seed, bit 14 the local seed */
        uint32_t b = MEM32(0x4F3CD8), a0 = b ? MEM32(b) : 0, a1 = b ? MEM32(b + 4) : 0;
        if (a0 != s_ct_sd0) x->depth |= 0x8000u;
        if (a1 != s_ct_sd1) x->depth |= 0x4000u;
        s_ct_sd0 = a0; s_ct_sd1 = a1;
    }
}
static void ct_event(int32_t tick)
{
    uint32_t k, n = 0, slot;
    CtEnt *dst;
    if (!s_ct) return;
    if (!s_ctev && !(s_ctev = (CtEnt *)VirtualAlloc(NULL, sizeof(CtEnt) * CT_EV * CT_EV_ENT, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))) return;
    slot = s_ctev_n++ % CT_EV; dst = s_ctev + (size_t)slot * CT_EV_ENT;
    for (k = s_ct_pos > CT_ENT ? s_ct_pos - CT_ENT : 0; k < s_ct_pos && n < CT_EV_ENT; k++)
        if (s_ct_tick[k % CT_ENT] == tick) dst[n++] = s_ct[k % CT_ENT];
    s_ctev_h[slot].tick = tick; s_ctev_h[slot].n = n;
}
static void ct_dump(const char *stamp)
{
    char name[96], p[MAX_PATH];
    FILE *f;
    uint32_t k, start, n;
    int32_t cur = -0x7FFFFFFF;
    if (!s_ct) return;
    snprintf(name, sizeof name, "logs\\coop-ctrace-%s.bin", stamp);
    coop_data_path(p, sizeof p, name);
    if (!(f = fopen(p, "wb"))) return;
    for (k = 0; k < CT_EV; k++) if (s_ctev && s_ctev_h[k].n) {
        fwrite(&s_ctev_h[k].tick, 4, 1, f); fwrite(&s_ctev_h[k].n, 4, 1, f); fwrite(s_ctev + (size_t)k * CT_EV_ENT, sizeof(CtEnt), s_ctev_h[k].n, f);
    }
    /* the ring, a run of entries per tick */
    start = s_ct_pos > CT_ENT ? s_ct_pos - CT_ENT : 0;
    for (k = start; k < s_ct_pos; ) {
        cur = s_ct_tick[k % CT_ENT];
        for (n = 0; k + n < s_ct_pos && s_ct_tick[(k + n) % CT_ENT] == cur; n++) {}
        fwrite(&cur, 4, 1, f); fwrite(&n, 4, 1, f);
        while (n--) { fwrite(&s_ct[k % CT_ENT], sizeof(CtEnt), 1, f); k++; }
    }
    fclose(f);
    coop_log("[COOP] call traces of dying units written to %s\n", name);
}
static void ct_begin_end(uint32_t handle, int k, uint32_t body, uint32_t noff, uint32_t nlen, int type)
{
    if (k == 0) {
        if (g_h2_ctrace) { s_ct_depth++; return; }
        /* a dead unit (body vitality +0xF0 at or under 0) still posed: trace its update */
        if (type != 0 || !(MEM32(body + 4) & 0x40000000u) || MEMF(body + 0xF0) > 0.0f) return;   /* a biped, dead, posed */
        if (!s_ct) {
            s_ct = (CtEnt *)VirtualAlloc(NULL, sizeof(CtEnt) * CT_ENT, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            s_ct_tick = (int32_t *)VirtualAlloc(NULL, sizeof(int32_t) * CT_ENT, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!s_ct || !s_ct_tick) { s_ct = NULL; return; }
        }
        s_ct_h = handle & 0xFFFFu; s_ct_body = body; s_ct_noff = noff; s_ct_nlen = nlen; s_ct_depth = 0;
        {   /* the object's whole size (header +6) */
            uint32_t hp = MEM32(0x4ECBD0), d, sz;
            s_ct_full = noff + nlen;
            if (hp && (d = MEM32(hp + 0x44)) && (sz = MEM32(hp + 0x24))) {
                uint32_t f = MEM16(d + (handle & 0xFFFFu) * sz + 6) & ~3u;
                if (f > s_ct_full && f <= 0x8000u) s_ct_full = f;
            }
        }
        if (MEM32(0x4F3CD8)) { s_ct_sd0 = MEM32(MEM32(0x4F3CD8)); s_ct_sd1 = MEM32(MEM32(0x4F3CD8) + 4); }
        g_h2_ctrace = 1;
    } else if (k == 8 && g_h2_ctrace) {
        if (s_ct_depth > 0) s_ct_depth--;
        else if ((handle & 0xFFFFu) == s_ct_h) { g_h2_ctrace = 0; s_ct_body = 0; }
    }
}
static void ct_phase(int k)
{
    if (k == 12) { g_h2_ctrace = 0; s_ct_body = 0; s_ct_depth = 0; }   /* the object loop is over */
    /* call 10 (sub_000B8F40, where units act on their input: 2026-12-05 auto77 a player's two shots spawned 0.01
     * apart in it) is traced whole, every tick, as unit 0xFFFF */
    if (k == 9 && !g_h2_ctrace) {
        if (!s_ct) {
            s_ct = (CtEnt *)VirtualAlloc(NULL, sizeof(CtEnt) * CT_ENT, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            s_ct_tick = (int32_t *)VirtualAlloc(NULL, sizeof(int32_t) * CT_ENT, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!s_ct || !s_ct_tick) s_ct = NULL;
        }
        if (s_ct) { s_ct_h = 0xFFFF; s_ct_body = 0; s_ct_depth = 0; g_h2_ctrace = 1;
                    if (MEM32(0x4F3CD8)) { s_ct_sd0 = MEM32(MEM32(0x4F3CD8)); s_ct_sd1 = MEM32(MEM32(0x4F3CD8) + 4); } }
    }
    if (k == 10 && s_ct_h == 0xFFFF) { g_h2_ctrace = 0; s_ct_h = 0; s_ct_depth = 0; }
    /* call 15 (sub_00179CD0, the effects update: 2026-12-05 auto81 object 734 got a different push in it at update
     * 9170) is traced whole too, as unit 0xFFFE */
    if (k == 14 && !g_h2_ctrace && s_ct) {
        s_ct_h = 0xFFFE; s_ct_body = 0; s_ct_depth = 0; g_h2_ctrace = 1;
        if (MEM32(0x4F3CD8)) { s_ct_sd0 = MEM32(MEM32(0x4F3CD8)); s_ct_sd1 = MEM32(MEM32(0x4F3CD8) + 4); }
    }
    if (k == 15 && s_ct_h == 0xFFFE) { g_h2_ctrace = 0; s_ct_h = 0; s_ct_depth = 0; }
}
void h2_coop_ostep(uint32_t handle, int k)
{
    uint32_t hp, data, size, i = handle & 0xFFFFu, e, body, blk, noff, nlen, w, h = 2166136261u;
    OsRec *r;
    if (!s_deep) return;
    if (!s_init || !s_on || !s_in_tick || !s_cur || !lockstep_world()) return;
    hp = MEM32(0x4ECBD0);
    if (!hp || !(data = MEM32(hp + 0x44)) || !(size = MEM32(hp + 0x24)) || i >= MEM32(hp + 0x38)) return;
    e = data + i * size;
    if (!MEM16(e) || !(body = MEM32(e + 8))) return;
    blk = MEM32(body + 0x114); noff = blk >> 16; nlen = blk & 0xFFFFu;
    if (!(noff >= 0x118u && noff <= 0x4000u && nlen >= 520u && nlen <= 0x8000u)) {
        if (k == 0 && g_h2_ctrace) s_ct_depth++; else if (k == 8 && g_h2_ctrace && s_ct_depth > 0) s_ct_depth--;
        return;
    }
    ct_begin_end(handle, k, body, noff, nlen, MEM8(e + 3));
    if (!s_os && !(s_os = (OsRec *)VirtualAlloc(NULL, sizeof(OsRec) * OS_TICKS, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))) return;
    for (w = 0x64; w < 0xA0; w += 4) h = (h ^ MEM32(body + w)) * 16777619u;
    {
        const uint32_t *p = (const uint32_t *)XBOX_PTR(body + noff);
        for (w = 0; w < nlen / 4; w++) h = (h ^ p[w]) * 16777619u;
    }
    r = &s_os[(uint32_t)s_cur->tick % OS_TICKS];
    if (r->tick != s_cur->tick || r->n > OS_ENT) { r->tick = s_cur->tick; r->n = 0; }
    if (r->n < OS_ENT) { OsEnt *x = &r->e[r->n++]; x->idx = (uint16_t)i; x->k = (uint8_t)k; x->depth = 0; x->h = h; }
}
static void ostep_event(int32_t tick)
{
    const OsRec *r;
    if (!s_os) return;
    r = &s_os[(uint32_t)tick % OS_TICKS];
    if (r->tick != tick) return;
    if (!s_osev && !(s_osev = (OsRec *)VirtualAlloc(NULL, sizeof(OsRec) * PH_EV, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))) return;
    memcpy(&s_osev[s_osev_n++ % PH_EV], r, sizeof *r);
}
static void ostep_dump(const char *stamp)
{
    char name[96], p[MAX_PATH];
    FILE *f;
    uint32_t k;
    if (!s_os) return;
    snprintf(name, sizeof name, "logs\\coop-ostep-%s.bin", stamp);
    coop_data_path(p, sizeof p, name);
    if (!(f = fopen(p, "wb"))) return;
    for (k = 0; k < PH_EV + OS_TICKS; k++) {
        const OsRec *r = k < PH_EV ? (s_osev ? &s_osev[k] : NULL) : &s_os[k - PH_EV];
        if (!r || !r->n) continue;
        fwrite(&r->tick, 4, 1, f); fwrite(&r->n, 4, 1, f); fwrite(r->e, sizeof(OsEnt), r->n, f);
    }
    fclose(f);
    coop_log("[COOP] object-update checkpoints written to %s\n", name);
}
static void phase_dump(void)
{
    if (!s_deep) return;
    char name[96], p[MAX_PATH];
    SYSTEMTIME st;
    FILE *f;
    uint32_t k, q;
    if (!s_ph) return;
    GetLocalTime(&st);
    snprintf(name, sizeof name, "logs\\coop-phase-%04u%02u%02u-%02u%02u%02u.bin", st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    {
        char stamp[32];
        snprintf(stamp, sizeof stamp, "%04u%02u%02u-%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        ostep_dump(stamp);
        ct_dump(stamp);
    }
    coop_data_path(p, sizeof p, name);
    if (!(f = fopen(p, "wb"))) return;
    for (k = 0; k < PH_EV + PH_TICKS; k++) {
        const PhRec *r = k < PH_EV ? (s_phev ? &s_phev[k] : NULL) : &s_ph[k - PH_EV];
        if (!r || !r->n) continue;
        fwrite(&r->tick, 4, 1, f); fwrite(&r->n, 4, 1, f); fwrite(r->idx, 4, r->n, f);
        for (q = 0; q < PH_N; q++) fwrite(r->h[q], 4, r->n, f);
    }
    fclose(f);
    coop_log("[COOP] update-call checkpoints of the last %d ticks written to %s\n", PH_TICKS, name);
    /* the game and local seeds at every checkpoint: [tick][PH_N x (game, local)] per tick, ring only */
    snprintf(name, sizeof name, "logs\\coop-seed-%04u%02u%02u-%02u%02u%02u.bin", st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    coop_data_path(p, sizeof p, name);
    if ((f = fopen(p, "wb"))) {
        for (k = 0; k < PH_TICKS; k++) if (s_ph[k].n) { fwrite(&s_ph[k].tick, 4, 1, f); fwrite(s_ph[k].sd, 4, PH_N * 2, f); fwrite(s_ph[k].pl, 4, PH_N * PH_POOLS, f); }
        fclose(f);
    }
}
static void act_dump(void)
{
    if (!s_deep) return;
    char name[96], p[MAX_PATH];
    SYSTEMTIME st;
    FILE *f;
    uint32_t k;
    if (!s_act) return;
    GetLocalTime(&st);
    snprintf(name, sizeof name, "logs\\coop-actraw-%04u%02u%02u-%02u%02u%02u.bin", st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    coop_data_path(p, sizeof p, name);
    if (!(f = fopen(p, "wb"))) return;
    for (k = 0; k < ACT_TICKS; k++) {
        const ActRec *a = &s_act[k];
        if (!a->n) continue;
        fwrite(&a->tick, 4, 1, f); fwrite(&a->n, 4, 1, f); fwrite(a->data, 0x888, a->n, f);
    }
    fclose(f);
    coop_log("[COOP] raw actors of the last %d ticks written to %s\n", ACT_TICKS, name);
}
/* Debug: every tick, the state records whose hash changed since the tick before (and the ones that went away, hash 0)
 * go to logs\coop-trace-<time>.bin as [tick][n][n x (kind u16, index u16, tag, hash)]. Comparing the two PCs' files
 * (scratchpad coop\tracediff.py) names the first tick, element and kind (0 position, 1 actor, 5 nodes, 6 whole
 * object) that differ, whenever it happens, not only in the last ticks before a desync. */
#define TRACE_KINDS 8
static FILE *s_trace;
static uint32_t *s_trace_prev;      /* TRACE_KINDS x STATE_MAX: last hash written, 0 = none */
static int32_t *s_trace_seen;       /* tick that last had the element */
static uint32_t s_trace_buf[3 * STATE_MAX * 2 + 2];
static void state_trace(const TickRec *r)
{
    uint32_t slot = (uint32_t)s_ring_pos % STATE_TICKS, n, k, cnt = 0;
    StateRec *recs;
    if (!s_state || r->tick < 0) return;
    if (!s_trace_prev) {
        s_trace_prev = (uint32_t *)calloc(TRACE_KINDS * STATE_MAX, 4);
        s_trace_seen = (int32_t *)calloc(TRACE_KINDS * STATE_MAX, 4);
        if (!s_trace_prev || !s_trace_seen) return;
    }
    if (!s_trace) {
        char name[96], p[MAX_PATH];
        SYSTEMTIME st;
        GetLocalTime(&st);
        snprintf(name, sizeof name, "logs\\coop-trace-%04u%02u%02u-%02u%02u%02u.bin", st.wYear, st.wMonth, st.wDay,
                 st.wHour, st.wMinute, st.wSecond);
        coop_data_path(p, sizeof p, name);
        if (!(s_trace = fopen(p, "wb"))) return;
        memset(s_trace_prev, 0, TRACE_KINDS * STATE_MAX * 4);
        memset(s_trace_seen, 0xFF, TRACE_KINDS * STATE_MAX * 4);
        coop_log("[COOP] every tick's changed state goes to %s\n", name);
    }
    n = s_state_hdr[slot].n;
    recs = s_state + slot * STATE_MAX;
    for (k = 0; k < n; k++) {
        const StateRec *e = &recs[k];
        uint32_t at = (uint32_t)e->kind * STATE_MAX + e->index, h = e->hash ? e->hash : 1;
        if (e->kind >= TRACE_KINDS || e->index >= STATE_MAX) continue;
        s_trace_seen[at] = r->tick;
        if (s_trace_prev[at] == h) continue;
        s_trace_prev[at] = h;
        if (cnt < STATE_MAX * 2) {
            s_trace_buf[2 + cnt * 3] = (uint32_t)e->kind | (uint32_t)e->index << 16;
            s_trace_buf[3 + cnt * 3] = e->tag; s_trace_buf[4 + cnt * 3] = h; cnt++;
        }
    }
    for (k = 0; k < TRACE_KINDS * STATE_MAX; k++) {
        if (!s_trace_prev[k] || s_trace_seen[k] == r->tick) continue;
        s_trace_prev[k] = 0;
        if (cnt < STATE_MAX * 2) {
            s_trace_buf[2 + cnt * 3] = (k / STATE_MAX) | (k % STATE_MAX) << 16;
            s_trace_buf[3 + cnt * 3] = 0; s_trace_buf[4 + cnt * 3] = 0; cnt++;
        }
    }
    s_trace_buf[0] = (uint32_t)r->tick; s_trace_buf[1] = cnt;
    fwrite(s_trace_buf, 4, 2 + cnt * 3, s_trace);
    if (r->tick % 30 == 0) fflush(s_trace);
}
static void state_snapshot(const TickRec *r)
{
    uint32_t slot = (uint32_t)s_ring_pos % STATE_TICKS;
    if (!s_state || r->tick < 0 || r->tick % SNAP_EVERY) return;
    if (!s_snap) {
        char name[96], p[MAX_PATH];
        SYSTEMTIME st;
        GetLocalTime(&st);
        snprintf(name, sizeof name, "logs\\coop-snap-%04u%02u%02u-%02u%02u%02u.bin", st.wYear, st.wMonth, st.wDay,
                 st.wHour, st.wMinute, st.wSecond);
        coop_data_path(p, sizeof p, name);
        if (!(s_snap = fopen(p, "wb"))) return;
        coop_log("[COOP] state snapshots every %d ticks go to %s\n", SNAP_EVERY, name);
    }
    fwrite(&s_state_hdr[slot], sizeof(StateHdr), 1, s_snap);
    fwrite(s_state + slot * STATE_MAX, sizeof(StateRec), s_state_hdr[slot].n, s_snap);
    fflush(s_snap);
    /* every 1500 ticks the actor pool's raw bytes too (coop-actors-<tick>.bin), to find the fields that differ */
    if (r->tick % 1500 == 0) {
        uint32_t pool = MEM32(0x5020C8), size, hw, data;
        if (pool && (data = MEM32(pool + 0x44)) && (size = MEM32(pool + 0x24)) && (hw = MEM32(pool + 0x38)) <= 256) {
            char name[64], p[MAX_PATH];
            FILE *f;
            snprintf(name, sizeof name, "logs\\coop-actors-%d.bin", (int)r->tick);
            coop_data_path(p, sizeof p, name);
            if ((f = fopen(p, "wb"))) {
                uint32_t i;
                for (i = 0; i < hw * size; i++) fputc(MEM8(data + i), f);
                fclose(f);
            }
        }
    }

}
/* Debug: writes to object memory between two lockstep ticks. The simulation only changes objects inside a tick; anything
 * that changes an object's body or node matrices between ticks (drawing, frame smoothing, sound, the bot) runs per
 * frame on this PC alone, so it is a desync source. At the end of a tick every object's bytes (body + node matrices)
 * are copied; at the start of the next tick they are compared and the changed fields logged (counts per offset every
 * 30 s, and the first changes of each object type). +0xCC (render cache record) is left out. */
#define LEAK_BUF (16u << 20)
/* full: the object's whole size (header +6). 2026-12-06 auto107 Outskirts desync: a dying Elite's animation state past
 * its node matrices (+0x1EA8 of 0x2068) split first, and nothing recorded or checked that part (len stops at the
 * node block's end). From auto108 the snapshot, the ring and the between-tick check cover the whole object. */
typedef struct { uint32_t index, body, len, off, tag, blk, hdr, flags, full; } LeakObj;
static uint8_t *s_leak_buf;
static uint32_t s_tail_count[0x1000];      /* between-tick changes past the node block, per 4-byte offset */
static uint32_t s_tail_total;
static int s_tail_swap = -1;               /* data\coop_tailswap.off turns the tail put-back off */
static uint32_t s_tail_said;
static LeakObj *s_leak_obj;
static uint32_t s_leak_n, s_leak_tick_ok;
static uint32_t s_leak_count[0x1000];      /* per 4-byte offset (body offsets below 0x4000, node block mapped to 0xFFF) */
static uint32_t s_leak_total, s_leak_ticks, s_leak_said;
static DWORD s_leak_t;
#define OBJ_TICKS 300                /* auto108: whole objects (bipeds about twice as big), same 600 MB */
#define OBJ_SLOT (2048u << 10)
#define OBJ_MINLEN 0u         /* every object (auto15: the 2026-12-04 ragdoll split came after small objects split) */
static uint8_t *s_objring;
static struct { int32_t tick; uint32_t used; } s_objhdr[OBJ_TICKS];
static void objring_dump(void);
/* ---- live state check (debug, 2026-12-05): the joining PC sends the object/actor checksums of its latest updates
 * every half second (h2_coop_net.c, UDP kind 3); the host compares them with its own. At the first update that
 * differs (T), both PCs write their rings at update T+100 (kind 4 back to the joining PC), so the physics ring (128
 * updates) holds the updates just before objects split. The game's own desync check (the random seed) went off up to
 * 43 s later, past every ring. At most 6 per map, 30 s apart. ---- */
static volatile LONG s_sc_dump_at = -1;
static DWORD s_sc_last;
static void leak_snap(void)
{
    uint32_t hp = MEM32(0x4ECBD0), size, hw, data, i, used = 0;
    s_leak_n = 0; s_leak_tick_ok = 0;
    if (!hp || !(data = MEM32(hp + 0x44)) || !(size = MEM32(hp + 0x24)) || (hw = MEM32(hp + 0x38)) > 0x4000) return;
    if (!s_leak_buf) {
        s_leak_buf = (uint8_t *)VirtualAlloc(NULL, LEAK_BUF, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        s_leak_obj = (LeakObj *)VirtualAlloc(NULL, sizeof(LeakObj) * 0x4000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!s_leak_buf || !s_leak_obj) return;
    }
    for (i = 0; i < hw; i++) {
        uint32_t e = data + i * size, body, blk, len;
        if (!MEM16(e) || !(body = MEM32(e + 8))) continue;
        blk = MEM32(body + 0x114);
        len = (blk >> 16) >= 0x118u && (blk >> 16) <= 0x4000u && (blk & 0xFFFFu) <= 0x8000u ? (blk >> 16) + (blk & 0xFFFFu) : 0x118u;
        {
            uint32_t full = MEM16(e + 6);
            if (full < len || full > 0x8000u) full = len;
            full &= ~3u; if (full < len) full = len;
            if (used + full > LEAK_BUF) break;
            s_leak_obj[s_leak_n].full = full;
        }
        s_leak_obj[s_leak_n].index = i; s_leak_obj[s_leak_n].body = body; s_leak_obj[s_leak_n].len = len;
        s_leak_obj[s_leak_n].off = used;
        s_leak_obj[s_leak_n].tag = MEM32(body); s_leak_obj[s_leak_n].blk = blk; s_leak_obj[s_leak_n].hdr = MEM32(e); s_leak_obj[s_leak_n].flags = MEM32(body + 4);
        memcpy(s_leak_buf + used, XBOX_PTR(body), s_leak_obj[s_leak_n].full);
        used += s_leak_obj[s_leak_n].full; s_leak_n++;
    }
    s_leak_tick_ok = 1;
    /* Debug: the same bytes go to a ring of the last OBJ_TICKS ticks, written to logs\coop-objring-<time>.bin with the
     * desync history ([tick][bytes] then [index][tag][len][len bytes] records per tick), so the two PCs' files name the
     * first object field that differs even when the desync shows up a few seconds later. */
    if (s_ring_pos > 0) {
        int32_t tick = (int32_t)s_ring[(s_ring_pos - 1) % TICK_RING].tick;
        uint32_t k, at = 0, slot = (uint32_t)tick % OBJ_TICKS;
        uint8_t *dst;
        if (!s_objring && !(s_objring = (uint8_t *)VirtualAlloc(NULL, (size_t)OBJ_SLOT * OBJ_TICKS, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)))
            return;
        dst = s_objring + (size_t)slot * OBJ_SLOT;
        for (k = 0; k < s_leak_n; k++) {
            const LeakObj *o = &s_leak_obj[k];
            if (o->full < OBJ_MINLEN) continue;
            if (at + 12 + o->full > OBJ_SLOT) { static int said; if (!said++) coop_log("[COOP] object ring: a tick did not fit in %u bytes (objects from %u left out)\n", OBJ_SLOT, o->index); break; }
            memcpy(dst + at, &o->index, 4); memcpy(dst + at + 4, &o->tag, 4); memcpy(dst + at + 8, &o->full, 4);
            memcpy(dst + at + 12, s_leak_buf + o->off, o->full);
            at += 12 + o->full;
        }
        /* the players pool (0x4F54F4) as records with index 0x10000 + player, tag = the element's first word: it
         * differs between the PCs by design, and the Elite split of 2026-12-04 came from state outside the objects */
        {
            uint32_t pp = MEM32(0x4F54F4), psz, phw, pdata, j;
            if (pp && (pdata = MEM32(pp + 0x44)) && (psz = MEM32(pp + 0x24)) && psz <= 0x1000u && (phw = MEM32(pp + 0x38)) <= 16u)
                for (j = 0; j < phw; j++) {
                    uint32_t idx = 0x10000u + j, tg = MEM32(pdata + j * psz);
                    if (at + 12 + psz > OBJ_SLOT) break;
                    memcpy(dst + at, &idx, 4); memcpy(dst + at + 4, &tg, 4); memcpy(dst + at + 8, &psz, 4);
                    memcpy(dst + at + 12, XBOX_PTR(pdata + j * psz), psz);
                    at += 12 + psz;
                }
        }
        s_objhdr[slot].tick = tick; s_objhdr[slot].used = at;
        /* the live state check asked for the rings: write them once this update reaches the asked one */
        if (s_sc_dump_at >= 0 && tick >= s_sc_dump_at) {
            coop_log("[COOP] check: writing the rings at update %d (asked for %d)\n", (int)tick, (int)s_sc_dump_at);
            s_sc_dump_at = -1;
            objring_dump();
            act_dump(); phase_dump();   /* the actors' fields too: the AI split first in the 2026-12-05 Metropolis runs */
        }
        /* data\coop_dumpring.trig (made by the tester's watch when the traces split): write the ring now */
        if (tick % 15 == 0) {
            char p[MAX_PATH];
            coop_data_path(p, sizeof p, "coop_dumpring.trig");
            if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) { DeleteFileA(p); objring_dump(); }
        }
    }
}
static void objring_dump(void)
{
    if (!s_deep) return;
    char name[96], p[MAX_PATH];
    SYSTEMTIME st;
    FILE *f;
    uint32_t k;
    if (!s_objring) return;
    GetLocalTime(&st);
    snprintf(name, sizeof name, "logs\\coop-objring-%04u%02u%02u-%02u%02u%02u.bin", st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    {
        char stamp[32];
        snprintf(stamp, sizeof stamp, "%04u%02u%02u-%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        hkring_dump(stamp);
    }
    coop_data_path(p, sizeof p, name);
    if (!(f = fopen(p, "wb"))) return;
    for (k = 0; k < OBJ_TICKS; k++) {
        if (!s_objhdr[k].used) continue;
        fwrite(&s_objhdr[k].tick, 4, 1, f); fwrite(&s_objhdr[k].used, 4, 1, f);
        fwrite(s_objring + (size_t)k * OBJ_SLOT, 1, s_objhdr[k].used, f);
    }
    fclose(f);
    coop_log("[COOP] raw objects of the last %d ticks written to %s\n", OBJ_TICKS, name);
}
/* The fix (lockstep): drawing rebuilds node matrices in place between ticks (the head turned toward this PC's own
 * player, retail 0x1132f0 from 0xbd610; frame smoothing keeps such rebuilt nodes), so the next tick started from a
 * per-PC pose: a dying unit's pose and its dropped weapon split the PCs (2026-12-04). Before each tick every object's
 * node matrices are put back as the last tick left them, when it is still the same object (header, tag and node block
 * unchanged), with the +4 bit 30 the draw clears. data\coop_noderevert.off
 * turns it off. */
static int s_revert_on = -1;
static uint32_t s_revert_objs, s_revert_words, s_revert_skip, s_revert_why[5];
static void leak_revert(uint32_t index, const LeakObj *o, uint8_t *now, const uint8_t *was)
{
    uint32_t hp = MEM32(0x4ECBD0), data, size, e, noff = o->blk >> 16, nlen = o->blk & 0xFFFFu, w, n = 0;
    if (s_revert_on < 0) {
        char p[MAX_PATH];
        coop_data_path(p, sizeof p, "coop_noderevert.off");
        s_revert_on = GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES;
        coop_log("[COOP] node matrices put back before each tick: %s\n", s_revert_on ? "on" : "off (coop_noderevert.off)");
    }
    if (!s_revert_on || noff < 0x118u || noff + nlen != o->len) return;
    if (!hp || !(data = MEM32(hp + 0x44)) || !(size = MEM32(hp + 0x24))) return;
    e = data + index * size;
    for (w = noff; w + 4 <= o->len; w += 4) if (memcmp(now + w, was + w, 4)) n++;
    if (!n) return;
    /* same object: the slot's salt (the header's other half holds per-tick flags), body, tag and node block; and not
     * moved since */
    {
        int why = MEM16(e) != (o->hdr & 0xFFFFu) ? 0 : MEM32(e + 8) != o->body ? 1 : MEM32(o->body) != o->tag ? 2 :
                  MEM32(o->body + 0x114) != o->blk ? 3 : -1;
        if (why >= 0) { s_revert_skip++; s_revert_why[why]++; return; }
    }
    memcpy(now + noff, was + noff, nlen);
    /* the tick sets +4 bit 30 when it has posed the nodes and the draw clears it as it rebuilds them: put it back too,
     * so the tick starts exactly as the last one ended */
    MEM32(o->body + 4) = (MEM32(o->body + 4) & ~0x40000000u) | (o->flags & 0x40000000u);
    s_revert_objs++; s_revert_words += n;
}
/* Unit +0x208 (a 0..1 level, n/255 or 0.3/0.6, set between ticks at a different tick and value on each PC: the mouth
 * level from the sound playing, 2026-12-04 hpvictus+Origin desync at 14878) is read by the tick when it poses the unit
 * and decayed there (retail 0x117340: v += clamp(-v, [0x4502C4], [0x46A178])). The tick gets back its own value; the
 * value set between ticks is kept for drawing (put back after the tick, decayed as the tick would). +4 bit 30 is put
 * back every time, not only with the node matrices. */
static float s_mouth[0x4000], s_mouth_sim[0x4000];
static uint32_t s_mouth_body[0x4000];
static uint32_t s_mouth_n, s_flag_n;
typedef struct { uint32_t body, tag, off, draw, sim; } Swap;
#define SWAP_MAX 65536
static Swap s_swap[SWAP_MAX];
static uint32_t s_swap_n, s_swap_total;
static int same_obj(const LeakObj *o)
{
    uint32_t hp = MEM32(0x4ECBD0), data, size, e;
    if (!hp || !(data = MEM32(hp + 0x44)) || !(size = MEM32(hp + 0x24))) return 0;
    e = data + o->index * size;
    return MEM16(e) == (o->hdr & 0xFFFFu) && MEM32(e + 8) == o->body && MEM32(o->body) == o->tag &&
           MEM32(o->body + 0x114) == o->blk;
}
static void sim_fields_back(const LeakObj *o, uint8_t *now, const uint8_t *was)
{
    uint32_t f;
    if (!s_revert_on || o->index >= 0x4000u || !same_obj(o)) return;
    memcpy(&f, now + 4, 4);
    if ((f ^ o->flags) & 0x40000000u) { f = (f & ~0x40000000u) | (o->flags & 0x40000000u); memcpy(now + 4, &f, 4); s_flag_n++; }
    if (o->len >= 0x20Cu && memcmp(now + 0x208, was + 0x208, 4)) {
        memcpy(&s_mouth[o->index], now + 0x208, 4);
        memcpy(&s_mouth_sim[o->index], was + 0x208, 4);
        s_mouth_body[o->index] = o->body;
        memcpy(now + 0x208, was + 0x208, 4);
        s_mouth_n++;
    }
    /* every other body word drawing changed (the bounding sphere +0x28..+0x3C that patch 39's look target reads, and
     * whatever else the draw keeps there): the tick gets its own value, drawing gets its value back after the tick when
     * the tick left the word alone. Not +4 (flags, only bit 30 above), +0xB4 (Havok handle), +0xCC (render cache) or
     * +0x208 (above). 2026-12-04 auto11 desync: an Elite's aim and head vectors split at tick 15765 from equal inputs. */
    {
        uint32_t noff = (o->blk >> 16) >= 0x118u && (o->blk >> 16) <= o->len ? (o->blk >> 16) : o->len, w;
        for (w = 8; w + 4 <= noff; w += 4) {
            if (w == 0xB4 || w == 0xCC || w == 0x208 || !memcmp(now + w, was + w, 4)) continue;
            if (s_swap_n < SWAP_MAX) {
                Swap *s = &s_swap[s_swap_n++];
                s->body = o->body; s->tag = o->tag; s->off = w;
                memcpy(&s->draw, now + w, 4); memcpy(&s->sim, was + w, 4);
            }
            memcpy(now + w, was + w, 4);
            s_swap_total++;
        }
        /* auto108: the same for the words past the node matrices (animation state: the 2026-12-06 Outskirts desync
         * split there first, at a dying Elite's +0x1EA8). data\coop_tailswap.off turns this part off. */
        if (s_tail_swap < 0) {
            char p[MAX_PATH];
            coop_data_path(p, sizeof p, "coop_tailswap.off");
            s_tail_swap = GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES;
            coop_log("[COOP] object words past the node matrices changed between ticks are put back for the tick: %s\n",
                     s_tail_swap ? "on" : "off (coop_tailswap.off)");
        }
        if (s_tail_swap)
            for (w = o->len; w + 4 <= o->full; w += 4) {
                if (!memcmp(now + w, was + w, 4)) continue;
                s_tail_count[(w >> 2) & 0xFFF]++; s_tail_total++;   /* counted here: the check below sees it put back */
                if (s_tail_said < 30) {
                    uint32_t a, b;
                    memcpy(&a, was + w, 4); memcpy(&b, now + w, 4);
                    s_tail_said++;
                    coop_log("[COOP] leak (past the node matrices): object %u (tag %08X) +0x%X %08X -> %08X between ticks (put back for the tick)\n",
                             o->index, o->tag, w, a, b);
                }
                if (s_swap_n < SWAP_MAX) {
                    Swap *s = &s_swap[s_swap_n++];
                    s->body = o->body; s->tag = o->tag; s->off = w;
                    memcpy(&s->draw, now + w, 4); memcpy(&s->sim, was + w, 4);
                }
                memcpy(now + w, was + w, 4);
                s_swap_total++;
            }
    }
}
/* after the tick (and its snapshot): drawing's own body words back where the tick left them alone */
static void swap_for_draw(void)
{
    uint32_t k;
    for (k = 0; k < s_swap_n; k++) {
        const Swap *s = &s_swap[k];
        /* the same object, the tick left the word alone; not the position .. velocities (+0x64..+0x9F: frame
         * smoothing sets those for each frame itself) */
        if (MEM32(s->body) == s->tag && MEM32(s->body + s->off) == s->sim && (s->off < 0x64u || s->off >= 0xA0u))
            MEM32(s->body + s->off) = s->draw;
    }
    s_swap_n = 0;
}
/* after the tick (and its snapshot): give drawing its mouth level back */
static void mouth_for_draw(void)
{
    uint32_t k;
    float lo, hi;
    memcpy(&lo, XBOX_PTR(0x4502C4), 4); memcpy(&hi, XBOX_PTR(0x46A178), 4);
    for (k = 0; k < s_leak_n; k++) {
        const LeakObj *o = &s_leak_obj[k];
        uint32_t i = o->index;
        float sim, r, d;
        if (i >= 0x4000u || s_mouth_body[i] != o->body || o->len < 0x20Cu) continue;
        memcpy(&sim, XBOX_PTR(o->body + 0x208), 4);
        if (sim != s_mouth_sim[i]) { s_mouth_body[i] = 0; continue; }   /* the tick set it itself: drawing follows */
        r = s_mouth[i];
        d = -r; if (lo > d) d = lo; else if (d > hi) d = hi;
        r += d;
        s_mouth[i] = r;
        if (r == sim) { s_mouth_body[i] = 0; continue; }
        memcpy(XBOX_PTR(o->body + 0x208), &r, 4);
    }
}
static void leak_check(int tick)
{
    uint32_t k;
    if (!s_leak_tick_ok) return;
    s_leak_tick_ok = 0;
    if (InterlockedExchange(&s_world_reload, 0)) {
        /* the world was loaded again since the snapshot: nothing to put back, and drawing's saved values are stale */
        s_swap_n = 0;
        memset(s_mouth_body, 0, sizeof s_mouth_body);
        coop_log("[COOP] leak check skipped at tick %d: the game restarted or reverted since the last tick\n", tick);
        return;
    }
    s_leak_ticks++;
    for (k = 0; k < s_leak_n; k++) {
        LeakObj *o = &s_leak_obj[k];
        const uint8_t *now = (const uint8_t *)XBOX_PTR(o->body), *was = s_leak_buf + o->off;
        uint32_t blk = MEM32(o->body + 0x114), noff = (blk >> 16) >= 0x118u ? (blk >> 16) : o->len, w, nch = 0, first = 0xFFFFFFFFu;
        if (!memcmp(now, was, o->full)) continue;
        leak_revert(o->index, o, (uint8_t *)now, was);
        sim_fields_back(o, (uint8_t *)now, was);
        for (w = 0; w + 4 <= o->full; w += 4) {
            if (w == 0xCC || !memcmp(now + w, was + w, 4)) continue;
            if (w >= o->len) { s_tail_count[(w >> 2) & 0xFFF]++; s_tail_total++; }
            else s_leak_count[w < noff ? (w >> 2) & 0xFFF : 0xFFF]++;
            s_leak_total++;
            if (first == 0xFFFFFFFFu) first = w;
            nch++;
        }
        if (nch && tick > 30) {
            /* after the start: the first change of each (type, first offset) pair, then a count */
            static uint32_t seen[512]; static int nseen;
            uint32_t key = (MEM32(o->body) & 0xFFFF0000u) | (first < noff ? first : first >= o->len ? 0xFFFEu : 0xFFFFu), q;
            for (q = 0; q < (uint32_t)nseen && seen[q] != key; q++) {}
            if (q == (uint32_t)nseen && nseen < 512) {
                uint32_t a, b, w2; char offs[256]; int no = 0;
                seen[nseen++] = key;
                memcpy(&a, was + first, 4); memcpy(&b, now + first, 4);
                for (w2 = 0; w2 + 4 <= o->full && no < 200; w2 += 4)
                    if (w2 != 0xCC && memcmp(now + w2, was + w2, 4)) no += snprintf(offs + no, sizeof offs - no, " %X", w2);
                coop_log("[COOP] leak (play): between ticks %d and %d object %u (tag %08X) changed %u words (node block at +0x%X), first +0x%X %08X -> %08X; offsets%s\n",
                         tick - 1, tick, o->index, MEM32(o->body), nch, noff, first, a, b, offs);
            }
        } else if (nch && s_leak_said < 40) {
            uint32_t a, b;
            memcpy(&a, was + first, 4); memcpy(&b, now + first, 4);
            s_leak_said++;
            coop_log("[COOP] leak: between ticks %d and %d object %u (tag %08X) changed %u words, first +0x%X %08X -> %08X%s\n",
                     tick - 1, tick, o->index, MEM32(o->body), nch, first, a, b, first >= noff ? " (node matrices)" : "");
        }
    }
    if (GetTickCount() - s_leak_t > 30000) {
        uint32_t w, shown = 0;
        char line[1024]; int n = 0;
        s_leak_t = GetTickCount();
        static uint32_t last[0x1000];
        while (shown < 20) {
            uint32_t best = 0, bw = 0;
            for (w = 0; w < 0x1000; w++) if (s_leak_count[w] - last[w] > best) { best = s_leak_count[w] - last[w]; bw = w; }
            if (!best) break;
            n += snprintf(line + n, sizeof line - n, " %s%X:%u", bw == 0xFFF ? "nodes" : "+0x", bw == 0xFFF ? 0 : bw * 4, best);
            last[bw] = s_leak_count[bw] - 0; shown++;
            last[bw] = s_leak_count[bw];
        }
        memcpy(last, s_leak_count, sizeof last);
        coop_log("[COOP] leak summary: %u ticks, %u words changed between ticks;%s; node matrices put back: %u objects, %u words (%u left alone: salt %u body %u tag %u block %u first %u); mouth level put back %u, flag bit 30 put back %u, other body words put back %u\n",
                 s_leak_ticks, s_leak_total, n ? line : " none", s_revert_objs, s_revert_words, s_revert_skip,
                 s_revert_why[0], s_revert_why[1], s_revert_why[2], s_revert_why[3], s_revert_why[4], s_mouth_n, s_flag_n, s_swap_total);
        {   /* past the node block (animation state and the rest of the object), auto108 */
            static uint32_t tlast[0x1000];
            char tl[512]; int tn = 0, ts = 0;
            while (ts < 12) {
                uint32_t best = 0, bw = 0;
                for (w = 0; w < 0x1000; w++) if (s_tail_count[w] - tlast[w] > best) { best = s_tail_count[w] - tlast[w]; bw = w; }
                if (!best) break;
                tn += snprintf(tl + tn, sizeof tl - tn, " +0x%X:%u", bw * 4, best);
                tlast[bw] = s_tail_count[bw]; ts++;
            }
            memcpy(tlast, s_tail_count, sizeof tlast);
            coop_log("[COOP] leak summary (past the node matrices): %u words changed between ticks so far;%s; put back for the tick: %s\n",
                     s_tail_total, tn ? tl : " none", s_tail_swap > 0 ? "on" : s_tail_swap == 0 ? "off (coop_tailswap.off)" : "not decided yet");
        }
    }
}
/* Debug: data\coop_memdump.trig lists update ticks ("3000 4500 ..."); at the end of each of those ticks the whole
 * guest memory (64 MB) goes to logs\coop-mem-<tick>.bin. Both PCs write at the same tick, so diffing the two files
 * shows every byte of state that differs (Havok's own memory included, which no hash covers) before anything moves
 * apart. The list is read at the first tick of each map. */
#define MEMDUMP_MAX 16
static int32_t s_md_ticks[MEMDUMP_MAX];
static int s_md_n = -1;
static void memdump_tick(int32_t tick)
{
    int i;
    static LONG last_pos;
    if (s_ring_pos < last_pos) s_md_n = -1;   /* a new map */
    last_pos = s_ring_pos;
    if (s_md_n < 0) {
        char p[MAX_PATH];
        FILE *f;
        s_md_n = 0;
        data_path(p, sizeof p, "coop_memdump.trig");
        if ((f = fopen(p, "r")) != NULL) {
            long v;
            while (s_md_n < MEMDUMP_MAX && fscanf(f, "%ld", &v) == 1) s_md_ticks[s_md_n++] = (int32_t)v;
            fclose(f);
            coop_log("[COOP] memory dumps armed for %d ticks\n", s_md_n);
        }
    }
    for (i = 0; i <= s_md_n; i++) {
        /* the listed ticks, then (i == s_md_n) the update 3 after the last lockstep revert */
        if (i < s_md_n ? s_md_ticks[i] == tick : (s_md_after > 0 && s_md_after == tick && (s_md_after = 0, 1))) {
            char nm[96], p[MAX_PATH];
            FILE *f;
            uint32_t a;
            static uint8_t zero[0x10000];
            snprintf(nm, sizeof nm, "logs\\coop-mem-%d.bin", (int)tick);
            data_path(p, sizeof p, nm);
            if (!(f = fopen(p, "wb"))) return;
            for (a = 0; a < 0x4000000u; a += 0x10000) {
                MEMORY_BASIC_INFORMATION mi;
                const void *hp = (const void *)XBOX_PTR(a);
                int ok = VirtualQuery(hp, &mi, sizeof mi) == sizeof mi && mi.State == MEM_COMMIT
                         && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))
                         && (uintptr_t)mi.BaseAddress + mi.RegionSize >= (uintptr_t)hp + 0x10000;
                fwrite(ok ? hp : zero, 1, 0x10000, f);
            }
            fclose(f);
            coop_log("[COOP] guest memory at update tick %d written to %s\n", (int)tick, nm);
        }
    }
}
static void objraw_dump(const TickRec *r)
{
    if (r->tick < 0) return;
    /* debug: every object's raw bytes (body + node matrices) at some ticks (coop-objraw-<tick>.bin:
     * [index][tag][length][bytes] per object), so the offsets that differ between the PCs can be named */
    if (r->tick % 1500 == 0 || r->tick == 4) {
        uint32_t hp = MEM32(0x4ECBD0), size, hw, data;
        if (hp && (data = MEM32(hp + 0x44)) && (size = MEM32(hp + 0x24)) && (hw = MEM32(hp + 0x38)) <= 0x4000) {
            char name[64], p[MAX_PATH];
            FILE *f;
            snprintf(name, sizeof name, "logs\\coop-objraw-%d.bin", (int)r->tick);
            coop_data_path(p, sizeof p, name);
            if ((f = fopen(p, "wb"))) {
                uint32_t i, k;
                for (i = 0; i < hw; i++) {
                    uint32_t e = data + i * size, body, blk, len, hdr[3];
                    if (!MEM16(e) || !(body = MEM32(e + 8))) continue;
                    blk = MEM32(body + 0x114);
                    len = (blk >> 16) >= 0x118u && (blk >> 16) <= 0x4000u && (blk & 0xFFFFu) <= 0x8000u ?
                          (blk >> 16) + (blk & 0xFFFFu) : 0x118u;
                    hdr[0] = i; hdr[1] = MEM32(body); hdr[2] = len;
                    fwrite(hdr, 4, 3, f);
                    for (k = 0; k < len; k++) fputc(MEM8(body + k), f);
                }
                fclose(f);
            }
        }
    }
}
/* ---- object looping sounds on the update, not the frame (co-op desync fix, 2026-12-06) ----
 * sub_0018EE50 (object looping sounds: start/stop the voices, free finished records) runs once per DRAWN frame from
 * sub_0013A9B0. It frees records of the game-state table "object looping sounds" (MEM32(0x4F9B5C)), and impacts keep
 * their sound's handle and make a new one when it is gone, so the PCs freed and re-made them at different updates
 * (each draws a different number of frames per update): the table's slots drifted (Metropolis trace: impact EDB50001
 * went through 3 sounds on the host, 2 on the joining PC), impacts then lived different lengths, and the bodies they
 * touch split (the 2.38 / 2.58 Warthog). Halo 2's own co-op was one console, where this never mattered. In a System
 * Link co-op game the frame call is skipped (recomp_0030.c asks h2_coop_frame_sounds_skip) and the same function runs
 * here, at the end of every update with one update's time (1/30 s), at the same point on both PCs. */
void sub_0018EE50(void);
int h2_coop_frame_sounds_skip(void) { return coop_role() >= 2; }
static void loop_sounds_on_update(void)
{
    uint32_t sa = g_eax, sb = g_ebx, sc = g_ecx, sd = g_edx, ss = g_esi, sdi = g_edi, sp = g_esp, sbp = g_ebp,
             sseh = g_seh_ebp, sfl = g_eflags;
    RecompXmm x[8];
    double fp[8];
    int fpt = g_fp_top, fcmp = g_fp_cmp;
    uint16_t fcw = g_fp_control_word, fcc = g_fp_cc;
    x[0] = g_xmm0; x[1] = g_xmm1; x[2] = g_xmm2; x[3] = g_xmm3; x[4] = g_xmm4; x[5] = g_xmm5; x[6] = g_xmm6; x[7] = g_xmm7;
    memcpy(fp, (const void *)g_fp_stack, sizeof fp);
    g_esp = (g_esp - 0x600) & ~15u;          /* below everything the update uses */
    PUSH32(g_esp, 0x3D088889u);              /* 1/30 s */
    PUSH32(g_esp, 0x0013A9DDu);              /* the frame call's return address (the callee pops it and the arg) */
    sub_0018EE50();
    g_eax = sa; g_ebx = sb; g_ecx = sc; g_edx = sd; g_esi = ss; g_edi = sdi; g_esp = sp; g_ebp = sbp; g_seh_ebp = sseh;
    g_eflags = sfl;
    g_xmm0 = x[0]; g_xmm1 = x[1]; g_xmm2 = x[2]; g_xmm3 = x[3]; g_xmm4 = x[4]; g_xmm5 = x[5]; g_xmm6 = x[6]; g_xmm7 = x[7];
    memcpy((void *)g_fp_stack, fp, sizeof fp);
    g_fp_top = fpt; g_fp_cmp = fcmp; g_fp_control_word = fcw; g_fp_cc = fcc;
}
void h2_coop_tick_end(void)
{
    if (coop_role() >= 2) loop_sounds_on_update();
    action_tick_end();
    if (s_cur) {
        state_hash(s_cur);
        /* every 900 updates (30 s) the state hashes go to the log at the same update on both PCs, so a drift shows
         * in the logs long before it reaches the seed */
        if (s_cur->tick > 0 && s_cur->tick % 900 == 0)
            coop_log("[COOP] state check: update %d, objects %08X, actors %08X, players %08X, seed %08X, script %08X, deep %08X\n",
                     (int)s_cur->tick, s_cur->objh, s_cur->acth, s_cur->plyh, MEM32(MEM32(0x4F3CD8)), s_cur->scrh,
                     s_cur->deeph);
        if (s_deep) {   /* the files and rings of the desync hunt: they write to the disk all through a game */
            state_snapshot(s_cur);
            state_trace(s_cur);
            objraw_dump(s_cur);
            act_record(s_cur);
            memdump_tick(s_cur->tick);
        }
        s_hk_last_tick = s_cur->tick;
        hkrec_tick(s_cur->tick);
        hkmem_end(s_cur->tick);
        s_batch_n = 0;
        s_cur->seed1 = MEM32(MEM32(0x4F3CD8));
        s_cur->lseed1 = MEM32(MEM32(0x4F3CD8) + 4);
        InterlockedIncrement(&s_ring_pos);
    }
    s_cur = NULL;
    s_in_tick = 0;
    local_seed_out();
    leak_snap();
    mouth_for_draw();
    swap_for_draw();
    s_in_bot = 1;
    { extern void h2_bot_game_tick(void); h2_bot_game_tick(); }   /* companion bot: line-of-sight tests */
    s_in_bot = 0;
    hk_report();
}
/* Patch 38 (debug): every effect_new_from_parameters call (sub_00178E30, retail 0x175fa0) inside a game tick goes in
 * the tick's record (tag, guest caller, the source's position when there is one), so the first tick where the PCs
 * created different effects shows in the two dumps. */
void h2_coop_effect_trace(uint32_t prm, uint32_t caller)
{
    TickRec *r = s_cur;
    uint32_t n, src;
    if (s_init && s_on && !s_in_tick && prm && lockstep_world()) {
        /* debug: an effect made between ticks takes a slot on this PC only (2026-12-05 auto79: the PCs' effect handles
         * already differed, E7770029 vs E7760027). First sighting of each caller goes to the log, then a count. */
        static uint32_t seen[64], cnt[64]; static int ns;
        int i;
        for (i = 0; i < ns && seen[i] != caller; i++) {}
        if (i == ns && ns < 64) { seen[ns] = caller; cnt[ns++] = 0; coop_log("[COOP] effect made outside a game tick: tag %08X from %08X\n", MEM32(prm + 4), caller); }
        if (i < ns && ++cnt[i] % 500 == 0) coop_log("[COOP] effect outside ticks from %08X: %u so far\n", caller, cnt[i]);
    }
    if (!s_init || !s_on || !s_in_tick || !r || !prm) return;
    n = r->ne++;
    if (n >= TICK_EFFECTS) return;
    r->etag[n] = MEM32(prm + 4); r->ecall[n] = caller;
    src = MEM32(prm + 0x5C);
    if (src) { r->ex[n] = MEMF(src + 8); r->ey[n] = MEMF(src + 0xC); r->ez[n] = MEMF(src + 0x10); }
    else { r->ex[n] = r->ey[n] = r->ez[n] = 0.0f; }
}
static void ring_reset(void) { s_note_desync = 0; s_ring_pos = 0; s_ring_dumped = 0; s_seed_logs = 0; }

/* write the ring to the co-op log: the last 60 ticks in full, the earlier ones as seeds only */
static void coop_dump_history(const char *why)
{
    LONG end = s_ring_pos, start = end > TICK_RING ? end - TICK_RING : 0, k;
    char nm[160];
    if (!s_init || !s_on || s_ring_dumped) return;
    s_ring_dumped = 1;
    coop_dump_prune();
    coop_log("[COOP] ==== tick history (%s): %ld ticks recorded, showing %ld ====\n", why, (long)end, (long)(end - start));
    for (k = start; k < end; k++) {
        TickRec *r = &s_ring[k % TICK_RING];
        coop_log("[COOP] hist update %d sim %u time %u seed %08X -> %08X local %08X writes %u state %08X %08X %08X script %08X\n", r->tick, r->flag,
                 r->gtime, r->seed0, r->seed1, r->lseed1, r->nw, r->objh, r->acth, r->plyh, r->scrh);
        if (end - k <= 60) {
            uint32_t i;
            for (i = 0; i < r->nw && i < TICK_WRITES; i++)
                coop_log("[COOP] hist   write %u: %s (guest %08X)\n", i, host_sym(r->rip[i], nm, sizeof nm), r->caller[i]);
            if (r->nw > TICK_WRITES) coop_log("[COOP] hist   ... %u more writes\n", r->nw - TICK_WRITES);
            for (i = 0; i < r->ne && i < TICK_EFFECTS; i++)
                coop_log("[COOP] hist   effect %u: tag %08X from %08X at %.1f %.1f %.1f\n", i, r->etag[i], r->ecall[i],
                         r->ex[i], r->ey[i], r->ez[i]);
            if (r->ne > TICK_EFFECTS) coop_log("[COOP] hist   ... %u more effects\n", r->ne - TICK_EFFECTS);
        }
    }
    coop_log("[COOP] ==== end of tick history ====\n");
    state_dump();
    hs_dump();
    act_dump(); phase_dump();
    objring_dump();
}

/* every game tick (sub_0013AAC0, after it built or took its update): record the update's tick, simulate flag and
 * game time; the first 60 of each map also go to the log as they happen */
void h2_coop_game_tick(uint32_t tick, uint32_t flag, uint32_t time, uint32_t seed)
{
    uint32_t world = MEM32(0x4DC04C);
    if (!s_init || !s_on || !lockstep_world()) return;
    if (s_cur) { s_cur->tick = (int32_t)tick; s_cur->flag = flag & 0xFF; s_cur->gtime = time; }
    {
        static DWORD last;
        DWORD now = GetTickCount();
        if (!last || now - last >= 60000) {
            last = now;
            coop_log("[COOP] heartbeat: %s, update %d, game time %u, seed %08X, %ld ticks this map\n",
                     MEM32(world + 8) == 2 ? "host" : "client", (int)tick, time, seed, (long)s_ring_pos);
        }
    }
    if (s_tick_lines >= 60) return;
    s_tick_lines++;
    coop_log("[COOP] game tick: update %d, simulate %u, game time %u, seed %08X, world tick %d (t=%lu)\n", (int)tick,
            flag & 0xFF, time, seed, (int)MEM32(world + 0x1214), (unsigned long)GetTickCount());
}

/* sub_00089790 sets a view's state; a lockstep host's remote view (word +2 == 2) at state 5 is active */
void h2_coop_view_state(uint32_t view, uint32_t state)
{
    uint32_t world = MEM32(0x4DC04C);
    if (!s_init || !s_on || !view || !world || MEM32(world + 8) != 2) return;
    if ((int16_t)MEM16(view + 2) == 2 && state == 5 && !s_remote_active) {
        s_remote_active = 1;
        coop_log("[COOP] lockstep host: joining PC's view active, next update tick %d (t=%lu)\n",
                (int)MEM32(world + 0x28), (unsigned long)GetTickCount());
    }
}

/* sub_000694B0, the game's "ticks available" query: before the joining PC's view is active, a lockstep host runs no
 * ticks at all (the view work runs every frame without them), so its first synchronous update is tick 0 */
/* Patch 29: after a hitch (a second or two on either PC) the game ran every missed tick in one frame (over 100 once
 * a level starts), each queueing an update message behind one packet a frame. A lockstep world runs at most TICK_CAP
 * ticks a frame and catches up over the next frames instead. (The channel close after a hitch was the joining PC's
 * action messages: patch 30.) */
#define TICK_CAP 8u
uint32_t h2_coop_tick_cap(uint32_t ticks)
{
    static DWORD last_said;
    if (ticks <= TICK_CAP || (int32_t)ticks < 0 || !s_init || !s_on || !lockstep_world()) return ticks;
    /* the host is paced by the joining PC's actions and always has a backlog: only the joining PC's count means much */
    if (ticks != 0x7FFFFFFFu && MEM32(MEM32(0x4DC04C) + 8) == 3 && GetTickCount() - last_said > 5000) {
        last_said = GetTickCount();
        coop_log("[COOP] catch-up: %u ticks due this frame, %u run now\n", ticks, TICK_CAP);
    }
    return TICK_CAP;
}
/* Patch 30: the joining PC sends its action message (type 0x28, 384 bytes = 12 of the unreliable stream's 512 32-byte
 * message fragments) once a frame, not once a tick, and a fragment leaves the window only when the other PC acks the
 * packet that carried it. While the host stalls (a hitch of a second or so) nothing is acked and the window filled in
 * about a second: the stream flagged itself (+5) and the joining PC closed the channel (reason 12). In a lockstep world
 * a new action message is skipped while the window is over half full; the stream is unreliable, so the host already
 * takes the newest action message it has, and the next one goes out once the acks catch up. */
#define STREAM_ACTION_TYPE 0x28u
int h2_coop_stream_send(uint32_t header, uint32_t type, uint32_t size)
{
    static uint32_t skipped;
    static DWORD last_said;
    uint32_t count, cap;
    (void)size;
    if (!header || type != STREAM_ACTION_TYPE || !s_init || !s_on || !lockstep_world()) return 0;
    count = MEM32(header + 0x28); cap = MEM32(header + 0x14);
    if (!cap || count * 2 <= cap) return 0;
    skipped++;
    if (GetTickCount() - last_said > 5000) {
        last_said = GetTickCount();
        coop_log("[COOP] action message skipped: stream window %u/%u (other PC not acking), %u skipped so far\n",
                 count, cap, skipped);
    }
    return 1;
}
/* Patch 31: the network's page heap (sub_00085370, 1 MB from the network configuration in the 15-connection layout)
 * also holds the world's queue of incoming updates, and each queued update is a 16 KB block. When the joining PC
 * stalled for a second or so, the updates that arrived in the meantime took about 40 blocks, the heap ran out, the
 * unreliable stream could not get a 32-byte block for the next action message and flagged itself, and the channel
 * closed (reason 12). With co-op on, the heap is the largest the page heap can index (0x3FB pages + the header). */
#define NET_HEAP_COOP 0x3FC000u
uint32_t h2_coop_net_heap(uint32_t size)
{
    coop_init();
    if (!s_on || size >= NET_HEAP_COOP) return size;
    coop_log("[COOP] network heap %u KB -> %u KB (queued updates are 16 KB each)\n", size >> 10, NET_HEAP_COOP >> 10);
    return NET_HEAP_COOP;
}
int h2_coop_hold_early(void)
{
    static int state;   /* 0 not seen, 1 holding, 2 released */
    static DWORD since;
    uint32_t world = MEM32(0x4DC04C);
    if (s_init && s_on && world && MEM32(world + 8) == 3) return client_action_hold(world);
    if (s_init && s_on && world && MEM32(world + 8) == 2) rs_host_frame();
    if (!s_init || !s_on || !world || MEM32(world + 8) != 2 || state == 2) return 0;
    if (no_remote_pc("ticks run")) { state = 2; return 0; }
    if (s_remote_active) {
        coop_log("[COOP] lockstep host: ticks released after %lu ms, next update tick %d\n",
                (unsigned long)(state ? GetTickCount() - since : 0), (int)MEM32(world + 0x28));
        state = 2; return 0;
    }
    if (state == 0) { state = 1; since = GetTickCount();
        coop_log("[COOP] lockstep host: no ticks until the joining PC's view is active (next update tick %d)\n", (int)MEM32(world + 0x28)); }
    if (GetTickCount() - since > 90000) { state = 2; coop_log("[COOP] lockstep host: no active view after 90 s, ticks run\n"); return 0; }
    return 1;
}

int h2_coop_hold_ticks(uint32_t world, uint32_t ready_view)
{
    static int state;   /* 0 not seen, 1 holding, 2 released */
    static DWORD since;
    if (!s_init || !s_on || !world || MEM32(world + 8) != 2 || state == 2) return 0;
    if (no_remote_pc("ticks start")) { state = 2; return 0; }
    /* release once a remote view is ready (sub_0006ABB0 found one): holding longer stops the per-tick view work */
    if (ready_view) {
        if (state == 1) coop_log("[COOP] lockstep host: remote view ready after %lu ms, ticks start at %d\n",
                                (unsigned long)(GetTickCount() - since), (int)MEM32(world + 0x1214));
        state = 2; return 0;
    }
    if (state == 0) { state = 1; since = GetTickCount();
        coop_log("[COOP] lockstep host: holding ticks until the joining PC's view is ready (tick %d)\n", (int)MEM32(world + 0x1214)); }
    if (GetTickCount() - since > 90000) { state = 2; coop_log("[COOP] lockstep host: no remote view after 90 s, ticks run\n"); return 0; }
    return 1;
}

/* sub_00191CA0's memory configuration: a lockstep campaign (options +0 == 1, +4 == 2/3) gets the networked layout
 * (configuration 1) like a multiplayer-mode campaign, so its connections survive the map load */
int h2_coop_net_memory(uint32_t options)
{
    static int said;
    coop_init();
    if (!s_on || !options || MEM32(options) != 1) return 0;
    if (MEM8(options + 4) != 2 && MEM8(options + 4) != 3) return 0;
    if (!said) { said = 1; coop_log("[COOP] lockstep campaign: networked memory layout (configuration 1)\n"); }
    return 1;
}

/* the receive loop's decoder (sub_0009F8C0) and its failures: a failed decode flags the connection and the channel
 * closes with reason 12 */
static uint32_t s_last_decoder;
void h2_coop_note_decoder(uint32_t fn) { s_last_decoder = fn; }
void h2_coop_decode_failed(void)
{
    static int lines;
    if (!s_init || !s_on || lines >= 300) return;
    lines++;
    coop_log("[COOP] receive decode FAILED: decoder %08X (0 = header check) t=%lu\n", s_last_decoder,
            (unsigned long)GetTickCount());
}

/* logs a pair of values each time it changes (per watch id) */
void h2_coop_watch(int id, const char *what, uint32_t a, uint32_t b, uint32_t c)
{
    static uint32_t la[8], lb[8], lc[8];
    static int seen[8], lines;
    if (!s_init || !s_on || id < 0 || id >= 8 || lines >= 2000) return;
    if (seen[id] && la[id] == a && lb[id] == b && lc[id] == c) return;
    seen[id] = 1; la[id] = a; lb[id] = b; lc[id] = c;
    lines++;
    coop_log("[COOP] %s: %u %u %u (t=%lu)\n", what, a, b, c, (unsigned long)GetTickCount());
}

/* named call counters, all logged together once a second while a networked game runs (network mode >= 2) */
#define COOP_COUNTERS 16
static const char *s_cnt_name[COOP_COUNTERS];
static unsigned s_cnt[COOP_COUNTERS];
void h2_coop_count(int idx, const char *name)
{
    static DWORD since;
    DWORD now;
    int i;
    if (!s_init || !s_on || idx < 0 || idx >= COOP_COUNTERS) return;
    s_cnt_name[idx] = name;
    s_cnt[idx]++;
    now = GetTickCount();
    if (!since) since = now;
    if (now - since >= 1000) {
        uint8_t mode = MEM32(0x4F3218) ? MEM8(MEM32(0x4F3218) + 0xC) : 0;
        if (mode >= 2) {
            char buf[512];
            size_t o = 0;
            for (i = 0; i < COOP_COUNTERS; i++)
                if (s_cnt_name[i]) o += (size_t)snprintf(buf + o, sizeof buf - o, " %s %u", s_cnt_name[i], s_cnt[i]);
            coop_log("[COOP] per second:%s (t=%lu)\n", buf, (unsigned long)now);
        }
        for (i = 0; i < COOP_COUNTERS; i++) s_cnt[i] = 0;
        since = now;
    }
}

/* counts calls and logs the count once a second (only while a networked game has been started) */
void h2_coop_tick(const char *what)
{
    static DWORD since;
    static unsigned count;
    DWORD now = GetTickCount();
    if (!s_init || !s_on) return;
    run_deferred_start();
    count++;
    if (!since) since = now;
    if (now - since >= 1000) {
        uint8_t mode = MEM32(0x4F3218) ? MEM8(MEM32(0x4F3218) + 0xC) : 0;
        if (mode >= 2) coop_log("[COOP] %s: %u calls in the last %lu ms (network mode %u, t=%lu)\n", what, count,
                               (unsigned long)(now - since), mode, (unsigned long)now);
        count = 0;
        since = now;
    }
}

/* Deferred co-op start (the host): when a lockstep session (+0x4DAC == 1) enters life-cycle 4 (+0x4980) the
 * start-game step (sub_000727C0) calls sub_00072840 once, which loads the level and creates the host's
 * lockstep world in the same frame. From then on the host's connection carries almost nothing until the
 * clients join, so the "start" parameters never reach them. The hook skips that call and h2_coop_tick runs it
 * 0.5 s later from the network update, after the start has gone out. */
void sub_00072840(void);
void sub_0006EDF0(void);
static uint32_t s_defer_obj, s_defer_arg, s_defer_session;
static DWORD s_defer_at;
static int s_defer_state;   /* 0 none, 1 waiting, 2 our own call is running / done */

int h2_coop_defer_start(uint32_t session, uint32_t obj, uint32_t arg)
{
    coop_init();
    if (!s_on || !session || MEM32(session + 0x4DAC) != 1 || MEM32(session + 0x4980) != 4
        || MEM32(session + 0x741C) != 5) {
        if (s_defer_state == 2 && session && MEM32(session + 0x4980) != 4) s_defer_state = 0;
        return 0;
    }
    if (s_defer_state == 2) return 0;          /* our own deferred call goes through */
    if (s_defer_state == 1) return 1;
    if (!s_hold) {
        /* default: send first, start now. One extra network update (sub_0006EDF0) builds and sends the session's
         * pending messages -- the "start" parameters -- before the lockstep world is created. */
        uint32_t sa = g_eax, sb = g_ebx, sc = g_ecx, sd = g_edx, ss = g_esi, sdi = g_edi, sp = g_esp, sbp = g_ebp,
                 sseh = g_seh_ebp;
        s_defer_state = 2;
        PUSH32(g_esp, 0x000727F4u);
        sub_0006EDF0();
        g_eax = sa; g_ebx = sb; g_ecx = sc; g_edx = sd; g_esi = ss; g_edi = sdi; g_esp = sp; g_ebp = sbp; g_seh_ebp = sseh;
        coop_log("[COOP] co-op start: sent the start to the joined PCs first (t=%lu)\n", (unsigned long)GetTickCount());
        return 0;
    }
    s_defer_state = 1;
    s_defer_obj = obj;
    s_defer_arg = arg;
    s_defer_session = session;
    s_defer_at = GetTickCount() + 500;
    coop_log("[COOP] co-op start deferred 0.5 s so the joined PCs hear it (t=%lu)\n", (unsigned long)GetTickCount());
    return 1;
}

static void run_deferred_start(void)
{
    uint32_t sa, sb, sc, sd, ss, sdi, sp, sbp, sseh;
    if (s_defer_state != 1 || (int)(GetTickCount() - s_defer_at) < 0) return;
    if (MEM32(s_defer_session + 0x4980) != 4 || MEM32(s_defer_session + 0x741C) < 5 || MEM32(s_defer_session + 0x741C) > 8) {
        coop_log("[COOP] deferred co-op start cancelled: state %u, life-cycle %u\n",
                MEM32(s_defer_session + 0x741C), MEM32(s_defer_session + 0x4980));
        s_defer_state = 0;
        return;
    }
    s_defer_state = 2;
    sa = g_eax; sb = g_ebx; sc = g_ecx; sd = g_edx; ss = g_esi; sdi = g_edi; sp = g_esp; sbp = g_ebp; sseh = g_seh_ebp;
    g_eax = s_defer_arg;
    g_ecx = s_defer_obj;
    PUSH32(g_esp, 0x000727FDu);
    sub_00072840();
    coop_log("[COOP] deferred co-op start ran (t=%lu)\n", (unsigned long)GetTickCount());
    g_eax = sa; g_ebx = sb; g_ecx = sc; g_edx = sd; g_esi = ss; g_edi = sdi; g_esp = sp; g_ebp = sbp; g_seh_ebp = sseh;
}

/* the old experiment: hold the start (it skipped the host's start for good); only with data\coop_hold.flag */
int h2_coop_hold_start(uint32_t session)
{
    static DWORD since;
    static int armed;
    DWORD now = GetTickCount();
    coop_init();
    if (!s_hold) return 0;   /* off unless data\coop_hold.flag: holding once skipped the host's start */
    /* host only (session state 5): a joined PC starts as soon as it hears the start */
    if (!s_on || !session || MEM32(session + 0x4DAC) != 1 || MEM32(session + 0x4980) != 4
        || MEM32(session + 0x741C) != 5) {
        if (armed == 1) coop_log("[COOP] co-op start hold ended early: state %u, life-cycle %u (t=%lu)\n",
                                session ? MEM32(session + 0x741C) : 0, session ? MEM32(session + 0x4980) : 0,
                                (unsigned long)now);
        armed = 0;
        return 0;
    }
    if (!armed) {
        armed = 1;
        since = now;
        coop_log("[COOP] holding the co-op start 0.5 s so every machine gets it (t=%lu)\n", (unsigned long)now);
    }
    if (now - since < 500) return 1;
    if (armed == 1) {
        armed = 2;
        coop_log("[COOP] co-op start released (t=%lu)\n", (unsigned long)now);
    }
    return 0;
}

/* sub_000728B0's campaign rule (one machine in the session): with the switch on, more machines pass */
/* session messages sent (sub_00079CD0): logs each change of type, so steady streams stay one line */
void h2_coop_send(uint32_t peer, uint32_t type, uint32_t size)
{
    static uint32_t last_type = 0xFFFFFFFFu, repeats;
    static int lines;
    if (!s_init || !s_on || lines >= 600) return;
    if (type == last_type) { repeats++; return; }
    if (repeats) coop_log("[COOP] send: (type %02X sent %u more times)\n", last_type, repeats);
    last_type = type;
    repeats = 0;
    lines++;
    coop_log("[COOP] send: type %02X to peer %u, %u bytes (t=%lu)\n", type, peer, size, (unsigned long)GetTickCount());
}

/* the peer behind each parameters-update send (0x21): logs each change of connection state or channel */
void h2_coop_send_peer(uint32_t type, uint32_t state, uint32_t channel)
{
    static uint32_t last_state = 0xFFFFFFFFu, last_channel = 0xFFFFFFFEu;
    static int lines;
    if (!s_init || !s_on || type != 0x21 || lines >= 100) return;
    if (state == last_state && channel == last_channel) return;
    last_state = state;
    last_channel = channel;
    lines++;
    coop_log("[COOP] send 21: peer connection state %u, channel %d%s (t=%lu)\n", state, (int)channel,
            (int)channel == -1 ? " (dropped)" : "", (unsigned long)GetTickCount());
}

/* session messages received and dispatched (sub_00099370): logs each change of type */
void h2_coop_recv(uint32_t type)
{
    static uint32_t last_type = 0xFFFFFFFFu, repeats;
    static int lines;
    if (!s_init || !s_on || lines >= 600) return;
    if (type == last_type) { repeats++; return; }
    if (repeats) coop_log("[COOP] recv: (type %02X %u more times)\n", last_type, repeats);
    last_type = type;
    repeats = 0;
    lines++;
    coop_log("[COOP] recv: type %02X (t=%lu)\n", type, (unsigned long)GetTickCount());
}

/* a rough guest backtrace: the first code-like values on the stack (return addresses, mostly) */
void h2_coop_backtrace(const char *what, uint32_t a, uint32_t sp)
{
    static int n;
    char buf[256];
    size_t o = 0;
    uint32_t i, found = 0;
    /* The host chose Save and Quit: the joined PC's channel closes with reason 13 and, left alone, its world waits
     * ~28 s, becomes a lockstep host and then waits for a PC that never comes. Quit it the same way (main_globals
     * quit_game, 0x556E01, as the pause menu's Save and Quit sets it): the last checkpoint stays saved. */
    if (s_init && s_on && !strncmp(what, "channel close", 13) && a == 13) {
        uint32_t world = MEM32(0x4DC04C);
        extern int s_rs_left;
        if (world && MEM32(world + 8) == 3 && s_rs_left) {
            coop_log("[COOP] this PC left the host's game (out of sync too often); back to the main menu\n");
            coop_notice("Left the co-op game: it kept going out of sync with the host");
        } else if (world && MEM32(world + 8) == 3 && !MEM8(0x556E01)) {
            MEM8(0x556E01) = 1;
            coop_log("[COOP] the host left the game: this PC saves and quits to the main menu too\n");
            coop_notice("The host left the game. Saving and returning to the main menu");
        }
    }
    if (s_init && s_on && (!strncmp(what, "remove machine", 14) || !strncmp(what, "channel close", 13)) &&
        coop_role() == 2)
    {
        if (!s_peer_left) coop_log("[COOP] the other PC left: its player no longer counts for checkpoints or the all-dead revert\n");
        s_peer_left = 1;
        coop_notice(s_note_desync ? "The other player dropped out (the games went out of sync). You're on your own now"
                                  : "The other player left the game. You're on your own now");
    }
    if (!s_init || !s_on || n >= 2000) return;
    n++;
    for (i = 0; i < 0x200 && found < 10; i += 4) {
        uint32_t v = MEM32(sp + i);
        if (v >= 0x11000 && v < 0x3E0000) {
            o += (size_t)snprintf(buf + o, sizeof buf - o, " %08X", v);
            found++;
        }
    }
    buf[o] = 0;
    coop_log("[COOP] %s %u; stack:%s t=%lu\n", what, a, buf, (unsigned long)GetTickCount());
    if (!strncmp(what, "remove machine", 14) || !strncmp(what, "channel close", 13)) coop_dump_history(what);
}

int h2_coop_allow_machines(uint32_t machines)
{
    coop_init();
    if (!s_on || machines <= 1) return 0;
    coop_log("[COOP] campaign start with %u machines: allowed (lockstep co-op)\n", machines);
    return 1;
}

void h2_coop_world_set(uint32_t type)
{
    static const char *const names[] = { "none", "local", "lockstep host", "lockstep client", "multiplayer host",
                                         "multiplayer client" };
    coop_init();
    if (s_on && (type == 2 || type == 3)) {
        void rs_net_start(void);
        coop_set_active(1, "lockstep co-op world"); watch_load(); watch_arm();
        if (s_rs_on_now()) rs_net_start();
    }
    else seed_disarm();
    if (s_on || s_dump)
        coop_log("[COOP] simulation world type %u (%s)\n", type, type < 6 ? names[type] : "?");
    /* a new world (level start, restart, next level): the missed-update replay starts over */
    s_sync_n = 0; s_sync_done = 0; s_remote_active = 0; s_tick_lines = 0;
    ring_reset();
    if (s_snap) { fclose(s_snap); s_snap = NULL; }
    if (s_trace) { fclose(s_trace); s_trace = NULL; }
    s_mark_tick = -1; s_pend_tick = -1; s_pend_bits = 0; s_pend_set = 0;
    s_hks_cap_tick = -1;
    s_voice_seed = VOICE_SEED_START; s_voice_in = 0;
    s_peer_left = 0;
    s_rs_left = 0;
}

/* sub_0007B1F0 closes a channel with reason 16 when nothing has come from the other PC for the network config's
 * timeouts. A level load blocks the loading PC's game thread: 2026-12-06 Captain's PC (hpvictus) took 23 s to load
 * The Arbiter (the map was out of the file cache), Chief's PC loaded in 0.2 s, closed the channel 3 s later and both
 * PCs went on alone (the host's screen stayed black). For 60 s after a co-op level starts loading the close waits:
 * the loading PC's traffic comes back as soon as its load is done. */
static DWORD s_newmap_t;
int h2_coop_hold_starve_close(void)
{
    static DWORD said;
    DWORD now = GetTickCount();
    if (!s_init || !s_on || !s_newmap_t || now - s_newmap_t > 60000) return 0;
    if (now - said > 2000) {
        said = now;
        coop_log("[COOP] the other PC is quiet past the channel timeout, %.1f s after the level started loading: still loading, the channel stays open (up to 60 s)\n",
                 (now - s_newmap_t) / 1000.0);
    }
    return 1;
}

void h2_coop_options(uint32_t va)
{
    uint8_t o[OPTS_SIZE];
    uint32_t mode;
    coop_init();
    if ((!s_on && !s_dump) || !va) return;
    read_opts(va, o);
    memcpy(&mode, o, 4);
    if (s_on && mode == 1 && o[4] >= 2 && o[4] <= 5) coop_set_active(1, "campaign over System Link");
    else if (s_on && mode == 2) coop_set_active(0, "a multiplayer game started");
    else if (s_on && mode == 1 && o[4] == 1) coop_set_active(0, "a solo or split-screen campaign started");
    describe("new map", o);
    s_newmap_t = (s_on && mode == 1 && o[4] >= 2 && o[4] <= 5) ? GetTickCount() : 0;
    if (s_dump && s_dumps < 40) {
        char p[MAX_PATH], name[64];
        FILE *f;
        snprintf(name, sizeof name, "logs\\coop_opts_%02d.bin", s_dumps++);
        data_path(p, sizeof p, name);
        f = fopen(p, "wb");
        if (f) { fwrite(o, 1, OPTS_SIZE, f); fclose(f); }
    }
    if (!s_on) return;
#ifndef H2_RELEASE
    if (mode == 1 && o[4] == 1) {
        char p[MAX_PATH];
        FILE *f;
        data_path(p, sizeof p, "coop_template.bin");
        f = fopen(p, "wb");
        if (f) { fwrite(o, 1, OPTS_SIZE, f); fclose(f); }
        memcpy(s_tmpl, o, OPTS_SIZE);
        s_have_tmpl = 1;
        coop_log("[COOP] saved this campaign start as the co-op template\n");
        return;
    }
#endif
    if (mode == 1 && o[4] == 3 && s_force_client) {
        /* test: the joining machine built its options as the lockstep host; make it the lockstep client */
        MEM8(va + 4) = 2;
        coop_log("[COOP] campaign over the network: forced lockstep client (data\\coop_client.flag)\n");
        return;
    }
    if (mode == 1 && (o[4] == 4 || o[4] == 5)) {
        /* the lobby's own co-op game over System Link: run it in the lockstep mode instead */
        MEM8(va + 4) = o[4] == 5 ? 3 : 2;
        coop_log("[COOP] campaign over the network: network mode %u -> %u (lockstep)\n", o[4], MEM8(va + 4));
        return;
    }
    if (mode == 2 && o[4] >= 2 && o[4] <= 5 && s_tmpl_rewrite) {
        uint8_t n[OPTS_SIZE];
        if (!s_have_tmpl) {
            coop_log("[COOP] networked start but no campaign template yet, left as multiplayer\n");
            return;
        }
        memcpy(n, s_tmpl, OPTS_SIZE);
        n[4] = (o[4] == 5 || o[4] == 3) ? 3 : 2;      /* lockstep host / client */
        memcpy(n + 0x10, o + 0x10, 4);                /* the session's random seed, same on every machine */
        write_opts(va, n);
        describe("turned into co-op", n);
    }
}

/* ===== Auto resync (dev builds, co-op on; data\coop_noresync.flag turns it off) =====
 * When the joining PC's desync check fails (sub_000696D0), it no longer leaves: it asks the host for the host's
 * latest checkpoint over a side link (h2_coop_net.c). The host sends it, then reverts to it the way a pause-menu
 * revert does (the joining PC holds the marked update tick and reverts with it). When the joining PC's revert reads
 * its own checkpoint file, the read gets the host's bytes instead, except the parts that belong to this PC: which
 * player is local (players +0x24/+0x28), the per-local-player block after the players array (input, camera,
 * local player mapping) and two identity words in the header. Both games then continue from the same state.
 *
 * Checkpoints are the 4.2 MB game state arena written to n:\savegame0/1.bin (data\Cache); the toolkit's file hook
 * (xbox_file_io_hook) keeps a copy of each one written and lets the read be changed. Layout notes (Outskirts,
 * 2026-12-05): players data array header at 0x29F0 (16 x 0x21C, data 0x2A3C..0x4BFC), then the per-local-player
 * block up to the "widget" array at 0x6314; header words 0x400 / 0x19B8 hold a per-PC value. */
#define CK_SIZE 0x40B000u   /* the file */
#define CK_DATA 0x3FE000u   /* what the game writes and reads of it (16 pieces: 15 x 256 KB + 248 KB) */
#define RS_MAX_PER_MAP 5
#define RS_WAIT_MS 30000u
enum { RS_IDLE, RS_WANT, RS_READY, RS_LOADED };
void rs_net_start(void);
void rs_net_request(uint32_t seq, uint32_t tick);
void rs_net_cancel(void);
extern void (*xbox_file_io_hook)(HANDLE h, int op, void *buffer, uint32_t bytes, const LARGE_INTEGER *offset);

static CRITICAL_SECTION s_ck_cs;
static uint8_t *s_ck[2];
#define CK_PAGES ((CK_SIZE + 0xFFFu) >> 12)
static uint8_t s_ck_page[2][CK_PAGES];   /* pages written in this burst */
static uint32_t s_ck_cover[2];
static DWORD s_ck_last[2];
static int s_ck_full[2];
static int32_t s_ck_tick[2];
static volatile LONG s_ck_latest = -1;
static struct { HANDLE h; int slot; } s_fh[64];
static int s_fh_n;
static int s_rs_on;
static volatile LONG s_rs_state;
static uint32_t s_rs_seq;
static DWORD s_rs_since;
static int s_rs_count, s_rs_said_hold;
/* resyncs lately: the joining PC leaves at RS_MAX_PER_MAP of them, but each is forgotten after 3 minutes with none
 * (2026-12-05: Metropolis bot runs desynced now and then for an hour, each fixed in a second, and the 5th ended the
 * run). s_rs_count still numbers them. */
static int s_rs_recent;
static DWORD s_rs_recent_t;
static int rs_recent(DWORD now)
{
    while (s_rs_recent > 0 && now - s_rs_recent_t > 180000) { s_rs_recent--; s_rs_recent_t += 180000; }
    return s_rs_recent;
}
static uint8_t *s_rs_buf, *s_rs_mine;
static uint32_t s_rs_size, s_rs_slot, s_rs_served, s_rs_kept, s_rs_replaced;
static volatile LONG s_rs_host_busy, s_rs_host_go;
static int s_rs_mem_done, s_rs_adopt_seed;
static int32_t s_rs_adopt_tick;   /* the update tick the seed may be taken at (the one after the release) */
int s_rs_left;                    /* this PC left after too many resyncs (its own channel close follows) */

void h2_rs_log(const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    coop_log("%s", b);
}
void h2_rs_data_path(char *out, size_t n, const char *name) { data_path(out, n, name); }
/* joining PC: the latest n (update, object checksum, actor checksum) */
int h2_rs_client_sums(uint32_t *t, uint32_t *oh, uint32_t *ah, int max)
{
    LONG n = s_hsum_n, i;
    int k = 0;
    if (coop_role() != 3 || !s_hsum || n <= 0) return 0;
    for (i = n - 1; i >= 0 && i > n - 1 - max; i--) {
        const HSum *h = &s_hsum[i & (HSUM_MAX - 1)];
        t[k] = (uint32_t)h->tick; oh[k] = h->objh; ah[k] = h->acth; k++;
    }
    return k;
}
/* host: compare the joining PC's checksums; returns the update to write the rings at (and writes them here too), or -1 */
int32_t h2_rs_host_check(const uint32_t *t, const uint32_t *oh, const uint32_t *ah, int n)
{
    LONG hn = s_hsum_n, i;
    int k;
    int32_t bad = -1;
    int objs = 0;
    if (coop_role() != 2 || !s_hsum || hn <= 0) return -1;
    for (k = n - 1; k >= 0; k--) {          /* oldest first */
        for (i = hn - 1; i >= 0 && i > hn - 1 - 400; i--) {
            const HSum *h = &s_hsum[i & (HSUM_MAX - 1)];
            if ((uint32_t)h->tick != t[k]) continue;
            if (h->objh != oh[k] || h->acth != ah[k]) { bad = (int32_t)t[k]; objs = h->objh != oh[k]; }
            break;
        }
        if (bad >= 0) break;
    }
    /* auto108: objects that differ get 6 dumps per run of updates, actors alone 3 (2026-12-06 the actor-only splits,
     * an actor's +0x51C handle for a few updates, used up all six) */
    if (bad < 0 || s_sc_dump_at >= 0 || (objs ? s_sc_n >= 6 : s_sc_act_n >= 3) ||
        ((s_sc_n || s_sc_act_n) && GetTickCount() - s_sc_last < 30000)) return -1;
    if (objs) s_sc_n++; else s_sc_act_n++;
    s_sc_last = GetTickCount();
    InterlockedExchange(&s_sc_dump_at, bad + 100);
    coop_log("[COOP] check: %s differ at update %d (joining PC's checksums): both PCs write their rings at update %d\n",
             objs ? "objects" : "actors (objects equal)", (int)bad, (int)bad + 100);
    return bad + 100;
}
/* joining PC: the host asked for the rings at this update */
void h2_rs_client_dump_at(int32_t tick)
{
    if (s_sc_dump_at >= 0) return;
    InterlockedExchange(&s_sc_dump_at, tick);
    coop_log("[COOP] check: the host saw the objects split; writing the rings at update %d\n", (int)tick);
}

/* 0, 1: the checkpoint file this handle is; -1 any other (looked up once per handle, forgotten at its close) */
static int file_slot(HANDLE h)
{
#ifndef _WIN32
    /* Linux, Android: the open file's name comes from /proc */
    extern int w32_handle_fd(HANDLE h);
    char lnk[40], path[512];
    const char *b;
    ssize_t k;
    int fd = w32_handle_fd(h);
    if (fd < 0) return -1;
    snprintf(lnk, sizeof lnk, "/proc/self/fd/%d", fd);
    if ((k = readlink(lnk, path, sizeof path - 1)) <= 0) return -1;
    path[k] = 0;
    b = strrchr(path, '/');
    return b && (!strcasecmp(b, "/savegame0.bin") || !strcasecmp(b, "/savegame1.bin")) ? b[9] - '0' : -1;
#else
    int i, slot = -1;
    WCHAR p[MAX_PATH + 8];
    DWORD n;
    (void)i;   /* no cache: handle values are reused (a closed map file's handle came back as a checkpoint's) */
    n = GetFinalPathNameByHandleW(h, p, MAX_PATH, FILE_NAME_NORMALIZED);
    if (n > 0 && n < MAX_PATH) {
        const WCHAR *f = wcsrchr(p, L'\\');
        if (f && (!_wcsicmp(f, L"\\savegame0.bin") || !_wcsicmp(f, L"\\savegame1.bin"))) slot = f[9] - L'0';
    }
    return slot;
#endif
}

static int rs_layout_ok(const uint8_t *ck)
{
    return !memcmp(ck + 0x29F0, "players", 8) && ck[0x2A10] == 0x10 && ck[0x2A11] == 0 && ck[0x2A14] == 0x1C
           && ck[0x2A15] == 0x02;
}
/* the parts of a checkpoint that belong to this PC (see above) */
static int rs_keep_mine(uint32_t o)
{
    if (o >= 0x4BFC && o < 0x6314) return 1;
    if (o >= 0x2A3C && o < 0x4BFC) { uint32_t r = (o - 0x2A3C) % 0x21C; return r >= 0x24 && r < 0x2C; }
    return (o >= 0x400 && o < 0x404) || (o >= 0x19B8 && o < 0x19BC);
}

static void rs_drop(void)
{
    rs_net_cancel();
    free(s_rs_buf); s_rs_buf = NULL;
    free(s_rs_mine); s_rs_mine = NULL;
    s_rs_said_hold = 0;
    s_rs_mem_done = 0;
    InterlockedExchange(&s_rs_state, RS_IDLE);
}

static void rs_save_pair(void)
{
    if (!s_deep) return;
    char p[MAX_PATH], nm[96];
    SYSTEMTIME st;
    FILE *f;
    GetLocalTime(&st);
    snprintf(nm, sizeof nm, "logs\\coop-resync-%04u%02u%02u-%02u%02u%02u-host.bin", st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    data_path(p, sizeof p, nm);
    if (s_rs_buf && (f = fopen(p, "wb")) != NULL) { fwrite(s_rs_buf, 1, s_rs_size, f); fclose(f); }
    memcpy(nm + strlen(nm) - 8, "mine.bin", 9);
    data_path(p, sizeof p, nm);
    if (s_rs_mine && (f = fopen(p, "wb")) != NULL) { fwrite(s_rs_mine, 1, CK_SIZE, f); fclose(f); }
}

static void file_io(HANDLE h, int op, void *buffer, uint32_t n, const LARGE_INTEGER *offset)
{
    int slot;
    uint64_t o;
    EnterCriticalSection(&s_ck_cs);
    if (op == 2) {
        int i;
        for (i = 0; i < s_fh_n; i++)
            if (s_fh[i].h == h) { s_fh[i] = s_fh[--s_fh_n]; break; }
        LeaveCriticalSection(&s_ck_cs);
        return;
    }
    slot = n >= 0x1000 ? file_slot(h) : -1;   /* checkpoints move in 256 KB pieces */
    if (op == 1 && n >= 0x10000) {   /* diagnostics: the first big writes outside the map cache */
        static int said;
        WCHAR wp[MAX_PATH + 8];
        DWORD k = GetFinalPathNameByHandleW(h, wp, MAX_PATH, FILE_NAME_NORMALIZED);
        if (said < 40 && !(k && k < MAX_PATH && wcsstr(wp, L"cachemaps"))) {
            said++;
            coop_log("[COOP] resync: write %u bytes at %lld to %ls (slot %d)\n", n,
                     offset ? (long long)offset->QuadPart : -1LL, k && k < MAX_PATH ? wp : L"?", slot);
        }
    }
    if (slot < 0) { LeaveCriticalSection(&s_ck_cs); return; }
    {   /* no offset: the game writes a checkpoint as one pass of 256 KB pieces from the start, and the file
         * position can't be asked (2026-12-05: it read back 0), so keep each file's position here; a burst
         * starts at 0 (more than 2 s since this file's last I/O) */
        static uint64_t pos[2][2];   /* [slot][read/write] */
        static DWORD last_io[2][2];
        int w = op == 1;
        if (GetTickCount() - last_io[slot][w] > 2000) pos[slot][w] = 0;
        last_io[slot][w] = GetTickCount();
        if (offset && offset->QuadPart >= 0) pos[slot][w] = (uint64_t)offset->QuadPart;
        o = pos[slot][w];
        pos[slot][w] += n;
    }
    if (o >= CK_SIZE) { LeaveCriticalSection(&s_ck_cs); return; }
    if (o + n > CK_SIZE) n = (uint32_t)(CK_SIZE - o);
    if (op == 1) {
        if (!s_ck[slot]) s_ck[slot] = (uint8_t *)malloc(CK_SIZE);
        if (s_ck[slot]) {
            uint32_t world = MEM32(0x4DC04C);
            uint32_t pg, p0 = (uint32_t)(o >> 12), p1 = (uint32_t)((o + n + 0xFFF) >> 12);
            /* a burst of writes is one checkpoint (any order; a write 2 s after the last starts a new one) */
            if (GetTickCount() - s_ck_last[slot] > 2000) {
                memset(s_ck_page[slot], 0, CK_PAGES); s_ck_cover[slot] = 0; s_ck_full[slot] = 0;
            }
            s_ck_last[slot] = GetTickCount();
            memcpy(s_ck[slot] + o, buffer, n);
            for (pg = p0; pg < p1 && pg < CK_PAGES; pg++)
                if (!s_ck_page[slot][pg]) { s_ck_page[slot][pg] = 1; s_ck_cover[slot]++; }
            if (!s_ck_full[slot] && s_ck_cover[slot] >= (CK_DATA >> 12)) {
                s_ck_full[slot] = 1;
                s_ck_tick[slot] = world ? (int32_t)MEM32(world + 0x28) : -1;
                InterlockedExchange(&s_ck_latest, slot);
                coop_log("[COOP] resync: checkpoint written to slot %d at update tick %d\n", slot, (int)s_ck_tick[slot]);
            }
        }
    } else if ((s_rs_state == RS_READY || s_rs_state == RS_LOADED) && s_rs_buf && s_rs_size == CK_SIZE) {
        uint8_t *d = (uint8_t *)buffer;
        uint32_t i, kept = 0, repl = 0;
        int layout = rs_layout_ok(s_rs_buf);
        if (!s_rs_mine) s_rs_mine = (uint8_t *)calloc(1, CK_SIZE);
        if (s_rs_mine) memcpy(s_rs_mine + o, d, n);
        for (i = 0; i < n; i++) {
            uint32_t a = (uint32_t)o + i;
            if (d[i] == s_rs_buf[a]) continue;
            if (layout && rs_keep_mine(a)) { kept++; continue; }
            d[i] = s_rs_buf[a]; repl++;
        }
        s_rs_served += n; s_rs_kept += kept; s_rs_replaced += repl;
        coop_log("[COOP] resync: the revert read slot %d [%08llX +%u]: took the host's bytes (%u replaced, %u of this PC's "
                 "kept%s)\n", slot, (unsigned long long)o, n, repl, kept, layout ? "" : "; layout not recognised, kept none");
        if (s_rs_served >= CK_DATA) {
            InterlockedExchange(&s_rs_state, RS_LOADED);
            rs_save_pair();
        }
    } else {
        static int said;
        if (said++ < 20) coop_log("[COOP] resync: checkpoint slot %d read [%08llX +%u]\n", slot, (unsigned long long)o, n);
    }
    LeaveCriticalSection(&s_ck_cs);
}

static void rs_init(void)
{
    char p[MAX_PATH];
    data_path(p, sizeof p, "coop_noresync.flag");
    s_rs_on = GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES;
    InitializeCriticalSection(&s_ck_cs);
    if (s_rs_on) {
        extern int xbox_cache_share_read;
        xbox_file_io_hook = file_io;
        xbox_cache_share_read = 1;   /* the host can read its own checkpoint file while the game holds it */
    }
    coop_log("[COOP] auto resync %s\n", s_rs_on ? "on (data\\coop_noresync.flag turns it off)" : "off");
}

/* the newest checkpoint file on disk (the fallback when no write was seen): its slot, or -1 */
static int rs_read_newest(uint8_t *out)
{
    char p[2][MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA a[2];
    int k, ok[2], pick;
    for (k = 0; k < 2; k++) {
        char nm[32];
        snprintf(nm, sizeof nm, "Cache\\savegame%d.bin", k);
        data_path(p[k], sizeof p[k], nm);
        ok[k] = GetFileAttributesExA(p[k], GetFileExInfoStandard, &a[k]) && a[k].nFileSizeLow >= CK_SIZE;
    }
    if (!ok[0] && !ok[1]) return -1;
    pick = !ok[0] ? 1 : !ok[1] ? 0 : CompareFileTime(&a[1].ftLastWriteTime, &a[0].ftLastWriteTime) > 0;
    {
        HANDLE f = CreateFileA(p[pick], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                               OPEN_EXISTING, 0, NULL);
        DWORD got = 0;
        BOOL r;
        if (f == INVALID_HANDLE_VALUE) {
            coop_log("[COOP] resync: can't open %s (%lu)\n", p[pick], (unsigned long)GetLastError());
            return -1;
        }
        r = ReadFile(f, out, CK_SIZE, &got, NULL);
        CloseHandle(f);
        if (!r || got != CK_SIZE) return -1;
    }
    return pick;
}

/* host, from the side link: a copy of the latest checkpoint to send */
int h2_rs_host_take(uint32_t seq, uint8_t **buf, uint32_t *size, uint32_t *slot)
{
    static DWORD said;
    LONG s;
    if (!s_init || !s_on || !s_rs_on || coop_role() != 2) return 0;
    if (InterlockedCompareExchange(&s_rs_host_busy, 1, 0)) return 0;
    EnterCriticalSection(&s_ck_cs);
    s = s_ck_latest;
    if ((s < 0 || !s_ck_full[s]) && (*buf = (uint8_t *)malloc(CK_SIZE)) != NULL) {
        int d = rs_read_newest(*buf);
        if (d >= 0) {
            *size = CK_SIZE; *slot = (uint32_t)d;
            coop_log("[COOP] resync: the joining PC lost sync (request %u): no write seen, sending checkpoint file %d "
                     "from disk\n", seq, d);
            LeaveCriticalSection(&s_ck_cs);
            return 1;
        }
        free(*buf); *buf = NULL;
    }
    if (s < 0 || !s_ck_full[s] || !(*buf = (uint8_t *)malloc(CK_SIZE))) {
        LeaveCriticalSection(&s_ck_cs);
        InterlockedExchange(&s_rs_host_busy, 0);
        if (GetTickCount() - said > 5000) { said = GetTickCount(); coop_log("[COOP] resync: request %u, but no checkpoint written yet this map\n", seq); }
        return 0;
    }
    memcpy(*buf, s_ck[s], CK_SIZE);
    *size = CK_SIZE; *slot = (uint32_t)s;
    coop_log("[COOP] resync: the joining PC lost sync (request %u): sending checkpoint slot %ld (update tick %d)\n", seq,
             (long)s, (int)s_ck_tick[s]);
    LeaveCriticalSection(&s_ck_cs);
    return 1;
}
void h2_rs_host_sent(uint32_t seq, int ok)
{
    (void)seq;
    if (ok) InterlockedExchange(&s_rs_host_go, 1);
    InterlockedExchange(&s_rs_host_busy, 0);
}
/* joining PC, from the side link */
void h2_rs_client_got(uint8_t *buf, uint32_t size, uint32_t slot, uint32_t seq)
{
    EnterCriticalSection(&s_ck_cs);
    if (s_rs_state == RS_WANT && size == CK_SIZE) {
        free(s_rs_buf);
        s_rs_buf = buf; s_rs_size = size; s_rs_slot = slot;
        s_rs_served = s_rs_kept = s_rs_replaced = 0;
        InterlockedExchange(&s_rs_state, RS_READY);
        coop_log("[COOP] resync: got the host's checkpoint (slot %u, %u bytes, request %u, %lu ms after the desync), "
                 "layout %s\n", slot, size, seq, (unsigned long)(GetTickCount() - s_rs_since),
                 rs_layout_ok(buf) ? "recognised" : "NOT recognised");
    } else { free(buf); coop_log("[COOP] resync: checkpoint for request %u not wanted now\n", seq); }
    LeaveCriticalSection(&s_ck_cs);
}

/* the desync check failed on the joining PC: 1 = handled here (the game must not flag the desync) */
int h2_coop_resync_desync(uint32_t update)
{
    uint32_t world = MEM32(0x4DC04C);
    DWORD now = GetTickCount();
    if (!s_init || !s_on || !s_rs_on || coop_role() != 3) return 0;
    if (s_rs_adopt_seed && update && world && (int32_t)MEM32(update) > s_rs_adopt_tick + 1) {
        s_rs_adopt_seed = 0;
        coop_log("[COOP] resync: the seeds matched after resync %d; a later mismatch is a new desync\n", s_rs_count);
    }
    if (s_rs_adopt_seed && update && world && MEM32(update) == MEM32(world + 0x28)
        && MEM32(update + 0x4040) == MEM32(MEM32(0x51DF54) + 8) && MEM32(0x4F3CD8)) {
        /* the checkpoint doesn't hold the random seed, so after a resync this PC still has its own */
        s_rs_adopt_seed = 0;
        coop_log("[COOP] resync: took the host's random seed %08X (this PC had %08X) at update tick %d\n",
                 MEM32(update + 0x4044), MEM32(MEM32(0x4F3CD8)), (int)MEM32(update));
        MEM32(MEM32(0x4F3CD8)) = MEM32(update + 0x4044);
        return 1;
    }
    if (s_rs_state == RS_IDLE) {
        if (rs_recent(now) >= RS_MAX_PER_MAP) {
            coop_log("[COOP] resync: %d resyncs in a few minutes (%d on this map), leaving instead\n", s_rs_recent, s_rs_count);
            coop_notice("Co-op: the two games kept falling out of sync, so this one left.");
            s_rs_left = 1;
            return 0;
        }
        s_rs_count++;
        s_rs_recent++; s_rs_recent_t = now;
        s_rs_seq = (now & 0xFFFFFF00u) | (uint32_t)s_rs_count;
        s_rs_since = now;
        InterlockedExchange(&s_rs_state, RS_WANT);
        rs_net_request(s_rs_seq, world ? MEM32(world + 0x28) : 0);
        coop_log("[COOP] resync %d: lost sync at update tick %d, asking the host for its checkpoint (request %u)\n",
                 s_rs_count, world ? (int)MEM32(world + 0x28) : -1, s_rs_seq);
        return 1;
    }
    if (now - s_rs_since > RS_WAIT_MS) {
        coop_log("[COOP] resync: nothing after %u s (state %ld), leaving\n", RS_WAIT_MS / 1000, (long)s_rs_state);
        coop_notice("Co-op: could not get back in sync with the host. A firewall on this PC may block the game.");
        rs_drop();
        return 0;
    }
    return 1;
}

/* The game reverts from its in-memory copy of the last checkpoint when it has one, and reads the file only when
 * it doesn't (2026-12-05: the revert right after a checkpoint read nothing). That copy is byte for byte the file this
 * PC last wrote: find it in guest RAM and put the host's checkpoint into it, keeping this PC's own parts. */
static void rs_patch_memory(void)
{
    extern size_t g_xbox_total_ram;
    LONG s = s_ck_latest;
    uint32_t a, ram = g_xbox_total_ram ? (uint32_t)g_xbox_total_ram : 0x4000000u, found = 0, hits = 0;
    int layout;
    if (s < 0 || !s_ck_full[s] || !s_ck[s] || !s_rs_buf) {
        coop_log("[COOP] resync: no checkpoint of this PC's own to find in memory%s\n", "");
        return;
    }
    for (a = 0x1000; a + CK_DATA <= ram; a += 0x1000) {
        if (MEM32(a) != *(const uint32_t *)s_ck[s] || memcmp(&MEM8(a), s_ck[s], 256)) continue;
        hits++;
        if (!memcmp(&MEM8(a), s_ck[s], CK_DATA)) { found = a; break; }
    }
    if (!found) {
        coop_log("[COOP] resync: this PC's checkpoint (slot %ld) is not in memory (%u partial matches); the revert has to read the file\n",
                 (long)s, hits);
        return;
    }
    layout = rs_layout_ok(s_rs_buf);
    {
        uint8_t *d = &MEM8(found);
        uint32_t i, kept = 0, repl = 0;
        for (i = 0; i < CK_DATA; i++) {
            if (d[i] == s_rs_buf[i]) continue;
            if (layout && rs_keep_mine(i)) { kept++; continue; }
            d[i] = s_rs_buf[i]; repl++;
        }
        s_rs_kept = kept; s_rs_replaced = repl;
        if (!s_rs_mine) s_rs_mine = (uint8_t *)malloc(CK_SIZE);
        if (s_rs_mine) { memset(s_rs_mine, 0, CK_SIZE); memcpy(s_rs_mine, s_ck[s], CK_DATA); }
        coop_log("[COOP] resync: host's checkpoint put into this PC's in-memory checkpoint at %08X (%u bytes replaced, "
                 "%u of this PC's kept%s)\n", found, repl, kept, layout ? "" : "; layout not recognised, kept none");
    }
    s_rs_mem_done = 1;
    InterlockedExchange(&s_rs_state, RS_LOADED);
    rs_save_pair();
}

/* joining PC, at the host's marked revert tick: 1 = keep holding (the checkpoint isn't here yet) */
static int rs_client_hold(void)
{
    if (s_rs_state == RS_READY && !s_rs_mem_done) {
        EnterCriticalSection(&s_ck_cs);
        rs_patch_memory();
        s_rs_mem_done = 1;
        LeaveCriticalSection(&s_ck_cs);
    }
    if (s_rs_state != RS_WANT) return 0;
    if (!s_rs_said_hold) { s_rs_said_hold = 1; coop_log("[COOP] resync: the host's revert is here, waiting for its checkpoint\n"); }
    if (GetTickCount() - s_rs_since > RS_WAIT_MS) {
        coop_log("[COOP] resync: the checkpoint never came, reverting to this PC's own\n");
        rs_drop();
        return 0;
    }
    return 1;
}
/* joining PC, after the revert tick was released */
static void rs_client_after_revert(void)
{
    if (s_rs_state == RS_LOADED) {
        coop_log("[COOP] resync %d done in %lu ms: host's checkpoint loaded (%u bytes replaced, %u kept as this PC's)\n",
                 s_rs_count, (unsigned long)(GetTickCount() - s_rs_since), s_rs_replaced, s_rs_kept);
        coop_notice("Co-op: back in sync with the host (from the last checkpoint)");
        s_ring_dumped = 0; s_note_desync = 0;
        s_fxl_init = 0;   /* effect linger times start again from the loaded checkpoint */
        s_rs_adopt_seed = 1;   /* the random seed is not in the checkpoint: take the host's at the next update */
        {   /* only there: 2026-12-05 auto23 the flag stayed set and took the seed at a real desync 2,400 ticks later */
            uint32_t w = MEM32(0x4DC04C);
            s_rs_adopt_tick = w ? (int32_t)MEM32(w + 0x28) : -1;
        }
        rs_drop();
    } else if (s_rs_state == RS_READY) {
        coop_log("[COOP] resync: the revert didn't read a checkpoint file; still out of sync\n");
        rs_drop();
    }
}
/* host, once a frame outside the ticks: revert after sending */
static void rs_host_frame(void)
{
    if (!s_rs_host_go || !InterlockedExchange(&s_rs_host_go, 0)) return;
    /* the joining PC wrote its rings at the desync: write the host's for the same ticks, before the revert */
    s_ring_dumped = 0;
    coop_dump_history("resync request");
    MEM8(0x556E04) = 1; MEM8(0x556E05) = 1;   /* as the pause menu's Revert to Checkpoint (sub_002B3770) */
    MEM8(s_action_flag[1]) = 1;
    coop_log("[COOP] resync: host reverts to the checkpoint it sent\n");
    coop_notice("Co-op: back to the last checkpoint to get both games in sync again");
}

static int rs_in_progress(void) { return s_rs_on && s_rs_state != RS_IDLE; }
static int rs_can_start(void) { return s_rs_on && coop_role() == 3 && rs_recent(GetTickCount()) < RS_MAX_PER_MAP; }
int s_rs_on_now(void) { return s_rs_on; }

/* Physics memory after a revert (2026-12-05 auto43 Metropolis). The revert reloads the checkpoint's game state on
 * both PCs, and a whole-memory dump of both 3 updates later had that state byte for byte equal, but not Havok's:
 * the havok components array (0x01317000), its scratch and the Havok pool (MEM32(0x48606C), 0xF0390 bytes) are
 * rebuilt from the reloaded objects into a pool whose free lists and bump pointer still carry each PC's own history,
 * so the bodies sit at other addresses on each PC, and four globals point into it. From there the physics split
 * again within seconds every time (resyncs 2-5 at 11 s intervals, then the joining PC left). So the host copies that
 * memory at the start of the first update after its marked revert, and the joining PC, which holds that update until
 * the copy is here, puts it in at the same point. data\coop_nohksync.flag turns it off. */
#define HKS_START 0x01317000u
#define HKS_MAGIC 0x53594B48u   /* "HKYS" */
static const uint32_t s_hks_glob[4] = { 0x4860F0, 0x4860F4, 0x4880E0, 0x488124 };
typedef struct { uint32_t magic, tick, start, len, pool, glob[4]; } HksHead;
static uint8_t *s_hks_img;          /* host: the last capture (HksHead + bytes); client: the host's, when here */
static uint32_t s_hks_img_size;
static int32_t s_hks_img_tick = -1;
static int32_t s_hks_apply_tick = -1;   /* client: put the host's copy in at the start of this update tick */
static int32_t s_hks_want_tick = -1;    /* client: asked the host for this tick's copy */
static DWORD s_hks_since;
static int s_hks_off = -1;
void rs_net_request_hk(uint32_t tick);
void rs_net_cancel_hk(void);

static int hks_on(void)
{
    if (s_hks_off < 0) {
        char p[MAX_PATH];
        data_path(p, sizeof p, "coop_nohksync.flag");
        s_hks_off = GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES;
        coop_log("[COOP] physics memory copy after a revert %s\n", s_hks_off ? "off (data\\coop_nohksync.flag)" : "on");
    }
    return s_rs_on && !s_hks_off;
}
static uint32_t hks_len(uint32_t pool)
{
    if (pool < HKS_START || pool > HKS_START + 0x100000u) return 0;
    return pool + 0xF0390u - HKS_START;
}
static void hks_tick_begin(void)
{
    uint32_t world = MEM32(0x4DC04C), pool = MEM32(0x48606C), len;
    int32_t tick;
    int k;
    if (!world || !hks_on()) return;
    tick = (int32_t)MEM32(world + 0x28);
    len = hks_len(pool);
    if (coop_role() == 2 && s_hks_cap_tick >= 0 && tick >= s_hks_cap_tick) {
        uint8_t *b = len ? (uint8_t *)malloc(sizeof(HksHead) + len) : NULL;
        s_hks_cap_tick = -1;
        if (!b) { coop_log("[COOP] physics copy: nothing to capture at update %d (pool %08X)\n", (int)tick, pool); return; }
        {
            HksHead h;
            h.magic = HKS_MAGIC; h.tick = (uint32_t)tick; h.start = HKS_START; h.len = len; h.pool = pool;
            for (k = 0; k < 4; k++) h.glob[k] = MEM32(s_hks_glob[k]);
            memcpy(b, &h, sizeof h);
            memcpy(b + sizeof h, XBOX_PTR(HKS_START), len);
        }
        EnterCriticalSection(&s_ck_cs);
        free(s_hks_img);
        s_hks_img = b; s_hks_img_size = (uint32_t)sizeof(HksHead) + len; s_hks_img_tick = tick;
        LeaveCriticalSection(&s_ck_cs);
        coop_log("[COOP] physics copy: captured %u bytes at the start of update %d for the joining PC\n", len, (int)tick);
        return;
    }
    if (coop_role() == 3 && s_hks_apply_tick >= 0 && tick == s_hks_apply_tick) {
        uint8_t *b;
        s_hks_apply_tick = -1;
        EnterCriticalSection(&s_ck_cs);
        b = s_hks_img; s_hks_img = NULL; s_hks_img_tick = -1;
        LeaveCriticalSection(&s_ck_cs);
        if (b) {
            HksHead h;
            memcpy(&h, b, sizeof h);
            if (h.pool != pool || h.start != HKS_START || h.len != len || h.tick != (uint32_t)tick) {
                coop_log("[COOP] physics copy: the host's doesn't fit (pool %08X/%08X, %u/%u bytes, update %u/%d), not used\n",
                         h.pool, pool, h.len, len, h.tick, (int)tick);
            } else {
                const uint32_t *src = (const uint32_t *)(b + sizeof h), *dst = (const uint32_t *)XBOX_PTR(HKS_START);
                uint32_t i, diff = 0, gd = 0;
                for (i = 0; i < len / 4; i++) diff += src[i] != dst[i];
                memcpy(XBOX_PTR(HKS_START), b + sizeof h, len);
                for (k = 0; k < 4; k++) { gd += MEM32(s_hks_glob[k]) != h.glob[k]; MEM32(s_hks_glob[k]) = h.glob[k]; }
                coop_log("[COOP] physics copy: took the host's at the start of update %d (%u of %u words differed, %u of 4 "
                         "pointers)\n", (int)tick, diff, len / 4, gd);
            }
            free(b);
        }
    }
}
/* client, at the release of the host's revert tick: 1 = keep holding (the host's copy isn't here yet) */
static int hks_client_hold(int32_t tick)
{
    int here;
    if (!hks_on()) return 0;
    if (s_hks_want_tick != tick) {
        s_hks_want_tick = tick; s_hks_since = GetTickCount();
        rs_net_request_hk((uint32_t)tick);
        coop_log("[COOP] physics copy: asking the host for its copy at update %d\n", (int)tick);
    }
    EnterCriticalSection(&s_ck_cs);
    here = s_hks_img && s_hks_img_tick == tick;
    LeaveCriticalSection(&s_ck_cs);
    if (here) {
        coop_log("[COOP] physics copy: here after %lu ms\n", (unsigned long)(GetTickCount() - s_hks_since));
        s_hks_apply_tick = tick; s_hks_want_tick = -1;
        rs_net_cancel_hk();
        return 0;
    }
    if (GetTickCount() - s_hks_since > 8000u) {
        coop_log("[COOP] physics copy: none from the host in 8 s, going on without it\n");
        s_hks_want_tick = -1;
        rs_net_cancel_hk();
        return 0;
    }
    return 1;
}
/* host, from the side link: a copy of the capture for this tick, or 0 */
int h2_rs_host_take_hk(uint32_t tick, uint8_t **buf, uint32_t *size)
{
    int ok = 0;
    if (!s_init || !s_on || !s_rs_on || coop_role() != 2) return 0;
    EnterCriticalSection(&s_ck_cs);
    if (s_hks_img && s_hks_img_tick == (int32_t)tick && (*buf = (uint8_t *)malloc(s_hks_img_size)) != NULL) {
        memcpy(*buf, s_hks_img, s_hks_img_size);
        *size = s_hks_img_size;
        ok = 1;
    }
    LeaveCriticalSection(&s_ck_cs);
    return ok;
}
/* client, from the side link */
void h2_rs_client_got_hk(uint8_t *buf, uint32_t size, uint32_t tick)
{
    EnterCriticalSection(&s_ck_cs);
    if (s_hks_want_tick == (int32_t)tick && size >= sizeof(HksHead) && ((const HksHead *)buf)->magic == HKS_MAGIC) {
        free(s_hks_img);
        s_hks_img = buf; s_hks_img_size = size; s_hks_img_tick = (int32_t)tick;
        buf = NULL;
    }
    LeaveCriticalSection(&s_ck_cs);
    if (buf) { free(buf); coop_log("[COOP] physics copy: one for update %u arrived, not wanted now\n", tick); }
}
