/* h2_diag.c - what a player's problem report needs, in every build, at no cost while the game plays
 * (after Marvel vs. Capcom 2's mvc2_diag.c).
 *
 *   log file   the process the player starts copies everything it and its game and downloader processes
 *              print to <data>\logs\halo2-<date>-<time>.log and passes it on to the original stdout/stderr
 *              (a launch script's file, or RecompLauncher's pipe). The last three runs are kept, a log stops
 *              taking routine lines at 20 MB, and the Windows user name is replaced by %USERPROFILE%/%USERNAME%.
 *   [BUILD]    one line at start: version, symbol-file id, Windows, CPU, GPU, memory.
 *   [VIDEO]    the video settings in effect: once when the game is up, when the F1 menu or F11 changes one,
 *              and in every freeze or crash report.
 *   [FREEZE]   no new game frame for 10 s while no menu is open: every thread's call stack as module+offset; again 20 s
 *              later; a line when frames move again. scripts/symbolize_log.py names the offsets with the
 *              release's kept .pdb (out\symbols\<version>); generated functions are named after their guest
 *              address (sub_XXXXXXXX), so a stack is the game's own call chain.
 *   [CRASH]    a fatal exception nothing handled: code, where, call stack.
 *
 * Thread stacks are taken by suspending one thread at a time and unwinding with RtlVirtualUnwind (no heap, no
 * dbghelp while it is suspended). Output goes through WriteFile, never the C runtime's stream lock, which a stuck
 * thread may hold. */
#include <windows.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef H2_LINUX_SERVER
#include <io.h>
#include <tlhelp32.h>
#endif

#include "h2_layout.h"
#include "settings.h"
#include "version.h"

extern volatile LONG g_gpu_present_count;      /* toolkit gpu_present.c */
extern volatile LONG g_gpu_new_frame_count;    /* the same, new frames from the game only (no repeats) */
extern int halo2_overlay_active(void);

#define LOG_KEEP 3
#define LOG_CAP  (20u << 20)
#define MAX_FRAMES 24
#define FREEZE_SECS 10

#ifdef H2_LINUX_SERVER
/* ---- the Linux dedicated server's log: stdout and stderr go through a pipe to data/logs/halo2-<date>.log; the
 * terminal (docker logs) gets the server's own lines and the network, crash and error ones ---- */
#include <signal.h>
#include <execinfo.h>
#ifdef __ANDROID__
#pragma weak backtrace              /* Android 13 on; the app runs from Android 11 */
#pragma weak backtrace_symbols
#endif
static int s_log_fd = -1, s_orig_fd = -1, s_pipe_rd = -1;
static unsigned long long s_file_bytes;
static int s_capped;
static void (*volatile s_server_tee)(const char *line, size_t n);
void h2_diag_server_mode(void (*net_line)(const char *line, size_t n)) { s_server_tee = net_line; }
static int has_key(const char *s, size_t n, const char *const *keys, size_t nk, size_t within)
{
    size_t i, k;
    for (i = 0; i < nk; i++)
        for (k = 0; k + strlen(keys[i]) <= n && k < within; k++)
            if (!memcmp(s + k, keys[i], strlen(keys[i]))) return 1;
    return 0;
}
static int important(const char *s, size_t n)
{
    static const char *const keys[] = { "[CRASH]", "[FREEZE]", "[BUILD]", "ERROR", "[FATAL]", "[LOG]", "[GAME]", "[NVNET]", "[SERVER]" };
    return has_key(s, n, keys, sizeof keys / sizeof keys[0], n);
}
static int server_line(const char *s, size_t n)
{
    static const char *const keys[] = { "[NVNET]", "[NAT]", "[CRASH]", "[FREEZE]", "[FATAL]" };
    return has_key(s, n, keys, sizeof keys / sizeof keys[0], 16);
}
/* The Linux game in a terminal: only what went wrong is shown there, the rest is in the log file (issue #100). With
 * --verbose (H2_VERBOSE=1), or when the output goes to a file or a pipe (RecompLauncher, tests), all of it. */
