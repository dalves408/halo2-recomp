/* halo2_voices: adds a voice pack from the player's own Halo 2 disc of another region (issue #14).
 *
 *   halo2_voices <source> <install dir> [--lang ja|de|fr|es|it|ko|zh]
 *
 * <source> is that disc's image (.iso: a full Redump image or a plain XISO) or a folder holding its files. Only the 15
 * campaign maps and single_player_shared.map differ between the discs of the 1.0 game: they go to
 * <install dir>\Voices\<Language>\ (src/h2_voices.h), and the game uses them while its Language setting is that
 * language. A game set up from another region's disc (halo2_import.c, issue #63) has no English campaign files: for it
 * the USA/Europe disc's go to their usual place, game_files\maps. The game's own files are not touched. The folder is filled under a .part name and renamed once every file
 * is right, so a stopped copy is never taken for a pack.
 *
 * The discs in voices_manifest.h are known by their file sizes: their language is found here and every file is
 * checked against its SHA-256. Another region's disc needs --lang (the player says which language it speaks); its files
 * are then checked only for being a complete set of the same game version (mainmenu.map and shared.map are the same on
 * every disc).
 *
 * stdout: "LANG <code> <name>", "PROGRESS done total", "ERROR <text>", "OK <text>". Exit codes: 0 ok, 2 source not found,
 * 3 not an Xbox disc image, 4 not a Halo 2 disc of this version, 5 files missing or damaged, 6 cannot write or not
 * enough space, 7 the language is not known (use --lang), 8 the English disc, and the game has its voices. */
#include <windows.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "voices_manifest.h"
#define H2_TIDY_WIDE
#include "../src/h2_tidy.h"

#define SECTOR 2048ull
#define NFILES (VO_FILES + 2)       /* the pack's, then mainmenu.map and shared.map (checked, not copied) */
static const unsigned long long XDVDFS_OFFSETS[] = { 0, 0x18300000ull, 0x0FD90000ull, 0x02080000ull };
static const char *const CODE[8] = { "en", "ja", "de", "fr", "es", "it", "ko", "zh" };
static const char *const NAME[8] = { "English", "Japanese", "German", "French", "Spanish", "Italian", "Korean", "Chinese" };

static unsigned long long g_done, g_total;
static HANDLE g_img = INVALID_HANDLE_VALUE;
static unsigned long long g_base;
static struct { unsigned long long sector, size; int found; } g_disc[NFILES];
static WCHAR g_src_dir[MAX_PATH];   /* a folder source: the one holding the .map files */

static const char *file_name(int k) { return k < VO_FILES ? VO_NAME[k] : VO_SAME_NAME[k - VO_FILES]; }

static void progress(void)
{
    static unsigned long long last = ~0ull;
    if (g_done && g_done >> 22 == last >> 22 && g_done != g_total) return;       /* every 4 MB */
    last = g_done;
    printf("PROGRESS %llu %llu\n", g_done, g_total);
    fflush(stdout);
}

static int copy_checked(HANDLE in, unsigned long long len, const unsigned char *want, const WCHAR *dst, int count)
{   /* 1 ok, 0 damaged, -1 cannot write. want NULL: only the length counts */
    static unsigned char buf[1 << 20];
    unsigned char got[32];
    HANDLE out = INVALID_HANDLE_VALUE;
    unsigned long long left = len;
    BCRYPT_ALG_HANDLE alg;
    BCRYPT_HASH_HANDLE h;
    DWORD n, w;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0)) return -1;
    if (BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0)) { BCryptCloseAlgorithmProvider(alg, 0); return -1; }
    if (dst) {
        out = CreateFileW(dst, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (out == INVALID_HANDLE_VALUE) { BCryptDestroyHash(h); BCryptCloseAlgorithmProvider(alg, 0); return -1; }
    }
    while (left) {
        DWORD ask = left > sizeof buf ? (DWORD)sizeof buf : (DWORD)left;
        if (!ReadFile(in, buf, ask, &n, NULL) || n == 0) break;
        BCryptHashData(h, buf, n, 0);
        if (dst && (!WriteFile(out, buf, n, &w, NULL) || w != n)) {
            CloseHandle(out);
            BCryptDestroyHash(h); BCryptCloseAlgorithmProvider(alg, 0);
            return -1;
        }
        left -= n;
        if (count) { g_done += n; progress(); }
    }
    BCryptFinishHash(h, got, 32, 0);
    BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (dst) CloseHandle(out);
    return !left && (!want || !memcmp(got, want, 32));
}

