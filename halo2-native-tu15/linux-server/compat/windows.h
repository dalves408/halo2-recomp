/* windows.h for the Linux dedicated server (linux-server/): the toolkit's POSIX Win32 layer
 * (platform/win32_compat.h) plus what our own game files use beyond it -- ini files, sockets, string helpers,
 * file search, HMAC-SHA1 -- implemented in win_shim.c. Paths: our code builds them with '\'; every call here that
 * reaches the OS turns '\' into '/' (the toolkit's file calls do the same), and GetModuleFileNameA answers with
 * '\' so the code's own "strip to the folder" keeps working. */
#ifndef H2L_WINDOWS_H
#define H2L_WINDOWS_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <wchar.h>
#include <errno.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>

#include "platform/win32_compat.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- compiler words ---- */
#define __declspec(x) H2L_DECLSPEC_##x
#define H2L_DECLSPEC_thread __thread
#define H2L_DECLSPEC_dllexport __attribute__((visibility("default")))
#define H2L_DECLSPEC_noinline __attribute__((noinline))
#define H2L_DECLSPEC_noreturn __attribute__((noreturn))
#define H2L_DECLSPEC_align(n) __attribute__((aligned(n)))
/* SEH: the server's few guarded reads check their bounds first; a fault would end the process (the log has it) */
#define __try if (1)
#define __except(x) else if (0)
#ifndef __forceinline
#define __forceinline inline __attribute__((always_inline))
#endif

/* ---- strings and the C runtime ---- */
#define _stricmp strcasecmp
#define _strnicmp strncasecmp
#define stricmp strcasecmp
#define _snprintf snprintf
#define _vsnprintf vsnprintf
#define strtok_s strtok_r
#define _strdup strdup
#define _unlink h2l_unlink
#define _access access
#define _getpid getpid
char *_strlwr(char *s);
char *_strupr(char *s);
int _putenv_s(const char *name, const char *value);
int _putenv(const char *pair);

/* fopen/remove/rename with '\' paths */
FILE *h2l_fopen(const char *path, const char *mode);
int h2l_remove(const char *path);
int h2l_rename(const char *from, const char *to);
int h2l_unlink(const char *path);
#define fopen h2l_fopen
#define remove h2l_remove
#define rename h2l_rename

/* ---- files beyond the toolkit's ---- */
#ifndef FILE_ATTRIBUTE_HIDDEN
#define FILE_ATTRIBUTE_HIDDEN 0x2
#endif
#ifndef FILE_ATTRIBUTE_READONLY
#define FILE_ATTRIBUTE_READONLY 0x1
#endif
#define MOVEFILE_REPLACE_EXISTING 0x1
#define MOVEFILE_COPY_ALLOWED 0x2
#define MOVEFILE_WRITE_THROUGH 0x8
typedef void *HMODULE, *HINSTANCE;
typedef struct {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime;
    DWORD nFileSizeHigh, nFileSizeLow, dwReserved0, dwReserved1;
    char cFileName[MAX_PATH];
    char cAlternateFileName[14];
} WIN32_FIND_DATAA, *LPWIN32_FIND_DATAA;
typedef struct {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime;
    DWORD nFileSizeHigh, nFileSizeLow;
} WIN32_FILE_ATTRIBUTE_DATA;
typedef enum { GetFileExInfoStandard } GET_FILEEX_INFO_LEVELS;
HANDLE FindFirstFileA(const char *pattern, WIN32_FIND_DATAA *fd);
BOOL FindNextFileA(HANDLE h, WIN32_FIND_DATAA *fd);
BOOL FindClose(HANDLE h);
BOOL MoveFileExA(const char *from, const char *to, DWORD flags);
BOOL MoveFileA(const char *from, const char *to);
BOOL CopyFileA(const char *from, const char *to, BOOL fail_if_exists);
BOOL SetFileAttributesA(const char *path, DWORD attr);
BOOL GetFileAttributesExA(const char *path, GET_FILEEX_INFO_LEVELS lvl, void *out);
DWORD GetModuleFileNameA(HMODULE m, char *out, DWORD n);
DWORD GetEnvironmentVariableA(const char *name, char *out, DWORD n);
BOOL SetEnvironmentVariableA(const char *name, const char *value);
DWORD GetCurrentDirectoryA(DWORD n, char *out);
BOOL SetCurrentDirectoryA(const char *path);

#define FILE_BEGIN 0
#define FILE_CURRENT 1
#define FILE_END 2
BOOL SetFilePointerEx(HANDLE h, LARGE_INTEGER dist, LARGE_INTEGER *pos, DWORD how);
LONG CompareFileTime(const FILETIME *a, const FILETIME *b);
int fopen_s(FILE **f, const char *path, const char *mode);
#define _time64(t) ((int64_t)time(t))
#define SO_EXCLUSIVEADDRUSE SO_REUSEADDR   /* Linux: a bound port is exclusive already; reuse only lets a restart rebind at once */
#ifndef PAGE_GUARD
#define PAGE_GUARD 0x100
#endif
typedef uint64_t DWORD64, *PDWORD64;
#define _strtoui64 strtoull
#define _wcsicmp(a, b) wcscasecmp((const wchar_t *)(a), (const wchar_t *)(b))
#define FILE_NAME_NORMALIZED 0
/* a handle's path: not on the server (only co-op's checkpoint resync asks) */
static inline DWORD GetFinalPathNameByHandleW(HANDLE h, WCHAR *out, DWORD n, DWORD flags) { (void)h; (void)n; (void)flags; if (out) out[0] = 0; return 0; }
int rand_s(unsigned int *out);

