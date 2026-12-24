/* posix.c -- the Win32 calls of halo2_import and halo2_mappack on Linux (see windows.h here). */
#define _GNU_SOURCE
#include "windows.h"
#include "bcrypt.h"
#include "shlobj.h"

#include <dirent.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <locale.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

/* ---- paths: wide with '\' in, UTF-8 with '/' out ---------------------------------------------------------------- */
static void os_path(LPCWSTR in, char *out, size_t n)
{
    char *p;
    size_t r = wcstombs(out, in, n - 1);
    if (r == (size_t)-1) r = 0;
    out[r] = 0;
    for (p = out; *p; p++) if (*p == '\\') *p = '/';
}
static void win_path(const char *in, WCHAR *out, size_t n)
{
    WCHAR *p;
    size_t r = mbstowcs(out, in, n - 1);
    if (r == (size_t)-1) r = 0;
    out[r] = 0;
    for (p = out; *p; p++) if (*p == L'/') *p = L'\\';
}

/* ---- files already open: /proc/self/fd/<n> -------------------------------------------------------------------------
 * Android's file picker hands the app an open descriptor; opening its /proc/self/fd path again goes back through the
 * storage layer, which refuses the app (app_setup.c). So that path uses the descriptor itself: dup() for a handle
 * (the importers seek before every read), fstat() for its attributes. */
static int proc_fd(const char *p)
{
    return !strncmp(p, "/proc/self/fd/", 14) && p[14] >= '0' && p[14] <= '9' ? atoi(p + 14) : -1;
}
static int path_stat(const char *p, struct stat *st)
{
    int fd = proc_fd(p);
    return fd >= 0 ? fstat(fd, st) : stat(p, st);
}

/* ---- file handles: fd + 1 ---------------------------------------------------------------------------------------- */
static int fd_of(HANDLE h) { return (int)(intptr_t)h - 1; }
static HANDLE handle_of(int fd) { return fd < 0 ? INVALID_HANDLE_VALUE : (HANDLE)(intptr_t)(fd + 1); }

HANDLE CreateFileW(LPCWSTR name, DWORD access, DWORD share, void *sa, DWORD disposition, DWORD flags, HANDLE tmpl)
{
    char p[PATH_MAX];
    int mode = (access & GENERIC_WRITE) ? ((access & GENERIC_READ) ? O_RDWR : O_WRONLY) : O_RDONLY;
    (void)share; (void)sa; (void)flags; (void)tmpl;
    os_path(name, p, sizeof p);
    if (disposition == CREATE_ALWAYS) mode |= O_CREAT | O_TRUNC;
    if (mode == O_RDONLY && proc_fd(p) >= 0) {
        int fd = dup(proc_fd(p));
        if (fd >= 0) lseek(fd, 0, SEEK_SET);
        return handle_of(fd);
    }
    return handle_of(open(p, mode | O_CLOEXEC, 0666));
}
BOOL ReadFile(HANDLE h, void *buf, DWORD n, DWORD *got, void *ov)
{
    size_t done = 0;
    (void)ov;
    while (done < n) {
        ssize_t r = read(fd_of(h), (char *)buf + done, n - done);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { if (got) *got = (DWORD)done; return FALSE; }
        if (r == 0) break;
        done += (size_t)r;
    }
    if (got) *got = (DWORD)done;
    return TRUE;
}
BOOL WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *put, void *ov)
{
    size_t done = 0;
    (void)ov;
    while (done < n) {
        ssize_t r = write(fd_of(h), (const char *)buf + done, n - done);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { if (put) *put = (DWORD)done; return FALSE; }
        done += (size_t)r;
    }
    if (put) *put = (DWORD)done;
    return TRUE;
}
BOOL SetFilePointerEx(HANDLE h, LARGE_INTEGER dist, LARGE_INTEGER *pos, DWORD how)
{
    off_t r = lseek(fd_of(h), (off_t)dist.QuadPart, how == FILE_END ? SEEK_END : how == FILE_CURRENT ? SEEK_CUR : SEEK_SET);
    if (r < 0) return FALSE;
    if (pos) pos->QuadPart = r;
    return TRUE;
}
BOOL GetFileSizeEx(HANDLE h, LARGE_INTEGER *size)
{
    struct stat st;
    if (fstat(fd_of(h), &st)) return FALSE;
    size->QuadPart = st.st_size;
    return TRUE;
}
BOOL CloseHandle(HANDLE h) { return h != INVALID_HANDLE_VALUE && h && close(fd_of(h)) == 0; }

