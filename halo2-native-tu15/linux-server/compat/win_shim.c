/* win_shim.c - the Win32 calls our game files use beyond the toolkit's POSIX layer (compat/windows.h) */
#define _GNU_SOURCE
#include "windows.h"
#undef fopen
#undef remove
#undef rename
#include <dirent.h>
#include <fnmatch.h>
#include <limits.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

static void unslash(const char *in, char *out, size_t n)
{
    size_t i;
    for (i = 0; in && in[i] && i + 1 < n; i++) out[i] = in[i] == '\\' ? '/' : in[i];
    out[i] = 0;
}

/* ---- strings, environment ---- */
char *_strlwr(char *s) { char *p; for (p = s; p && *p; p++) *p = (char)tolower((unsigned char)*p); return s; }
char *_strupr(char *s) { char *p; for (p = s; p && *p; p++) *p = (char)toupper((unsigned char)*p); return s; }
int _putenv_s(const char *name, const char *value)
{
    if (!value || !*value) return unsetenv(name);   /* Windows: an empty value removes it */
    return setenv(name, value, 1);
}
int _putenv(const char *pair)
{
    char name[256];
    const char *eq = strchr(pair, '=');
    if (!eq || (size_t)(eq - pair) >= sizeof name) return -1;
    memcpy(name, pair, (size_t)(eq - pair));
    name[eq - pair] = 0;
    return _putenv_s(name, eq + 1);
}
DWORD GetEnvironmentVariableA(const char *name, char *out, DWORD n)
{
    const char *v = getenv(name);
    size_t len;
    if (!v) { SetLastError(203); return 0; }   /* ERROR_ENVVAR_NOT_FOUND */
    len = strlen(v);
    if (!out || n <= len) return (DWORD)(len + 1);
    memcpy(out, v, len + 1);
    return (DWORD)len;
}
BOOL SetEnvironmentVariableA(const char *name, const char *value)
{
    return (value ? setenv(name, value, 1) : unsetenv(name)) == 0;
}

/* ---- paths ---- */
FILE *h2l_fopen(const char *path, const char *mode)
{
    char p[PATH_MAX], m[16];
    size_t i, o = 0;
    unslash(path, p, sizeof p);
    for (i = 0; mode[i] && o + 1 < sizeof m; i++) if (mode[i] != 't') m[o++] = mode[i];   /* no text mode here */
    m[o] = 0;
    return fopen(p, m);
}
int h2l_remove(const char *path) { char p[PATH_MAX]; unslash(path, p, sizeof p); return remove(p); }
int h2l_unlink(const char *path) { char p[PATH_MAX]; unslash(path, p, sizeof p); return unlink(p); }
int h2l_rename(const char *from, const char *to)
{
    char a[PATH_MAX], b[PATH_MAX];
    unslash(from, a, sizeof a); unslash(to, b, sizeof b);
    return rename(a, b);
}
DWORD GetModuleFileNameA(HMODULE m, char *out, DWORD n)
{
    char p[PATH_MAX];
    ssize_t len;
    DWORD i;
    const char *dir = getenv("H2_DIR");
    (void)m;
    if (!out || n == 0) return 0;
    if (dir && *dir) {
        /* the install folder is elsewhere (a container's volume): the program "lives" there */
        size_t l;
        snprintf(p, sizeof p, "%s", dir);
        while ((l = strlen(p)) > 1 && p[l - 1] == '/') p[l - 1] = 0;
        strncat(p, "/h2server", sizeof p - strlen(p) - 1);
    } else {
        len = readlink("/proc/self/exe", p, sizeof p - 1);
        if (len <= 0) return 0;
        p[len] = 0;
    }
    for (i = 0; i + 1 < n && p[i]; i++) out[i] = p[i] == '/' ? '\\' : p[i];
    out[i] = 0;
    return i;
}
DWORD GetCurrentDirectoryA(DWORD n, char *out)
{
    char p[PATH_MAX];
    DWORD i;
    if (!getcwd(p, sizeof p)) return 0;
    if (!out || n <= strlen(p)) return (DWORD)strlen(p) + 1;
    for (i = 0; p[i]; i++) out[i] = p[i] == '/' ? '\\' : p[i];
    out[i] = 0;
    return i;
}
BOOL SetCurrentDirectoryA(const char *path) { char p[PATH_MAX]; unslash(path, p, sizeof p); return chdir(p) == 0; }

