/* voices.c: see voices.h. */
#include <windows.h>
#include <commdlg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "h2_lang.h"
#include "h2_layout.h"
#include "h2_voices.h"
#include "voices.h"

static HWND s_owner;
static char s_root[MAX_PATH], s_src[MAX_PATH], s_line[240];
static CRITICAL_SECTION s_lock;
static volatile LONG s_running, s_cancel, s_failed, s_permille = -1, s_ask, s_done = -1;
static HANDLE s_thread;
/* halo2_voices.exe's errors that have a translation (T(err) below; scripts/make_lang_table.py finds them here) */
static const char *const ERRORS[] = {
    "This is the English disc: its voices are already in the game.",
    "This is not a Halo 2 disc, or the image is incomplete.",
};

static void say(const char *fmt, ...)
{
    va_list ap;
    EnterCriticalSection(&s_lock);
    va_start(ap, fmt);
    vsnprintf(s_line, sizeof s_line, fmt, ap);
    va_end(ap);
    LeaveCriticalSection(&s_lock);
}

void vj_init(HWND owner, const char *root)
{
    InitializeCriticalSection(&s_lock);
    s_owner = owner;
    snprintf(s_root, sizeof s_root, "%s", root);
}
int vj_running(void) { return s_running; }
int vj_failed(void) { return s_failed; }
int vj_permille(void) { return s_running ? s_permille : -1; }

void vj_text(char *out, size_t n)
{
    int i, any = 0;
    size_t o;
    EnterCriticalSection(&s_lock);
    snprintf(out, n, "%s", s_line);
    LeaveCriticalSection(&s_lock);
    if (out[0]) return;
    o = (size_t)snprintf(out, n, "%s ", T("Installed:"));
    for (i = 1; i < H2_LANG_COUNT && !h2_voices_installed(s_root, i, NULL, 0); i++) {}
    for (i = i < H2_LANG_COUNT ? 0 : i; i < H2_LANG_COUNT && o < n; i++)
        if (h2_voices_installed(s_root, i, NULL, 0)) o += (size_t)snprintf(out + o, n - o, "%s%s", any++ ? ", " : "", h2_lang_name[i]);
    if (!any) out[0] = 0;
}

static DWORD WINAPI job(LPVOID arg)
{
    int lang = (int)(INT_PTR)arg, found = -1;
    char exe[MAX_PATH], cmd[3 * MAX_PATH + 64], line[512], err[200] = "";
    SECURITY_ATTRIBUTES sa;
    HANDLE rd = NULL, wr = NULL;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD code = 99, n;
    size_t ln = 0;
    h2_bin_path(s_root, "halo2_voices.exe", exe, sizeof exe);
    /* a root such as C:\ would end the quoted argument with \" */
    snprintf(cmd, sizeof cmd, "\"%s\" \"%s%s\" \"%s%s\"%s%s", exe, s_src, s_src[strlen(s_src) - 1] == '\\' ? "." : "", s_root,
             s_root[strlen(s_root) - 1] == '\\' ? "." : "", lang > 0 ? " --lang " : "", lang > 0 ? h2_lang_code[lang] : "");
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    CreatePipe(&rd, &wr, &sa, 0);
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    if (!CreateProcessA(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        say("halo2_voices.exe could not be started (error %lu).", GetLastError());
        CloseHandle(rd); CloseHandle(wr);
        s_failed = 1;
        InterlockedExchange(&s_running, 0);
        PostMessageA(s_owner, WM_APP_VOICES, 0, 0);
        return 0;
    }
    CloseHandle(wr);
    for (;;) {
        char c;
        if (s_cancel) TerminateProcess(pi.hProcess, 98);
        if (!ReadFile(rd, &c, 1, &n, NULL) || !n) break;
        if (c == '\r') continue;
        if (c != '\n') { if (ln < sizeof line - 1) line[ln++] = c; continue; }
        line[ln] = 0;
        ln = 0;
        if (!strncmp(line, "LANG ", 5)) {
            int i;
            for (i = 0; i < H2_LANG_COUNT; i++) if (!strncmp(line + 5, h2_lang_code[i], 2)) found = i;
        } else if (!strncmp(line, "PROGRESS ", 9)) {
            unsigned long long done = 0, total = 0;
            if (sscanf(line + 9, "%llu %llu", &done, &total) == 2 && total) {
                s_permille = (LONG)(done * 1000 / total);
                say("%s: %llu / %llu MB", found >= 0 ? h2_lang_name[found] : "", done >> 20, total >> 20);
            }
        } else if (!strncmp(line, "ERROR ", 6)) {
            snprintf(err, sizeof err, "%s", line + 6);
        }
    }
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (s_cancel) say("%s", T("Stopped. Nothing was added."));
    else if (code == 0) { say("%s", ""); s_done = found; }
    else if (code == 7) { say("%s", ""); s_ask = 1; }
    else {
        (void)ERRORS;
        say("%s", err[0] ? T(err) : T("The disc could not be read."));
        s_failed = 1;
    }
    InterlockedExchange(&s_running, 0);
    PostMessageA(s_owner, WM_APP_VOICES, 0, 0);
    return 0;
}

static void start(int lang)
{
    if (InterlockedExchange(&s_running, 1)) return;
    s_cancel = 0; s_failed = 0; s_permille = 0; s_ask = 0; s_done = -1;
    say("%s", T("Reading the disc..."));
    if (s_thread) CloseHandle(s_thread);
    s_thread = CreateThread(NULL, 0, job, (LPVOID)(INT_PTR)lang, 0, NULL);
}

void vj_cancel(void)
{
    if (!s_running) return;
    s_cancel = 1;
    if (s_thread) WaitForSingleObject(s_thread, 5000);
}

void vj_click(HWND owner)
{
    OPENFILENAMEA o;
    char file[MAX_PATH] = "", *sl;
    if (s_running) { vj_cancel(); return; }
    memset(&o, 0, sizeof o);
    o.lStructSize = sizeof o;
    o.hwndOwner = owner;
    o.lpstrFilter = "Halo 2 disc image or its default.xbe (*.iso;*.xiso;default.xbe)\0*.iso;*.xiso;default.xbe\0All files (*.*)\0*.*\0";
    o.lpstrFile = file;
    o.nMaxFile = sizeof file;
    o.lpstrTitle = "Select your Halo 2 disc with the voices you want (an image, or default.xbe in a folder of its files)";
    o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameA(&o)) return;
    sl = strrchr(file, '\\');
    if (sl && !_stricmp(sl + 1, "default.xbe")) *sl = 0;
    snprintf(s_src, sizeof s_src, "%s", file);
    start(0);
}

int vj_moved(HWND owner)
{
    if (s_ask) {
        HMENU m = CreatePopupMenu();
        POINT p;
        int i, pick;
        s_ask = 0;
        AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"This disc is not known yet. Which language does it speak?");
        AppendMenuW(m, MF_SEPARATOR, 0, NULL);
        for (i = 1; i < H2_LANG_COUNT; i++) {
            WCHAR w[64];
            MultiByteToWideChar(CP_UTF8, 0, h2_lang_name[i], -1, w, 64);
            AppendMenuW(m, MF_STRING, (UINT_PTR)(100 + i), w);
        }
        GetCursorPos(&p);
        SetForegroundWindow(owner);
        pick = (int)TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_CENTERALIGN, p.x, p.y, 0, owner, NULL);
        DestroyMenu(m);
        if (pick > 100) start(pick - 100);
        return -1;
    }
    if (s_done >= 0) { int d = (int)s_done; s_done = -1; return d; }
    return -1;
}