static int img_read(unsigned long long off, void *buf, DWORD n)
{
    LARGE_INTEGER p;
    DWORD got;
    p.QuadPart = (LONGLONG)off;
    return SetFilePointerEx(g_img, p, NULL, FILE_BEGIN) && ReadFile(g_img, buf, n, &got, NULL) && got == n;
}

/* one XDVDFS directory (a binary tree): finds `name` (a folder) or, name NULL, the files wanted from maps\ */
static int walk(unsigned long long sector, unsigned size, const char *name, unsigned long long *sub, unsigned *sub_n)
{
    unsigned char *d, *seen;
    unsigned st[512], sp = 0;
    int ok = 1;
    if (!size || size > (16u << 20)) return 0;
    d = (unsigned char *)malloc(size);
    seen = (unsigned char *)calloc(1, size / 4 + 1);
    if (!d || !seen || !img_read(g_base + sector * SECTOR, d, size)) { free(d); free(seen); return 0; }
    st[sp++] = 0;
    while (sp) {
        unsigned pos = st[--sp], left, right, nl, k;
        unsigned char *e = d + pos;
        char n[256];
        if (pos + 14 > size || seen[pos / 4]) continue;
        seen[pos / 4] = 1;
        left = e[0] | (e[1] << 8);
        right = e[2] | (e[3] << 8);
        if (left == 0xFFFF) continue;
        nl = e[13];
        if (pos + 14 + nl > size) { ok = 0; continue; }
        memcpy(n, e + 14, nl);
        n[nl] = 0;
        if (name) {
            if ((e[12] & 0x10) && !_stricmp(n, name)) {
                *sub = e[4] | (e[5] << 8) | (e[6] << 16) | ((unsigned)e[7] << 24);
                *sub_n = e[8] | (e[9] << 8) | (e[10] << 16) | ((unsigned)e[11] << 24);
            }
        } else if (!(e[12] & 0x10)) {
            for (k = 0; k < NFILES; k++)
                if (!_stricmp(n, file_name((int)k))) {
                    g_disc[k].sector = e[4] | (e[5] << 8) | (e[6] << 16) | ((unsigned)e[7] << 24);
                    g_disc[k].size = e[8] | (e[9] << 8) | (e[10] << 16) | ((unsigned)e[11] << 24);
                    g_disc[k].found = 1;
                }
        }
        if (left && sp < 511) st[sp++] = left * 4;
        if (right && sp < 511) st[sp++] = right * 4;
    }
    free(d);
    free(seen);
    return ok;
}