static int s_quiet;
static int trouble_line(const char *s, size_t n)
{
    static const char *const keys[] = { "[CRASH]", "[FATAL]", "[FREEZE]" };
    return has_key(s, n, keys, sizeof keys / sizeof keys[0], 16);
}
static int terminal_line(const char *s, size_t n)
{
    static const char *const keys[] = { "[SERVER]", "[CRASH]", "[FATAL]", "[BUILD]", "ERROR" };
    return has_key(s, n, keys, sizeof keys / sizeof keys[0], 24);
}
static void emit(const char *line, size_t n)
{
    if (s_server_tee && server_line(line, n)) s_server_tee(line, n);
    if (s_orig_fd >= 0 && (s_server_tee ? terminal_line(line, n) : !s_quiet || trouble_line(line, n))) { ssize_t r = write(s_orig_fd, line, n); (void)r; }
    if (s_log_fd < 0) return;
    if (s_file_bytes > LOG_CAP && !important(line, n)) {
        if (!s_capped) {
            static const char note[] = "[LOG] this log reached 20 MB: from here on only reports and errors are kept\n";
            ssize_t r = write(s_log_fd, note, sizeof note - 1); (void)r;
            s_capped = 1;
        }
        return;
    }
    if (write(s_log_fd, line, n) > 0) s_file_bytes += n;
}
static void put(const char *s) { emit(s, strlen(s)); }
static void putf(const char *fmt, ...)
{
    char b[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    put(b);
}
static DWORD WINAPI tee_thread(LPVOID p)
{
    static char buf[65536], line[8192];
    size_t ln = 0;
    (void)p;
    for (;;) {
        ssize_t got = read(s_pipe_rd, buf, sizeof buf), i;
        if (got <= 0) { if (got < 0 && errno == EINTR) continue; break; }
        for (i = 0; i < got; i++) {
            line[ln++] = buf[i];
            if (buf[i] == '\n' || ln == sizeof line) { emit(line, ln); ln = 0; }
        }
    }
    return 0;
}
static int by_name(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }
static void prune_logs(const char *dir)
{
    static char names[64][MAX_PATH];
    char pat[MAX_PATH], path[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int n = 0, i;
    snprintf(pat, sizeof pat, "%s\\halo2-*.log", dir);
    if ((h = FindFirstFileA(pat, &fd)) == INVALID_HANDLE_VALUE) return;
    do { if (n < 64) snprintf(names[n++], MAX_PATH, "%s", fd.cFileName); } while (FindNextFileA(h, &fd));
    FindClose(h);
    qsort(names, n, MAX_PATH, by_name);
    for (i = 0; i < n - (LOG_KEEP - 1); i++) {
        snprintf(path, sizeof path, "%s\\%s", dir, names[i]);
        DeleteFileA(path);
    }
}
static void build_line(void)
{
    char cpu[128] = "?", os[128] = "Linux", line[256];
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (f) {
        while (fgets(line, sizeof line, f))
            if (!strncmp(line, "model name", 10) && strchr(line, ':')) {
                snprintf(cpu, sizeof cpu, "%s", strchr(line, ':') + 2);
                cpu[strcspn(cpu, "\n")] = 0;
                break;
            }
        fclose(f);
    }
    if ((f = fopen("/etc/os-release", "r")) != NULL) {
        while (fgets(line, sizeof line, f))
            if (!strncmp(line, "PRETTY_NAME=", 12)) {
                snprintf(os, sizeof os, "%s", line + 12);
                os[strcspn(os, "\n")] = 0;
                if (os[0] == '"') { memmove(os, os + 1, strlen(os)); os[strcspn(os, "\"")] = 0; }
                break;
            }
        fclose(f);
    }
#ifdef H2_LINUX_GAME
    putf("[BUILD] Halo 2 Recomp (Linux game) %s | %s | %s, %ld logical CPUs\n", H2N_VERSION, os, cpu, sysconf(_SC_NPROCESSORS_ONLN));
#else
    putf("[BUILD] h2server (Linux dedicated server) | %s | %s, %ld logical CPUs\n", os, cpu, sysconf(_SC_NPROCESSORS_ONLN));
#endif
}
void h2_diag_video(const char *why) { (void)why; }
static void crash_signal(int sig, siginfo_t *si, void *uc)
{
    void *pcs[MAX_FRAMES];
    char b[160];
    int n, i;
    (void)uc;
    n = snprintf(b, sizeof b, "[CRASH] signal %d at address %p\n", sig, si ? si->si_addr : NULL);
    emit(b, (size_t)n);
#ifdef __ANDROID__
    n = backtrace && backtrace_symbols ? backtrace(pcs, MAX_FRAMES) : 0;
#else
    n = backtrace(pcs, MAX_FRAMES);
#endif
    for (i = 0; i < n; i++) {
        char **nm = backtrace_symbols(pcs + i, 1);
        int k = snprintf(b, sizeof b, "[CRASH]   %s\n", nm ? nm[0] : "?");
        emit(b, (size_t)k);
        free(nm);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}
void h2_diag_start_log(void)
{
    char root[MAX_PATH], dir[MAX_PATH], path[MAX_PATH];
    SYSTEMTIME st;
    int pfd[2];
    struct sigaction sa;
    halo2_install_root(root, sizeof root);
    h2_data_path(root, "", dir, sizeof dir);
    CreateDirectoryA(dir, NULL);
    h2_data_path(root, "logs", dir, sizeof dir);
    CreateDirectoryA(dir, NULL);
    prune_logs(dir);
    GetLocalTime(&st);
    snprintf(path, sizeof path, "%s/halo2-%04d%02d%02d-%02d%02d%02d.log", dir, st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    { int i; for (i = 0; path[i]; i++) if (path[i] == '\\') path[i] = '/'; }
    s_log_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    s_orig_fd = dup(2);         /* also the Linux game's language restart (app_linux.c restart_exec) */
#if defined(H2_LINUX_GAME) && !defined(__ANDROID__)
    s_quiet = s_orig_fd >= 0 && isatty(s_orig_fd) && !(getenv("H2_VERBOSE") && getenv("H2_VERBOSE")[0] == '1');
    if (s_quiet) {
        char hello[MAX_PATH + 160];
        int hn = snprintf(hello, sizeof hello, "Halo 2 Recomp %s. The log is in %s (--verbose shows it here).\n",
                          H2N_VERSION, path);
        if (hn > 0) { ssize_t r = write(s_orig_fd, hello, (size_t)hn < sizeof hello ? (size_t)hn : sizeof hello - 1); (void)r; }
    }
#endif
    if (pipe(pfd) == 0) {
        s_pipe_rd = pfd[0];
        dup2(pfd[1], 1);
        dup2(pfd[1], 2);
        close(pfd[1]);
        setvbuf(stdout, NULL, _IOLBF, 0);
        CloseHandle(CreateThread(NULL, 0, tee_thread, NULL, 0, NULL));
    }
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    build_line();
}
/* the stderr the program was started with (before the log's pipe), -1 when there is none */
int h2_diag_orig_fd(void) { return s_orig_fd; }
#else

static void put(const char *s) { DWORD n; WriteFile(GetStdHandle(STD_ERROR_HANDLE), s, (DWORD)strlen(s), &n, NULL); }

static void putf(const char *fmt, ...)
{
    char line[1024];
    va_list a;
    va_start(a, fmt);
    vsnprintf(line, sizeof line, fmt, a);
    va_end(a);
    put(line);
}

/* ---- where an address is ------------------------------------------------------------------------------------ */
static void where(const void *addr, char *out, size_t n)
{
    HMODULE mod = NULL;
    char path[MAX_PATH], *name;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)addr, &mod) || !GetModuleFileNameA(mod, path, sizeof path)) {
        snprintf(out, n, "0x%llX", (unsigned long long)(uintptr_t)addr);
        return;
    }
    name = strrchr(path, '\\');
    name = name ? name + 1 : path;
    if (strchr(name, '.')) *strrchr(name, '.') = 0;
    snprintf(out, n, "%s+0x%llX", name, (unsigned long long)((uintptr_t)addr - (uintptr_t)mod));
}

static int unwind(CONTEXT *ctx, DWORD64 *pcs, int max)
{
    int d = 0;
    while (d < max && ctx->Rip) {
        DWORD64 base = 0;
        PRUNTIME_FUNCTION f;
        pcs[d++] = ctx->Rip;
        f = RtlLookupFunctionEntry(ctx->Rip, &base, NULL);
        if (!f) {
            __try { ctx->Rip = *(const DWORD64 *)ctx->Rsp; } __except (EXCEPTION_EXECUTE_HANDLER) { break; }
            ctx->Rsp += 8;
        } else {
            PVOID hd = NULL;
            DWORD64 ef = 0;
            __try { RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx->Rip, f, ctx, &hd, &ef, NULL); }
            __except (EXCEPTION_EXECUTE_HANDLER) { break; }
        }
    }
    return d;
}

