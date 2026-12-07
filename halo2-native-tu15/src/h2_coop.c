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

#include "gen/recomp_types.h"

/* Co-op log: every [COOP] line goes to the game log (stderr) and, while co-op is on, also to its own file,
 * data\logs\coop-YYYYMMDD-HHMMSS.log, each line stamped with the wall clock and flushed at once, so a crash or a
 * closed window still leaves the whole story. */
/* Only while System Link co-op is in play (a co-op lobby with another PC in it, or a lockstep game): before that
 * the lines wait in memory (the last 300), and go into the file as context when co-op starts. Each co-op session
 * gets its own file; a solo, split-screen or multiplayer game ends it. */
#define COOP_PRE_LINES 300
static FILE *s_coop_file;
static int s_coop_active;
static CRITICAL_SECTION s_coop_cs;
static int s_coop_cs_ready;
static char s_pre[COOP_PRE_LINES][240];
static int s_pre_n, s_pre_head;
static void coop_data_path(char *out, size_t n, const char *name);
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
    } else {
        coop_log("[COOP] System Link co-op over (%s)\n", why);
        EnterCriticalSection(&s_coop_cs);
        s_coop_active = 0;
        if (s_coop_file) { fclose(s_coop_file); s_coop_file = NULL; }
        LeaveCriticalSection(&s_coop_cs);
    }
}

#define OPTS_SIZE 0x1118u

static int s_init, s_on, s_dump, s_dumps;
static uint8_t s_tmpl[OPTS_SIZE];
static int s_have_tmpl, s_tmpl_rewrite, s_force_client, s_hold, s_frame_gate;
static void run_deferred_start(void);
static int s_sync_n, s_sync_done, s_remote_active, s_tick_lines;
static void coop_dump_history(const char *why);
static void ring_reset(void);

/* diagnostics hooks (lobby life-cycle state changes, simulation aborts): what, two values, the guest caller */
void h2_coop_trace(const char *what, uint32_t a, uint32_t b, uint32_t ret)
{
    static int n;
    if (!s_init || !s_on) return;
    /* the events that end a co-op game: write the tick history right after (once per map) */
    if (!strncmp(what, "desync: update seed", 19) || !strncmp(what, "simulation abort", 16)) {
        coop_log("[COOP] %s: %u -> %u (called from %08X) t=%lu\n", what, a, b, ret, (unsigned long)GetTickCount());
        coop_dump_history(what);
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
    snprintf(out, n, "%sdata\\%s", exe, name);
}
static void coop_data_path(char *out, size_t n, const char *name) { data_path(out, n, name); }

static void coop_init(void)
{
    const char *e;
    char p[MAX_PATH];
    FILE *f;
    if (s_init) return;
    s_init = 1;
#ifdef H2_RELEASE
    /* Player builds: off (1.1.8). It was on in 1.1.3 to 1.1.7, as an experiment; it stays in development builds
     * (build_coop.cmd, RECOMP_COOP_SYNC). Off, every hook passes the game's own rule through: no campaign with
     * another PC, as on the Xbox. None of the development switches below exist here. */
    s_on = 0;
    coop_log("[COOP] System Link co-op is not in this build\n");
    (void)e; (void)f; (void)p;
    return;
#endif
    e = getenv("RECOMP_COOP_SYNC");  s_on = e && e[0] == '1';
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
    {
        extern void h2_server_init(void);
        h2_server_init();   /* dedicated server: idle unless data\server.ini enables it */
    }
    data_path(p, sizeof p, "coop_gate.flag");
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) s_frame_gate = 1;
    data_path(p, sizeof p, "coop_client.flag");
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) s_force_client = 1;
    if (!s_on && !s_dump) return;
    data_path(p, sizeof p, "coop_template.bin");
    f = fopen(p, "rb");
    if (f) {
        s_have_tmpl = fread(s_tmpl, 1, OPTS_SIZE, f) == OPTS_SIZE;
        fclose(f);
    }
    coop_log("[COOP] lockstep co-op %s, dump %s, campaign template %s\n", s_on ? "on" : "off",
            s_dump ? "on" : "off", s_have_tmpl ? "loaded" : "none yet (start a campaign level once)");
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

/* sub_00194ABC's co-op start check (exactly 2 players, all on this machine): with the switch on, 2 players
 * on any machines pass. Called every frame in a co-op lobby; logs only changes. */