static int open_source(const WCHAR *source)
{
    DWORD a = GetFileAttributesW(source);
    unsigned char v[28];
    size_t i;
    int k;
    if (a == INVALID_FILE_ATTRIBUTES) { printf("ERROR The disc image or folder was not found.\n"); return 2; }
    if (a & FILE_ATTRIBUTE_DIRECTORY) {
        const WCHAR *tail[2] = { L"\\maps", L"" };
        for (i = 0; i < 2 && !g_src_dir[0]; i++) {
            WCHAR t[MAX_PATH];
            swprintf_s(t, MAX_PATH, L"%s%s\\single_player_shared.map", source, tail[i]);
            if (GetFileAttributesW(t) != INVALID_FILE_ATTRIBUTES) swprintf_s(g_src_dir, MAX_PATH, L"%s%s", source, tail[i]);
        }
        if (!g_src_dir[0]) { printf("ERROR This folder does not hold a Halo 2 disc's files.\n"); return 4; }
        for (k = 0; k < NFILES; k++) {
            WCHAR n[80], p[MAX_PATH];
            WIN32_FILE_ATTRIBUTE_DATA fa;
            MultiByteToWideChar(CP_ACP, 0, file_name(k), -1, n, 80);
            swprintf_s(p, MAX_PATH, L"%s\\%s", g_src_dir, n);
            if (GetFileAttributesExW(p, GetFileExInfoStandard, &fa) && !(fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                g_disc[k].found = 1;
                g_disc[k].size = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
            }
        }
        return 0;
    }
    g_img = CreateFileW(source, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (g_img == INVALID_HANDLE_VALUE) { printf("ERROR The disc image could not be opened.\n"); return 2; }
    for (i = 0; i < sizeof XDVDFS_OFFSETS / sizeof *XDVDFS_OFFSETS; i++)
        if (img_read(XDVDFS_OFFSETS[i] + 32 * SECTOR, v, 28) && memcmp(v, "MICROSOFT*XBOX*MEDIA", 20) == 0) {
            unsigned long long ms = 0;
            unsigned mn = 0;
            g_base = XDVDFS_OFFSETS[i];
            if (!walk(v[20] | (v[21] << 8) | (v[22] << 16) | ((unsigned)v[23] << 24),
                      v[24] | (v[25] << 8) | (v[26] << 16) | ((unsigned)v[27] << 24), "maps", &ms, &mn)) {
                printf("ERROR The disc image is damaged or incomplete.\n");
                return 5;
            }
            if (!mn) { printf("ERROR This is not a Halo 2 disc.\n"); return 4; }
            if (!walk(ms, mn, NULL, NULL, NULL)) { printf("ERROR The disc image is damaged or incomplete.\n"); return 5; }
            return 0;
        }
    printf("ERROR This is not an Xbox disc image.\n");
    return 3;
}

static int copy_entry(int k, const unsigned char *want, const WCHAR *dst, int count)
{
    int r;
    if (g_img != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER p;
        p.QuadPart = (LONGLONG)(g_base + g_disc[k].sector * SECTOR);
        return SetFilePointerEx(g_img, p, NULL, FILE_BEGIN) ? copy_checked(g_img, g_disc[k].size, want, dst, count) : 0;
    } else {
        WCHAR n[80], src[MAX_PATH];
        HANDLE in;
        MultiByteToWideChar(CP_ACP, 0, file_name(k), -1, n, 80);
        swprintf_s(src, MAX_PATH, L"%s\\%s", g_src_dir, n);
        in = CreateFileW(src, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
        if (in == INVALID_HANDLE_VALUE) return 0;
        r = copy_checked(in, g_disc[k].size, want, dst, count);
        CloseHandle(in);
    }
    return r;
}

static void dir_of(const WCHAR *root, int lang, const WCHAR *ext, WCHAR *out)
{
    WCHAR n[40];
    if (!lang && !ext[0]) { swprintf_s(out, MAX_PATH, L"%s\\game_files\\maps", root); return; }
    MultiByteToWideChar(CP_ACP, 0, NAME[lang], -1, n, 40);
    swprintf_s(out, MAX_PATH, L"%s\\Voices\\%s%s", root, n, ext);
}
/* 1: the game has the English campaign files (by their sizes: a player may have put others there), or is not a set-up game's folder (nothing to add them to) */
static int english_there(const WCHAR *root)
{
    WCHAR dir[MAX_PATH], n[80], p[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA fa;
    int k;
    dir_of(root, 0, L"", dir);
    if (GetFileAttributesW(dir) == INVALID_FILE_ATTRIBUTES) return 1;
    for (k = 0; k < VO_FILES; k++) {
        MultiByteToWideChar(CP_ACP, 0, VO_NAME[k], -1, n, 80);
        swprintf_s(p, MAX_PATH, L"%s\\%s", dir, n);
        if (!GetFileAttributesExW(p, GetFileExInfoStandard, &fa) ||
            (((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow) != VO_DISC[0].f[k].size) return 0;
    }
    return 1;
}
/* the pack's files in a folder (only ours: anything else a player put there stays) and the folder when it is empty */
static void clear_dir(const WCHAR *dir)
{
    int k;
    for (k = 0; k < VO_FILES; k++) {
        WCHAR n[80], p[MAX_PATH];
        MultiByteToWideChar(CP_ACP, 0, VO_NAME[k], -1, n, 80);
        swprintf_s(p, MAX_PATH, L"%s\\%s", dir, n);
        DeleteFileW(p);
    }
    RemoveDirectoryW(dir);
}

int wmain(int argc, wchar_t **argv)
{
    WCHAR part[MAX_PATH], dir[MAX_PATH], root[MAX_PATH];
    int i, k, r, disc = -1, lang = -1, want_lang = -1;
    unsigned long long need = 0;
    g_done = g_total = 0;               /* Android runs this in one process again after a failure (app_setup.c) */
    g_img = INVALID_HANDLE_VALUE;
    g_src_dir[0] = 0;
    memset(g_disc, 0, sizeof g_disc);
    if (argc < 3) {
        printf("usage: halo2_voices <iso or folder> <install dir> [--lang ja|de|fr|es|it|ko|zh]\n");
        return 2;
    }
    for (i = 3; i + 1 < argc; i++)
        if (!wcscmp(argv[i], L"--lang")) {
            char c[8] = "";
            WideCharToMultiByte(CP_ACP, 0, argv[i + 1], -1, c, sizeof c, NULL, NULL);
            for (k = 1; k < 8; k++) if (!_stricmp(c, CODE[k])) want_lang = k;
        }
    if ((r = open_source(argv[1])) != 0) return r;
    for (k = 0; k < NFILES; k++)
        if (!g_disc[k].found) { printf("ERROR This is not a Halo 2 disc, or the image is incomplete.\n"); return 4; }
    for (k = 0; k < 2; k++)
        if (g_disc[VO_FILES + k].size != VO_SAME[k].size) {
            printf("ERROR This disc holds another version of Halo 2.\n");
            return 4;
        }
    for (i = 0; i < (int)(sizeof VO_DISC / sizeof *VO_DISC) && disc < 0; i++) {
        for (k = 0; k < VO_FILES && g_disc[k].size == VO_DISC[i].f[k].size; k++) {}
        if (k == VO_FILES) disc = i;
    }
    if (disc >= 0) lang = VO_DISC[disc].lang;
    if (!GetFullPathNameW(argv[2], MAX_PATH, root, NULL)) wcscpy_s(root, MAX_PATH, argv[2]);
    if (lang == 0 && english_there(root)) { printf("LANG en English\nERROR This is the English disc: its voices are already in the game.\n"); return 8; }
    if (disc < 0) {
        if (want_lang < 0) { printf("ERROR This disc is not known yet: choose the language it speaks.\n"); return 7; }
        lang = want_lang;
        if (copy_entry(VO_FILES, VO_SAME[0].sha256, NULL, 0) != 1) {
            printf("ERROR This disc holds another version of Halo 2, or the image is damaged.\n");
            return 4;
        }
    }
    printf("LANG %s %s\n", CODE[lang], NAME[lang]);
    fflush(stdout);
    if (!lang) {                                                /* what a player put in the English files' place is kept as a pack */
        H2Tidy t;
        h2_tidy_w(root, 2, &t);
    }
    for (k = 0; k < VO_FILES; k++) need += g_disc[k].size;
    g_total = need;
    dir_of(root, lang, L".part", part);
    dir_of(root, lang, L"", dir);
    clear_dir(part);
    SHCreateDirectoryExW(NULL, part, NULL);
    if (GetFileAttributesW(part) == INVALID_FILE_ATTRIBUTES) {
        printf("ERROR Could not write to the install folder.\n");
        return 6;
    }
    {
        ULARGE_INTEGER avail;
        if (GetDiskFreeSpaceExW(part, &avail, NULL, NULL) && avail.QuadPart < need + (64ull << 20)) {
            printf("ERROR Not enough free space: the voices need %.1f GB.\n", need / 1073741824.0);
            RemoveDirectoryW(part);
            return 6;
        }
    }
    progress();
    for (k = 0; k < VO_FILES; k++) {
        WCHAR n[80], dst[MAX_PATH];
        MultiByteToWideChar(CP_ACP, 0, VO_NAME[k], -1, n, 80);
        swprintf_s(dst, MAX_PATH, L"%s\\%s", part, n);
        r = copy_entry(k, disc >= 0 ? VO_DISC[disc].f[k].sha256 : NULL, dst, 1);
        if (r != 1) {
            if (r < 0) printf("ERROR Could not write to the install folder.\n");
            else printf("DAMAGED %s\nERROR The disc image is damaged or incomplete (%s).\n", VO_NAME[k], VO_NAME[k]);
            clear_dir(part);
            return r < 0 ? 6 : 5;
        }
    }
    if (g_img != INVALID_HANDLE_VALUE) CloseHandle(g_img);
    clear_dir(dir);                                             /* an older copy of the same pack */
    if (GetFileAttributesW(dir) != INVALID_FILE_ATTRIBUTES) {   /* something of the player's is in it: file by file */
        for (k = 0; k < VO_FILES; k++) {
            WCHAR n[80], a[MAX_PATH], b[MAX_PATH];
            MultiByteToWideChar(CP_ACP, 0, VO_NAME[k], -1, n, 80);
            swprintf_s(a, MAX_PATH, L"%s\\%s", part, n);
            swprintf_s(b, MAX_PATH, L"%s\\%s", dir, n);
            if (!MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING)) { printf("ERROR Could not write to the install folder.\n"); return 6; }
        }
        RemoveDirectoryW(part);
    } else if (!MoveFileExW(part, dir, 0)) {
        printf("ERROR Could not finish the voice pack (is the game running?).\n");
        return 6;
    }
    g_done = g_total;
    progress();
    printf("OK The %s voices are installed.\n", NAME[lang]);
    return 0;
}
