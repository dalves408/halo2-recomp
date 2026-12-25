/* h2_maps.c: maps a System Link server plays and a player lacks (user, 2026-12-23).
 *
 * Two kinds:
 *   - Microsoft's (the Map Packs, Uplift, District): a server never sends them. The player is told which are missing and
 *     where they come from: the in-game content download (Insignia) or their own disc.
 *   - community maps, whose authors agreed to them being passed on: the server's owner puts the package in
 *     <server>\community_maps\<any name>\ with a community.ini that names the author and says how they agreed. The
 *     server installs it for itself and offers it to the players in its lobby, who are asked before anything is
 *     fetched. Both ends refuse a map that is Microsoft's, by its geometry (h2_mapcheck.h), whatever it is called.
 *
 * A package is an ordinary content folder: ContentMeta.xbx, the map list entry (patch_v3.lvl, patch.lvl),
 * ContentImage.xbx and its .map files. Its id (ContentMeta +0x28) must be 00C00000..00CFFFFF, so it can't take the
 * place of a real one.
 *
 * On the wire ("XBLM" datagrams, nvnet_link.c, over the System Link port already open between the two), after a type
 * and a version byte:
 *   L  server -> players, every 5 s: token, list id, part i of n, the server's MAC, kind and
 *        'm' leaf\0name\0 ...                                    the playlist's maps
 *        'c' id, bytes, files, manifest size (16 bits), the manifest's SHA-256, title\0author\0leaf leaf ...\0
 *   G  player -> server: token, package id, file (255: the manifest), n, n piece numbers (32 at most)
 *   D  server -> player: package id, file, 0, piece number, up to 1200 bytes
 *   I  player -> server: token, package id: installed (the server stops skipping its maps)
 *   V  server -> players, twice a second in a map vote: token, the server's MAC, vote id, seconds left, n, votes for each of
 *      3, this player's vote (255: none), the winner (254: still running, 255: none), type\0map\0file name\0 of each
 *   N  server -> players: token, the server's MAC, the name of the lobby's map (48) and its file name (48), when some of them don't have it
 *   W  player -> server: token, vote id, the player's MAC, choice
 * A game takes the list only of the server whose lobby it is in (the MAC is one of the lobby's members): every server on
 * the network pings the games it hears. The token is made from the player's address, so only a machine that receives there can ask. The manifest lists each
 * file's name, size and SHA-256 and the list's hash covers the manifest, so every byte is checked. A server sends at
 * most RATE bytes a second to all players together. */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gen/recomp_types.h"
#include "settings.h"
#if defined(H2_MAPS_NO_TR)               /* the dedicated server (linux-server/CMakeLists.txt) */
#define T(s) (s)                        /* no menus, so no translations in it */
#else
#include "h2_lang.h"
#include "h2_voices.h"
#endif
#include "h2_layout.h"
#include "h2_mapcheck.h"
#include "h2_maps.h"

typedef struct { uint32_t ip; uint16_t port; } NvlinkAddr;       /* nvnet_link.h */
void nvlink_set_map_handler(void (*cb)(const uint8_t *msg, int n, const NvlinkAddr *from, int from_server));
int  nvlink_players(NvlinkAddr *out, int max);
int  nvlink_map_send(const NvlinkAddr *to, const void *msg, int n);
void nvlink_own_mac(uint8_t mac[6]);
int  h2_server_on(void);
void halo2_content_sign(void);          /* h2_content.c */
extern volatile LONG g_h2_screen_id;      /* h2_diag.c: the menu screen opened last (14: a lobby) */

#define PIECE 1200u
#define ASK_MAX 32                      /* pieces asked for in one datagram */
#define RATE (2500u * 1024u)
#define BURST (RATE / 8)
#define FILES_MAX 12
#define PKG_MAX 16
#define PKG_BYTES_MAX (400u << 20)
#define ID_FIRST 0x00C00000u
#define ID_LAST 0x00CFFFFFu
#define MANIFEST 255

/* ---- SHA-256 ---- */
static const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,
    0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,
    0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,
    0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,
    0xd192e819,0xd6990624,0xf40e3585,0x106aa070,0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,
    0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
