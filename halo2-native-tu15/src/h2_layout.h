/*
 * h2_layout.h -- where an install keeps its programs, game files and data.
 *
 *   installed (Setup, the release ZIP):   <install>\halo2_recomp.exe, config.exe, ...
 *                                          <install>\game_files\   the disc's files (halo2_import)
 *                                          <install>\data\         settings, key map, saves, identity, logs
 *   development tree:                     <tree>\build-ninja\halo2_recomp.exe, ...
 *                                          <tree>\game\, <tree>\SaveData\
 *
 * The program tells the two apart by the folder it runs from (build-ninja or
 * not), so the game, Config.exe (and its XBOX LIVE tab) and the updater agree without
 * a build switch. The install is portable: nothing outside its folder.
 */
#ifndef H2_LAYOUT_H
#define H2_LAYOUT_H

#include <windows.h>
#include <stdio.h>
#include <string.h>

/* 1 when this program runs from a development tree's build-ninja folder */
static __inline int h2_dev_layout(void)
{
    static int dev = -1;
    if (dev < 0) {
        char p[MAX_PATH], *sl;
        dev = 0;
        if (GetModuleFileNameA(NULL, p, sizeof p) && (sl = strrchr(p, '\\')) != NULL) {
            *sl = 0;
            if ((sl = strrchr(p, '\\')) != NULL && _stricmp(sl + 1, "build-ninja") == 0) dev = 1;
        }
    }
    return dev;
}

/* 1 when this is the Windows dedicated server: -server on the command line (h2server.exe, the "Halo 2 Recomp
 * Server" shortcut). The server shares the game files but keeps all its data in <install>\server, so its
 * profiles, settings, identity and logs never mix with the player's own (user, 2026-12-09). The Linux server
 * has an install folder of its own and keeps data. */
static __inline int h2_server_mode(void)
{
#ifdef H2_LINUX_SERVER
    return 0;
#else
    static int on = -1;
    if (on < 0) {
        const char *c = GetCommandLineA(), *p;
        on = GetEnvironmentVariableA("H2_SERVER_MODE", NULL, 0) > 0;   /* a hand-over or restart of the server */
        for (p = c; p && (p = strstr(p, "-server")) != NULL; p += 7)
            if (p > c && (p[-1] == ' ' || p[-1] == '"' || p[-1] == '-') && (!p[7] || p[7] == ' ' || p[7] == '"')) on = 1;
        if (on) SetEnvironmentVariableA("H2_SERVER_MODE", "1");      /* every process this one starts */
    }
    return on;
#endif
}

static __inline const char *h2_data_name(void)
{
    if (h2_server_mode()) return "server";
    return h2_dev_layout() ? "SaveData" : "data";
}
static __inline const char *h2_game_name(void) { return h2_dev_layout() ? "game" : "game_files"; }

/* <root>\<program>: a program beside the game (build-ninja\ in a development tree) */
static __inline void h2_bin_path(const char *root, const char *program, char *out, size_t n)
{
    if (h2_dev_layout()) snprintf(out, n, "%s\\build-ninja\\%s", root, program);
    else snprintf(out, n, "%s\\%s", root, program);
}

/* <root>\<data>\<rel> ("" for the data folder itself) */
static __inline void h2_data_path(const char *root, const char *rel, char *out, size_t n)
{
    if (rel && *rel) snprintf(out, n, "%s\\%s\\%s", root, h2_data_name(), rel);
    else snprintf(out, n, "%s\\%s", root, h2_data_name());
}

#endif
