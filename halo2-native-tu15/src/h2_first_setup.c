/*
 * h2_first_setup.c -- the first start of a game unpacked from the release ZIP, with no game files yet.
 *
 * Setup and RecompLauncher import the player's disc before the game first starts (installer/halo2_import.c). A
 * player who unpacks the ZIP on its own (by hand, or through a store that installs release ZIPs) has no game_files\
 * yet: then, before the window opens, the game asks for the disc with a file picker -- a disc image (.iso, .xiso), or
 * the default.xbe in a folder of the disc's files -- and runs the same import (halo2_import.exe --prepare, beside the
 * game), with a small progress window. The 79 files are checked against their pinned hashes, as in Setup. A wrong
 * file says why and asks again; Cancel closes the game.
 *
 * The dedicated server ([server] enabled=1 in data\server.ini, 2026-12-08) first looks for the disc images in its
 * own folder: every *.iso / *.xiso there is tried until one is the Halo 2 disc (the others answer "not this disc",
 * exit 3 or 4), and with no data\mappack.txt yet, until one is the Halo 2 Multiplayer Map Pack disc, whose maps
 * halo2_mappack.exe installs (optional). With -cli (the server in a terminal) the progress and any problem go to
 * the terminal, and no picker opens: with no Halo 2 disc image there, it says where to put one and stops. The
 * Linux server does the same (linux-server/disc_setup.c).
 */
#include <windows.h>
#include <commdlg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "h2_layout.h"

#include "settings.h"

static HWND s_win;
static volatile LONG s_permille;        /* progress, 0..1000 */
static WCHAR s_status[256] = L"Checking your disc";
static WCHAR s_error[512];
static CRITICAL_SECTION s_lock;

static int s_cli;                       /* the server's -cli: progress and messages in its terminal */
static LONG s_shown;                    /* the progress window is up (it waits for the first progress line) */

/* mappack: halo2_mappack.exe <source> <dest> instead of halo2_import.exe --prepare <source> <dest> */
typedef struct { WCHAR exe[MAX_PATH], source[MAX_PATH], dest[MAX_PATH]; DWORD code; int mappack; } Job;

int h2_server_on(void);                 /* h2_server.c */
int h2_server_cli(void);                /* h2_server_ui.inc */
void h2_server_cli_print(const char *text);
int h2_diag_tees(void);                 /* h2_diag.c */

static void say(const char *text)       /* the log, and the server's terminal (-cli) when the log does not reach it */
{
    fprintf(stderr, "%s", text);
    if (s_cli && !h2_diag_tees()) h2_server_cli_print(text);
}

static void set_status(const char *text)
{
    EnterCriticalSection(&s_lock);
    MultiByteToWideChar(CP_UTF8, 0, text, -1, s_status, (int)(sizeof s_status / sizeof s_status[0]));
    LeaveCriticalSection(&s_lock);
}

/* halo2_import.exe --prepare <source> <dest>: its "progress <0..1> <text>" lines move the bar, its "ERROR <text>"
 * line is what the player is told when it fails. */
