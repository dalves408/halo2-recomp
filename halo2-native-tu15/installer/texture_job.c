/* texture_job.c - download and install the hi-res texture pack from config.exe or the game's F1 menu.
 *
 * Runs halo2_texture_download.exe --install <install folder> (installer/texture_download.c: download the pack's parts
 * into data\Downloads, resumable; SHA-256 checks; unpack; manifest check; swap into textures; the downloads deleted) with
 * its output on a pipe, and keeps what its PROGRESS / DONE / ERROR lines say for the caller to show. The helper gets
 * this process's id (--parent) and stops if it exits; a stop asked for here is a flag file it polls (--cancel). Either
 * way the download made so far is kept and the next run resumes it. */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "texture_job.h"
#include "h2_layout.h"

static CRITICAL_SECTION s_cs;
static LONG s_cs_ready;
static volatile LONG s_state = TJ_IDLE;
static char s_phase[16], s_err[256];
static unsigned long long s_done, s_total, s_rate_done;
static DWORD s_rate_t;
static double s_rate;            /* bytes per second while downloading */
static wchar_t s_flag[MAX_PATH];

static void lock(void)
{
    if (InterlockedCompareExchange(&s_cs_ready, 1, 0) == 0) {
        InitializeCriticalSection(&s_cs);
        InterlockedExchange(&s_cs_ready, 2);
    }
    while (s_cs_ready != 2) Sleep(0);
    EnterCriticalSection(&s_cs);
}
static void unlock(void) { LeaveCriticalSection(&s_cs); }

static void line(const char *l)
{
    lock();
    if (!strncmp(l, "PROGRESS ", 9)) {
        unsigned long long d = 0, t = 0;
        char ph[16] = "";
        if (sscanf(l + 9, "%llu %llu %15s", &d, &t, ph) == 3) {
            DWORD now = GetTickCount();
            if (strcmp(ph, s_phase) || d < s_rate_done) { s_rate_t = now; s_rate_done = d; s_rate = 0; }
            else if (now - s_rate_t >= 1000) {
                double r = (double)(d - s_rate_done) * 1000.0 / (double)(now - s_rate_t);
                s_rate = s_rate ? s_rate * 0.6 + r * 0.4 : r;
                s_rate_t = now;
                s_rate_done = d;
            }
            s_done = d;
            s_total = t;
            strcpy(s_phase, ph);
        }
    } else if (!strncmp(l, "DONE", 4)) {
        InterlockedExchange(&s_state, TJ_DONE);
    } else if (!strncmp(l, "ERROR ", 6)) {
        snprintf(s_err, sizeof s_err, "%s", l + 6);
    }
    unlock();
}

typedef struct { HANDLE out, proc; } Job;

static DWORD WINAPI reader(LPVOID arg)
{
    Job *j = (Job *)arg;
    char buf[4096], acc[1024];
    size_t n = 0;
    DWORD got, code = 1;
    while (ReadFile(j->out, buf, sizeof buf, &got, NULL) && got) {
        DWORD i;
        for (i = 0; i < got; i++) {
            char c = buf[i];
            if (c == '\r') continue;
            if (c == '\n') { acc[n] = 0; line(acc); n = 0; }
            else if (n + 1 < sizeof acc) acc[n++] = c;
        }
    }
    WaitForSingleObject(j->proc, INFINITE);
    GetExitCodeProcess(j->proc, &code);
    CloseHandle(j->out);
    CloseHandle(j->proc);
    free(j);
    if (s_state != TJ_DONE) {
        lock();
        if (!s_err[0]) snprintf(s_err, sizeof s_err, "The texture helper stopped (code %lu).", (unsigned long)code);
        unlock();
        InterlockedExchange(&s_state, code == 2 ? TJ_STOPPED : TJ_FAILED);
    }
    DeleteFileW(s_flag);
    return 0;
}

static void fail(const char *why)
{
    lock();
    snprintf(s_err, sizeof s_err, "%s", why);
    unlock();
    InterlockedExchange(&s_state, TJ_FAILED);
}

