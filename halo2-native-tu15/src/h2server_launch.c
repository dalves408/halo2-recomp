/* h2server.exe - the dedicated server in this terminal (2026-12-08).
 *
 * The game exe is a Windows (GUI) program in the player build: started from cmd or PowerShell with -cli it would
 * share the terminal with the shell, which goes straight back to its prompt and reads the same keys. This console
 * program is what the shell waits for: it starts halo2_recomp.exe -cli beside it, which takes this terminal
 * (H2_CLI_PARENT=1: AttachConsole to us), and returns its exit status when the server stops.
 *
 *   h2server              the server in this terminal (data\server.ini [server] enabled=1)
 *   h2server <args>       passed on, after -cli
 *
 * The same name as the Linux server's program; there plain "h2server" opens the tray and "h2server -cli" the
 * terminal. Without a console (started from Explorer) Windows gives this program a new one. */
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

int wmain(int argc, wchar_t **argv)
{
    wchar_t exe[MAX_PATH], *sl, cmd[4096];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    DWORD code = 1;
    int i;

    if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return 1;
    if ((sl = wcsrchr(exe, L'\\')) != NULL) sl[1] = 0;
    wcsncat(exe, L"halo2_recomp.exe", MAX_PATH - wcslen(exe) - 1);
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
        fwprintf(stderr, L"h2server: %ls not found (h2server.exe goes in the game's folder).\n", exe);
        return 1;
    }
    swprintf(cmd, 4096, L"\"%ls\" -server -cli", exe);   /* -server: <install>\\server, not the game's data */
    for (i = 1; i < argc; i++) {
        if (!_wcsicmp(argv[i], L"-cli") || !_wcsicmp(argv[i], L"--cli") || !_wcsicmp(argv[i], L"-server")) continue;
        wcsncat(cmd, L" \"", 4096 - wcslen(cmd) - 1);
        wcsncat(cmd, argv[i], 4096 - wcslen(cmd) - 1);
        wcsncat(cmd, L"\"", 4096 - wcslen(cmd) - 1);
    }
    SetEnvironmentVariableW(L"H2_CLI_PARENT", L"1");
    SetConsoleCtrlHandler(NULL, TRUE);     /* Ctrl+C is the server's to handle (it stops cleanly); we wait */
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;     /* the terminal (or a pipe) as its stdin/stdout, GUI build too */
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    /* Restart (the web page's button, the console's "restart"): the server leaves serverestart.flag and ends;
     * start it again here, in this terminal (h2_server_ui.inc ui_restart) */
    {
        wchar_t flag[MAX_PATH];
        wcsncpy(flag, exe, MAX_PATH - 1);
        flag[MAX_PATH - 1] = 0;
        if ((sl = wcsrchr(flag, L'\\')) != NULL) sl[1] = 0;
        wcsncat(flag, L"server\\restart.flag", MAX_PATH - wcslen(flag) - 1);
        DeleteFileW(flag);
        for (;;) {
            if (!CreateProcessW(exe, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
                fwprintf(stderr, L"h2server: cannot start %ls (error %lu)\n", exe, GetLastError());
                return 1;
            }
            CloseHandle(pi.hThread);
            WaitForSingleObject(pi.hProcess, INFINITE);
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hProcess);
            if (!DeleteFileW(flag)) break;     /* no flag: it stopped for good */
            fwprintf(stdout, L"h2server: starting the server again\n");
            fflush(stdout);
        }
    }
    return (int)code;
}