static void put_stack(const char *tag, DWORD tid, const DWORD64 *pcs, int n)
{
    char line[4096], w[200];
    int len = snprintf(line, sizeof line, "%s thread %lu:", tag, (unsigned long)tid), i;
    for (i = 0; i < n && len < (int)sizeof line - 220; i++) {
        where((const void *)(uintptr_t)pcs[i], w, sizeof w);
        len += snprintf(line + len, sizeof line - len, "%s %s", i ? " <" : "", w);
    }
    snprintf(line + len, sizeof line - len, "\n");
    put(line);
}

/* ---- the log file ------------------------------------------------------------------------------------------- */
static HANDLE s_file = INVALID_HANDLE_VALUE, s_orig, s_rd, s_wr;
static DWORD s_tee_tid;
static volatile LONG s_tee_busy;
static unsigned long long s_file_bytes;
static int s_capped;
static char s_profile[MAX_PATH], s_user[128];
static size_t s_profile_len, s_user_len;

static int important(const char *s, size_t n)
{
    static const char *const keys[] = { "[CRASH]", "[FREEZE]", "[BUILD]", "ERROR", "[FATAL]", "[LOG]", "[VIDEO]", "[RTLOG]", "[GAME]", "[TRACE]", "[PADTRACE]", "[NVNET]" };
    size_t i, k;
    for (i = 0; i < sizeof keys / sizeof keys[0]; i++)
        for (k = 0; k + strlen(keys[i]) <= n; k++)
            if (!memcmp(s + k, keys[i], strlen(keys[i]))) return 1;
    return 0;
}

static size_t scrub(const char *in, size_t n, char *out, size_t cap)
{
    size_t i = 0, o = 0;
    while (i < n && o + 16 < cap) {
        if (s_profile_len && i + s_profile_len <= n && !_strnicmp(in + i, s_profile, s_profile_len)) {
            memcpy(out + o, "%USERPROFILE%", 13); o += 13; i += s_profile_len; continue;
        }
        if (s_user_len && (in[i] == '\\' || in[i] == '/') && i + 1 + s_user_len < n &&
            !_strnicmp(in + i + 1, s_user, s_user_len) && (in[i + 1 + s_user_len] == '\\' || in[i + 1 + s_user_len] == '/')) {
            out[o++] = in[i];
            memcpy(out + o, "%USERNAME%", 10); o += 10; i += 1 + s_user_len; continue;
        }
        out[o++] = in[i++];
    }
    return o;
}

/* A dedicated server (h2_server.c): no terminal echo; its network and crash lines also go to its own log, which the
 * tray console shows. */
static void (*volatile s_server_tee)(const char *line, size_t n);
void h2_diag_server_mode(void (*net_line)(const char *line, size_t n)) { s_server_tee = net_line; }
static int server_line(const char *s, size_t n)
{
    static const char *const keys[] = { "[NVNET]", "[NAT]", "[CRASH]", "[FREEZE]", "[FATAL]" };
    size_t i, k;
    for (i = 0; i < sizeof keys / sizeof keys[0]; i++)
        for (k = 0; k + strlen(keys[i]) <= n && k < 16; k++)
            if (!memcmp(s + k, keys[i], strlen(keys[i]))) return 1;
    return 0;
}

static void emit(const char *line, size_t n)
{
    static char clean[8192 + 64];
    DWORD w;
    size_t m = scrub(line, n, clean, sizeof clean);
    if (s_server_tee) {
        if (server_line(clean, m)) s_server_tee(clean, m);
    } else if (s_orig && !WriteFile(s_orig, clean, (DWORD)m, &w, NULL))
        s_orig = NULL;
    if (s_file == INVALID_HANDLE_VALUE)
        return;
    if (s_file_bytes > LOG_CAP && !important(clean, m)) {
        if (!s_capped) {
            static const char note[] = "[LOG] this log reached 20 MB: from here on only reports and errors are kept\n";
            s_capped = 1;
            WriteFile(s_file, note, sizeof note - 1, &w, NULL);
        }
        return;
    }
    if (WriteFile(s_file, clean, (DWORD)m, &w, NULL))
        s_file_bytes += w;
}

static DWORD WINAPI tee_thread(LPVOID p)
{
    static char buf[65536], line[8192];
    size_t ln = 0;
    DWORD idle = 0;
    (void)p;
    for (;;) {
        DWORD avail = 0, got = 0, i;
        if (!PeekNamedPipe(s_rd, NULL, 0, NULL, &avail, NULL))
            return 0;
        if (!avail) {
            if (ln && ++idle >= 10) { emit(line, ln); ln = 0; }
            if (!ln) InterlockedExchange(&s_tee_busy, 0);
            Sleep(20);
            continue;
        }
        idle = 0;
        InterlockedExchange(&s_tee_busy, 1);
        if (!ReadFile(s_rd, buf, avail < sizeof buf ? avail : sizeof buf, &got, NULL))
            return 0;
        for (i = 0; i < got; i++) {
            line[ln++] = buf[i];
            if (buf[i] == '\n' || ln == sizeof line) { emit(line, ln); ln = 0; }
        }
    }
}