BOOL MoveFileExA(const char *from, const char *to, DWORD flags)
{
    char a[PATH_MAX], b[PATH_MAX];
    unslash(from, a, sizeof a); unslash(to, b, sizeof b);
    if (!(flags & MOVEFILE_REPLACE_EXISTING) && access(b, F_OK) == 0) { SetLastError(183); return FALSE; }
    if (rename(a, b) == 0) return TRUE;
    if (errno == EXDEV && CopyFileA(from, to, FALSE)) { unlink(a); return TRUE; }
    return FALSE;
}
BOOL MoveFileA(const char *from, const char *to) { return MoveFileExA(from, to, 0); }
BOOL CopyFileA(const char *from, const char *to, BOOL fail_if_exists)
{
    char a[PATH_MAX], b[PATH_MAX], buf[65536];
    FILE *i, *o;
    size_t n;
    int ok = 1;
    unslash(from, a, sizeof a); unslash(to, b, sizeof b);
    if (fail_if_exists && access(b, F_OK) == 0) { SetLastError(80); return FALSE; }
    if (!(i = fopen(a, "rb"))) return FALSE;
    if (!(o = fopen(b, "wb"))) { fclose(i); return FALSE; }
    while ((n = fread(buf, 1, sizeof buf, i)) > 0) if (fwrite(buf, 1, n, o) != n) { ok = 0; break; }
    fclose(i);
    if (fclose(o) != 0) ok = 0;
    return ok;
}
BOOL SetFileAttributesA(const char *path, DWORD attr) { (void)path; (void)attr; return TRUE; }
static void filetime_from(time_t t, FILETIME *ft)
{
    uint64_t v = ((uint64_t)t + 11644473600ull) * 10000000ull;
    ft->dwLowDateTime = (DWORD)v; ft->dwHighDateTime = (DWORD)(v >> 32);
}
BOOL GetFileAttributesExA(const char *path, GET_FILEEX_INFO_LEVELS lvl, void *out)
{
    char p[PATH_MAX];
    struct stat st;
    WIN32_FILE_ATTRIBUTE_DATA *d = (WIN32_FILE_ATTRIBUTE_DATA *)out;
    (void)lvl;
    unslash(path, p, sizeof p);
    if (stat(p, &st) != 0) { SetLastError(2); return FALSE; }
    memset(d, 0, sizeof *d);
    d->dwFileAttributes = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    filetime_from(st.st_mtime, &d->ftLastWriteTime);
    filetime_from(st.st_mtime, &d->ftCreationTime);
    filetime_from(st.st_atime, &d->ftLastAccessTime);
    d->nFileSizeLow = (DWORD)st.st_size; d->nFileSizeHigh = (DWORD)((uint64_t)st.st_size >> 32);
    return TRUE;
}

/* ---- FindFirstFileA: one directory, a wildcard leaf (case-insensitive, as on Windows) ---- */
typedef struct { DIR *d; char dir[PATH_MAX], pat[256]; } FindState;
static int find_next(FindState *s, WIN32_FIND_DATAA *fd)
{
    struct dirent *e;
    while ((e = readdir(s->d)) != NULL) {
        char full[PATH_MAX];
        struct stat st;
        if (fnmatch(s->pat, e->d_name, FNM_CASEFOLD) != 0) continue;
        snprintf(full, sizeof full, "%s/%s", s->dir, e->d_name);
        memset(fd, 0, sizeof *fd);
        snprintf(fd->cFileName, sizeof fd->cFileName, "%s", e->d_name);
        if (stat(full, &st) == 0) {
            fd->dwFileAttributes = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
            filetime_from(st.st_mtime, &fd->ftLastWriteTime);
            fd->nFileSizeLow = (DWORD)st.st_size; fd->nFileSizeHigh = (DWORD)((uint64_t)st.st_size >> 32);
        }
        return 1;
    }
    return 0;
}
HANDLE FindFirstFileA(const char *pattern, WIN32_FIND_DATAA *fd)
{
    char p[PATH_MAX], *slash;
    FindState *s = (FindState *)calloc(1, sizeof *s);
    unslash(pattern, p, sizeof p);
    slash = strrchr(p, '/');
    if (slash) { *slash = 0; snprintf(s->dir, sizeof s->dir, "%s", *p ? p : "/"); snprintf(s->pat, sizeof s->pat, "%s", slash + 1); }
    else { snprintf(s->dir, sizeof s->dir, "."); snprintf(s->pat, sizeof s->pat, "%s", p); }
    if (!strcmp(s->pat, "*.*")) snprintf(s->pat, sizeof s->pat, "*");
    if (!(s->d = opendir(s->dir)) || !find_next(s, fd)) {
        if (s->d) closedir(s->d);
        free(s);
        SetLastError(2);
        return INVALID_HANDLE_VALUE;
    }
    return (HANDLE)s;
}
BOOL FindNextFileA(HANDLE h, WIN32_FIND_DATAA *fd)
{
    if (!h || h == INVALID_HANDLE_VALUE) return FALSE;
    if (find_next((FindState *)h, fd)) return TRUE;
    SetLastError(18);   /* ERROR_NO_MORE_FILES */
    return FALSE;
}
BOOL FindClose(HANDLE h)
{
    FindState *s = (FindState *)h;
    if (!s || h == INVALID_HANDLE_VALUE) return FALSE;
    closedir(s->d);
    free(s);
    return TRUE;
}

