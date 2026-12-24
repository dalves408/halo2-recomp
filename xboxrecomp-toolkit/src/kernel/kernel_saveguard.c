/* kernel_saveguard.c: see kernel_saveguard.h. */
#define _GNU_SOURCE
#include "kernel_saveguard.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define SG_MAX   16
#define SG_PATH  1024
#define SG_LIMIT (64ll << 20)   /* no save is larger */

void (*xbox_save_failed_hook)(int restored);

/* state: 0 free, 1 watched, 2 changed with a copy beside it, 3 changed without one, 4 being closed */
static struct { HANDLE h; int state, failed, copied; sg_char path[SG_PATH]; } s_sg[SG_MAX];

/* ---- the host --------------------------------------------------------------------------------------------------- */
#ifdef _WIN32
static SRWLOCK s_lock = SRWLOCK_INIT;
#define LOCK()   AcquireSRWLockExclusive(&s_lock)
#define UNLOCK() ReleaseSRWLockExclusive(&s_lock)
#define SG_T(s)  L##s
#define SG_FMT   "%S"
static size_t sg_len(const sg_char *s) { return wcslen(s); }
static int sg_same(const sg_char *a, const sg_char *b) { return !_wcsicmp(a, b); }
static int sg_exists(const sg_char *p) { return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES; }
static void sg_remove(const sg_char *p) { DeleteFileW(p); }
static int sg_move(const sg_char *a, const sg_char *b)
{
    int i;
    for (i = 0; i < 5; i++) {           /* a virus scanner may hold a new file for a moment */
        if (MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 1;
        Sleep(10u << i);
    }
    return 0;
}
static int sg_is_save(const sg_char *p)
{
    for (; *p; p++)
        if ((*p == L'\\' || *p == L'/') && !_wcsnicmp(p + 1, L"UDATA", 5) && (p[6] == L'\\' || p[6] == L'/')) return 1;
    return 0;
}
static long long sg_size(HANDLE h) { LARGE_INTEGER n; return GetFileSizeEx(h, &n) ? n.QuadPart : -1; }
static int sg_flush(HANDLE h) { return FlushFileBuffers(h) != 0; }
/* the file h has open, as it is now, to a new file */
static int sg_copy(HANDLE h, const sg_char *from, const sg_char *to, long long size)
{
    HANDLE in = CreateFileW(from, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                            OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL), out, src;
    LARGE_INTEGER zero = {0}, pos = {0};
    unsigned char *b = malloc(1 << 20);
    long long at = 0;
    int ok = 0;
    src = in != INVALID_HANDLE_VALUE ? in : h;          /* opened for itself alone: read through its own handle (this
                                                         * fails for an unbuffered one: kernel_file.c opens saves shared) */
    if (src == h) SetFilePointerEx(h, zero, &pos, FILE_CURRENT);
    out = CreateFileW(to, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (b && out != INVALID_HANDLE_VALUE) {
        for (ok = 1; ok && at < size;) {
            OVERLAPPED ov = {0};
            DWORD want = (DWORD)(size - at < (1 << 20) ? size - at : (1 << 20)), got = 0, put = 0;
            ov.Offset = (DWORD)at; ov.OffsetHigh = (DWORD)(at >> 32);
            ok = ReadFile(src, b, want, &got, &ov) && got == want && WriteFile(out, b, got, &put, NULL) && put == got;
            at += got;
        }
        ok = ok && FlushFileBuffers(out);
    }
    {
        DWORD e = GetLastError();
        if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
        if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
        if (src == h) SetFilePointerEx(h, pos, NULL, FILE_BEGIN);
        free(b);
        if (!ok) SetLastError(e);
    }
    return ok;
}
#else
#include <pthread.h>
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOCK()   pthread_mutex_lock(&s_lock)
#define UNLOCK() pthread_mutex_unlock(&s_lock)
#define SG_T(s)  s
#define SG_FMT   "%s"
static size_t sg_len(const sg_char *s) { return strlen(s); }
static int sg_same(const sg_char *a, const sg_char *b) { return !strcmp(a, b); }
static int sg_exists(const sg_char *p) { struct stat st; return stat(p, &st) == 0; }
static void sg_remove(const sg_char *p) { unlink(p); }
static void sg_sync_folder(const sg_char *p)
{
    char d[SG_PATH], *s;
    int fd;
    snprintf(d, sizeof d, "%s", p);
    if (!(s = strrchr(d, '/')) || s == d) return;
    *s = 0;
    if ((fd = open(d, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0) { fsync(fd); close(fd); }
}
static int sg_move(const sg_char *a, const sg_char *b)
{
    if (rename(a, b) != 0) return 0;
    sg_sync_folder(b);
    return 1;
}
static int sg_is_save(const sg_char *p)
{
    for (; *p; p++)
        if (*p == '/' && !strncasecmp(p + 1, "UDATA", 5) && p[6] == '/') return 1;
    return 0;
}
static long long sg_size(HANDLE h)
{
    struct stat st;
    int fd = w32_handle_fd(h);
    return fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ? (long long)st.st_size : -1;
}
static int sg_flush(HANDLE h) { int fd = w32_handle_fd(h); return fd >= 0 && fsync(fd) == 0; }
static int sg_copy(HANDLE h, const sg_char *from, const sg_char *to, long long size)
{
    int in = open(from, O_RDONLY | O_CLOEXEC), out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644), ok = 0;
    unsigned char *b = malloc(1 << 20);
    long long at = 0;
    (void)h;
    if (b && in >= 0 && out >= 0) {
        for (ok = 1; ok && at < size;) {
            size_t want = (size_t)(size - at < (1 << 20) ? size - at : (1 << 20));
            ssize_t got = pread(in, b, want, (off_t)at), put = got > 0 ? write(out, b, (size_t)got) : -1;
            if (got <= 0 || put != got) ok = 0;
            else at += got;
        }
        ok = ok && fsync(out) == 0;
    }
    if (in >= 0) close(in);
    if (out >= 0 && close(out) != 0) ok = 0;
    free(b);
    return ok;
}
#endif

/* ---- the rules -------------------------------------------------------------------------------------------------- */

static int sg_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RECOMP_SAVE_GUARD"); on = !(e && e[0] == '0'); }
    return on;
}

/* <path>.h2bak, or .h2bak.tmp */
static int sg_name(sg_char *out, const sg_char *path, int tmp)
{
    static const sg_char end[] = SG_T(".h2bak.tmp");
    size_t n = sg_len(path), k = tmp ? 10 : 6;
    if (n + k + 1 > SG_PATH) return 0;
    memcpy(out, path, n * sizeof *out);
    memcpy(out + n, end, k * sizeof *out);
    out[n + k] = 0;
    return 1;
}

static int sg_find(HANDLE h)
{
    int i;
    for (i = 0; i < SG_MAX; i++) if (s_sg[i].state && s_sg[i].state != 4 && s_sg[i].h == h) return i;
    return -1;
}

int save_guard_recover(const sg_char *path)
{
    sg_char bak[SG_PATH], tmp[SG_PATH];
    int i;
    if (!sg_on() || !sg_is_save(path) || !sg_name(bak, path, 0) || !sg_name(tmp, path, 1)) return 0;
    LOCK();
    for (i = 0; i < SG_MAX; i++)
        if (s_sg[i].state > 1 && sg_same(s_sg[i].path, path)) break;     /* being written now: the copy is in use */
    if (i == SG_MAX) {
        if (sg_exists(bak)) {
            int ok = sg_move(bak, path);
            fprintf(stderr, "  [SAVE] the last write of this file was cut off; the copy from before %s: " SG_FMT "\n",
                    ok ? "is back" : "could NOT be put back", path);
            fflush(stderr);
        }
        if (sg_exists(tmp)) sg_remove(tmp);
    }
    UNLOCK();
    return 1;
}

void save_guard_open(HANDLE h, const sg_char *path, int writable)
{
    int i;
    size_t n = sg_len(path);
    if (!sg_on() || !h || n >= SG_PATH) return;
    LOCK();
    if ((i = sg_find(h)) >= 0) {        /* the number of a handle closed behind our back: its file is whole */
        sg_char bak[SG_PATH];
        if (s_sg[i].state == 2 && sg_name(bak, s_sg[i].path, 0)) sg_remove(bak);
        s_sg[i].state = 0;
    }
    if (writable && sg_is_save(path)) {
        long long size = sg_size(h);
        for (i = 0; size > 0 && size <= SG_LIMIT && i < SG_MAX; i++)
            if (!s_sg[i].state) {
                memcpy(s_sg[i].path, path, (n + 1) * sizeof *path);
                s_sg[i].h = h;
                s_sg[i].failed = 0;
                s_sg[i].state = 1;
                break;
            }
    }
    UNLOCK();
}

void save_guard_change(HANDLE h)
{
    int i;
    sg_char bak[SG_PATH], tmp[SG_PATH];
    LOCK();
    if ((i = sg_find(h)) >= 0 && s_sg[i].state == 1) {
        s_sg[i].state = 3;
        if (sg_name(bak, s_sg[i].path, 0) && sg_name(tmp, s_sg[i].path, 1)) {
            if (sg_copy(h, s_sg[i].path, tmp, sg_size(h)) && sg_move(tmp, bak)) s_sg[i].state = 2;
            else {
                static int said;
#ifdef _WIN32
                unsigned e = GetLastError();
#else
                unsigned e = (unsigned)errno;
#endif
                sg_remove(tmp);
                if (!said++) {
                    fprintf(stderr, "  [SAVE] no copy of the old save could be made (error %u; is the disk full?): " SG_FMT "\n",
                            e, s_sg[i].path);
                    fflush(stderr);
                }
            }
        }
    }
    UNLOCK();
}

void save_guard_failed(HANDLE h)
{
    int i;
    LOCK();
    if ((i = sg_find(h)) >= 0) s_sg[i].failed = 1;
    UNLOCK();
}

void save_guard_forget(HANDLE h)
{
    int i;
    sg_char bak[SG_PATH];
    LOCK();
    if ((i = sg_find(h)) >= 0) {
        if (s_sg[i].state == 2 && sg_name(bak, s_sg[i].path, 0)) sg_remove(bak);
        s_sg[i].state = 0;
    }
    UNLOCK();
}

int save_guard_closing(HANDLE h)
{
    int i;
    LOCK();
    if ((i = sg_find(h)) >= 0) {
        if (s_sg[i].state == 1) { s_sg[i].state = 0; i = -1; }          /* nothing was written */
        else {
            s_sg[i].copied = s_sg[i].state == 2;
            if (!sg_flush(h)) s_sg[i].failed = 1;       /* a disk may only tell now that it is full */
            s_sg[i].state = 4;
        }
    }
    UNLOCK();
    return i;
}

void save_guard_closed(int i)
{
    sg_char bak[SG_PATH];
    int failed, back = 0;
    if (i < 0) return;
    LOCK();
    failed = s_sg[i].failed;
    if (s_sg[i].copied && sg_name(bak, s_sg[i].path, 0)) {
        if (failed) back = sg_move(bak, s_sg[i].path);
        else sg_remove(bak);
    }
    if (failed) {
        fprintf(stderr, "  [SAVE] this file could not be written (is the disk full?); %s: " SG_FMT "\n",
                back ? "the save from before is back" : "it may be damaged", s_sg[i].path);
        fflush(stderr);
    }
    s_sg[i].state = 0;
    UNLOCK();
    if (failed && xbox_save_failed_hook) xbox_save_failed_hook(back);
}