static int by_name(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

static void prune_logs(const char *dir)
{
    static char names[64][MAX_PATH];
    char pat[MAX_PATH], path[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int n = 0, i;
    snprintf(pat, sizeof pat, "%s\\halo2-*.log", dir);
    if ((h = FindFirstFileA(pat, &fd)) == INVALID_HANDLE_VALUE)
        return;
    do {
        if (n < 64) snprintf(names[n++], MAX_PATH, "%s", fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    qsort(names, n, MAX_PATH, by_name);
    for (i = 0; i < n - (LOG_KEEP - 1); i++) {
        snprintf(path, sizeof path, "%s\\%s", dir, names[i]);
        DeleteFileA(path);
    }
}

static void flush_log(void)
{
    int i;
    fflush(stdout);
    fflush(stderr);
    if (!s_rd) return;
    for (i = 0; i < 100; i++) {
        DWORD avail = 0;
        if (!PeekNamedPipe(s_rd, NULL, 0, NULL, &avail, NULL) || (!avail && !s_tee_busy))
            break;
        Sleep(10);
    }
    if (s_file != INVALID_HANDLE_VALUE)
        FlushFileBuffers(s_file);
}

/* ---- [BUILD] ------------------------------------------------------------------------------------------------ */
static void build_line(void)
{
    char ver[32] = "dev", pdb[64] = "none", cpu[96] = "?", gpu[128] = "?", os[64] = "?", disp[16] = "", exe[MAX_PATH];
    const char *name;
    BYTE *base = (BYTE *)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    MEMORYSTATUSEX ms;
    DISPLAY_DEVICEA dev;
    HRSRC r;
    DWORD i, sz;

    if ((r = FindResourceA(NULL, MAKEINTRESOURCEA(1), RT_VERSION)) != NULL) {
        const BYTE *v = (const BYTE *)LockResource(LoadResource(NULL, r));
        DWORD n = SizeofResource(NULL, r), k;
        for (k = 0; v && k + 52 <= n; k += 4)
            if (*(const DWORD *)(v + k) == 0xFEEF04BDu) {
                const VS_FIXEDFILEINFO *f = (const VS_FIXEDFILEINFO *)(v + k);
                snprintf(ver, sizeof ver, "%u.%u.%u", HIWORD(f->dwFileVersionMS), LOWORD(f->dwFileVersionMS),
                         HIWORD(f->dwFileVersionLS));
                break;
            }
    }
    for (i = 0; dd.VirtualAddress && i < dd.Size / sizeof(IMAGE_DEBUG_DIRECTORY); i++) {
        const IMAGE_DEBUG_DIRECTORY *d = (const IMAGE_DEBUG_DIRECTORY *)(base + dd.VirtualAddress) + i;
        if (d->Type == IMAGE_DEBUG_TYPE_CODEVIEW && d->AddressOfRawData) {
            const BYTE *cv = base + d->AddressOfRawData;
            if (*(const DWORD *)cv == 0x53445352u) {
                const GUID *g = (const GUID *)(cv + 4);
                snprintf(pdb, sizeof pdb, "%08lX%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X%lX", g->Data1, g->Data2,
                         g->Data3, g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5],
                         g->Data4[6], g->Data4[7], *(const DWORD *)(cv + 20));
            }
        }
    }
    { HKEY k;
      if (!RegOpenKeyExA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_READ, &k)) {
          sz = sizeof cpu; RegQueryValueExA(k, "ProcessorNameString", NULL, NULL, (BYTE *)cpu, &sz); RegCloseKey(k);
          for (sz = (DWORD)strlen(cpu); sz && cpu[sz - 1] == ' '; ) cpu[--sz] = 0; }
      if (!RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", 0, KEY_READ, &k)) {
          char build[16] = "?", pn[64] = "Windows"; DWORD ubr = 0;
          sz = sizeof build; RegQueryValueExA(k, "CurrentBuild", NULL, NULL, (BYTE *)build, &sz);
          sz = sizeof pn; RegQueryValueExA(k, "ProductName", NULL, NULL, (BYTE *)pn, &sz);
          sz = sizeof disp; RegQueryValueExA(k, "DisplayVersion", NULL, NULL, (BYTE *)disp, &sz);
          sz = sizeof ubr; RegQueryValueExA(k, "UBR", NULL, NULL, (BYTE *)&ubr, &sz);
          if (atoi(build) >= 22000 && !strncmp(pn, "Windows 10", 10)) pn[9] = '1';
          snprintf(os, sizeof os, "%s %s (%s.%lu)", pn, disp, build, (unsigned long)ubr);
          RegCloseKey(k); } }
    memset(&dev, 0, sizeof dev);
    dev.cb = sizeof dev;
    for (i = 0; EnumDisplayDevicesA(NULL, i, &dev, 0); i++)
        if (dev.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) { snprintf(gpu, sizeof gpu, "%s", dev.DeviceString); break; }
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    GetModuleFileNameA(NULL, exe, sizeof exe);
    name = strrchr(exe, '\\') ? strrchr(exe, '\\') + 1 : exe;
    { SYSTEM_INFO si; GetSystemInfo(&si);
      putf("[BUILD] %s %s, symbols %s | %s | %s, %lu logical CPUs | display %s | %llu GB\n", name, ver, pdb, os, cpu,
           (unsigned long)si.dwNumberOfProcessors, gpu, (unsigned long long)((ms.ullTotalPhys + (1ull << 29)) >> 30)); }
}

/* ---- [VIDEO] ------------------------------------------------------------------------------------------------ */
void h2_diag_video(const char *why)
{
    static const char *const wide[4] = { "off", "auto", "16:9", "16:10" };
    Halo2Settings s;
    SYSTEMTIME st;
    DEVMODEA dm;
    memset(&s, 0, sizeof s);
    halo2_settings_load(&s);
    memset(&dm, 0, sizeof dm);
    dm.dmSize = sizeof dm;
    EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm);
    GetLocalTime(&st);
    putf("[VIDEO] %02d:%02d:%02d %s: scale %s, fullscreen %d, vsync %d, anisotropy %dx, anti-aliasing %s, "
         "widescreen %s, mouse aim %d | display %lux%lu at %lu Hz\n",
         st.wHour, st.wMinute, st.wSecond, why, halo2_scale_name(s.resolution_scale), s.fullscreen, s.vsync, s.anisotropy, s.aa ? "SMAA" : "off",
         wide[s.widescreen & 3], s.mouse_aim, dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency);
}

/* ---- [FREEZE] ----------------------------------------------------------------------------------------------- */
static ULONGLONG s_t0;
static DWORD s_watch_tid;

static void dump_threads(void)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te;
    DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    BOOL ok;
    if (snap == INVALID_HANDLE_VALUE) return;
    te.dwSize = sizeof te;
    for (ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        DWORD64 pcs[MAX_FRAMES];
        CONTEXT ctx;
        HANDLE th;
        int n = 0;
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me || te.th32ThreadID == s_tee_tid) continue;
        th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!th) continue;
        if (SuspendThread(th) != (DWORD)-1) {
            memset(&ctx, 0, sizeof ctx);
            ctx.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(th, &ctx))
                n = unwind(&ctx, pcs, MAX_FRAMES);
            ResumeThread(th);
        }
        CloseHandle(th);
        if (n) put_stack("[FREEZE]", te.th32ThreadID, pcs, n);
    }
    CloseHandle(snap);
}