/* ---- ini files: [section] and key=value lines, matched without case; written back whole ---- */
static char *ini_load(const char *file, size_t *len)
{
    FILE *f = h2l_fopen(file, "rb");
    char *b;
    long n;
    if (!f) { *len = 0; return NULL; }
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    b = (char *)malloc((size_t)n + 1);
    *len = fread(b, 1, (size_t)n, f);
    b[*len] = 0;
    fclose(f);
    return b;
}
static const char *trim(const char *s, const char *e, size_t *n)
{
    while (s < e && (*s == ' ' || *s == '\t')) s++;
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) e--;
    *n = (size_t)(e - s);
    return s;
}
static int same(const char *a, size_t an, const char *b)
{
    return strlen(b) == an && strncasecmp(a, b, an) == 0;
}
/* calls fn for every key=value line of section sec; fn returns nonzero to stop */
typedef int (*ini_fn)(const char *k, size_t kn, const char *v, size_t vn, void *ctx);
static void ini_walk(const char *buf, const char *sec, ini_fn fn, void *ctx)
{
    const char *p = buf;
    int in = 0;
    while (p && *p) {
        const char *e = strchr(p, '\n'), *line_end = e ? e : p + strlen(p), *q;
        size_t n;
        q = trim(p, line_end, &n);
        if (n && q[0] == '[') {
            const char *c = memchr(q, ']', n);
            size_t sn;
            const char *s = c ? trim(q + 1, c, &sn) : NULL;
            in = s && same(s, sn, sec);
        } else if (in && n && q[0] != ';' && q[0] != '#') {
            const char *eq = memchr(q, '=', n);
            if (eq) {
                size_t kn, vn;
                const char *k = trim(q, eq, &kn), *v = trim(eq + 1, q + n, &vn);
                if (vn >= 2 && ((v[0] == '"' && v[vn - 1] == '"') || (v[0] == '\'' && v[vn - 1] == '\''))) { v++; vn -= 2; }
                if (fn(k, kn, v, vn, ctx)) return;
            }
        }
        p = e ? e + 1 : NULL;
    }
}
typedef struct { const char *key; char *out; size_t n; int found; } FindKey;
static int find_key(const char *k, size_t kn, const char *v, size_t vn, void *ctx)
{
    FindKey *f = (FindKey *)ctx;
    if (!same(k, kn, f->key)) return 0;
    if (vn >= f->n) vn = f->n - 1;
    memcpy(f->out, v, vn);
    f->out[vn] = 0;
    f->found = 1;
    return 1;
}
DWORD GetPrivateProfileStringA(const char *sec, const char *key, const char *def, char *out, DWORD n, const char *file)
{
    size_t len;
    char *b;
    if (!out || !n) return 0;
    out[0] = 0;
    b = ini_load(file, &len);
    if (b && sec && key) {
        FindKey f = { key, out, n, 0 };
        ini_walk(b, sec, find_key, &f);
        free(b);
        if (f.found) return (DWORD)strlen(out);
    } else free(b);
    snprintf(out, n, "%s", def ? def : "");
    return (DWORD)strlen(out);
}
UINT GetPrivateProfileIntA(const char *sec, const char *key, int def, const char *file)
{
    char v[64], *end;
    long r;
    GetPrivateProfileStringA(sec, key, "", v, sizeof v, file);
    if (!v[0]) return (UINT)def;
    r = strtol(v, &end, 0);
    return end == v ? (UINT)def : (UINT)r;
}
typedef struct { char *out; size_t n, o; } Sect;
static int sect_add(const char *k, size_t kn, const char *v, size_t vn, void *ctx)
{
    Sect *s = (Sect *)ctx;
    if (s->o + kn + vn + 3 > s->n) return 1;
    memcpy(s->out + s->o, k, kn); s->o += kn;
    s->out[s->o++] = '=';
    memcpy(s->out + s->o, v, vn); s->o += vn;
    s->out[s->o++] = 0;
    return 0;
}
DWORD GetPrivateProfileSectionA(const char *sec, char *out, DWORD n, const char *file)
{
    size_t len;
    char *b = ini_load(file, &len);
    Sect s = { out, n, 0 };
    if (n < 2) return 0;
    if (b) ini_walk(b, sec, sect_add, &s);
    free(b);
    out[s.o] = 0;
    if (s.o + 1 < n) out[s.o + 1] = 0;
    return (DWORD)s.o;
}
/* rewrites the file: the section's lines are replaced by `lines` (NULL: the section goes), or one key is set or
 * removed (value NULL) */