static DWORD WINAPI import_thread(LPVOID arg)
{
    Job *j = (Job *)arg;
    SECURITY_ATTRIBUTES sa;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE rd = NULL, wr = NULL;
    WCHAR cmd[3 * MAX_PATH + 64];
    char line[512], c;
    size_t ln = 0;
    DWORD n;

    int last = -1;
    j->code = 99;
    s_error[0] = 0;
    if (j->mappack)
        swprintf_s(cmd, sizeof cmd / sizeof cmd[0], L"\"%s\" \"%s\" \"%s\"", j->exe, j->source, j->dest);
    else
        swprintf_s(cmd, sizeof cmd / sizeof cmd[0], L"\"%s\" --prepare \"%s\" \"%s\"", j->exe, j->source, j->dest);
    memset(&sa, 0, sizeof sa);
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    if (CreatePipe(&rd, &wr, &sa, 0)) {
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = wr;
        if (CreateProcessW(j->exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            CloseHandle(wr);
            wr = NULL;
            while (ReadFile(rd, &c, 1, &n, NULL) && n) {
                if (c == '\r') continue;
                if (c != '\n') { if (ln < sizeof line - 1) line[ln++] = c; continue; }
                line[ln] = 0;
                ln = 0;
                double f = -1;
                const char *text = "";
                if (!strncmp(line, "progress ", 9)) {       /* halo2_import --prepare: "progress <0..1> <text>" */
                    char *end;
                    f = strtod(line + 9, &end);
                    if (end == line + 9) f = -1;
                    while (*end == ' ') end++;
                    text = end;
                } else if (!strncmp(line, "PROGRESS ", 9)) { /* halo2_mappack: "PROGRESS <done> <total>" */
                    unsigned long long done = 0, total = 0;
                    if (sscanf(line + 9, "%llu %llu", &done, &total) == 2 && total) f = (double)done / (double)total;
                    text = "Installing the Map Pack's maps";
                }
                if (f >= 0) {
                    int pct = (int)(f * 100.0 + 0.5);
                    InterlockedExchange(&s_permille, (LONG)(f < 0 ? 0 : f > 1 ? 1000 : f * 1000.0));
                    if (*text) set_status(text);
                    if (s_win) PostMessageW(s_win, WM_APP, 0, 0);
                    if (s_cli && (last < 0 || pct / 5 != last / 5)) {
                        char t[600];
                        snprintf(t, sizeof t, "[SETUP] %3d%% %s\n", pct, text);
                        h2_server_cli_print(t);
                        last = pct;
                    }
                } else if (!strncmp(line, "ERROR ", 6)) {
                    EnterCriticalSection(&s_lock);
                    MultiByteToWideChar(CP_UTF8, 0, line + 6, -1, s_error, (int)(sizeof s_error / sizeof s_error[0]));
                    LeaveCriticalSection(&s_lock);
                }
            }
            WaitForSingleObject(pi.hProcess, INFINITE);
            GetExitCodeProcess(pi.hProcess, &j->code);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        } else {
            swprintf_s(s_error, sizeof s_error / sizeof s_error[0],
                       L"halo2_import.exe could not be started (error %lu). Unpack the whole release ZIP again.",
                       GetLastError());
        }
        if (wr) CloseHandle(wr);
        CloseHandle(rd);
    }
    if (s_win) PostMessageW(s_win, WM_APP + 1, 0, 0);
    return 0;
}

static const WCHAR *s_job_title = L"Setting up Halo 2 from your disc (once)";

static LRESULT CALLBACK win_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_APP) {
        if (!s_shown) {                 /* the first progress: the disc is the right one, the copy runs */
            s_shown = 1;
            ShowWindow(h, SW_SHOWNORMAL);
        }
        InvalidateRect(h, NULL, FALSE);
        return 0;
    }
    if (m == WM_APP + 1) {
        DestroyWindow(h);
        return 0;
    }
    if (m == WM_CLOSE)              /* the copy is not stopped half way: it ends on its own */
        return 0;
    if (m == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps), mem;
        RECT rc, t, bar, fill;
        HBITMAP bmp;
        HFONT font = CreateFontW(-18, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0,
                                 L"Segoe UI"), old;
        HBRUSH bg = CreateSolidBrush(RGB(16, 24, 38)), track = CreateSolidBrush(RGB(40, 56, 80)),
               blue = CreateSolidBrush(RGB(86, 160, 230));
        WCHAR text[256];
        GetClientRect(h, &rc);
        mem = CreateCompatibleDC(dc);
        bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        SelectObject(mem, bmp);
        FillRect(mem, &rc, bg);
        old = (HFONT)SelectObject(mem, font);
        SetBkMode(mem, TRANSPARENT);
        SetTextColor(mem, RGB(230, 236, 245));
        SetRect(&t, 24, 20, rc.right - 24, 50);
        DrawTextW(mem, s_job_title, -1, &t, DT_LEFT | DT_SINGLELINE);
        EnterCriticalSection(&s_lock);
        wcscpy_s(text, sizeof text / sizeof text[0], s_status);
        LeaveCriticalSection(&s_lock);
        SetTextColor(mem, RGB(150, 178, 210));
        SetRect(&t, 24, 56, rc.right - 24, 84);
        DrawTextW(mem, text, -1, &t, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
        SetRect(&bar, 24, 96, rc.right - 24, 112);
        FillRect(mem, &bar, track);
        fill = bar;
        fill.right = bar.left + (LONG)((bar.right - bar.left) * (long long)s_permille / 1000);
        FillRect(mem, &fill, blue);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(font);
        DeleteObject(bg);
        DeleteObject(track);
        DeleteObject(blue);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

/* the import with its progress window; the exit code of halo2_import (0: the game files are ready) */
static DWORD run_with_window(Job *j)
{
    WNDCLASSW wc;
    RECT work, r = { 0, 0, 560, 140 };
    HANDLE t;
    MSG msg;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = win_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_WAIT);
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"Halo2FirstSetup";
    RegisterClassW(&wc);
    AdjustWindowRect(&r, WS_CAPTION | WS_SYSMENU, FALSE);
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) SetRect(&work, 0, 0, 1280, 720);
    InterlockedExchange(&s_permille, 0);
    wcscpy_s(s_status, sizeof s_status / sizeof s_status[0], L"Checking your disc");
    s_win = CreateWindowExW(0, wc.lpszClassName, L"Halo 2", WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                            work.left + (work.right - work.left - (r.right - r.left)) / 2,
                            work.top + (work.bottom - work.top - (r.bottom - r.top)) / 2,
                            r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (!s_win) {
        import_thread(j);
        return j->code;
    }
    /* shown with the first progress line (win_proc): a disc image that is not this job's disc answers at once,
     * with no window flashing up for it (the server tries every image in its folder) */
    s_shown = 0;
    t = CreateThread(NULL, 0, import_thread, j, 0, NULL);
    if (!t) { DestroyWindow(s_win); return 99; }
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    s_win = NULL;
    return j->code;
}