int h2_coop_allow_players(uint32_t total, uint32_t local)
{
    static int last = -1;
    int ok;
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
#define SYNC_TICK_MASK   0x0FFFFFFFu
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
/* sub_0012E5A0 (k 0, about to restart) / sub_0012E540 (k 1, about to revert): 1 = drop the request */
int h2_coop_main_action(int k)
{
    uint32_t world = MEM32(0x4DC04C), type;
    const char *what = k ? "revert" : "restart";
    if (!s_init || !s_on || !world || k < 0 || k > 1) return 0;
    type = MEM32(world + 8);
    if (type != 2 && type != 3) return 0;
    if (s_flag_from_tick[k]) {
        s_flag_from_tick[k] = 0;
        coop_log("[COOP] %s requested by the game (both PCs), next update tick %d\n", what, (int)MEM32(world + 0x28));
        return 0;
    }
    if (type == 2) {
        s_mark_tick = (int32_t)MEM32(world + 0x28);
        s_mark_bits = k ? SYNC_REVERT_BIT : SYNC_RESTART_BIT;
        coop_log("[COOP] host: %s from the pause menu, marking update tick %d for the joining PC\n", what, (int)s_mark_tick);
        return 0;
    }
    if (s_pend_set && (s_pend_bits & (k ? SYNC_REVERT_BIT : SYNC_RESTART_BIT))) {
        s_pend_done[k] = 1;
        coop_log("[COOP] client: %s with the host before update tick %d\n", what, (int)s_pend_tick);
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
    if (!s_pend_set) {
        s_pend_set = 1;
        s_pend_done[0] = s_pend_done[1] = 0;
        if (s_pend_bits & SYNC_RESTART_BIT) MEM8(s_action_flag[0]) = 1;
        if (s_pend_bits & SYNC_REVERT_BIT) MEM8(s_action_flag[1]) = 1;
        coop_log("[COOP] client: holding update tick %d for the host's %s\n", (int)s_pend_tick,
                 (s_pend_bits & SYNC_RESTART_BIT) ? "restart" : "revert");
        return 1;
    }
    for (k = 0; k < 2; k++)
        if ((s_pend_bits & (k ? SYNC_REVERT_BIT : SYNC_RESTART_BIT)) && !s_pend_done[k]) return 1;
    coop_log("[COOP] client: update tick %d released\n", (int)s_pend_tick);
    s_pend_tick = -1; s_pend_bits = 0; s_pend_set = 0;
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
        uint32_t bits = t & (SYNC_RESTART_BIT | SYNC_REVERT_BIT);
        t &= ~(SYNC_RESTART_BIT | SYNC_REVERT_BIT);
        MEM32(update) = t;
        if (s_pend_tick != (int32_t)(t & SYNC_TICK_MASK)) {
            s_pend_tick = (int32_t)(t & SYNC_TICK_MASK); s_pend_bits = bits; s_pend_set = 0;
            coop_log("[COOP] client: the host's %s comes before update tick %d\n",
                     (bits & SYNC_RESTART_BIT) ? "restart" : "revert", (int)s_pend_tick);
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
typedef struct {
    int32_t tick;
    uint32_t flag, gtime, seed0, seed1, nw;
    uint32_t objh, acth, plyh;   /* state checksums after the tick: objects, actors, players */
    uint32_t scrh;               /* script threads + script globals */
    uint64_t rip[TICK_WRITES];
    uint32_t caller[TICK_WRITES];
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
/* Patch 28: an ai vocalization record picks its sound permutation with the second, time-seeded random seed (+4 of
 * the seed block), and the sound's length then times the actor's response, so the two PCs' actors went a tick apart
 * and the main seed split a few minutes into a level. In a lockstep world that call runs on a seed of its own that
 * starts the same on both PCs (each new world) and only that call draws from. */
#define VOICE_SEED_START 0x5EED2C0Fu
static uint32_t s_voice_seed = VOICE_SEED_START, s_voice_saved;
static int s_voice_in;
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
void h2_coop_tick_begin(void)
{
    TickRec *r;
    if (!s_init || !s_on || !lockstep_world()) return;
    tick_stack_clear();
    seed_arm();
    r = &s_ring[s_ring_pos % TICK_RING];
    memset(r, 0, sizeof *r - sizeof r->rip - sizeof r->caller);
    r->tick = -1;
    r->seed0 = MEM32(MEM32(0x4F3CD8));
    action_tick_begin();
    watch_arm();
    s_cur = r;
    s_in_tick = 1;
}
/* State checksums. The seed only shows a desync once a random draw differs, often long after the state did. So
 * after each tick every object (position, orientation, velocities), actor and player is hashed; the per-element
 * hashes of the last STATE_TICKS ticks are kept and written to coop-state-*.bin with the history dump, and
 * coop_state_diff.py names the first tick and element that differ between the two PCs. */
#define STATE_TICKS 64
#define STATE_MAX 4096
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
    r->objh = hash_pool(0x4ECBD0, 0, 0x64, 0x3C, out, &n);    /* objects: position .. angular velocity */
    r->acth = hash_pool(0x5020C8, 1, 0, 0x888, out, &n);      /* actors, whole */
    r->plyh = hash_pool(0x4F54F4, 2, 0, 0x21C, out, &n);      /* players, whole */
    r->scrh = hash_pool(0x505E5C, 3, 0, 0, out, &n) ^ hash_pool(0x505E58, 4, 0, 0, out, &n);   /* script threads, globals */
    s_state_hdr[slot].tick = r->tick;
    s_state_hdr[slot].n = n;
}
static void state_dump(void)
{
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
static void act_dump(void)
{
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
void h2_coop_tick_end(void)
{
    action_tick_end();
    if (s_cur) {
        state_hash(s_cur);
        /* every 900 updates (30 s) the state hashes go to the log at the same update on both PCs, so a drift shows
         * in the logs long before it reaches the seed */
        if (s_cur->tick > 0 && s_cur->tick % 900 == 0)
            coop_log("[COOP] state check: update %d, objects %08X, actors %08X, players %08X, seed %08X, script %08X\n",
                     (int)s_cur->tick, s_cur->objh, s_cur->acth, s_cur->plyh, MEM32(MEM32(0x4F3CD8)), s_cur->scrh);
        state_snapshot(s_cur);
        act_record(s_cur);
        s_cur->seed1 = MEM32(MEM32(0x4F3CD8));
        InterlockedIncrement(&s_ring_pos);
    }
    s_cur = NULL;
    s_in_tick = 0;
}
static void ring_reset(void) { s_ring_pos = 0; s_ring_dumped = 0; s_seed_logs = 0; }

/* write the ring to the co-op log: the last 60 ticks in full, the earlier ones as seeds only */
static void coop_dump_history(const char *why)
{
    LONG end = s_ring_pos, start = end > TICK_RING ? end - TICK_RING : 0, k;
    char nm[160];
    if (!s_init || !s_on || s_ring_dumped) return;
    s_ring_dumped = 1;
    coop_log("[COOP] ==== tick history (%s): %ld ticks recorded, showing %ld ====\n", why, (long)end, (long)(end - start));
    for (k = start; k < end; k++) {
        TickRec *r = &s_ring[k % TICK_RING];
        coop_log("[COOP] hist update %d sim %u time %u seed %08X -> %08X writes %u state %08X %08X %08X script %08X\n", r->tick, r->flag,
                 r->gtime, r->seed0, r->seed1, r->nw, r->objh, r->acth, r->plyh, r->scrh);
        if (end - k <= 60) {
            uint32_t i;
            for (i = 0; i < r->nw && i < TICK_WRITES; i++)
                coop_log("[COOP] hist   write %u: %s (guest %08X)\n", i, host_sym(r->rip[i], nm, sizeof nm), r->caller[i]);
            if (r->nw > TICK_WRITES) coop_log("[COOP] hist   ... %u more writes\n", r->nw - TICK_WRITES);
        }
    }
    coop_log("[COOP] ==== end of tick history ====\n");
    state_dump();
    hs_dump();
    act_dump();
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
    if (!s_init || !s_on || !world || MEM32(world + 8) != 2 || state == 2) return 0;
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
    if (s_on && (type == 2 || type == 3)) { coop_set_active(1, "lockstep co-op world"); watch_load(); watch_arm(); }
    else seed_disarm();
    if (s_on || s_dump)
        coop_log("[COOP] simulation world type %u (%s)\n", type, type < 6 ? names[type] : "?");
    /* a new world (level start, restart, next level): the missed-update replay starts over */
    s_sync_n = 0; s_sync_done = 0; s_remote_active = 0; s_tick_lines = 0;
    ring_reset();
    if (s_snap) { fclose(s_snap); s_snap = NULL; }
    s_mark_tick = -1; s_pend_tick = -1; s_pend_bits = 0; s_pend_set = 0;
    s_voice_seed = VOICE_SEED_START; s_voice_in = 0;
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