static void freeze_report(unsigned secs, LONG frames)
{
    putf("[FREEZE] no new game frame for %u s (game frames so far %ld, presents %ld, %lu s since start)\n", secs,
         (long)frames, (long)g_gpu_present_count,
         (unsigned long)((GetTickCount64() - s_t0) / 1000));
    build_line();
    h2_diag_video("at the freeze");
    dump_threads();
    put("[FREEZE] end of report\n");
    flush_log();
}

/* Counted on the game's own frames, not on presents: while the game thread is stuck the window loop keeps showing
 * the last frame at 60 Hz, and counting those presents (until 1.2.0) the watch never saw a hang -- issue #21 / report
 * 179959, the white fade after the Gravemind cutscene: 0 game frames, the game thread at 100%, and no [FREEZE]
 * report. A long level load also stops the game's frames for a while: it gets a report too, and a "moving again"
 * line when the loading screen goes on. */
static DWORD WINAPI watch_thread(LPVOID p)
{
    LONG last = g_gpu_new_frame_count;
    unsigned still = 0, reports = 0, total = 0;
    int video_logged = 0;
    (void)p;
    for (;;) {
        LONG now;
        Sleep(1000);
        now = g_gpu_new_frame_count;
        if (now && !video_logged) { h2_diag_video("start"); video_logged = 1; }
        if (now != last || now == 0 || halo2_overlay_active()) {
            if (reports && now != last) putf("[FREEZE] frames are moving again after %u s\n", still);
            last = now; still = 0; reports = 0;
            continue;
        }
        still++;
        if ((still == FREEZE_SECS || still == FREEZE_SECS + 20) && total < 6) {
            freeze_report(still, now);
            reports++; total++;
        }
    }
}

/* ---- [CRASH] ------------------------------------------------------------------------------------------------ */
static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep)
{
    static volatile LONG once;
    DWORD64 pcs[MAX_FRAMES];
    CONTEXT ctx;
    char w[200];
    int n;
    if (InterlockedExchange(&once, 1))
        return EXCEPTION_CONTINUE_SEARCH;
    where(ep->ExceptionRecord->ExceptionAddress, w, sizeof w);
    putf("[CRASH] unhandled exception 0x%08lX at %s\n", (unsigned long)ep->ExceptionRecord->ExceptionCode, w);
    ctx = *ep->ContextRecord;
    n = unwind(&ctx, pcs, MAX_FRAMES);
    put_stack("[CRASH]", GetCurrentThreadId(), pcs, n);
    build_line();
    h2_diag_video("at the crash");
    flush_log();
    return EXCEPTION_CONTINUE_SEARCH;
}

/* 1 when the log's lines also reach the terminal this process was started from (the server's -cli first start
 * prints its setup lines itself only when they would not, h2_first_setup.c) */
int h2_diag_tees(void) { return s_orig != NULL; }

/* The process the player starts takes the log (its game and downloader processes inherit the pipe); every
 * process gets the crash report, and the game process the freeze watch. */
void h2_diag_start_log(void)
{
    char root[MAX_PATH], dir[MAX_PATH], path[MAX_PATH];
    SYSTEMTIME st;
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    int fd;

    s_t0 = GetTickCount64();
    SetUnhandledExceptionFilter(crash_filter);
    if (getenv("H2_FRAME_HWND")) {           /* a game or downloader process: the log is the frame's */
#ifndef H2_DOWNLOADER
        CloseHandle(CreateThread(NULL, 0, watch_thread, NULL, 0, &s_watch_tid));
#endif
        build_line();
        return;
    }
    if (!GetEnvironmentVariableA("USERPROFILE", s_profile, sizeof s_profile)) s_profile[0] = 0;
    if (!GetEnvironmentVariableA("USERNAME", s_user, sizeof s_user)) s_user[0] = 0;
    s_profile_len = strlen(s_profile);
    s_user_len = strlen(s_user);
    if (s_profile_len < 4) s_profile_len = 0;
    if (s_user_len < 2) s_user_len = 0;

    halo2_install_root(root, sizeof root);
    h2_data_path(root, "", dir, sizeof dir);
    CreateDirectoryA(dir, NULL);
    h2_data_path(root, "logs", dir, sizeof dir);
    CreateDirectoryA(dir, NULL);
    prune_logs(dir);
    GetLocalTime(&st);
    snprintf(path, sizeof path, "%s\\halo2-%04d%02d%02d-%02d%02d%02d.log", dir, st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    s_file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, NULL);

    s_orig = GetStdHandle(STD_ERROR_HANDLE);
    if (s_orig == INVALID_HANDLE_VALUE || !s_orig || GetFileType(s_orig) == FILE_TYPE_UNKNOWN)
        s_orig = GetStdHandle(STD_OUTPUT_HANDLE);
    if (s_orig == INVALID_HANDLE_VALUE || !s_orig || GetFileType(s_orig) == FILE_TYPE_UNKNOWN)
        s_orig = NULL;
    if (s_orig && !DuplicateHandle(GetCurrentProcess(), s_orig, GetCurrentProcess(), &s_orig, 0, FALSE,
                                   DUPLICATE_SAME_ACCESS))
        s_orig = NULL;
    /* The write end is inheritable: the game and downloader processes write into the same log. */
    if (!CreatePipe(&s_rd, &s_wr, &sa, 1 << 20)) { build_line(); return; }
    SetHandleInformation(s_rd, HANDLE_FLAG_INHERIT, 0);
    if (_fileno(stdout) < 0) freopen("NUL", "w", stdout);
    if (_fileno(stderr) < 0) freopen("NUL", "w", stderr);
    fd = _open_osfhandle((intptr_t)s_wr, _O_WRONLY | _O_BINARY);
    if (fd >= 0) {
        _dup2(fd, _fileno(stdout));
        _dup2(fd, _fileno(stderr));
    }
    SetStdHandle(STD_OUTPUT_HANDLE, s_wr);
    SetStdHandle(STD_ERROR_HANDLE, s_wr);
    CloseHandle(CreateThread(NULL, 0, tee_thread, NULL, 0, &s_tee_tid));
    atexit(flush_log);
    build_line();
}
#endif /* !H2_LINUX_SERVER */