/* The disc image, or a folder of the disc's files (its default.xbe picked); 0 on Cancel. */
static int pick_source(WCHAR *out, size_t n)
{
    OPENFILENAMEW o;
    WCHAR file[MAX_PATH] = L"", *sl;
    memset(&o, 0, sizeof o);
    o.lStructSize = sizeof o;
    o.lpstrFilter = L"Halo 2 disc image or default.xbe (*.iso, *.xiso, default.xbe)\0*.iso;*.xiso;default.xbe\0"
                    L"All files (*.*)\0*.*\0";
    o.lpstrFile = file;
    o.nMaxFile = MAX_PATH;
    o.lpstrTitle = L"Your Halo 2 disc: its image (.iso), or default.xbe in a folder of its files";
    o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&o))
        return 0;
    sl = wcsrchr(file, L'\\');
    if (sl && !_wcsicmp(sl + 1, L"default.xbe"))
        *sl = 0;                        /* a folder of the disc's files */
    wcscpy_s(out, n, file);
    return 1;
}

static const WCHAR *code_text(DWORD code)
{
    switch (code) {
    case 2: return L"The disc image or folder could not be found.";
    case 3: return L"That file is not an Xbox disc image.";
    case 4: return L"That is not the supported Halo 2 disc (USA, Europe).";
    case 5: return L"The disc image is damaged or incomplete.";
    case 6: return L"The game files could not be written to the game's folder. Put the game in a folder you can "
                   L"write to (not Program Files).";
    case 7: return L"Title update 1.5 could not be made from your disc's files: the disc image may be damaged.";
    default: return L"The game files could not be set up.";
    }
}

