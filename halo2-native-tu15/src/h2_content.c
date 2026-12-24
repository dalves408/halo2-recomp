/* h2_content.c: downloaded content (the map packs) signed for the hard-drive key the game runs with.
 *
 * Each package in <data>\TDATA\4d530064\$c\<offering id>\ has a ContentMeta.xbx whose first 20 bytes are
 * HMAC-SHA1(HMAC-SHA1(hard-drive key, title id), header from +0x14), and XAPI drops a package whose digest does not
 * match. The key is the player's console's when a console identity is given, else 16 zero bytes (kernel_bridge.c,
 * XboxHDKey). Packs installed from the Map Pack disc (halo2_mappack) are signed for zero bytes, and packs downloaded
 * from Insignia for the identity's key, so adding or removing an identity would hide them. At every start, before the
 * game runs, a ContentMeta.xbx that does not match the current key is signed again for it. Nothing else in the file
 * changes, and a package already right is not written. Uplift and
 * District made by version 1.2.4 are deleted first (vista_drop). */
#include <windows.h>
#include <bcrypt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "settings.h"
#include "h2_layout.h"
#include "vista_maps.h"
#include "h2_maps.h"

int xbox_ConsoleHdKey(uint8_t out[16]);

static int hmac_sha1(const uint8_t *key, ULONG kn, const uint8_t *d, ULONG n, uint8_t out[20])
{
    BCRYPT_ALG_HANDLE a;
    BCRYPT_HASH_HANDLE h;
    int ok = 0;
    if (BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA1_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG)) return 0;
    if (!BCryptCreateHash(a, &h, NULL, 0, (PUCHAR)key, kn, 0)) {
        ok = !BCryptHashData(h, (PUCHAR)d, n, 0) && !BCryptFinishHash(h, out, 20, 0);
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(a, 0);
    return ok;
}

/* 1 signed again, 0 already right, -1 not a content header or not writable */
static int resign(const char *path, const uint8_t hdkey[16])
{
    uint8_t b[8192], key[20], dig[20];
    HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    DWORD n = 0, w;
    uint32_t hdr, tid;
    int r = -1;
    if (f == INVALID_HANDLE_VALUE) return -1;
    if (ReadFile(f, b, sizeof b, &n, NULL) && n >= 0x28 && !memcmp(b + 20, "XCSF", 4)) {
        memcpy(&hdr, b + 0x18, 4);
        memcpy(&tid, b + 0x24, 4);
        if (hdr > 0x14 && hdr <= n && hmac_sha1(hdkey, 16, (uint8_t *)&tid, 4, key) &&
            hmac_sha1(key, 20, b + 0x14, hdr - 0x14, dig)) {
            if (!memcmp(dig, b, 20)) r = 0;
            else {
                LARGE_INTEGER z;
                z.QuadPart = 0;
                r = SetFilePointerEx(f, z, NULL, FILE_BEGIN) && WriteFile(f, dig, 20, &w, NULL) && w == 20 ? 1 : -1;
            }
        }
    }
    CloseHandle(f);
    return r;
}

/* ---- Uplift and District made by version 1.2.4 (vista_maps.h) ----
 * Deleted, not repaired (user, 2026-12-21): the player runs the Vista disc through the converter again. Only the
 * package's own files go, its header last, so a run cut short is finished at the next start. g_h2_vista_removed tells
 * the player (main.c, linux_menu.c). Returns 1 when the package is gone. */
int g_h2_vista_removed;

static int vista_drop(const char *pkg, const char *meta)
{
    static const char *const files[] = { "needle.map", "street_sweeper.map", "patch_v3.lvl", "ContentImage.xbx" };
    char p[MAX_PATH];
    int i, ok = 1;
    if (!vista_maps_old(meta)) return 0;
    for (i = 0; i < 4; i++) {
        snprintf(p, sizeof p, "%s\\%s", pkg, files[i]);
        if (!DeleteFileA(p) && GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) ok = 0;
    }
    ok = ok && DeleteFileA(meta);
    if (ok) {
        RemoveDirectoryA(pkg);                  /* stays when the player keeps something else in it */
        g_h2_vista_removed = 1;
    }
    fprintf(stderr, ok ? "[CONTENT] Uplift and District were made by an older version and have been removed: convert your Halo 2 for "
                         "Windows Vista disc again to play them\n"
                       : "[CONTENT] Uplift and District were made by an older version and could not be removed\n");
    return ok;
}

void halo2_content_sign(void)
{
    uint8_t hdkey[16];
    char root[MAX_PATH], dir[MAX_PATH], pat[MAX_PATH], meta[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int fixed = 0, bad = 0, n = 0;
    h2_maps_start();                    /* a server's community maps first: they are packages too */
    memset(hdkey, 0, sizeof hdkey);
    xbox_ConsoleHdKey(hdkey);
    halo2_install_root(root, sizeof root);
    h2_data_path(root, "TDATA\\4d530064\\$c", dir, sizeof dir);
    snprintf(pat, sizeof pat, "%s\\*", dir);
    if ((h = FindFirstFileA(pat, &fd)) == INVALID_HANDLE_VALUE) return;
    do {
        int r;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.') continue;
        snprintf(meta, sizeof meta, "%s\\%s\\ContentMeta.xbx", dir, fd.cFileName);
        if (GetFileAttributesA(meta) == INVALID_FILE_ATTRIBUTES) {
            /* Linux names are case-sensitive and the Map Pack disc writes contentmeta.xbx: the game finds it either
             * way (the kernel matches names without case), so this must too, or the server never re-signs the
             * packages and the game ignores them (Unraid, 2026-12-08) */
            snprintf(meta, sizeof meta, "%s\\%s\\contentmeta.xbx", dir, fd.cFileName);
            if (GetFileAttributesA(meta) == INVALID_FILE_ATTRIBUTES) continue;
        }
        if (!strcmp(fd.cFileName, "4d530064000000a0")) {
            snprintf(pat, sizeof pat, "%s\\%s", dir, fd.cFileName);
            if (vista_drop(pat, meta)) continue;
        }
        n++;
        r = resign(meta, hdkey);
        if (r > 0) fixed++;
        else if (r < 0) bad++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    SecureZeroMemory(hdkey, sizeof hdkey);
    fprintf(stderr, "[CONTENT] %d downloaded content package(s); %d signed again for this hard-drive key%s\n",
            n, fixed, bad ? "; some could not be read or written" : "");
}