/* [GAME] the game's own state, read once a second from the frame loop and printed only when it changes, so a
 * report shows what the game thought was happening (issue #6: a lobby with 0 players and nothing in the log).
 * A few guest reads a second; nothing when nothing changes. Found 2026-11-28 by comparing memory snapshots of
 * Split Screen lobbies with 1 and 2 players (TU 1.5 addresses):
 *   0x56B000      local players who have picked a profile (count; 0x44-byte entries follow)
 *   0x53E0A0      the party: count, then a bitmask of occupied slots, then 16 slots of 0x13C bytes from 0x53E0A8:
 *                 +0 the player's controller on their console, +0x18 profile name (UTF-16). A slot that leaves
 *                 keeps its old name, so only slots in the bitmask count. The block sits inside the network
 *                 session data sub_0006E830 sets up (pointer 0x515F44 = 0x53CF88).
 *   0x47C610      the loaded scenario's path (mainmenu in the menus): a new one is a map loading, a match or
 *                 mission starting; back to mainmenu is the end of one
 *   0x541C98      the map picked in the lobby
 *   sub_00236071  the base constructor of every menu screen; its first argument is the screen's id (patch 15
 *                 in analysis/apply-gen-patches.py calls h2_diag_screen at its entry)
 * The log is often posted publicly: it says "Default" or "saved profile", never the name, and never the slot's
 * machine id (the console's MAC address). */
#include "gen/recomp_types.h"

#define GAME_LOCAL      0x56B000u
#define GAME_SESSION    0x515F44u      /* holds 0x53CF88 once the session data is set up */
#define GAME_PARTY      0x53E0A0u
#define GAME_SLOT0      0x53E0A8u
#define GAME_SLOT_SIZE  0x13Cu
#define GAME_SLOTS      16
#define GAME_SCENARIO   0x47C610u
#define GAME_LOBBY_MAP  0x541C98u
#define GAME_SCREEN_CAP 2000           /* screen lines in one run: a loop that rebuilds screens can't fill the log */

static uint32_t gread32(uint32_t va) { return *(volatile uint32_t *)XBOX_PTR(va); }

#ifdef H2_ISSUE6_TRACE
static void trace_cut(const char *why);
#else
#define trace_cut(why) ((void)0)
#endif

static void game_state(void)
{
    static uint32_t last_local = 0xFFFFFFFFu, last_count = 0xFFFFFFFFu, last_mask = 0xFFFFFFFFu;
    uint32_t local = gread32(GAME_LOCAL), count, mask;
    char line[512];
    int n, k, first = 1;

    if (gread32(GAME_SESSION) != 0x53CF88u)
        return;                                         /* not set up yet */
    count = gread32(GAME_PARTY);
    mask = gread32(GAME_PARTY + 4);
    if (local > 4 || count > GAME_SLOTS)
        return;                                         /* not what this layout expects: say nothing */
    if (local == last_local && count == last_count && mask == last_mask)
        return;
    last_local = local; last_count = count; last_mask = mask;
    n = snprintf(line, sizeof line, "[GAME] local players with a profile %u; party %u", local, count);
    for (k = 0; k < GAME_SLOTS && n < (int)sizeof line - 64; k++) {
        uint32_t slot = GAME_SLOT0 + (uint32_t)k * GAME_SLOT_SIZE;
        const uint16_t *name;
        int is_default;
        if (!(mask & (1u << k)))
            continue;
        name = (const uint16_t *)XBOX_PTR(slot + 0x18);
        is_default = name[0] == 'D' && name[1] == 'e' && name[2] == 'f' && name[3] == 'a' && name[4] == 'u' &&
                     name[5] == 'l' && name[6] == 't' && name[7] == 0;
        n += snprintf(line + n, sizeof line - n, "%s slot %d: controller %u, %s", first ? ";" : ",", k + 1, (unsigned)(*(volatile uint8_t *)XBOX_PTR(slot) + 1u),
                      name[0] == 0 ? "no profile" : is_default ? "Default" : "saved profile");
        first = 0;
    }
    if (n < (int)sizeof line - 2) { line[n++] = '\n'; line[n] = 0; }
    put(line);
    trace_cut("party");
}

/* A path the game keeps as a C string, if it looks like one (printable, ends within the buffer). */
static int game_path(uint32_t va, char *out, size_t cap)
{
    const char *p = (const char *)XBOX_PTR(va);
    size_t i;
    for (i = 0; i + 1 < cap; i++) {
        char c = p[i];
        if (c == 0) { out[i] = 0; return i > 0; }
        if (c < 0x20 || c > 0x7E) return 0;
        out[i] = c;
    }
    return 0;
}

/* 1 while a map other than the main menu is loaded (a match, a mission, their loading screen); 0 in the menus
 * and before the first map. The Vulkan renderer's automatic resolution step keeps a size for each. */
int h2_game_in_map(void)
{
    char cur[128];
#ifdef H2_DOWNLOADER
    return 0;           /* the content downloader: other code at the game's addresses */
#endif
    return game_path(GAME_SCENARIO, cur, sizeof cur) && !strstr(cur, "mainmenu");
}

static void game_maps(void)
{
    static char last_map[128], last_lobby[128];
    char cur[128], line[192];
    if (game_path(GAME_SCENARIO, cur, sizeof cur) && strcmp(cur, last_map) != 0) {
        snprintf(line, sizeof line, "[GAME] map %s\n", cur);
        put(line);
        memcpy(last_map, cur, sizeof cur);
        trace_cut(strstr(cur, "mainmenu") ? "map mainmenu" : "map loaded");
    }
    if (game_path(GAME_LOBBY_MAP, cur, sizeof cur) && strcmp(cur, last_lobby) != 0) {
        snprintf(line, sizeof line, "[GAME] lobby map %s\n", cur);
        put(line);
        memcpy(last_lobby, cur, sizeof cur);
    }
}

