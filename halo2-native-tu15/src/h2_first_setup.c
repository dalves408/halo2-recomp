/*
 * h2_first_setup.c -- the first start of a game unpacked from the release ZIP, with no game files yet.
 *
 * Setup and RecompLauncher import the player's disc before the game first starts (installer/halo2_import.c). A
 * player who unpacks the ZIP on its own (by hand, or through a store that installs release ZIPs) has no game_files\
 * yet: then, before the window opens, the game asks for the disc with a file picker -- a disc image (.iso, .xiso), or
 * the default.xbe in a folder of the disc's files -- and runs the same import (halo2_import.exe --prepare, beside the
 * game), with a small progress window. The 79 files are checked against their pinned hashes, as in Setup. A wrong
 * file says why and asks again; Cancel closes the game.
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

typedef struct { WCHAR exe[MAX_PATH], source[MAX_PATH], dest[MAX_PATH]; DWORD code; } Job;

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

    j->code = 99;
    s_error[0] = 0;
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
                if (!strncmp(line, "progress ", 9)) {
                    char *end;
                    double f = strtod(line + 9, &end);
                    if (end != line + 9) {
                        InterlockedExchange(&s_permille, (LONG)(f < 0 ? 0 : f > 1 ? 1000 : f * 1000.0));
                        while (*end == ' ') end++;
                        if (*end) set_status(end);
                        PostMessageW(s_win, WM_APP, 0, 0);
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
    PostMessageW(s_win, WM_APP + 1, 0, 0);
    return 0;
}

static LRESULT CALLBACK win_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_APP) {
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
        DrawTextW(mem, L"Setting up Halo 2 from your disc (once)", -1, &t, DT_LEFT | DT_SINGLELINE);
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
    ShowWindow(s_win, SW_SHOWNORMAL);
    UpdateWindow(s_win);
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

/* 1 when the game can start (its files were there, or are now), 0 when the player cancelled. */
int h2_first_setup(void)
{
    char root[MAX_PATH], xbe[MAX_PATH];
    Job j;
    WCHAR msg[1024];

    if (h2_dev_layout() || getenv("H2_FRAME_HWND"))
        return 1;
    halo2_install_root(root, sizeof root);
    snprintf(xbe, sizeof xbe, "%s\\%s\\default.xbe", root, h2_game_name());
    if (GetFileAttributesA(xbe) != INVALID_FILE_ATTRIBUTES)
        return 1;
    InitializeCriticalSection(&s_lock);
    memset(&j, 0, sizeof j);
    MultiByteToWideChar(CP_ACP, 0, root, -1, j.dest, MAX_PATH);
    swprintf_s(j.exe, MAX_PATH, L"%s\\halo2_import.exe", j.dest);
    wcscat_s(j.dest, MAX_PATH, L"\\game_files");
    if (GetFileAttributesW(j.exe) == INVALID_FILE_ATTRIBUTES) {
        MessageBoxW(NULL, L"The game files are not set up, and halo2_import.exe is missing beside the game.\n\n"
                          L"Unpack the whole release ZIP again, or install with Halo2-Recomp-Setup.",
                    L"Halo 2", MB_ICONERROR);
        return 0;
    }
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
        code = run_with_window(&j);
        if (code == 0) {
            fprintf(stderr, "[SETUP] game files ready\n");
            return 1;
        }
        fprintf(stderr, "[SETUP] import failed with code %lu\n", (unsigned long)code);
        swprintf_s(msg, sizeof msg / sizeof msg[0], L"%s\n\nPick the disc again?",
                   s_error[0] ? s_error : code_text(code));
        if (MessageBoxW(NULL, msg, L"Halo 2", MB_RETRYCANCEL | MB_ICONWARNING) != IDRETRY)
            return 0;
    }
}