void tj_start(const char *root)
{
    wchar_t dir[MAX_PATH], exe[MAX_PATH + 40], cmd[MAX_PATH * 3 + 120];
    char exe_a[MAX_PATH + 40], data_a[MAX_PATH];
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE rd = NULL, wr = NULL, th;
    Job *j;

    if (InterlockedCompareExchange(&s_state, TJ_RUNNING, TJ_RUNNING) == TJ_RUNNING) return;
    lock();
    s_err[0] = 0; s_phase[0] = 0; s_done = s_total = 0; s_rate = 0;
    unlock();
    if (!root || !root[0] || !MultiByteToWideChar(CP_ACP, 0, root, -1, dir, MAX_PATH)) { fail("The game folder was not found."); return; }
    h2_bin_path(root, "halo2_texture_download.exe", exe_a, sizeof exe_a);
    h2_data_path(root, "", data_a, sizeof data_a);
    MultiByteToWideChar(CP_ACP, 0, exe_a, -1, exe, MAX_PATH + 40);
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
        fail("halo2_texture_download.exe is missing from the game folder. Reinstall the game, or use the texture addon Setup.");
        return;
    }
    MultiByteToWideChar(CP_ACP, 0, data_a, -1, s_flag, MAX_PATH);
    CreateDirectoryW(s_flag, NULL);
    wcscat_s(s_flag, MAX_PATH, L"\\stop-texture-install");
    DeleteFileW(s_flag);
    _snwprintf_s(cmd, sizeof cmd / sizeof *cmd, _TRUNCATE, L"\"%s\" --install \"%s\" --parent %lu --cancel \"%s\"",
                 exe, dir, GetCurrentProcessId(), s_flag);
    if (!CreatePipe(&rd, &wr, &sa, 0)) { fail("The texture helper could not be started."); return; }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = NULL;
    if (!CreateProcessW(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, NULL, dir, &si, &pi)) {
        CloseHandle(rd); CloseHandle(wr);
        fail("The texture helper could not be started.");
        return;
    }
    CloseHandle(wr);
    CloseHandle(pi.hThread);
    j = (Job *)malloc(sizeof *j);
    if (!j) { CloseHandle(rd); CloseHandle(pi.hProcess); fail("Out of memory."); return; }
    j->out = rd;
    j->proc = pi.hProcess;
    InterlockedExchange(&s_state, TJ_RUNNING);
    th = CreateThread(NULL, 0, reader, j, 0, NULL);
    if (th) CloseHandle(th);
    else { TerminateProcess(pi.hProcess, 2); CloseHandle(rd); CloseHandle(pi.hProcess); free(j); fail("The texture helper could not be started."); }
}

void tj_stop(void)
{
    HANDLE f;
    if (s_state != TJ_RUNNING || !s_flag[0]) return;
    f = CreateFileW(s_flag, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
}

int tj_state(void) { return (int)s_state; }

int tj_permille(void)
{
    int r = -1;
    lock();
    if (s_state == TJ_RUNNING && s_total && strcmp(s_phase, "WAITING") && strcmp(s_phase, "CHECKING")
        && strcmp(s_phase, "INSTALLING"))
        r = (int)(s_done >= s_total ? 1000 : s_done * 1000 / s_total);
    unlock();
    return r;
}

void tj_short(char *out, size_t n)
{
    const char *what = "Downloading";
    int pm = tj_permille();
    lock();
    if (!strcmp(s_phase, "VERIFYING")) what = "Checking";
    else if (!strcmp(s_phase, "EXTRACTING")) what = "Unpacking";
    else if (!strcmp(s_phase, "INSTALLING")) what = "Installing";
    unlock();
    if (pm >= 0) snprintf(out, n, "%s %d%%", what, pm / 10);
    else snprintf(out, n, "%s", what);
}

void tj_text(char *out, size_t n)
{
    int st = (int)s_state;
    lock();
    if (st == TJ_IDLE) snprintf(out, n, "Not installed");
    else if (st == TJ_DONE) snprintf(out, n, "Installed");
    else if (st == TJ_STOPPED) snprintf(out, n, "Stopped. Start it again to resume the download.");
    else if (st == TJ_FAILED) snprintf(out, n, "Failed: %s", s_err[0] ? s_err : "unknown error");
    else {
        double pct = s_total ? (double)(s_done > s_total ? s_total : s_done) * 100.0 / (double)s_total : 0.0;
        if (!strcmp(s_phase, "DOWNLOADING") || !strcmp(s_phase, "RESUMING")) {
            if (s_rate > 0)
                snprintf(out, n, "Downloading %.0f%% (%.0f / %.0f MB, %.1f MB/s)", pct, s_done / 1e6, s_total / 1e6, s_rate / 1e6);
            else
                snprintf(out, n, "Downloading %.0f%% (%.0f / %.0f MB)", pct, s_done / 1e6, s_total / 1e6);
        } else if (!strcmp(s_phase, "VERIFYING")) snprintf(out, n, "Checking the download %.0f%%", pct);
        else if (!strcmp(s_phase, "EXTRACTING")) snprintf(out, n, "Unpacking %.0f%%", pct);
        else if (!strcmp(s_phase, "INSTALLING")) snprintf(out, n, "Installing");
        else if (!strcmp(s_phase, "RESTARTING")) snprintf(out, n, "Restarting the download");
        else if (!strcmp(s_phase, "WAITING")) snprintf(out, n, "Waiting for another texture download");
        else snprintf(out, n, "Starting");
    }
    unlock();
}