/* Entry of sub_00236071 (patch 15): a menu screen is being built. Names for the ids seen on screen
 * (2026-11-28, through Split Screen into a match and out); others print as the number. */
static const char *screen_name(uint32_t id)
{
    switch (id) {
    case 6:   return "main menu";
    case 7:   return "confirmation (e.g. Leave Game?)";
    case 10:  return "choose profile";
    case 13:  return "System Link games";
    case 14:  return "pregame lobby";
    case 20:  return "sign in to Xbox Live";
    case 30:  return "split screen choose profile";
    case 195: return "game menu (pause)";
    default:  return NULL;
    }
}

/* 1 while the four-quadrant Choose Profile screen (30) is up; its profile list (10) opening over it keeps it, any
 * other screen ends it (the companion bot's add-bot key, h2_bot.c) */
volatile LONG g_h2_profile_screen;
volatile LONG g_h2_screen_id, g_h2_screen_seq;   /* the last screen opened, and a count of them */
volatile LONG g_h2_screen_prev = -1;             /* the one before it */

void h2_mouse_screen_opened(uint32_t id);
void h2_maps_link_list(void);            /* h2_maps.c */

void h2_diag_screen(uint32_t id, uint32_t arg2)
{
    static LONG lines;
    char line[128];
    const char *name = screen_name(id);
    LONG n = InterlockedIncrement(&lines);
    (void)arg2;
    if (id == 30) g_h2_profile_screen = 1;
    else if (id != 10 && id != 7 && id != 167) g_h2_profile_screen = 0;   /* 7: its "Sign out?" box; 167: the name keyboard */
    g_h2_screen_prev = g_h2_screen_id;
    g_h2_screen_id = (LONG)id;
    h2_mouse_screen_opened(id);   /* h2_mouse.c: the START menu (195) holds the mouse back while it lives */
    InterlockedIncrement(&g_h2_screen_seq);
#ifndef H2_DOWNLOADER
    if (id == 13) h2_maps_link_list();   /* System Link's Available Games */
#endif
    if (n > GAME_SCREEN_CAP)
        return;
    snprintf(line, sizeof line, "[GAME] screen %u%s%s%s%s\n", (unsigned)id, name ? " (" : "", name ? name : "",
             name ? ")" : "", n == GAME_SCREEN_CAP ? "; no more screen lines this run" : "");
    put(line);
#ifdef H2_ISSUE6_TRACE
    {
        char why[48];
        snprintf(why, sizeof why, "screen %u", (unsigned)id);
        trace_cut(why);
    }
#endif
}

#ifdef H2_ISSUE6_TRACE
/* ---- the issue #6 trace build (H2_ISSUE6_TRACE, with /DRECOMP_CALL_PROFILE) ---------------------------------
 * Split Screen and System Link lobbies stay at "0 player(s)" on one reporter's PC and nowhere else, with nothing
 * in the log. This build writes, into <data>\logs\issue6-<date>-<time>\:
 *   calls_NNN.txt  every game function called since the previous cut, in the order each was first called, with
 *                  its count. A cut is a menu screen opening, the party or local players changing, a map loading,
 *                  or 5 s passing in the menus. Diffing a lobby's files against a working PC's shows the step of
 *                  the join that never runs.
 *   snap_NNN.bin   at the same cuts: the network session data (party, 0x53CF88..), the local players (0x56B000..)
 *                  and the lobby state near 0x541C98, as "va, length, bytes" records. The console's MAC address
 *                  and the address the NIC gives it are zeroed wherever they appear.
 * and [PADTRACE] lines in the log: each change of buttons a pad reports to the game.
 * Call counting costs a few percent of the game thread; menus only after the first match (cuts stop in a match,
 * counting goes on). */
void xbox_ConsoleMac(uint8_t mac[6]);           /* toolkit nvnet.c */

#define TR_LO    0x00010000u
#define TR_HI    0x00500000u
#define TR_N     (TR_HI - TR_LO)
#define TR_ORDER 120000
#define TR_FILES 400

extern void h2_account_call_hit(uint32_t va);
extern void (*g_usb_gamepad_report_hook)(int pad, const uint8_t *report);

static uint32_t *s_tr_cnt, *s_tr_prev;
static uint32_t s_tr_order[TR_ORDER];
static volatile LONG s_tr_norder;
static char s_tr_dir[MAX_PATH], s_tr_label[64] = "start";
static int s_tr_files, s_tr_in_match;
static DWORD s_tr_last_cut, s_tr_phase_at;
static CRITICAL_SECTION s_tr_lock;

void recomp_call_profile_hit(uint32_t va)
{
    uint32_t i = va - TR_LO;
    h2_account_call_hit(va);
    if (i < TR_N && s_tr_cnt) {
        uint32_t c = s_tr_cnt[i]++;
        if (c == s_tr_prev[i]) {                      /* first call in this phase */
            LONG k = InterlockedIncrement(&s_tr_norder) - 1;
            if (k < TR_ORDER) s_tr_order[k] = va;
        }
    }
}

static void tr_scrub(uint8_t *b, size_t n, const uint8_t mac[6])
{
    /* the console's LAN address in both of nvnet.c's schemes (router 10.x, or 169.254.x without it), both orders */
    uint8_t ip[4] = { 10, mac[3], mac[4], (uint8_t)(2 + mac[5] % 252) }, ipr[4] = { ip[3], ip[2], ip[1], ip[0] };
    uint8_t ll[4] = { 169, 254, (uint8_t)(1 + mac[4] % 253), (uint8_t)(1 + (mac[5] ^ mac[3]) % 253) };
    uint8_t llr[4] = { ll[3], ll[2], ll[1], ll[0] };
    size_t i;
    for (i = 0; i + 6 <= n; i++)
        if (!memcmp(b + i, mac, 6)) memset(b + i, 0, 6);
    for (i = 0; i + 4 <= n; i++)
        if (!memcmp(b + i, ip, 4) || !memcmp(b + i, ipr, 4) || !memcmp(b + i, ll, 4) || !memcmp(b + i, llr, 4))
            memset(b + i, 0, 4);
}