static BOOL ini_write(const char *sec, const char *key, const char *value, const char *lines, int whole, const char *file)
{
    size_t len, cap;
    char *b = ini_load(file, &len), *o;
    const char *p = b;
    size_t on = 0;
    int in = 0, done = 0, seen = 0;
    FILE *f;
    cap = len + (lines ? strlen(lines) : 0) + (key ? strlen(key) : 0) + (value ? strlen(value) : 0) + strlen(sec) + 64;
    o = (char *)malloc(cap);
#define PUT(s, n) do { memcpy(o + on, (s), (n)); on += (n); } while (0)
    while (p && *p) {
        const char *e = strchr(p, '\n'), *line_end = e ? e + 1 : p + strlen(p), *q;
        size_t n;
        q = trim(p, e ? e : line_end, &n);
        if (n && q[0] == '[') {
            const char *c = memchr(q, ']', n);
            size_t sn;
            const char *s = c ? trim(q + 1, c, &sn) : NULL;
            if (in && !done && !whole && key && value) {   /* the key was not there: add it at the section's end */
                PUT(key, strlen(key)); PUT("=", 1); PUT(value, strlen(value)); PUT("\n", 1); done = 1;
            }
            in = s && same(s, sn, sec);
            if (in) {
                seen = 1;
                if (whole) {
                    if (lines) { PUT("[", 1); PUT(sec, strlen(sec)); PUT("]\n", 2); PUT(lines, strlen(lines)); done = 1; }
                    p = e ? e + 1 : NULL;
                    continue;
                }
            }
        } else if (in) {
            if (whole) { p = e ? e + 1 : NULL; continue; }
            if (key && n && q[0] != ';' && q[0] != '#') {
                const char *eq = memchr(q, '=', n);
                size_t kn;
                const char *k = eq ? trim(q, eq, &kn) : NULL;
                if (k && same(k, kn, key)) {
                    if (value && !done) { PUT(key, strlen(key)); PUT("=", 1); PUT(value, strlen(value)); PUT("\n", 1); done = 1; }
                    p = e ? e + 1 : NULL;
                    continue;
                }
            }
            if (!key) { p = e ? e + 1 : NULL; continue; }   /* the section goes */
        }
        PUT(p, (size_t)(line_end - p));
        if (!e && line_end > p && line_end[-1] != '\n') PUT("\n", 1);
        p = e ? e + 1 : NULL;
    }
    if (in && !done && !whole && key && value) { PUT(key, strlen(key)); PUT("=", 1); PUT(value, strlen(value)); PUT("\n", 1); done = 1; }
    if (!seen && ((key && value) || (whole && lines))) {
        PUT("[", 1); PUT(sec, strlen(sec)); PUT("]\n", 2);
        if (whole) PUT(lines, strlen(lines));
        else { PUT(key, strlen(key)); PUT("=", 1); PUT(value, strlen(value)); PUT("\n", 1); }
    }
#undef PUT
    free(b);
    f = h2l_fopen(file, "wb");
    if (!f) { free(o); return FALSE; }
    fwrite(o, 1, on, f);
    fclose(f);
    free(o);
    return TRUE;
}
BOOL WritePrivateProfileStringA(const char *sec, const char *key, const char *value, const char *file)
{
    if (!sec || !file) return FALSE;
    return ini_write(sec, key, value, NULL, 0, file);
}
BOOL WritePrivateProfileSectionA(const char *sec, const char *pairs, const char *file)
{
    /* pairs: "k=v\0k=v\0\0" -> lines */
    size_t n = 0, cap = 1;
    const char *p;
    char *lines;
    BOOL r;
    for (p = pairs; p && *p; p += strlen(p) + 1) cap += strlen(p) + 1;
    lines = (char *)malloc(cap);
    for (p = pairs; p && *p; p += strlen(p) + 1) { size_t l = strlen(p); memcpy(lines + n, p, l); n += l; lines[n++] = '\n'; }
    lines[n] = 0;
    r = ini_write(sec, NULL, NULL, pairs ? lines : NULL, 1, file);
    free(lines);
    return r;
}

