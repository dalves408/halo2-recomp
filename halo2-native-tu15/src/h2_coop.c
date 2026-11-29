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
    /* Player builds (1.1.3 on, experimental): on unless settings.ini [network] systemlink_coop=0. None of the
     * development switches below (environment, flag files, the template rewrite) exist here. */
    {
        extern void halo2_settings_ini_path(char *buf, size_t n);
        halo2_settings_ini_path(p, sizeof p);
        s_on = GetPrivateProfileIntA("network", "systemlink_coop", 1, p) != 0;
        coop_log("[COOP] System Link co-op %s (settings.ini [network] systemlink_coop)\n", s_on ? "on" : "off");
        (void)e; (void)f;
        return;
    }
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
void h2_coop_sync_encode(uint32_t update)
{
    if (!s_init || !s_on || !update) return;
    if (MEM8(update + 4)) MEM32(update) |= SYNC_FLAG_BIT;
}
void h2_coop_sync_decode(uint32_t update)
{
    static int said;
    uint32_t t;
    if (!s_init || !s_on || !update) return;
    t = MEM32(update);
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
void h2_coop_tick_begin(void)
{
    TickRec *r;
    if (!s_init || !s_on || !lockstep_world()) return;
    seed_arm();
    r = &s_ring[s_ring_pos % TICK_RING];
    memset(r, 0, sizeof *r - sizeof r->rip - sizeof r->caller);
    r->tick = -1;
    r->seed0 = MEM32(MEM32(0x4F3CD8));
    s_cur = r;
    s_in_tick = 1;
}
void h2_coop_tick_end(void)
{
    if (s_cur) {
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
        coop_log("[COOP] hist update %d sim %u time %u seed %08X -> %08X writes %u\n", r->tick, r->flag, r->gtime, r->seed0,
                 r->seed1, r->nw);
        if (end - k <= 60) {
            uint32_t i;
            for (i = 0; i < r->nw && i < TICK_WRITES; i++)
                coop_log("[COOP] hist   write %u: %s (guest %08X)\n", i, host_sym(r->rip[i], nm, sizeof nm), r->caller[i]);
            if (r->nw > TICK_WRITES) coop_log("[COOP] hist   ... %u more writes\n", r->nw - TICK_WRITES);
        }
    }
    coop_log("[COOP] ==== end of tick history ====\n");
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
int h2_coop_hold_early(void)
{
    static int state;   /* 0 not seen, 1 holding, 2 released */
    static DWORD since;
    uint32_t world = MEM32(0x4DC04C);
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
    if (s_on && (type == 2 || type == 3)) coop_set_active(1, "lockstep co-op world");
    else seed_disarm();
    if (s_on || s_dump)
        coop_log("[COOP] simulation world type %u (%s)\n", type, type < 6 ? names[type] : "?");
    /* a new world (level start, restart, next level): the missed-update replay starts over */
    s_sync_n = 0; s_sync_done = 0; s_remote_active = 0; s_tick_lines = 0;
    ring_reset();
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