/* ---- ini files (GetPrivateProfile*) ---- */
UINT GetPrivateProfileIntA(const char *sec, const char *key, int def, const char *file);
DWORD GetPrivateProfileStringA(const char *sec, const char *key, const char *def, char *out, DWORD n, const char *file);
DWORD GetPrivateProfileSectionA(const char *sec, char *out, DWORD n, const char *file);
BOOL WritePrivateProfileStringA(const char *sec, const char *key, const char *value, const char *file);
BOOL WritePrivateProfileSectionA(const char *sec, const char *pairs, const char *file);

/* ---- sockets (Winsock names on BSD sockets) ---- */
typedef int SOCKET;
#define INVALID_SOCKET (-1)
#define SOCKET_ERROR (-1)
#define closesocket close
#define ioctlsocket ioctl
#define WSAEWOULDBLOCK EWOULDBLOCK
#define WSAECONNRESET ECONNRESET
#define WSAEMSGSIZE EMSGSIZE
#define WSAEINTR EINTR
#define WSAEADDRINUSE EADDRINUSE
#define SD_SEND SHUT_WR
#define SD_BOTH SHUT_RDWR
typedef struct { WORD wVersion, wHighVersion; char szDescription[257], szSystemStatus[129]; } WSADATA;
static inline int WSAStartup(WORD v, WSADATA *d) { (void)v; if (d) memset(d, 0, sizeof *d); return 0; }
static inline int WSACleanup(void) { return 0; }
static inline int WSAGetLastError(void) { return errno; }
typedef struct sockaddr SOCKADDR;
typedef struct sockaddr_in SOCKADDR_IN;
typedef struct addrinfo ADDRINFOA;
typedef struct pollfd WSAPOLLFD;
#define WSAPoll poll

/* ---- HMAC-SHA1 / SHA1 through OpenSSL (BCrypt names) ---- */
typedef void *BCRYPT_ALG_HANDLE, *BCRYPT_HASH_HANDLE;
#define BCRYPT_SHA1_ALGORITHM L"SHA1"
#define BCRYPT_SHA256_ALGORITHM L"SHA256"
#define BCRYPT_ALG_HANDLE_HMAC_FLAG 0x8
#define BCRYPT_USE_SYSTEM_PREFERRED_RNG 0x2
#define BCRYPT_SUCCESS(s) ((s) >= 0)
NTSTATUS BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE *a, const wchar_t *alg, const wchar_t *impl, ULONG flags);
NTSTATUS BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE a, ULONG flags);
NTSTATUS BCryptCreateHash(BCRYPT_ALG_HANDLE a, BCRYPT_HASH_HANDLE *h, PUCHAR obj, ULONG objn, PUCHAR key, ULONG keyn, ULONG flags);
NTSTATUS BCryptHashData(BCRYPT_HASH_HANDLE h, PUCHAR data, ULONG n, ULONG flags);
NTSTATUS BCryptFinishHash(BCRYPT_HASH_HANDLE h, PUCHAR out, ULONG n, ULONG flags);
NTSTATUS BCryptDestroyHash(BCRYPT_HASH_HANDLE h);
NTSTATUS BCryptGenRandom(BCRYPT_ALG_HANDLE a, PUCHAR out, ULONG n, ULONG flags);
BOOLEAN RtlGenRandom(PVOID out, ULONG n);
#define SystemFunction036 RtlGenRandom

/* ---- windows and keys: none on the server ---- */
#define VK_SHIFT 0x10
#define VK_CONTROL 0x11
#define VK_F1 0x70
#define VK_F2 0x71
#define VK_F3 0x72
#define VK_F4 0x73
#define VK_F5 0x74
#define VK_F6 0x75
#define VK_F7 0x76
#define VK_F8 0x77
#define VK_F9 0x78
#define VK_F10 0x79
#define VK_F11 0x7A
#define VK_F12 0x7B
#define SW_HIDE 0
#define SW_SHOW 5
#define SW_SHOWNORMAL 1
static inline HWND GetForegroundWindow(void) { return NULL; }
static inline DWORD GetWindowThreadProcessId(HWND w, DWORD *pid) { (void)w; if (pid) *pid = 0; return 0; }
static inline HWND GetConsoleWindow(void) { return NULL; }
static inline BOOL ShowWindow(HWND w, int c) { (void)w; (void)c; return FALSE; }
static inline BOOL IsWindowVisible(HWND w) { (void)w; return FALSE; }
static inline BOOL FreeConsole(void) { return TRUE; }
static inline void timeBeginPeriod(UINT ms) { (void)ms; }
static inline void timeEndPeriod(UINT ms) { (void)ms; }

#ifdef __cplusplus
}
#endif
#endif