static void tr_snap(FILE *f, uint32_t va, uint32_t len, const uint8_t mac[6])
{
    uint8_t *b = (uint8_t *)malloc(len);
    if (!b) return;
    memcpy(b, (const void *)XBOX_PTR(va), len);
    tr_scrub(b, len, mac);
    fwrite(&va, 4, 1, f); fwrite(&len, 4, 1, f); fwrite(b, 1, len, f);
    free(b);
}

static void trace_cut(const char *why)
{
    char path[MAX_PATH];
    FILE *f;
    LONG n, k;
    DWORD now = GetTickCount();
    uint8_t mac[6];
    if (!s_tr_cnt || s_tr_files >= TR_FILES)
        return;
    EnterCriticalSection(&s_tr_lock);
    n = s_tr_norder < TR_ORDER ? s_tr_norder : TR_ORDER;
    snprintf(path, sizeof path, "%s\\calls_%03d.txt", s_tr_dir, s_tr_files);
    f = fopen(path, "w");
    if (f) {
        fprintf(f, "# phase %d: from \"%s\" (at %lu ms) to \"%s\" (at %lu ms); %ld functions%s\n", s_tr_files,
                s_tr_label, (unsigned long)s_tr_phase_at, why, (unsigned long)now, (long)n,
                s_tr_norder > TR_ORDER ? " (list full)" : "");
        for (k = 0; k < n; k++) {
            uint32_t i = s_tr_order[k] - TR_LO;
            fprintf(f, "%08X %u\n", s_tr_order[k], s_tr_cnt[i] - s_tr_prev[i]);
        }
        fclose(f);
    }
    xbox_ConsoleMac(mac);
    snprintf(path, sizeof path, "%s\\snap_%03d.bin", s_tr_dir, s_tr_files);
    f = fopen(path, "wb");
    if (f) {
        tr_snap(f, 0x0053CF88u, 0x7500u, mac);       /* network session data: party at +0x1118 */
        tr_snap(f, GAME_LOCAL, 0x400u, mac);          /* local players with a profile */
        tr_snap(f, 0x00541C00u, 0x800u, mac);         /* lobby state around the picked map */
        tr_snap(f, 0x00515F00u, 0x100u, mac);         /* the session pointer and its neighbours */
        fclose(f);
    }
    memcpy(s_tr_prev, s_tr_cnt, TR_N * sizeof *s_tr_cnt);
    s_tr_norder = 0;
    putf("[TRACE] phase %d written (%ld functions): \"%s\" -> \"%s\"\n", s_tr_files, (long)n, s_tr_label, why);
    s_tr_files++;
    snprintf(s_tr_label, sizeof s_tr_label, "%s", why);
    s_tr_phase_at = now;
    s_tr_last_cut = now;
    if (!strcmp(why, "map loaded")) s_tr_in_match = 1;
    else if (!strcmp(why, "map mainmenu")) s_tr_in_match = 0;
    LeaveCriticalSection(&s_tr_lock);
}

/* [PADTRACE]: a pad's buttons as the game receives them, on each change (digital byte pair, and the analog
 * buttons A B X Y black white LT RT as pressed past 0x20). The OHCI thread calls it per report. */
static void tr_pad(int pad, const uint8_t *r)
{
    static uint32_t last[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    static volatile LONG lines;
    uint32_t v;
    int i;
    if (pad < 0 || pad > 3) return;
    v = (uint32_t)r[2] | (uint32_t)r[3] << 8;
    for (i = 0; i < 8; i++)
        if (r[4 + i] > 0x20) v |= 1u << (16 + i);
    if (v == last[pad]) return;
    last[pad] = v;
    if (InterlockedIncrement(&lines) > 3000) return;
    putf("[PADTRACE] %lu ms: pad %d digital %04X analog %s%s%s%s%s%s%s%s\n", (unsigned long)GetTickCount(), pad + 1,
         v & 0xFFFF, v & 0x10000 ? "A " : "", v & 0x20000 ? "B " : "", v & 0x40000 ? "X " : "", v & 0x80000 ? "Y " : "",
         v & 0x100000 ? "black " : "", v & 0x200000 ? "white " : "", v & 0x400000 ? "LT " : "", v & 0x800000 ? "RT" : "");
}

static void trace_init(void)
{
    char root[MAX_PATH], dir[MAX_PATH];
    SYSTEMTIME st;
    InitializeCriticalSection(&s_tr_lock);
    halo2_install_root(root, sizeof root);
    h2_data_path(root, "logs", dir, sizeof dir);
    GetLocalTime(&st);
    snprintf(s_tr_dir, sizeof s_tr_dir, "%s\\issue6-%04d%02d%02d-%02d%02d%02d", dir, st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    CreateDirectoryA(s_tr_dir, NULL);
    s_tr_prev = (uint32_t *)VirtualAlloc(NULL, TR_N * sizeof(uint32_t), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (s_tr_prev)
        s_tr_cnt = (uint32_t *)VirtualAlloc(NULL, TR_N * sizeof(uint32_t), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    g_usb_gamepad_report_hook = tr_pad;
    {
        LARGE_INTEGER qf;
        QueryPerformanceFrequency(&qf);
        putf("[TRACE] issue #6 trace build: files in logs\\%s; performance counter %lld Hz, %s\n",
             strrchr(s_tr_dir, '\\') + 1, (long long)qf.QuadPart, s_tr_cnt ? "call counting on" : "no memory for call counts");
    }
    s_tr_phase_at = s_tr_last_cut = GetTickCount();
}
#endif

void h2_diag_frame(void)
{
    static DWORD next;
    DWORD now = GetTickCount();
#ifdef H2_ISSUE6_TRACE
    static int started;
    if (!started) { started = 1; trace_init(); }
    game_state();                                     /* every frame in this build */
    if (!s_tr_in_match && now - s_tr_last_cut >= 5000)
        trace_cut("5 s later");
#endif
    if ((LONG)(now - next) < 0)
        return;
    next = now + 1000;
    game_state();
    game_maps();
#ifndef H2_DOWNLOADER
    {
        extern void h2_maps_frame(void);
        h2_maps_frame();                /* the maps a server plays and this game lacks (h2_maps.c) */
    }
#endif
}