/* the server's disc images: every *.iso and *.xiso in its folder, in name order */
#define MAX_DISCS 16
static int find_discs(const char *root, WCHAR out[][MAX_PATH])
{
    static const WCHAR *const pats[] = { L"*.iso", L"*.xiso" };
    WCHAR dir[MAX_PATH], pat[MAX_PATH];
    int n = 0, i, k;
    MultiByteToWideChar(CP_ACP, 0, root, -1, dir, MAX_PATH);
    for (k = 0; k < 2; k++) {
        WIN32_FIND_DATAW fd;
        HANDLE h;
        swprintf_s(pat, MAX_PATH, L"%s\\%s", dir, pats[k]);
        if ((h = FindFirstFileW(pat, &fd)) == INVALID_HANDLE_VALUE) continue;
        do {
            WCHAR full[MAX_PATH];
            int dup = 0;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || n >= MAX_DISCS) continue;
            swprintf_s(full, MAX_PATH, L"%s\\%s", dir, fd.cFileName);
            for (i = 0; i < n; i++) if (!_wcsicmp(out[i], full)) dup = 1;
            if (!dup) wcscpy_s(out[n++], MAX_PATH, full);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return n;
}

static void say_w(const char *fmt, const WCHAR *w)
{
    char a[MAX_PATH * 3], t[MAX_PATH * 3 + 256];
    const WCHAR *b = wcsrchr(w, L'\\');
    WideCharToMultiByte(CP_UTF8, 0, b ? b + 1 : w, -1, a, sizeof a, NULL, NULL);
    snprintf(t, sizeof t, fmt, a);
    say(t);
}

static DWORD run_job(Job *j)
{
    s_job_title = j->mappack ? L"Installing the Map Pack's maps from your disc (once)"
                             : L"Setting up Halo 2 from your disc (once)";
    if (s_cli) {                        /* the terminal shows the progress */
        import_thread(j);
        return j->code;
    }
    return run_with_window(j);
}

/* 1 when the game can start (its files were there, or are now), 0 when the player cancelled. */
/* the Windows server in a game install (<install>\server, h2_layout.h): the Map Pack the player installed for
 * the game (data\TDATA) is copied once into the server's own folder. A copy, not a link: the server signs its
 * map packs for its own console (h2_content.c), which would change the player's files. */
static int copy_tree(const char *from, const char *to)
{
    char pat[MAX_PATH], a[MAX_PATH], b[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int n = 0;
    CreateDirectoryA(to, NULL);
    snprintf(pat, sizeof pat, "%s\\*", from);
    if ((h = FindFirstFileA(pat, &fd)) == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        snprintf(a, sizeof a, "%s\\%s", from, fd.cFileName);
        snprintf(b, sizeof b, "%s\\%s", to, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) n += copy_tree(a, b);
        else if (CopyFileA(a, b, TRUE)) n++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return n;
}
static void server_mappack_from_game(const char *root)
{
    char from[MAX_PATH], to[MAX_PATH], mark[MAX_PATH];
    int n;
    if (strcmp(h2_data_name(), "server")) return;            /* only the Windows server has a folder of its own */
    snprintf(mark, sizeof mark, "%s\\server\\mappack.txt", root);
    snprintf(from, sizeof from, "%s\\data\\TDATA\\4d530064", root);
    if (GetFileAttributesA(mark) != INVALID_FILE_ATTRIBUTES || GetFileAttributesA(from) == INVALID_FILE_ATTRIBUTES) return;
    snprintf(to, sizeof to, "%s\\server\\TDATA", root);
    CreateDirectoryA(to, NULL);
    snprintf(to, sizeof to, "%s\\server\\TDATA\\4d530064", root);
    if ((n = copy_tree(from, to)) > 0) {
        FILE *f = fopen(mark, "w");
        if (f) { fputs("copied from data\\TDATA (the game's Map Pack)\n", f); fclose(f); }
        say("[SETUP] the Map Pack the game has: copied into the server's folder\n");
    }
}

int h2_first_setup(void)
{
    char root[MAX_PATH], xbe[MAX_PATH], marker[MAX_PATH];
    WCHAR discs[MAX_DISCS][MAX_PATH], wroot[MAX_PATH];
    Job j;
    WCHAR msg[1024];
    int server, have, n = 0, i, used = -1;

    if (h2_dev_layout() || getenv("H2_FRAME_HWND"))
        return 1;
    halo2_install_root(root, sizeof root);
    snprintf(xbe, sizeof xbe, "%s\\%s\\default.xbe", root, h2_game_name());
    have = GetFileAttributesA(xbe) != INVALID_FILE_ATTRIBUTES;
    server = h2_server_on();
    if (have && !server)
        return 1;
    s_cli = server && h2_server_cli();
    InitializeCriticalSection(&s_lock);
    memset(&j, 0, sizeof j);
    MultiByteToWideChar(CP_ACP, 0, root, -1, wroot, MAX_PATH);
    if (server)
        n = find_discs(root, discs);

    if (!have) {
        swprintf_s(j.exe, MAX_PATH, L"%s\\halo2_import.exe", wroot);
        swprintf_s(j.dest, MAX_PATH, L"%s\\game_files", wroot);
        if (GetFileAttributesW(j.exe) == INVALID_FILE_ATTRIBUTES) {
            if (s_cli) {
                say("[SETUP] The game files are not set up, and halo2_import.exe is missing beside the server. "
                    "Unpack the whole release ZIP again.\n");
                return 0;
            }
            MessageBoxW(NULL, L"The game files are not set up, and halo2_import.exe is missing beside the game.\n\n"
                              L"Unpack the whole release ZIP again, or install with Halo2-Recomp-Setup.",
                        L"Halo 2", MB_ICONERROR);
            return 0;
        }
        /* the server: a Halo 2 disc image in its folder, before asking */
        for (i = 0; i < n && !have; i++) {
            DWORD code;
            say_w("[SETUP] no game files yet: trying %s\n", discs[i]);
            wcscpy_s(j.source, MAX_PATH, discs[i]);
            j.mappack = 0;
            code = run_job(&j);
            if (code == 0) {
                say("[SETUP] game files ready (every file checked)\n");
                have = 1;
                used = i;
            } else if (code == 3 || code == 4) {
                say_w("[SETUP] %s is not the Halo 2 disc\n", discs[i]);
            } else {
                char e[600];
                WideCharToMultiByte(CP_UTF8, 0, s_error[0] ? s_error : code_text(code), -1, e, sizeof e, NULL, NULL);
                say_w("[SETUP] the game files could not be set up from %s:\n", discs[i]);
                say("[SETUP] ");
                say(e);
                say("\n");
                if (s_cli) return 0;
                break;                  /* the tray server: the picker below says it again and asks */
            }
        }
        if (!have && s_cli) {
            char t[MAX_PATH + 400];
            snprintf(t, sizeof t,
                     "[SETUP] No game files yet, and no Halo 2 disc image in %s.\n"
                     "[SETUP] Put your Halo 2 disc image (.iso or .xiso; Halo 2 USA/Europe) in that folder and start "
                     "the server again. The Halo 2 Multiplayer Map Pack disc image can go beside it (optional).\n", root);
            say(t);
            return 0;
        }
        if (!have) {
            fprintf(stderr, "[SETUP] no game files yet: asking for the disc\n");
            if (MessageBoxW(NULL, L"Halo 2 needs your own Halo 2 disc (USA, Europe), once.\n\n"
                                  L"Next, pick its disc image (.iso or .xiso), or default.xbe in a folder of the disc's "
                                  L"files. The game copies the 79 files it uses (about 4.7 GB) into game_files beside it "
                                  L"and checks each one. Title update 1.5 is made from the disc.",
                            L"Halo 2", MB_OKCANCEL | MB_ICONINFORMATION) != IDOK)
                return 0;
            for (;;) {
                DWORD code;
                if (!pick_source(j.source, MAX_PATH))
                    return 0;
                j.mappack = 0;
                code = run_job(&j);
                if (code == 0) {
                    fprintf(stderr, "[SETUP] game files ready\n");
                    break;
                }
                fprintf(stderr, "[SETUP] import failed with code %lu\n", (unsigned long)code);
                swprintf_s(msg, sizeof msg / sizeof msg[0], L"%s\n\nPick the disc again?",
                           s_error[0] ? s_error : code_text(code));
                if (MessageBoxW(NULL, msg, L"Halo 2", MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY)
                    return 0;
            }
        }
    }

    /* the server: the Map Pack's maps from its disc image, once (data\mappack.txt is written when they are in) */
    snprintf(marker, sizeof marker, "%s\\%s\\mappack.txt", root, h2_data_name());
    if (server) server_mappack_from_game(root);
    if (server && n && GetFileAttributesA(marker) == INVALID_FILE_ATTRIBUTES) {
        swprintf_s(j.exe, MAX_PATH, L"%s\\halo2_mappack.exe", wroot);
        swprintf_s(j.dest, MAX_PATH, L"%s\\%S", wroot, h2_data_name());
        if (GetFileAttributesW(j.exe) != INVALID_FILE_ATTRIBUTES)
            for (i = 0; i < n; i++) {
                DWORD code;
                if (i == used) continue;
                wcscpy_s(j.source, MAX_PATH, discs[i]);
                j.mappack = 1;
                code = run_job(&j);
                if (code == 0) {
                    say_w("[SETUP] Map Pack maps installed from %s\n", discs[i]);
                    break;
                }
                if (code == 3 || code == 4) continue;   /* not the Map Pack disc: quietly the next one */
                say_w("[SETUP] the Map Pack maps could not be installed from %s (the server starts without them)\n",
                      discs[i]);
                break;
            }
    }
    return 1;
}