#define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))
static void sha_block(uint32_t h[8], const uint8_t *p)
{
    uint32_t w[64], v[8], a, b;
    int i;
    for (i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (; i < 64; i++)
        w[i] = w[i - 16] + w[i - 7] + (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3)) +
               (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10));
    memcpy(v, h, 32);
    for (i = 0; i < 64; i++) {
        a = v[7] + (ROR(v[4], 6) ^ ROR(v[4], 11) ^ ROR(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + K256[i] + w[i];
        b = (ROR(v[0], 2) ^ ROR(v[0], 13) ^ ROR(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 28);
        v[4] += a;
        v[0] = a + b;
    }
    for (i = 0; i < 8; i++) h[i] += v[i];
}
static void sha_of(const uint8_t *p, size_t n, uint8_t out[32])
{
    uint32_t h[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
    uint8_t t[128] = { 0 };
    size_t r = n % 64, tn = r < 56 ? 64 : 128, i;
    for (i = 0; i + 64 <= n; i += 64) sha_block(h, p + i);
    if (r) memcpy(t, p + i, r);
    t[r] = 0x80;
    for (i = 0; i < 8; i++) t[tn - 1 - i] = (uint8_t)((uint64_t)n * 8 >> (8 * i));
    sha_block(h, t);
    if (tn == 128) sha_block(h, t + 64);
    for (i = 0; i < 32; i++) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}
static void sha_text(const uint8_t *p, size_t n, char out[65])
{
    uint8_t h[32];
    int i;
    sha_of(p, n, h);
    for (i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", h[i]);
}

/* ---- both ends ---- */
typedef struct { char name[48], path[MAX_PATH]; uint32_t size; } PFile;
typedef struct {
    uint32_t id, bytes;
    uint8_t sha[32];                    /* of the manifest */
    char title[64], author[64], leafs[160];
    int nfiles, manifest_n;
    PFile f[FILES_MAX];
    char *manifest;
    volatile LONG sent;                 /* times its last piece went out */
} Pkg;

static CRITICAL_SECTION s_cs;
static volatile LONG s_ready;
static char s_note[260];
static volatile LONG s_note_seq;

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static unsigned to_mb(uint32_t bytes) { unsigned m = (bytes + (1u << 19)) >> 20; return m ? m : 1; }
static void note(const char *text)
{
    EnterCriticalSection(&s_cs);
    snprintf(s_note, sizeof s_note, "%s", text);
    LeaveCriticalSection(&s_cs);
    InterlockedIncrement(&s_note_seq);
}
/* a save that could not be written (kernel_saveguard.c): the same line at the top tells the player, as the game does not */
extern void (*xbox_save_failed_hook)(int restored);
static void save_failed(int back)
{
    note(back ? T("The game could not be saved. Is the disk full? Your last save is kept.")
              : T("The game could not be saved. Is the disk full?"));
}
int h2_maps_note(int *seq, char *out, size_t n)
{
    LONG q = s_note_seq;
    if (!s_ready || q == *seq) return 0;
    *seq = q;
    EnterCriticalSection(&s_cs);
    snprintf(out, n, "%s", s_note);
    LeaveCriticalSection(&s_cs);
    return out[0] != 0;
}
static uint8_t *slurp(const char *path, uint32_t max, uint32_t *n)
{
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER sz;
    uint8_t *b = NULL;
    DWORD got = 0;
    if (f == INVALID_HANDLE_VALUE) return NULL;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= (LONGLONG)max && (b = (uint8_t *)malloc((size_t)sz.QuadPart)) != NULL &&
        (!ReadFile(f, b, (DWORD)sz.QuadPart, &got, NULL) || got != (DWORD)sz.QuadPart)) { free(b); b = NULL; }
    CloseHandle(f);
    *n = got;
    return b;
}
static int spit(const char *path, const void *b, uint32_t n)
{
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD w = 0;
    int ok;
    if (f == INVALID_HANDLE_VALUE) return 0;
    ok = WriteFile(f, b, n, &w, NULL) && w == n;
    CloseHandle(f);
    if (!ok) DeleteFileA(path);
    return ok;
}
/* the names a package may hold, and nothing else: no folders, no other kinds of file */
static int name_ok(const char *s)
{
    size_t n = strlen(s), i;
    if (!strcmp(s, "ContentMeta.xbx") || !strcmp(s, "ContentImage.xbx") || !strcmp(s, "patch.lvl") || !strcmp(s, "patch_v3.lvl")) return 1;
    if (n < 5 || n > 36 || strcmp(s + n - 4, ".map")) return 0;
    for (i = 0; i < n - 4; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '_')) return 0;
    return 1;
}
/* printable, for the screen and the log: text another machine sent */
static void clean(char *s)
{
    for (; *s; s++) if ((unsigned char)*s < 32 || *s == 127) *s = ' ';
}
static void content_dir(uint32_t id, char *out, size_t n)
{
    char root[MAX_PATH], rel[64];
    halo2_install_root(root, sizeof root);
    snprintf(rel, sizeof rel, id ? "TDATA\\4d530064\\$c\\4d530064%08x" : "TDATA\\4d530064\\$c", id);
    h2_data_path(root, rel, out, n);
}
static uint32_t meta_id(const uint8_t *b, uint32_t n)
{
    return n >= 0x88 && !memcmp(b + 0x14, "XCSF", 4) && rd32(b + 0x24) == 0x4d530064u ? rd32(b + 0x28) : 0;
}
static void make_dirs(const char *path)
{
    char p[MAX_PATH];
    size_t i;
    snprintf(p, sizeof p, "%s", path);
    for (i = 3; p[i]; i++)
        if (p[i] == '\\' || p[i] == '/') { char c = p[i]; p[i] = 0; CreateDirectoryA(p, NULL); p[i] = c; }
    CreateDirectoryA(p, NULL);
}
/* one file of a package, checked by what it is. NULL: fine; else why not (which: Microsoft's map it is). */
static const char *file_bad(const char *name, const uint8_t *b, uint32_t n, uint32_t id, char *which, size_t wn)
{
    size_t l = strlen(name);
    which[0] = 0;
    if (!strcmp(name, "ContentMeta.xbx")) return n > 65536 || meta_id(b, n) != id ? "its ContentMeta.xbx is not for this package" : NULL;
    if (l > 4 && !strcmp(name + l - 4, ".map")) {
        int r = h2_map_check(b, n, which, wn);
        return r > 0 ? "it holds one of Microsoft's maps" : r < 0 ? "a .map file in it is not a Halo 2 (Xbox) multiplayer map" : NULL;
    }
    return n > (4u << 20) ? "a file in it is too large" : NULL;
}

/* ---- the server ---- */
static Pkg s_pkg[PKG_MAX];
static int s_npkg;
static uint8_t s_secret[16];
static uint32_t s_list_id;
static char s_pairs[2400];
static int s_pairs_n;

static volatile LONG s_got;            /* a bit for each package a player has just installed */
static int random_bytes(uint8_t *p, int n);
static uint32_t token_for(const NvlinkAddr *a)
{
    uint8_t m[22], h[32];
    memcpy(m, s_secret, 16); memcpy(m + 16, &a->ip, 4); memcpy(m + 20, &a->port, 2);
    sha_of(m, sizeof m, h);
    return rd32(h) | 1u;
}

static void pkg_scan_one(const char *dir, const char *folder)
{
    static const char *const FIXED[] = { "ContentMeta.xbx", "ContentImage.xbx", "patch.lvl", "patch_v3.lvl" };
    static char man[FILES_MAX * 140];
    char path[MAX_PATH], how[200], cdir[MAX_PATH], which[40], hx[65];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    Pkg *p = &s_pkg[s_npkg];
    const char *bad = NULL;
    uint8_t *b;
    uint32_t n = 0;
    int i, maps = 0, lvl = 0, mn = 0;
    memset(p, 0, sizeof *p);
    which[0] = 0;
    snprintf(path, sizeof path, "%s\\%s\\community.ini", dir, folder);
    GetPrivateProfileStringA("map", "title", "", p->title, sizeof p->title, path);
    GetPrivateProfileStringA("map", "author", "", p->author, sizeof p->author, path);
    GetPrivateProfileStringA("map", "permission", "", how, sizeof how, path);
    clean(p->title); clean(p->author); clean(how);
    if (!p->title[0] || !p->author[0] || strlen(how) < 8) {
        fprintf(stderr, "[MAPS] community_maps\\%s is not offered: its community.ini needs title, author and permission (how the author agreed)\n", folder);
        return;
    }
    for (i = 0; i < 4; i++) {
        PFile *f = &p->f[p->nfiles];
        snprintf(f->path, sizeof f->path, "%s\\%s\\%s", dir, folder, FIXED[i]);
        if (GetFileAttributesA(f->path) == INVALID_FILE_ATTRIBUTES) continue;
        snprintf(f->name, sizeof f->name, "%s", FIXED[i]);
        p->nfiles++;
        if (i >= 2) lvl = 1;
    }
    snprintf(path, sizeof path, "%s\\%s\\*", dir, folder);
    if ((h = FindFirstFileA(path, &fd)) != INVALID_HANDLE_VALUE) {
        do {
            PFile *f = &p->f[p->nfiles];
            char low[64];
            size_t l;
            snprintf(low, sizeof low, "%s", fd.cFileName);
            for (l = 0; low[l]; l++) if (low[l] >= 'A' && low[l] <= 'Z') low[l] += 32;
            if (l < 5 || strcmp(low + l - 4, ".map") || p->nfiles >= FILES_MAX) continue;
            snprintf(f->path, sizeof f->path, "%s\\%s\\%s", dir, folder, fd.cFileName);
            snprintf(f->name, sizeof f->name, "%.47s", low);
            p->nfiles++;
            l = strlen(p->leafs);
            snprintf(p->leafs + l, sizeof p->leafs - l, "%s%.*s", maps ? " " : "", (int)strlen(low) - 4, low);
            maps++;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    snprintf(path, sizeof path, "%s\\%s\\ContentMeta.xbx", dir, folder);
    if ((b = slurp(path, 65536, &n)) != NULL) { p->id = meta_id(b, n); free(b); }
    if (!p->id) bad = "it has no ContentMeta.xbx for Halo 2";
    else if (p->id < ID_FIRST || p->id > ID_LAST) bad = "its package id must be 00C00000 to 00CFFFFF";
    else if (!maps || !lvl) bad = "it needs a .map file and its patch_v3.lvl";
    for (i = 0; !bad && i < s_npkg; i++) if (s_pkg[i].id == p->id) bad = "another package has the same id";
    for (i = 0; !bad && i < p->nfiles; i++) {
        PFile *f = &p->f[i];
        if (!name_ok(f->name)) { bad = "a map's file name may only have a-z, 0-9 and _ (32 at most)"; break; }
        if (!(b = slurp(f->path, H2_MAP_MAX, &f->size))) { bad = "a file cannot be read, or is larger than the game loads"; break; }
        bad = file_bad(f->name, b, f->size, p->id, which, sizeof which);
        sha_text(b, f->size, hx);
        free(b);
        p->bytes += f->size;
        mn += snprintf(man + mn, sizeof man - (size_t)mn, "%s %u %s\n", f->name, (unsigned)f->size, hx);
        if (p->bytes > PKG_BYTES_MAX) bad = "it is larger than 400 MB";
    }
    if (bad) {
        fprintf(stderr, "[MAPS] community_maps\\%s is not offered: %s%s%s%s\n", folder, bad, which[0] ? " (" : "", which, which[0] ? ")" : "");
        return;
    }
    if (!(p->manifest = (char *)malloc((size_t)mn + 1))) return;
    memcpy(p->manifest, man, (size_t)mn + 1);
    p->manifest_n = mn;
    sha_of((const uint8_t *)man, (size_t)mn, p->sha);
    /* the server's own game plays it too: a copy in its content folder */
    content_dir(p->id, cdir, sizeof cdir);
    make_dirs(cdir);
    for (i = 0; i < p->nfiles; i++) {
        snprintf(path, sizeof path, "%s\\%s", cdir, p->f[i].name);
        CopyFileA(p->f[i].path, path, FALSE);
    }
    fprintf(stderr, "[MAPS] offering \"%s\" by %s (%s), %u MB; permission: %s\n", p->title, p->author, p->leafs, to_mb(p->bytes), how);
    s_npkg++;
}

static void srv_scan(void)
{
    static const char HELP[] =
        "Community maps this server passes on to its players\r\n\r\n"
        "Put each map's package in a folder of its own here: ContentMeta.xbx, patch_v3.lvl, ContentImage.xbx and the\r\n"
        ".map file. Add a file named community.ini:\r\n\r\n"
        "[map]\r\ntitle=My Map\r\nauthor=The map's author\r\n"
        "permission=how the author agreed, e.g. their post of 2026-12-20 allows sharing\r\n\r\n"
        "Only maps whose author agreed. Microsoft's own maps are refused, whatever they are called: players get those\r\n"
        "from Insignia or from their discs. The package's id must be 00C00000 to 00CFFFFF. Players who lack a map are\r\n"
        "asked before it is downloaded. This folder is read when the server starts.\r\n";
    char dir[MAX_PATH], pat[MAX_PATH], root[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int i;
    halo2_install_root(root, sizeof root);
    h2_data_path(root, "community_maps", dir, sizeof dir);
    if (GetFileAttributesA(dir) == INVALID_FILE_ATTRIBUTES) {
        make_dirs(dir);
        snprintf(pat, sizeof pat, "%s\\README.txt", dir);
        spit(pat, HELP, sizeof HELP - 1);
        return;
    }
    snprintf(pat, sizeof pat, "%s\\*", dir);
    if ((h = FindFirstFileA(pat, &fd)) == INVALID_HANDLE_VALUE) return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != '.' && s_npkg < PKG_MAX) pkg_scan_one(dir, fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    for (i = 0; i < s_npkg; i++) s_list_id = s_list_id * 31u + rd32(s_pkg[i].sha);
}
int h2_maps_offered(void) { return s_npkg; }
int h2_maps_installed(char *leafs, size_t n)
{
    LONG g = InterlockedExchange(&s_got, 0);
    int i;
    size_t o = 0;
    leafs[0] = 0;
    for (i = 0; i < s_npkg; i++)
        if ((g >> i & 1) && o + strlen(s_pkg[i].leafs) + 3 < n) o += (size_t)snprintf(leafs + o, n - o, " %s ", s_pkg[i].leafs);
    return o != 0;
}
int h2_maps_describe(int i, char *title, size_t tn, char *author, size_t an, char *maps, size_t mn, unsigned *mb, unsigned *sent)
{
    if (i < 0 || i >= s_npkg) return 0;
    snprintf(title, tn, "%s", s_pkg[i].title);
    snprintf(author, an, "%s", s_pkg[i].author);
    snprintf(maps, mn, "%s", s_pkg[i].leafs);
    *mb = to_mb(s_pkg[i].bytes);
    *sent = (unsigned)s_pkg[i].sent;
    return 1;
}
void h2_maps_playlist(const char *pairs, int bytes)
{
    if (!s_ready || bytes < 0 || bytes > (int)sizeof s_pairs) return;
    EnterCriticalSection(&s_cs);
    memcpy(s_pairs, pairs, (size_t)bytes);
    s_pairs_n = bytes;
    LeaveCriticalSection(&s_cs);
}
/* the list to every player */
#define LIST_PARTS (PKG_MAX + 3)
static void srv_list(void)
{
    static uint8_t part[LIST_PARTS][1300];
    int len[LIST_PARTS], n = 0, i, k, np;
    NvlinkAddr to[16];
    uint32_t id = s_list_id;
    if ((np = nvlink_players(to, 16)) <= 0) return;
    EnterCriticalSection(&s_cs);
    for (i = 0; i < s_pairs_n && n < 3; n++) {      /* the playlist's maps, whole pairs in each part */
        uint8_t *b = part[n];
        int o = 19;
        while (i < s_pairs_n) {
            int l = (int)strlen(s_pairs + i) + 1;
            l += (int)strlen(s_pairs + i + l) + 1;
            if (o + l > 1100) break;
            memcpy(b + o, s_pairs + i, (size_t)l);
            for (k = 0; k < l; k++) id = (id ^ (uint8_t)s_pairs[i + k]) * 16777619u;
            o += l; i += l;
        }
        b[18] = 'm';
        len[n] = o;
    }
    LeaveCriticalSection(&s_cs);
    for (i = 0; i < s_npkg; i++, n++) {
        uint8_t *b = part[n];
        const Pkg *p = &s_pkg[i];
        int o = 62;
        b[18] = 'c';
        wr32(b + 19, p->id); wr32(b + 23, p->bytes); b[27] = (uint8_t)p->nfiles;
        b[28] = (uint8_t)p->manifest_n; b[29] = (uint8_t)(p->manifest_n >> 8);
        memcpy(b + 30, p->sha, 32);
        o += snprintf((char *)b + o, 80, "%s", p->title) + 1;
        o += snprintf((char *)b + o, 80, "%s", p->author) + 1;
        o += snprintf((char *)b + o, 180, "%s", p->leafs) + 1;
        len[n] = o;
    }
    for (k = 0; k < np; k++)
        for (i = 0; i < n; i++) {
            uint8_t *b = part[i];
            b[0] = 'L'; b[1] = 1;
            wr32(b + 2, token_for(&to[k])); wr32(b + 6, id | 1u);
            b[10] = (uint8_t)i; b[11] = (uint8_t)n;
            nvlink_own_mac(b + 12);
            nvlink_map_send(&to[k], b, len[i]);
        }
}
/* network thread: a player asks for pieces */
static void srv_asked(const uint8_t *m, int n, const NvlinkAddr *from)
{
    static HANDLE f = INVALID_HANDLE_VALUE;
    static const PFile *open_f;
    static DWORD last;
    static uint32_t budget;
    uint8_t d[12 + PIECE];
    DWORD now = GetTickCount(), got;
    Pkg *p = NULL;
    int i, cnt, file;
    if (n < 12 || rd32(m + 2) != token_for(from)) return;
    for (i = 0; i < s_npkg; i++) if (s_pkg[i].id == rd32(m + 6)) p = &s_pkg[i];
    file = m[10]; cnt = m[11];
    if (!p || cnt > ASK_MAX || n < 12 + 4 * cnt || (file != MANIFEST && file >= p->nfiles)) return;
    if (now - last > 1000) budget = BURST;
    else { uint64_t b = budget + (uint64_t)RATE * (now - last) / 1000; budget = b > BURST ? BURST : (uint32_t)b; }
    last = now;
    d[0] = 'D'; d[1] = 1;
    wr32(d + 2, p->id); d[6] = (uint8_t)file; d[7] = 0;
    for (i = 0; i < cnt; i++) {
        uint32_t piece = rd32(m + 12 + 4 * i), size = file == MANIFEST ? (uint32_t)p->manifest_n : p->f[file].size, o, l;
        if (piece >= (size + PIECE - 1) / PIECE) return;
        o = piece * PIECE;
        l = size - o < PIECE ? size - o : PIECE;
        if (budget < l) return;                 /* it is asked for again */
        budget -= l;
        wr32(d + 8, piece);
        if (file == MANIFEST) memcpy(d + 12, p->manifest + o, l);
        else {
            LARGE_INTEGER at;
            if (open_f != &p->f[file]) {
                if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
                f = CreateFileA(p->f[file].path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
                open_f = f == INVALID_HANDLE_VALUE ? NULL : &p->f[file];
                if (!open_f) return;
            }
            at.QuadPart = o;
            if (!SetFilePointerEx(f, at, NULL, FILE_BEGIN) || !ReadFile(f, d + 12, l, &got, NULL) || got != l) return;
            if (file == p->nfiles - 1 && o + l == size) InterlockedIncrement(&p->sent);
        }
        nvlink_map_send(from, d, 12 + (int)l);
    }
}

/* ---- the player's game ---- */
typedef struct { uint32_t id, bytes, manifest_n; uint8_t sha[32]; int nfiles; char title[64], author[64], leafs[160]; } Offer;
typedef struct {
    NvlinkAddr from;
    uint8_t mac[6];
    uint32_t token, list, parts;        /* parts: a bit for each seen */
    int n;
    DWORD at;
    char pairs[2400];
    int pairs_n;
    Offer o[PKG_MAX];
    int no;
} SrvList;
static SrvList s_in, s_srv;             /* arriving; whole (s_cs) */
static uint8_t s_party[16][6];          /* the machines in this game's lobby (s_cs) */
static int s_party_n;
static int in_party(const uint8_t *mac)
{
    int i;
    for (i = 0; i < s_party_n; i++) if (!memcmp(s_party[i], mac, 6)) return 1;
    return 0;
}
static uint32_t s_seen[32];             /* lists the disc question was thought about for */
static int s_seen_n;
static uint32_t s_refused[64];          /* packages answered for, until the next start */
static int s_refused_n;
static int s_kind;                      /* the open question */
static Offer s_get[PKG_MAX];
static int s_get_n;
static char s_lack[400];
static char s_need[48];                 /* the lobby's map, which this game lacks: the disc question is about it */
static char s_told_leaf[48];
static char s_told[48];                 /* the server says: this is the lobby's map and not everybody has it (s_cs) */
static DWORD s_told_at;
static NvlinkAddr s_from;
static uint32_t s_token;
static volatile LONG s_loading, s_refresh;
static uint32_t s_tell[PKG_MAX];        /* installed: the server is told once the game knows them */
static volatile LONG s_tell_n;

static struct {                         /* the file being fetched */
    uint32_t id, size, pieces;
    int file;
    uint8_t *buf, *have;
} s_rx;
static CRITICAL_SECTION s_rx_cs;

/* network thread */
static void cl_list(const uint8_t *m, int n, const NvlinkAddr *from)
{
    uint32_t list, i, cnt;
    if (n < 19) return;
    list = rd32(m + 6); i = m[10]; cnt = m[11];
    if (!cnt || cnt > LIST_PARTS || i >= cnt) return;
    EnterCriticalSection(&s_cs);
    if (!in_party(m + 12)) { LeaveCriticalSection(&s_cs); return; }
    if (s_in.list != list || s_in.n != (int)cnt || s_in.from.ip != from->ip || s_in.from.port != from->port) {
        memset(&s_in, 0, sizeof s_in);
        s_in.list = list; s_in.n = (int)cnt; s_in.from = *from;
        memcpy(s_in.mac, m + 12, 6);
    }
    s_in.token = rd32(m + 2);
    s_in.at = GetTickCount();
    if (!(s_in.parts >> i & 1)) {
        s_in.parts |= 1u << i;
        if (m[18] == 'm') {
            int l = n - 19;
            if (l > 0 && m[n - 1] == 0 && s_in.pairs_n + l <= (int)sizeof s_in.pairs) {
                memcpy(s_in.pairs + s_in.pairs_n, m + 19, (size_t)l);
                s_in.pairs_n += l;
            }
        } else if (m[18] == 'c' && n > 65 && m[n - 1] == 0 && s_in.no < PKG_MAX) {
            Offer *o = &s_in.o[s_in.no];
            const char *s = (const char *)m + 62, *end = (const char *)m + n;
            memset(o, 0, sizeof *o);
            o->id = rd32(m + 19); o->bytes = rd32(m + 23); o->nfiles = m[27];
            o->manifest_n = m[28] | (uint32_t)m[29] << 8;
            memcpy(o->sha, m + 30, 32);
            snprintf(o->title, sizeof o->title, "%s", s); s += strlen(s) + 1;
            if (s < end) { snprintf(o->author, sizeof o->author, "%s", s); s += strlen(s) + 1; }
            if (s < end) snprintf(o->leafs, sizeof o->leafs, "%s", s);
            clean(o->title); clean(o->author); clean(o->leafs);
            if (o->id >= ID_FIRST && o->id <= ID_LAST && o->bytes <= PKG_BYTES_MAX && o->nfiles && o->nfiles <= FILES_MAX &&
                o->manifest_n && o->manifest_n <= FILES_MAX * 140 && o->title[0]) s_in.no++;
        }
    }
    if (s_in.parts == (1u << cnt) - 1) s_srv = s_in;
    LeaveCriticalSection(&s_cs);
}
static void cl_data(const uint8_t *m, int n)
{
    uint32_t piece, o, l;
    if (n < 13 || !s_loading) return;
    piece = rd32(m + 8);
    EnterCriticalSection(&s_rx_cs);
    if (s_rx.buf && rd32(m + 2) == s_rx.id && m[6] == (uint8_t)s_rx.file && piece < s_rx.pieces && !s_rx.have[piece]) {
        o = piece * PIECE;
        l = s_rx.size - o < PIECE ? s_rx.size - o : PIECE;
        if ((uint32_t)(n - 12) == l) { memcpy(s_rx.buf + o, m + 12, l); s_rx.have[piece] = 1; }
    }
    LeaveCriticalSection(&s_rx_cs);
}
/* ---- the map vote ---- */
typedef struct { NvlinkAddr a; uint8_t mac[6]; int choice; } Ballot;
static struct { H2Vote v; Ballot b[16]; int nb; } s_poll;                               /* the server's (s_cs) */
static struct { H2Vote v; NvlinkAddr from; uint32_t token; DWORD at, end; int told; uint32_t known; } s_vote;     /* the player's (s_cs) */
static volatile LONG s_lobby;           /* the player's game is in a lobby (h2_maps_frame) */

/* s_cs held: the lobby's machines: the session at *0x535F34, members of 0x10C bytes at +0x58, their MAC at +0xA */
static void party_read(int lobby)
{
    uint32_t s = MEM32(0x535F34), i, k;
    s_party_n = 0;
    if (lobby && s && MEM32(s + 0x741C))
        for (i = 0; i < 16; i++) {
            uint8_t *q = s_party[s_party_n], any = 0;
            for (k = 0; k < 6; k++) any |= q[k] = MEM8(s + 0x58 + i * 0x10C + 0xA + k);
            if (any) s_party_n++;
        }
}

void h2_vote_open(int n, char type[][48], char map[][48], char leaf[][48])
{
    static uint32_t id;
    int i;
    if (!s_ready) return;
    EnterCriticalSection(&s_cs);
    memset(&s_poll, 0, sizeof s_poll);
    id = id ? id + 1 : GetTickCount() | 1u;
    s_poll.v.id = id;
    s_poll.v.n = n > H2_VOTE_MAX ? H2_VOTE_MAX : n;
    for (i = 0; i < s_poll.v.n; i++) {
        snprintf(s_poll.v.type[i], sizeof s_poll.v.type[i], "%s", type[i]);
        snprintf(s_poll.v.map[i], sizeof s_poll.v.map[i], "%s", map[i]);
        snprintf(s_poll.v.leaf[i], sizeof s_poll.v.leaf[i], "%s", leaf[i]);
    }
    LeaveCriticalSection(&s_cs);
}
/* s_cs held: the votes of the machines still in the lobby */
static int poll_tally(void)
{
    int i, n = 0;
    party_read(1);
    memset(s_poll.v.votes, 0, sizeof s_poll.v.votes);
    for (i = 0; i < s_poll.nb; i++)
        if (in_party(s_poll.b[i].mac)) { s_poll.v.votes[s_poll.b[i].choice]++; n++; }
    return n;
}
static void vote_out(int secs, int winner)
{
    NvlinkAddr to[16];
    uint8_t b[23 + H2_VOTE_MAX * 150];
    int np = nvlink_players(to, 16), i, k, o = 23;
    if (!s_ready || np <= 0) return;
    EnterCriticalSection(&s_cs);
    poll_tally();
    b[0] = 'V'; b[1] = 1;
    nvlink_own_mac(b + 6);
    wr32(b + 12, s_poll.v.id);
    b[16] = (uint8_t)secs; b[17] = (uint8_t)s_poll.v.n; b[22] = (uint8_t)winner;
    for (i = 0; i < 3; i++) b[18 + i] = (uint8_t)s_poll.v.votes[i];
    for (i = 0; i < s_poll.v.n; i++) {
        o += snprintf((char *)b + o, 48, "%s", s_poll.v.type[i]) + 1;
        o += snprintf((char *)b + o, 48, "%s", s_poll.v.map[i]) + 1;
        o += snprintf((char *)b + o, 48, "%s", s_poll.v.leaf[i]) + 1;
    }
    for (k = 0; k < np; k++) {
        b[21] = 255;
        for (i = 0; i < s_poll.nb; i++)
            if (s_poll.b[i].a.ip == to[k].ip && s_poll.b[i].a.port == to[k].port) b[21] = (uint8_t)s_poll.b[i].choice;
        wr32(b + 2, token_for(&to[k]));
        nvlink_map_send(&to[k], b, o);
    }
    LeaveCriticalSection(&s_cs);
}
void h2_vote_send(int secs) { vote_out(secs < 0 ? 0 : secs > 250 ? 250 : secs, 254); }
void h2_vote_tell(int winner) { vote_out(0, winner < 0 ? 255 : winner); }
int h2_vote_count(int *machines)
{
    int n;
    EnterCriticalSection(&s_cs);
    n = poll_tally();
    *machines = s_party_n > 0 ? s_party_n - 1 : 0;      /* without the server */
    LeaveCriticalSection(&s_cs);
    return n;
}
int h2_vote_result(unsigned rnd, int votes[H2_VOTE_MAX])
{
    int i, best = 0, ties = 0, w = -1;
    EnterCriticalSection(&s_cs);
    poll_tally();
    for (i = 0; i < H2_VOTE_MAX; i++) {
        votes[i] = s_poll.v.votes[i];
        if (votes[i] > best) { best = votes[i]; ties = 0; }
        if (best && votes[i] == best) ties++;
    }
    if (best) for (rnd %= (unsigned)ties, i = 0; i < H2_VOTE_MAX; i++) if (votes[i] == best && rnd-- == 0) { w = i; break; }
    LeaveCriticalSection(&s_cs);
    return w;
}
/* network thread, the server: a player's vote */
static void srv_voted(const uint8_t *m, int n, const NvlinkAddr *from)
{
    int i;
    if (n < 17 || rd32(m + 2) != token_for(from)) return;
    EnterCriticalSection(&s_cs);
    if (rd32(m + 6) == s_poll.v.id && m[16] < s_poll.v.n) {
        for (i = 0; i < s_poll.nb; i++)                 /* one vote per machine, by its address and by its MAC */
            if ((s_poll.b[i].a.ip == from->ip && s_poll.b[i].a.port == from->port) || !memcmp(s_poll.b[i].mac, m + 10, 6)) break;
        if (i < 16) {
            if (i == s_poll.nb) s_poll.nb++;
            s_poll.b[i].a = *from;
            memcpy(s_poll.b[i].mac, m + 10, 6);
            s_poll.b[i].choice = m[16];
        }
    }
    LeaveCriticalSection(&s_cs);
}
/* s_cs held */
static void vote_say(void)
{
    uint8_t m[17] = { 'W', 1 };
    if (s_vote.v.mine < 0) return;
    wr32(m + 2, s_vote.token); wr32(m + 6, s_vote.v.id);
    nvlink_own_mac(m + 10);
    m[16] = (uint8_t)s_vote.v.mine;
    nvlink_map_send(&s_vote.from, m, sizeof m);
}
/* network thread, the player: the vote as it stands */
static void cl_vote(const uint8_t *m, int n, const NvlinkAddr *from)
{
    H2Vote v;
    const char *s = (const char *)m + 23, *end = (const char *)m + n;
    char t[160] = "";
    int i;
    if (n < 25 || m[n - 1] || m[17] < 1 || m[17] > H2_VOTE_MAX) return;
    memset(&v, 0, sizeof v);
    v.id = rd32(m + 12); v.n = m[17]; v.secs = m[16]; v.mine = -1;
    for (i = 0; i < v.n; i++) {
        v.votes[i] = m[18 + i];
        if (s >= end) return;
        snprintf(v.type[i], sizeof v.type[i], "%s", s); s += strlen(s) + 1;
        if (s >= end) return;
        snprintf(v.map[i], sizeof v.map[i], "%s", s); s += strlen(s) + 1;
        if (s >= end) return;
        snprintf(v.leaf[i], sizeof v.leaf[i], "%s", s); s += strlen(s) + 1;
        clean(v.type[i]); clean(v.map[i]); clean(v.leaf[i]);
    }
    EnterCriticalSection(&s_cs);
    if (in_party(m + 6)) {
        int was = s_vote.v.id == v.id;
        if (m[22] == 254) {
            s_vote.told = 254;
            if (was) { v.mine = s_vote.v.mine; v.total = s_vote.v.total; memcpy(v.lacks, s_vote.v.lacks, sizeof v.lacks); }
            if (v.secs > v.total) v.total = v.secs;
            s_vote.v = v; s_vote.from = *from; s_vote.token = rd32(m + 2);
            s_vote.at = GetTickCount(); s_vote.end = s_vote.at + (DWORD)v.secs * 1000u;
            if (v.mine >= 0 && m[21] != v.mine) vote_say();     /* it did not arrive */
        } else if (was && s_vote.told != m[22]) {       /* told again when the winner had to change */
            s_vote.told = m[22];
            if (m[22] < v.n) snprintf(t, sizeof t, T("Next match: %s on %s"), v.type[m[22]], v.map[m[22]]);
            s_vote.v.n = 0;
        }
    }
    LeaveCriticalSection(&s_cs);
    if (t[0]) note(t);
}
void h2_maps_need(const char *map, const char *leaf)
{
    NvlinkAddr to[16];
    uint8_t b[108];
    int np = nvlink_players(to, 16), k;
    if (!s_ready) return;
    memset(b, 0, sizeof b);
    b[0] = 'N'; b[1] = 1;
    nvlink_own_mac(b + 6);
    snprintf((char *)b + 12, 48, "%s", map);
    snprintf((char *)b + 60, 48, "%s", leaf);
    for (k = 0; k < np; k++) { wr32(b + 2, token_for(&to[k])); nvlink_map_send(&to[k], b, 108); }
}
static void cl_need(const uint8_t *m, int n)
{
    if (n != 108 || m[59] || m[107]) return;
    EnterCriticalSection(&s_cs);
    if (in_party(m + 6)) { snprintf(s_told, sizeof s_told, "%s", (const char *)m + 12); clean(s_told); snprintf(s_told_leaf, sizeof s_told_leaf, "%s", (const char *)m + 60); clean(s_told_leaf); s_told_at = GetTickCount(); }
    LeaveCriticalSection(&s_cs);
}
int h2_vote_get(H2Vote *v)
{
    DWORD now = GetTickCount();
    int on = 0;
    if (!s_ready || !s_lobby) return 0;
    EnterCriticalSection(&s_cs);
    if (s_vote.v.n && now - s_vote.at < 4000 && s_vote.known == s_vote.v.id) {
        LONG left = (LONG)(s_vote.end - now);
        *v = s_vote.v;
        v->secs = left > 0 ? (int)(left + 999) / 1000 : 0;
        on = 1;
    }
    LeaveCriticalSection(&s_cs);
    return on;
}
void h2_vote_cast(int choice)
{
    if (!s_ready) return;
    EnterCriticalSection(&s_cs);
    if (s_vote.v.n && choice >= 0 && choice < s_vote.v.n) {
        s_vote.v.mine = choice;
        vote_say();
        fprintf(stderr, "[VOTE] voted for %s on %s\n", s_vote.v.type[choice], s_vote.v.map[choice]);
    }
    LeaveCriticalSection(&s_cs);
}

static void heard(const uint8_t *m, int n, const NvlinkAddr *from, int from_server)
{
    int srv = h2_server_on();
    if (n < 2 || m[1] != 1) return;
    if (m[0] == 'G' && srv) srv_asked(m, n, from);
    else if (m[0] == 'I' && srv && n >= 10 && rd32(m + 2) == token_for(from)) {
        int i;
        for (i = 0; i < s_npkg; i++) if (s_pkg[i].id == rd32(m + 6)) InterlockedOr(&s_got, 1L << i);
    }
    else if (m[0] == 'W' && srv) srv_voted(m, n, from);
    else if (m[0] == 'V' && !srv && from_server) cl_vote(m, n, from);
    else if (m[0] == 'N' && !srv && from_server) cl_need(m, n);
    else if (m[0] == 'L' && !srv && from_server) cl_list(m, n, from);
    else if (m[0] == 'D' && !srv && from_server && from->ip == s_from.ip && from->port == s_from.port) cl_data(m, n);
}

static void ask_pieces(uint8_t *m, int k)
{
    if (!k) return;
    m[11] = (uint8_t)k;
    wr32(m + 2, s_token);
    nvlink_map_send(&s_from, m, 12 + 4 * k);
}
/* one file whole into memory: pieces asked for in a window that grows while they arrive and shrinks when they don't.
 * NULL: nothing came for 20 s. */
static uint8_t *cl_fetch(uint32_t id, int file, uint32_t size, uint32_t done, uint32_t total, const char *title)
{
    uint32_t pieces = (size + PIECE - 1) / PIECE, i, window = 64, first = 0, last_left = pieces;
    DWORD *asked = (DWORD *)calloc(pieces, sizeof *asked), heard_at = GetTickCount(), now, shown = 0;
    uint8_t *buf = (uint8_t *)malloc(size), *have = (uint8_t *)calloc(pieces, 1), m[12 + 4 * ASK_MAX];
    int ok = 0;
    if (!asked || !buf || !have) { free(asked); free(buf); free(have); return NULL; }
    EnterCriticalSection(&s_rx_cs);
    s_rx.id = id; s_rx.file = file; s_rx.size = size; s_rx.pieces = pieces;
    s_rx.buf = buf; s_rx.have = have;
    LeaveCriticalSection(&s_rx_cs);
    m[0] = 'G'; m[1] = 1; wr32(m + 6, id); m[10] = (uint8_t)file;
    for (;;) {
        uint32_t out = 0, lost = 0, left = 0;
        int k = 0;
        now = GetTickCount();
        EnterCriticalSection(&s_rx_cs);
        while (first < pieces && have[first]) first++;
        for (i = first; i < pieces; i++) left += !have[i];
        LeaveCriticalSection(&s_rx_cs);
        if (!left) { ok = 1; break; }
        for (i = first; i < pieces && out < window; i++) {      /* a piece landing meanwhile is only asked for once more */
            if (have[i]) continue;
            out++;
            if (asked[i] && now - asked[i] < 600) continue;
            if (asked[i]) lost++;
            asked[i] = now | 1u;
            wr32(m + 12 + 4 * k++, i);
            if (k == ASK_MAX) { ask_pieces(m, k); k = 0; }
        }
        ask_pieces(m, k);
        if (left != last_left) { heard_at = now; last_left = left; if (!lost && window < 768) window += 8; }
        if (lost > window / 4 && window > 32) window = window * 3 / 4;
        if (now - heard_at > 20000) break;
        if (file != MANIFEST && now - shown > 1000) {
            char t[200];
            uint64_t d = done + (uint64_t)(pieces - left) * PIECE;
            shown = now;
            snprintf(t, sizeof t, T("Downloading %s: %d%%"), title, (int)(d >= total ? 100 : d * 100 / (total ? total : 1)));
            note(t);
        }
        Sleep(10);
    }
    EnterCriticalSection(&s_rx_cs);
    s_rx.buf = s_rx.have = NULL;
    LeaveCriticalSection(&s_rx_cs);
    free(asked); free(have);
    if (!ok) { free(buf); return NULL; }
    return buf;
}

/* a package's folder and the files in it (it has no folders inside) */
static void drop_folder(const char *dir)
{
    char p[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(p, sizeof p, "%s\\*", dir);
    if ((h = FindFirstFileA(p, &fd)) != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            snprintf(p, sizeof p, "%s\\%s", dir, fd.cFileName);
            DeleteFileA(p);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(dir);
}
/* a package fetched, checked and moved into the content folder. NULL: done; else what went wrong (English) */
static const char *cl_package(const Offer *o)
{
    static const char NOT_VALID[] = "The server's package is not valid.", NOT_SAME[] = "What arrived was not what the server offered.",
                      NOT_SAVED[] = "It could not be saved (is the disk full?).";
    struct { char name[48], sha[65]; unsigned size; } f[FILES_MAX];
    char root[MAX_PATH], tmp[MAX_PATH], cdir[MAX_PATH], path[MAX_PATH], which[40], hx[65], *man, *line, *ctx = NULL;
    uint8_t h[32], *b;
    uint32_t done = 0, total = 0;
    const char *bad = NULL;
    int i, maps = 0, meta = 0, nf = 0;
    if (!(b = cl_fetch(o->id, MANIFEST, o->manifest_n, 0, 0, o->title))) return "The server did not answer.";
    sha_of(b, o->manifest_n, h);
    if (memcmp(h, o->sha, 32) || !(man = (char *)malloc(o->manifest_n + 1))) { free(b); return NOT_SAME; }
    memcpy(man, b, o->manifest_n); man[o->manifest_n] = 0;
    free(b);
    for (line = strtok_s(man, "\n", &ctx); line; line = strtok_s(NULL, "\n", &ctx)) {
        if (nf == FILES_MAX || sscanf(line, "%47s %u %64s", f[nf].name, &f[nf].size, f[nf].sha) != 3 || strlen(f[nf].sha) != 64 ||
            !name_ok(f[nf].name) || !f[nf].size || f[nf].size > H2_MAP_MAX || total + f[nf].size > PKG_BYTES_MAX) { free(man); return NOT_VALID; }
        total += f[nf].size;
        meta += !strcmp(f[nf].name, "ContentMeta.xbx");
        maps += !strcmp(f[nf].name + strlen(f[nf].name) - 4, ".map");
        nf++;
    }
    free(man);
    if (meta != 1 || !maps) return NOT_VALID;
    halo2_install_root(root, sizeof root);
    snprintf(path, sizeof path, "maps_download.%08x", (unsigned)o->id);
    h2_data_path(root, path, tmp, sizeof tmp);
    drop_folder(tmp);
    make_dirs(tmp);
    for (i = 0; i < nf && !bad; i++) {
        if (!(b = cl_fetch(o->id, i, f[i].size, done, total, o->title))) { bad = "The connection to the server was lost."; break; }
        sha_text(b, f[i].size, hx);
        if (strcmp(hx, f[i].sha)) bad = NOT_SAME;
        else if (file_bad(f[i].name, b, f[i].size, o->id, which, sizeof which))
            bad = which[0] ? "It is one of Microsoft's maps, so it was refused." : NOT_VALID;
        else {
            snprintf(path, sizeof path, "%s\\%s", tmp, f[i].name);
            if (!spit(path, b, f[i].size)) bad = NOT_SAVED;
        }
        free(b);
        done += f[i].size;
    }
    if (!bad) {
        content_dir(0, cdir, sizeof cdir);
        make_dirs(cdir);
        content_dir(o->id, cdir, sizeof cdir);
        drop_folder(cdir);                      /* an older version of it */
        if (!MoveFileA(tmp, cdir)) bad = NOT_SAVED;
    }
    if (bad) drop_folder(tmp);
    return bad;
}
typedef struct { int n; Offer o[PKG_MAX]; } Job;
static DWORD WINAPI cl_thread(LPVOID arg)
{
    Job *q = (Job *)arg;
    int i, ok = 0;
    char t[260];
    for (i = 0; i < q->n; i++) {
        const char *bad = cl_package(&q->o[i]);
        fprintf(stderr, "[MAPS] \"%s\" by %s from the server: %s\n", q->o[i].title, q->o[i].author, bad ? bad : "installed");
        if (bad) snprintf(t, sizeof t, "%s: %s", q->o[i].title, T(bad));
        else { s_tell[ok++] = q->o[i].id; snprintf(t, sizeof t, T("%s is ready to play."), q->o[i].title); }
        note(t);
        if (i + 1 < q->n) Sleep(3000);
    }
    if (ok) { halo2_content_sign(); InterlockedExchange(&s_tell_n, ok); InterlockedExchange(&s_refresh, 1); }
    free(q);
    InterlockedExchange(&s_loading, 0);
    return 0;
}

int h2_maps_ask(char *title, size_t tn, char *msg, size_t mn)
{
    int k, i;
    if (!s_ready || s_loading) return 0;
    EnterCriticalSection(&s_cs);
    if ((k = s_kind) == H2_MAPS_ASK_DOWNLOAD) {
        unsigned mb = 0;
        char who[400] = "";
        for (i = 0; i < s_get_n; i++) {
            size_t l = strlen(who);
            mb += to_mb(s_get[i].bytes);
            snprintf(who + l, sizeof who - l, "%s%s (%s)", i ? ", " : "", s_get[i].title, s_get[i].author);
        }
        snprintf(title, tn, "%s", T("DOWNLOAD THIS SERVER'S MAPS?"));
        snprintf(msg, mn, T("Community maps you don't have yet: %s. %u MB, from this server."), who, mb);
    } else if (k == H2_MAPS_ASK_DISC) {
        if (s_need[0]) {
            snprintf(title, tn, "%s", T("YOU NEED THIS MAP"));
#if defined(_WIN32)
            snprintf(msg, mn, T("The next match is on %s, and you don't have it. You leave the lobby when it starts. Get it from Insignia (Xbox Live, content download) or add it from your own disc, then join again."), s_need);
#elif defined(__ANDROID__)
            snprintf(msg, mn, T("The next match is on %s, and you don't have it. You leave the lobby when it starts. The Multiplayer Map Pack disc is added when the game is set up."), s_need);
#else
            snprintf(msg, mn, T("The next match is on %s, and you don't have it. You leave the lobby when it starts. Add it from your own disc, then join again."), s_need);
#endif
        } else {
        snprintf(title, tn, "%s", T("MAPS YOU DON'T HAVE"));
#if defined(_WIN32)
        snprintf(msg, mn, T("This server also plays these maps: %s. Get them from Insignia (Xbox Live, content download) or add them from your own disc."), s_lack);
#elif defined(__ANDROID__)      /* the Map Pack disc is added by the app's first setup */
        snprintf(msg, mn, T("This server also plays these maps: %s. The Multiplayer Map Pack disc is added when the game is set up."), s_lack);
#else       /* the content download is a Windows program so far */
        snprintf(msg, mn, T("This server also plays these maps: %s. You can add them from your own disc."), s_lack);
#endif
        }
    }
    LeaveCriticalSection(&s_cs);
    return k;
}
void h2_maps_answer(int kind, int yes)
{
    int i;
    Job *q;
    EnterCriticalSection(&s_cs);
    if (kind == s_kind && kind == H2_MAPS_ASK_DOWNLOAD) {
        for (i = 0; i < s_get_n && s_refused_n < 64; i++) s_refused[s_refused_n++] = s_get[i].id;
        if (yes && (q = (Job *)malloc(sizeof *q)) != NULL) {
            HANDLE t;
            q->n = s_get_n;
            memcpy(q->o, s_get, sizeof q->o);
            InterlockedExchange(&s_loading, 1);
            if ((t = CreateThread(NULL, 0, cl_thread, q, 0, NULL)) != NULL) CloseHandle(t);
            else { free(q); InterlockedExchange(&s_loading, 0); }
        }
    }
    if (kind == s_kind) { s_kind = 0; s_need[0] = 0; }
    LeaveCriticalSection(&s_cs);
}

/* game thread: is it in the game's own list of multiplayer maps (the menu's, as h2_server.c find_map)? -1: no list */
static int have_leaf(const char *leaf)
{
    uint32_t ui = MEM32(0x4ECC1C), t, n, e, k;
    if (!ui || !(t = MEM32(ui + 0x17C))) return -1;
    n = MEM32(t + 0x10); e = MEM32(t + 0x14);
    if (n > 200 || !e) return -1;
    for (k = 0; k < n; k++) {
        uint32_t a = e + k * 0xC64 + 0xB4C, i, s = 0;
        char p[96];
        if ((int)MEM32(e + k * 0xC64) < 0) continue;
        for (i = 0; i < sizeof p - 1 && MEM8(a + i); i++) { p[i] = (char)MEM8(a + i); if (p[i] == '\\') s = i + 1; }
        p[i] = 0;
        if (!_stricmp(p + s, leaf)) return 1;
    }
    return 0;
}
/* the content packages read again, as the game does whenever it loads a map (sub_001A59D0) */
void sub_001A59D0(void);
static void content_again(void)
{
#ifndef H2_DOWNLOADER                    /* halo2_downloader.exe has other game code, and no lobby */
    uint32_t a = g_eax, b = g_ebx, c = g_ecx, d = g_edx, s = g_esi, di = g_edi, sp = g_esp, bp = g_ebp, sb = g_seh_ebp;
    PUSH32(g_esp, 0x001A5A0Eu);
    sub_001A59D0();
    g_eax = a; g_ebx = b; g_ecx = c; g_edx = d; g_esi = s; g_edi = di; g_esp = sp; g_ebp = bp; g_seh_ebp = sb;
    /* the maps the lobby could not load, 8 entries of 0x108 bytes (the path first), which the game empties only when the
     * player leaves the lobby (sub_00071D10): emptied, so the map that has just arrived is tried again */
    for (a = 0; a < 0x840; a += 4) MEM32(0x569AF4 + a) = 0;
    fprintf(stderr, "[MAPS] content packages read again\n");
#endif
}
static int in_menus(void)
{
    uint32_t gg = MEM32(0x4F3218);
    return gg && MEM32(gg + 8) == 3;            /* the game's mode: the main menu's map (h2_coop.c) */
}

/* s_cs held: what this server has and this game has not */
static void cl_compare(void)
{
    int i, k, seen = 0;
    size_t ln = 0;
    s_get_n = 0;
    for (i = 0; i < s_srv.no; i++) {
        char l[160], *w, *ctx = NULL;
        int lack = 0;
        snprintf(l, sizeof l, "%s", s_srv.o[i].leafs);
        for (w = strtok_s(l, " ", &ctx); w; w = strtok_s(NULL, " ", &ctx)) lack |= have_leaf(w) == 0;
        for (k = 0; k < s_refused_n; k++) if (s_refused[k] == s_srv.o[i].id) lack = 0;
        if (lack) s_get[s_get_n++] = s_srv.o[i];
    }
    if (s_get_n) {
        s_from = s_srv.from; s_token = s_srv.token;
        s_kind = H2_MAPS_ASK_DOWNLOAD;
        fprintf(stderr, "[MAPS] this server offers %d community package(s) this game doesn't have\n", s_get_n);
        return;
    }
    for (i = 0; i < s_seen_n; i++) seen |= s_seen[i] == s_srv.list;
    if (seen) return;
    if (s_seen_n < 32) s_seen[s_seen_n++] = s_srv.list;
    s_lack[0] = 0;
    for (i = 0; i < s_srv.pairs_n; ) {          /* "leaf\0name\0" */
        const char *leaf = s_srv.pairs + i, *name = leaf + strlen(leaf) + 1;
        char nm[64];
        int theirs = 0;
        if (name >= s_srv.pairs + s_srv.pairs_n) break;
        i = (int)(name + strlen(name) + 1 - s_srv.pairs);
        for (k = 0; k < s_srv.no; k++) theirs |= strstr(s_srv.o[k].leafs, leaf) != NULL;
        snprintf(nm, sizeof nm, "%s", name);
        clean(nm);
        if (!theirs && have_leaf(leaf) == 0 && !strstr(s_lack, nm) && ln + strlen(nm) + 3 < sizeof s_lack)
            ln += (size_t)snprintf(s_lack + ln, sizeof s_lack - ln, "%s%s", ln ? ", " : "", nm);
    }
    if (s_lack[0]) {
        s_kind = H2_MAPS_ASK_DISC;
        fprintf(stderr, "[MAPS] this server also plays maps this game doesn't have: %s\n", s_lack);
    }
}

/* ---- the maps' pictures ----
 * The menu's map list entry names its picture: a bitmap tag (+8), one A8R8G8B8 image of 220x207 with rows of 896 bytes, whose
 * pixels lie as they are in mainmenu.map at the bitmap's +0x1C. A map from a content package has its list entry in
 * patch_v3.lvl (8 bytes, then 185344 for each map: 0xC the scenario's path, the last 182160 the picture, rows of 880). */
static uint8_t s_pic[H2_VOTE_MAX][H2_PIC_W * H2_PIC_H * 4];     /* s_cs */
static int s_pic_ok[H2_VOTE_MAX];
#define LVL_ENTRY 185344u
#define LVL_PIC (H2_PIC_W * H2_PIC_H * 4u)

static int file_part(const char *path, uint32_t at, void *out, uint32_t n)
{
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER o;
    DWORD got = 0;
    int ok;
    if (f == INVALID_HANDLE_VALUE) return 0;
    o.QuadPart = at;
    ok = SetFilePointerEx(f, o, NULL, FILE_BEGIN) && ReadFile(f, out, n, &got, NULL) && got == n;
    CloseHandle(f);
    return ok;
}
static const char *leaf_of(const char *p)
{
    const char *s = strrchr(p, '\\');
    return s ? s + 1 : p;
}
/* game thread, in the lobby: the map's picture */
static int map_picture(const char *leaf, uint8_t *out)
{
    static uint8_t row[896 * H2_PIC_H];
    uint32_t ui = MEM32(0x4ECC1C), t, n, e, k, i;
    char root[MAX_PATH], path[MAX_PATH], p[128];
    if (!ui || !(t = MEM32(ui + 0x17C))) return 0;
    n = MEM32(t + 0x10); e = MEM32(t + 0x14);
    for (k = 0; k < n && n <= 200 && e; k++) {
        uint32_t a = e + k * 0xC64, id;
        const char *c;
        char head[12 + sizeof p];
        if ((int)MEM32(a) < 0) continue;
        for (i = 0; i < sizeof p - 1 && MEM8(a + 0xB4C + i); i++) p[i] = (char)MEM8(a + 0xB4C + i);
        p[i] = 0;
        if (_stricmp(leaf_of(p), leaf)) continue;
        if ((c = strstr(p, "4d530064")) != NULL && strlen(c) > 17 && c[16] == '\\') {      /* t:\$c\4d530064<id>\<leaf> */
            char hex[9];
            memcpy(hex, c + 8, 8); hex[8] = 0;
            content_dir((uint32_t)strtoul(hex, NULL, 16), path, sizeof path);
            strncat(path, "\\patch_v3.lvl", sizeof path - strlen(path) - 1);
            for (i = 0; i < 16 && file_part(path, 8 + i * LVL_ENTRY, head, sizeof head); i++) {
                head[sizeof head - 1] = 0;
                if (!_stricmp(leaf_of(head + 12), leaf)) return file_part(path, 8 + (i + 1) * LVL_ENTRY - LVL_PIC, out, LVL_PIC);
            }
            return 0;
        }
        id = MEM32(a + 8);
        if (MEM32(a + 4) != 0x6269746Du || id == 0xFFFFFFFFu || !(t = MEM32(0x4F0414))) return 0;     /* 'bitm' */
        t += (id & 0xFFFFu) * 16;
        if (MEM32(t + 4) != id || !(t = MEM32(t + 8)) || MEM32(t + 0x44) < 1 || !(t = MEM32(t + 0x48))) return 0;
        if (MEM32(t + 4) != ((uint32_t)H2_PIC_H << 16 | H2_PIC_W) || (MEM32(t + 0xC) & 0xFFFF) != 11 || MEM32(t + 0x34) < sizeof row ||
            MEM32(t + 0x1C) >= 0x80000000u) return 0;       /* the top bits: 0 the map loaded, 1 mainmenu.map */
        halo2_install_root(root, sizeof root);
        snprintf(path, sizeof path, "%s\\game_files\\maps\\mainmenu.map", root);
        if (!file_part(path, MEM32(t + 0x1C) & 0x3FFFFFFFu, row, sizeof row)) return 0;
        for (i = 0; i < H2_PIC_H; i++) memcpy(out + i * H2_PIC_W * 4, row + i * 896, H2_PIC_W * 4);
        return 1;
    }
    return 0;
}
int h2_vote_picture(int i, uint8_t *bgra)
{
    int ok;
    if (!s_ready || i < 0 || i >= H2_VOTE_MAX) return 0;
    EnterCriticalSection(&s_cs);
    if ((ok = s_pic_ok[i]) != 0) memcpy(bgra, s_pic[i], sizeof s_pic[i]);
    LeaveCriticalSection(&s_cs);
    return ok;
}

void h2_vote_card(int i, int lit, uint8_t *bgra)
{
    int x, y, k, ok = h2_vote_picture(i, bgra);
    static const int dark[3] = { 40, 18, 5 };           /* blue, green, red */
    for (y = 0; y < H2_PIC_H; y++) {
        float t = (y - H2_PIC_H * 0.42f) / (H2_PIC_H * 0.44f), keep;
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        t = t * t * (3 - 2 * t);
        keep = (1 - 0.90f * t) * (lit ? 1.0f : 0.78f);
        for (x = 0; x < H2_PIC_W; x++) {
            uint8_t *q = bgra + (y * H2_PIC_W + x) * 4;
            if (!ok) { q[0] = 74; q[1] = 44; q[2] = 18; }
            for (k = 0; k < 3; k++) q[k] = (uint8_t)(dark[k] + (q[k] - dark[k]) * keep + 0.5f);
            q[3] = 255;
        }
    }
}

/* s_cs held, about once a second in the menus: the server's next map is not here: the player is told how to add it */
static void vote_need(DWORD now)
{
    static char asked[48];
    static DWORD last;
    int i;
    if (s_need[0] && have_leaf(s_told_leaf) == 1) { s_need[0] = 0; if (s_kind == H2_MAPS_ASK_DISC) s_kind = 0; }    /* it has it now */
    if (!s_told[0] || now - s_told_at > 4000) { if (now - last > 30000) asked[0] = 0; return; }
    last = now;
    if (s_loading || s_kind == H2_MAPS_ASK_DOWNLOAD || !strcmp(asked, s_told) || have_leaf(s_told_leaf) != 0) return;
    snprintf(asked, sizeof asked, "%s", s_told);
    for (i = 0; i < s_srv.no; i++) {            /* a community map: its download is asked about again */
        char l[164];
        int k;
        snprintf(l, sizeof l, " %s ", s_srv.o[i].leafs);
        if (!strstr(l, s_told_leaf)) continue;
        for (k = 0; k < s_refused_n; k++) if (s_refused[k] == s_srv.o[i].id) s_refused[k] = 0;
        return;
    }
    snprintf(s_need, sizeof s_need, "%s", s_told);
    s_kind = H2_MAPS_ASK_DISC;
    fprintf(stderr, "[MAPS] the next match is on %s, which this game doesn't have\n", s_told);
}

#ifndef H2_MAPS_NO_TR
/* once the main menu has been up for a moment: voice files the start has moved out of game_files (h2_tidy.h) */
static void voices_note(DWORD now)
{
    static DWORD since;
    static int done;
    int lang, english = 0;
    char t[260];
    if (done || g_h2_screen_id != 6) { since = now; return; }           /* 6: the main menu */
    if (now - since < 2000) return;
    done = 1;
    if ((lang = h2_voices_moved(&english)) < 0) return;
    snprintf(t, sizeof t, T(english ? "Voices moved from game_files to Voices: %s."
                                    : "Voices moved to the Voices folder: %s. For English, add your USA disc."),
             h2_lang_name[lang]);
    note(t);
}
#endif

void h2_maps_frame(void)
{
    static DWORD sent;
    DWORD now = GetTickCount();
    if (!s_ready) return;
#ifndef H2_MAPS_NO_TR
    if (!h2_server_on()) voices_note(now);
#endif
    if (h2_server_on()) {
        if (now - sent >= 5000) { sent = now; srv_list(); }
        return;
    }
    if (s_kind && (!in_menus() || (g_h2_screen_id != 14 && !s_need[0]))) {      /* the lobby is over: asked again in the next one (s_need: it stays, the player had to leave) */
        EnterCriticalSection(&s_cs);
        if (s_kind == H2_MAPS_ASK_DISC && s_seen_n && !s_need[0]) s_seen_n--;
        s_kind = 0;
        s_need[0] = 0;
        LeaveCriticalSection(&s_cs);
    }
    InterlockedExchange(&s_lobby, in_menus() && g_h2_screen_id == 14);
    if (!in_menus()) return;
    if (s_refresh) {
        int i, k;
        InterlockedExchange(&s_refresh, 0);
        content_again();
        for (i = 0; i < s_tell_n; i++) {
            uint8_t m[10] = { 'I', 1 };
            wr32(m + 2, s_token); wr32(m + 6, s_tell[i]);
            for (k = 0; k < 3; k++) nvlink_map_send(&s_from, m, sizeof m);
        }
    }
    EnterCriticalSection(&s_cs);
    party_read(g_h2_screen_id == 14);
    vote_need(now);
    if (s_vote.v.n && s_lobby) {                /* the choices this game doesn't have, for the box */
        int i;
        for (i = 0; i < s_vote.v.n; i++) {
            s_vote.v.lacks[i] = have_leaf(s_vote.v.leaf[i]) == 0;
            if (s_vote.known != s_vote.v.id) s_pic_ok[i] = map_picture(s_vote.v.leaf[i], s_pic[i]);
        }
        s_vote.known = s_vote.v.id;
    }
    if (s_srv.n && !in_party(s_srv.mac)) s_srv.n = 0;
    if (s_srv.n) s_token = s_srv.token;
    if (s_srv.n && now - s_srv.at < 15000 && !s_loading && !s_kind && g_h2_screen_id == 14 && have_leaf("lockout") == 1) cl_compare();
    LeaveCriticalSection(&s_cs);
}

void h2_maps_start(void)
{
    if (s_ready) return;
    InitializeCriticalSection(&s_cs);
    InitializeCriticalSection(&s_rx_cs);
    if (h2_server_on()) {
        if (random_bytes(s_secret, sizeof s_secret)) srv_scan();
        else fprintf(stderr, "[MAPS] no random numbers from the system: no community maps are offered\n");
    }
    InterlockedExchange(&s_ready, 1);
    xbox_save_failed_hook = save_failed;
    nvlink_set_map_handler(heard);
}

#if defined(_WIN32)
#include <bcrypt.h>
static int random_bytes(uint8_t *p, int n) { return BCryptGenRandom(NULL, p, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0; }
#else
static int random_bytes(uint8_t *p, int n)
{
    FILE *f = fopen("/dev/urandom", "rb");
    int k = f ? (int)fread(p, 1, (size_t)n, f) : 0;
    if (f) fclose(f);
    return k == n;
}
#endif