/* ---- hashing ---- */
typedef struct { int hmac, sha256; } Alg;
typedef struct { int hmac; EVP_MD_CTX *md; HMAC_CTX *hm; } Hash;
NTSTATUS BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE *a, const wchar_t *alg, const wchar_t *impl, ULONG flags)
{
    Alg *x = (Alg *)calloc(1, sizeof *x);
    (void)impl;
    x->hmac = (flags & BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0;
    x->sha256 = alg && !wcscmp(alg, L"SHA256");
    *a = x;
    return 0;
}
NTSTATUS BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE a, ULONG flags) { (void)flags; free(a); return 0; }
NTSTATUS BCryptCreateHash(BCRYPT_ALG_HANDLE a, BCRYPT_HASH_HANDLE *h, PUCHAR obj, ULONG objn, PUCHAR key, ULONG keyn, ULONG flags)
{
    Alg *x = (Alg *)a;
    Hash *s = (Hash *)calloc(1, sizeof *s);
    const EVP_MD *md = x->sha256 ? EVP_sha256() : EVP_sha1();
    (void)obj; (void)objn; (void)flags;
    s->hmac = x->hmac;
    if (s->hmac) { s->hm = HMAC_CTX_new(); HMAC_Init_ex(s->hm, key, (int)keyn, md, NULL); }
    else { s->md = EVP_MD_CTX_new(); EVP_DigestInit_ex(s->md, md, NULL); }
    *h = s;
    return 0;
}
NTSTATUS BCryptHashData(BCRYPT_HASH_HANDLE h, PUCHAR data, ULONG n, ULONG flags)
{
    Hash *s = (Hash *)h;
    (void)flags;
    if (s->hmac) HMAC_Update(s->hm, data, n); else EVP_DigestUpdate(s->md, data, n);
    return 0;
}
NTSTATUS BCryptFinishHash(BCRYPT_HASH_HANDLE h, PUCHAR out, ULONG n, ULONG flags)
{
    Hash *s = (Hash *)h;
    unsigned char r[64];
    unsigned int rn = 0;
    (void)flags;
    if (s->hmac) HMAC_Final(s->hm, r, &rn); else EVP_DigestFinal_ex(s->md, r, &rn);
    memcpy(out, r, n < rn ? n : rn);
    return 0;
}
NTSTATUS BCryptDestroyHash(BCRYPT_HASH_HANDLE h)
{
    Hash *s = (Hash *)h;
    if (s->hm) HMAC_CTX_free(s->hm);
    if (s->md) EVP_MD_CTX_free(s->md);
    free(s);
    return 0;
}
NTSTATUS BCryptGenRandom(BCRYPT_ALG_HANDLE a, PUCHAR out, ULONG n, ULONG flags)
{
    (void)a; (void)flags;
    return RAND_bytes(out, (int)n) == 1 ? 0 : (NTSTATUS)0xC0000001;
}
BOOLEAN RtlGenRandom(PVOID out, ULONG n) { return RAND_bytes((unsigned char *)out, (int)n) == 1; }

/* ---- small gaps ---- */
int w32_handle_fd(HANDLE h);   /* toolkit win32_compat.c */
BOOL SetFilePointerEx(HANDLE h, LARGE_INTEGER dist, LARGE_INTEGER *pos, DWORD how)
{
    int fd = w32_handle_fd(h);
    off_t r;
    if (fd < 0) return FALSE;
    r = lseek(fd, (off_t)dist.QuadPart, how == FILE_END ? SEEK_END : how == FILE_CURRENT ? SEEK_CUR : SEEK_SET);
    if (r < 0) return FALSE;
    if (pos) pos->QuadPart = (LONGLONG)r;
    return TRUE;
}
LONG CompareFileTime(const FILETIME *a, const FILETIME *b)
{
    uint64_t x = ((uint64_t)a->dwHighDateTime << 32) | a->dwLowDateTime;
    uint64_t y = ((uint64_t)b->dwHighDateTime << 32) | b->dwLowDateTime;
    return x < y ? -1 : x > y ? 1 : 0;
}
int fopen_s(FILE **f, const char *path, const char *mode)
{
    *f = h2l_fopen(path, mode);
    return *f ? 0 : errno;
}
int rand_s(unsigned int *out) { return RAND_bytes((unsigned char *)out, sizeof *out) == 1 ? 0 : EINVAL; }