/* ---- attributes, moves, copies ----------------------------------------------------------------------------------- */
static DWORD attr_of(const struct stat *st)
{
    return S_ISDIR(st->st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
}
DWORD GetFileAttributesW(LPCWSTR path)
{
    char p[PATH_MAX];
    struct stat st;
    os_path(path, p, sizeof p);
    return path_stat(p, &st) ? INVALID_FILE_ATTRIBUTES : attr_of(&st);
}
BOOL GetFileAttributesExW(LPCWSTR path, GET_FILEEX_INFO_LEVELS lvl, void *out)
{
    char p[PATH_MAX];
    struct stat st;
    WIN32_FILE_ATTRIBUTE_DATA *a = (WIN32_FILE_ATTRIBUTE_DATA *)out;
    unsigned long long ft;
    (void)lvl;
    os_path(path, p, sizeof p);
    if (path_stat(p, &st)) return FALSE;
    memset(a, 0, sizeof *a);
    a->dwFileAttributes = attr_of(&st);
    a->nFileSizeHigh = (DWORD)((unsigned long long)st.st_size >> 32);
    a->nFileSizeLow = (DWORD)st.st_size;
    /* the stamp compares write times: FILETIME's 100 ns steps since 1601 */
    ft = ((unsigned long long)st.st_mtim.tv_sec + 11644473600ull) * 10000000ull + (unsigned long long)st.st_mtim.tv_nsec / 100;
    a->ftLastWriteTime.dwLowDateTime = (DWORD)ft;
    a->ftLastWriteTime.dwHighDateTime = (DWORD)(ft >> 32);
    return TRUE;
}
BOOL DeleteFileW(LPCWSTR path) { char p[PATH_MAX]; os_path(path, p, sizeof p); return unlink(p) == 0; }
BOOL RemoveDirectoryW(LPCWSTR path) { char p[PATH_MAX]; os_path(path, p, sizeof p); return rmdir(p) == 0; }
BOOL GetDiskFreeSpaceExW(LPCWSTR dir, ULARGE_INTEGER *avail, ULARGE_INTEGER *total, ULARGE_INTEGER *free_all)
{
    char p[PATH_MAX];
    struct statvfs v;
    os_path(dir, p, sizeof p);
    if (statvfs(p, &v)) return FALSE;
    if (avail) avail->QuadPart = (unsigned long long)v.f_bavail * v.f_frsize;
    if (total) total->QuadPart = (unsigned long long)v.f_blocks * v.f_frsize;
    if (free_all) free_all->QuadPart = (unsigned long long)v.f_bfree * v.f_frsize;
    return TRUE;
}
BOOL MoveFileExW(LPCWSTR from, LPCWSTR to, DWORD flags)
{
    char a[PATH_MAX], b[PATH_MAX];
    struct stat st;
    os_path(from, a, sizeof a);
    os_path(to, b, sizeof b);
    if (!(flags & MOVEFILE_REPLACE_EXISTING) && lstat(b, &st) == 0) { errno = EEXIST; return FALSE; }
    return rename(a, b) == 0;
}
BOOL MoveFileW(LPCWSTR from, LPCWSTR to) { return MoveFileExW(from, to, 0); }
BOOL CopyFileW(LPCWSTR from, LPCWSTR to, BOOL fail_if_exists)
{
    char a[PATH_MAX], b[PATH_MAX], buf[1 << 16];
    int in, out, ok = 1;
    ssize_t n;
    os_path(from, a, sizeof a);
    os_path(to, b, sizeof b);
    if ((in = open(a, O_RDONLY | O_CLOEXEC)) < 0) return FALSE;
    out = open(b, O_WRONLY | O_CREAT | O_CLOEXEC | (fail_if_exists ? O_EXCL : O_TRUNC), 0666);
    if (out < 0) { close(in); return FALSE; }
    while ((n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n) { ok = 0; break; }
    if (n < 0) ok = 0;
    close(in);
    if (close(out)) ok = 0;
    return ok;
}

/* ---- folder search: the importers only ask for "<dir>\*" ------------------------------------------------------- */
typedef struct { DIR *d; char dir[PATH_MAX]; } Find;
static int find_fill(Find *f, WIN32_FIND_DATAW *fd)
{
    struct dirent *e;
    while ((e = readdir(f->d)) != NULL) {
        char full[PATH_MAX];
        struct stat st;
        memset(fd, 0, sizeof *fd);
        snprintf(full, sizeof full, "%s/%s", f->dir, e->d_name);
        if (stat(full, &st) == 0) {
            fd->dwFileAttributes = attr_of(&st);
            fd->nFileSizeHigh = (DWORD)((unsigned long long)st.st_size >> 32);
            fd->nFileSizeLow = (DWORD)st.st_size;
        } else
            fd->dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
        win_path(e->d_name, fd->cFileName, MAX_PATH);
        return 1;
    }
    return 0;
}
HANDLE FindFirstFileW(LPCWSTR pattern, WIN32_FIND_DATAW *fd)
{
    Find *f = calloc(1, sizeof *f);
    char *sl;
    if (!f) return INVALID_HANDLE_VALUE;
    os_path(pattern, f->dir, sizeof f->dir);
    if ((sl = strrchr(f->dir, '/')) != NULL) *sl = 0; else strcpy(f->dir, ".");
    if (!(f->d = opendir(f->dir)) || !find_fill(f, fd)) {
        if (f->d) closedir(f->d);
        free(f);
        return INVALID_HANDLE_VALUE;
    }
    return (HANDLE)f;
}
BOOL FindNextFileW(HANDLE h, WIN32_FIND_DATAW *fd) { return find_fill((Find *)h, fd); }
BOOL FindClose(HANDLE h) { Find *f = (Find *)h; if (!f || h == INVALID_HANDLE_VALUE) return FALSE; closedir(f->d); free(f); return TRUE; }

/* ---- folders --------------------------------------------------------------------------------------------------- */
int SHCreateDirectoryExW(HWND w, LPCWSTR path, void *sa)
{
    char p[PATH_MAX], *s;
    struct stat st;
    (void)w; (void)sa;
    os_path(path, p, sizeof p);
    if (stat(p, &st) == 0) return S_ISDIR(st.st_mode) ? ERROR_ALREADY_EXISTS : -1;
    for (s = p + 1; *s; s++)
        if (*s == '/') { *s = 0; mkdir(p, 0777); *s = '/'; }
    return mkdir(p, 0777) == 0 || errno == EEXIST ? ERROR_SUCCESS : -1;
}
static int rm_one(const char *p, const struct stat *st, int flag, struct FTW *ftw)
{
    (void)st; (void)flag; (void)ftw;
    remove(p);
    return 0;
}
int SHFileOperationW(SHFILEOPSTRUCTW *op)
{
    char p[PATH_MAX];
    if (op->wFunc != FO_DELETE || !op->pFrom || !op->pFrom[0]) return 1;
    os_path(op->pFrom, p, sizeof p);
    if (!strcmp(p, "/") || !p[0]) return 1;
    return nftw(p, rm_one, 16, FTW_DEPTH | FTW_PHYS) == 0 ? 0 : 1;
}

/* ---- where this program is; full paths ------------------------------------------------------------------------- */
DWORD GetModuleFileNameW(void *module, WCHAR *out, DWORD n)
{
    char p[PATH_MAX];
    ssize_t r;
    const char *tools = getenv("H2_TOOL_DIR");   /* run inside an app (Android's setup screen): its patches/ there */
    (void)module;
    if (tools && *tools) {
        snprintf(p, sizeof p, "%s/halo2_import", tools);
        win_path(p, out, n);
        return (DWORD)wcslen(out);
    }
    r = readlink("/proc/self/exe", p, sizeof p - 1);
    if (r <= 0) { if (n) out[0] = 0; return 0; }
    p[r] = 0;
    win_path(p, out, n);
    return (DWORD)wcslen(out);
}
DWORD GetFullPathNameW(LPCWSTR in, DWORD n, WCHAR *out, WCHAR **file_part)
{
    char p[PATH_MAX], full[PATH_MAX * 2], cwd[PATH_MAX];
    os_path(in, p, sizeof p);
    if (p[0] == '/') snprintf(full, sizeof full, "%s", p);
    else if (getcwd(cwd, sizeof cwd)) snprintf(full, sizeof full, "%s/%s", cwd, p);
    else return 0;
    {   /* drop "." and ".." parts, as Windows does */
        char *seg[512], *s, *ctx = NULL, buf[PATH_MAX * 2];
        int k = 0, i;
        strcpy(buf, full);
        for (s = strtok_r(buf, "/", &ctx); s; s = strtok_r(NULL, "/", &ctx)) {
            if (!strcmp(s, ".")) continue;
            if (!strcmp(s, "..")) { if (k) k--; continue; }
            if (k < 512) seg[k++] = s;
        }
        full[0] = 0;
        for (i = 0; i < k; i++) { strcat(full, "/"); strcat(full, seg[i]); }
        if (!k) strcpy(full, "/");
    }
    win_path(full, out, n);
    if (file_part) { WCHAR *sl = wcsrchr(out, L'\\'); *file_part = sl ? sl + 1 : out; }
    return (DWORD)wcslen(out);
}
FILE *_wfopen(LPCWSTR path, LPCWSTR mode)
{
    char p[PATH_MAX], m[16];
    os_path(path, p, sizeof p);
    wcstombs(m, mode, sizeof m);
    m[sizeof m - 1] = 0;
    return fopen(p, m);
}
int _wfopen_s(FILE **f, LPCWSTR path, LPCWSTR mode) { *f = _wfopen(path, mode); return *f ? 0 : errno ? errno : EINVAL; }

/* ---- the rest ---------------------------------------------------------------------------------------------------- */
DWORD GetLastError(void) { return (DWORD)errno; }
DWORD GetCurrentProcessId(void) { return (DWORD)getpid(); }
void GetLocalTime(SYSTEMTIME *t)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    memset(t, 0, sizeof *t);
    t->wYear = (unsigned short)(tm.tm_year + 1900); t->wMonth = (unsigned short)(tm.tm_mon + 1);
    t->wDay = (unsigned short)tm.tm_mday; t->wDayOfWeek = (unsigned short)tm.tm_wday;
    t->wHour = (unsigned short)tm.tm_hour; t->wMinute = (unsigned short)tm.tm_min; t->wSecond = (unsigned short)tm.tm_sec;
}
int MultiByteToWideChar(UINT cp, DWORD flags, const char *in, int inn, WCHAR *out, int outn)
{
    size_t r;
    (void)cp; (void)flags; (void)inn;
    if (!out || outn <= 0) return (int)mbstowcs(NULL, in, 0) + 1;
    r = mbstowcs(out, in, (size_t)outn - 1);
    if (r == (size_t)-1) r = 0;
    out[r] = 0;
    return (int)r + 1;
}
int WideCharToMultiByte(UINT cp, DWORD flags, LPCWSTR in, int inn, char *out, int outn, const char *def, BOOL *used)
{
    size_t r;
    (void)cp; (void)flags; (void)inn; (void)def;
    if (used) *used = FALSE;
    if (!out || outn <= 0) return (int)wcstombs(NULL, in, 0) + 1;
    r = wcstombs(out, in, (size_t)outn - 1);
    if (r == (size_t)-1) r = 0;
    out[r] = 0;
    return (int)r + 1;
}
/* the language of "Another Day at the Beach" by default: LANGUAGE / LC_ALL / LC_MESSAGES / LANG */
unsigned short GetUserDefaultUILanguage(void)
{
    static const char *const vars[] = { "LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG" };
    static const struct { const char *code; unsigned short id; } map[] = {
        { "de", LANG_GERMAN }, { "fr", LANG_FRENCH }, { "it", LANG_ITALIAN }, { "es", LANG_SPANISH },
        { "ja", LANG_JAPANESE }, { "ko", LANG_KOREAN }, { "zh", LANG_CHINESE } };
    size_t i, k;
    for (i = 0; i < sizeof vars / sizeof *vars; i++) {
        const char *v = getenv(vars[i]);
        if (!v || !*v) continue;
        for (k = 0; k < sizeof map / sizeof *map; k++)
            if (!strncmp(v, map[k].code, 2)) return map[k].id;
        return LANG_ENGLISH;
    }
    return LANG_ENGLISH;
}
int strncpy_s(char *dst, size_t n, const char *src, size_t count)
{
    (void)count;
    if (!n) return EINVAL;
    snprintf(dst, n, "%s", src);
    return 0;
}
int wcscpy_s(WCHAR *dst, size_t n, const WCHAR *src)
{
    if (!n) return EINVAL;
    wcsncpy(dst, src, n - 1);
    dst[n - 1] = 0;
    return 0;
}
int wcscat_s(WCHAR *dst, size_t n, const WCHAR *src)
{
    size_t l = wcslen(dst);
    if (l >= n) return EINVAL;
    return wcscpy_s(dst + l, n - l, src);
}
int h2imp_swprintf(WCHAR *out, size_t n, const WCHAR *fmt, ...)
{
    WCHAR f[512];
    size_t i = 0, o = 0;
    va_list ap;
    int r;
    /* %s -> %ls (a wide string), %hs -> %s (a narrow one); every other conversion is the same */
    while (fmt[i] && o < sizeof f / sizeof *f - 4) {
        if (fmt[i] != L'%') { f[o++] = fmt[i++]; continue; }
        f[o++] = fmt[i++];
        if (fmt[i] == L'%') { f[o++] = fmt[i++]; continue; }
        while (fmt[i] && wcschr(L"-+ #0123456789.*", fmt[i]) && o < sizeof f / sizeof *f - 4) f[o++] = fmt[i++];
        if (fmt[i] == L'h' && fmt[i + 1] == L's') { f[o++] = L's'; i += 2; }
        else if (fmt[i] == L's') { f[o++] = L'l'; f[o++] = L's'; i++; }
    }
    f[o] = 0;
    va_start(ap, fmt);
    r = vswprintf(out, n, f, ap);
    va_end(ap);
    if (r < 0 && n) out[n - 1] = 0;
    return r;
}

/* ---- hashing ----------------------------------------------------------------------------------------------------- */
typedef struct { int sha1_hmac; } Alg;
typedef struct { int hmac; EVP_MD_CTX *md; unsigned char key[128]; unsigned kn; unsigned char *data; size_t n, cap; } Hash;
NTSTATUS BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE *a, LPCWSTR alg, LPCWSTR impl, ULONG flags)
{
    Alg *x = calloc(1, sizeof *x);
    (void)impl;
    if (!x) return -1;
    x->sha1_hmac = !wcscmp(alg, L"SHA1") && (flags & BCRYPT_ALG_HANDLE_HMAC_FLAG);
    if (wcscmp(alg, L"SHA256") && !x->sha1_hmac) { free(x); return -1; }
    *a = x;
    return 0;
}
NTSTATUS BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE a, ULONG flags) { (void)flags; free(a); return 0; }
NTSTATUS BCryptCreateHash(BCRYPT_ALG_HANDLE a, BCRYPT_HASH_HANDLE *h, PUCHAR obj, ULONG objn, PUCHAR key, ULONG keyn, ULONG flags)
{
    Hash *x = calloc(1, sizeof *x);
    (void)obj; (void)objn; (void)flags;
    if (!x) return -1;
    x->hmac = ((Alg *)a)->sha1_hmac;
    if (x->hmac) {
        if (keyn > sizeof x->key) { free(x); return -1; }
        memcpy(x->key, key, keyn);
        x->kn = keyn;
    } else if (!(x->md = EVP_MD_CTX_new()) || EVP_DigestInit_ex(x->md, EVP_sha256(), NULL) != 1) {
        EVP_MD_CTX_free(x->md);
        free(x);
        return -1;
    }
    *h = x;
    return 0;
}
NTSTATUS BCryptHashData(BCRYPT_HASH_HANDLE h, PUCHAR data, ULONG n, ULONG flags)
{
    Hash *x = (Hash *)h;
    (void)flags;
    if (!x->hmac) return EVP_DigestUpdate(x->md, data, n) == 1 ? 0 : -1;
    if (x->n + n > x->cap) {    /* HMAC (ContentMeta.xbx signatures): small, kept and signed at the end */
        size_t cap = (x->n + n) * 2 + 256;
        unsigned char *d = realloc(x->data, cap);
        if (!d) return -1;
        x->data = d;
        x->cap = cap;
    }
    memcpy(x->data + x->n, data, n);
    x->n += n;
    return 0;
}
NTSTATUS BCryptFinishHash(BCRYPT_HASH_HANDLE h, PUCHAR out, ULONG n, ULONG flags)
{
    Hash *x = (Hash *)h;
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned len = 0;
    (void)flags;
    if (x->hmac) {
        if (!HMAC(EVP_sha1(), x->key, (int)x->kn, x->data ? x->data : (const unsigned char *)"", x->n, md, &len)) return -1;
    } else if (EVP_DigestFinal_ex(x->md, md, &len) != 1)
        return -1;
    if (n > len) return -1;
    memcpy(out, md, n);
    return 0;
}
NTSTATUS BCryptDestroyHash(BCRYPT_HASH_HANDLE h)
{
    Hash *x = (Hash *)h;
    if (x) { EVP_MD_CTX_free(x->md); free(x->data); free(x); }
    return 0;
}

/* ---- main: UTF-8 arguments to wide (H2_POSIX_NO_MAIN: linked into an app, which calls the tools' wmain itself) --- */
#ifndef H2_POSIX_NO_MAIN
int main(int argc, char **argv)
{
    wchar_t **w = calloc((size_t)argc + 1, sizeof *w);
    int i;
    if (!setlocale(LC_CTYPE, "C.UTF-8")) setlocale(LC_CTYPE, "");
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!w) return 6;
    for (i = 0; i < argc; i++) {
        size_t n = mbstowcs(NULL, argv[i], 0);
        if (n == (size_t)-1) n = 0;
        w[i] = calloc(n + 1, sizeof **w);
        if (!w[i]) return 6;
        if (n) mbstowcs(w[i], argv[i], n + 1);
    }
    return wmain(argc, w);
}
#endif
