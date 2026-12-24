/* windows.h for the Linux build of halo2_import and halo2_mappack (linux-server/CMakeLists.txt): just the Win32
 * calls the two importers use, on POSIX. WCHAR is wchar_t, so their L"..." strings work as they are; paths are
 * built with '\' and every call here that reaches the OS turns '\' into '/' (GetModuleFileNameW and
 * GetFullPathNameW answer with '\', so the code's own "strip to the folder" keeps working). Text is UTF-8.
 * The server's own Win32 layer (linux-server/compat) is a different one: its WCHAR is the Xbox's 16-bit one. */
#ifndef H2IMP_POSIX_WINDOWS_H
#define H2IMP_POSIX_WINDOWS_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wchar.h>
#include <wctype.h>
#include <errno.h>

#define H2_IMPORT_POSIX 1

#undef MAX_PATH
#define MAX_PATH 1024

typedef wchar_t WCHAR;
typedef const wchar_t *LPCWSTR;
typedef wchar_t *LPWSTR;
typedef uint32_t DWORD, ULONG, UINT;
typedef int32_t LONG, NTSTATUS;
typedef long long LONGLONG;
typedef int BOOL;
typedef unsigned char BYTE, UCHAR, *PUCHAR, BOOLEAN;
typedef void *HANDLE, *HWND, *PVOID;
typedef union { struct { DWORD LowPart; LONG HighPart; } u; LONGLONG QuadPart; } LARGE_INTEGER;
typedef struct { DWORD dwLowDateTime, dwHighDateTime; } FILETIME;
typedef struct { unsigned short wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds; } SYSTEMTIME;
typedef struct { DWORD nLength; void *lpSecurityDescriptor; BOOL bInheritHandle; } SECURITY_ATTRIBUTES;

#define TRUE 1
#define FALSE 0
#define WINAPI
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define INVALID_FILE_ATTRIBUTES ((DWORD)-1)
#define FILE_ATTRIBUTE_READONLY 0x1
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define FILE_ATTRIBUTE_NORMAL 0x80
#define FILE_ATTRIBUTE_REPARSE_POINT 0x400
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define FILE_SHARE_READ 0x1
#define FILE_SHARE_WRITE 0x2
#define FILE_FLAG_SEQUENTIAL_SCAN 0x08000000u
#define CREATE_ALWAYS 2
#define OPEN_EXISTING 3
#define FILE_BEGIN 0
#define FILE_CURRENT 1
#define FILE_END 2
#define MOVEFILE_REPLACE_EXISTING 0x1
#define ERROR_SUCCESS 0
#define ERROR_ALREADY_EXISTS 183
#define CP_ACP 0
#define CP_UTF8 65001
#define _TRUNCATE ((size_t)-1)

typedef struct {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime;
    DWORD nFileSizeHigh, nFileSizeLow;
} WIN32_FILE_ATTRIBUTE_DATA;
typedef enum { GetFileExInfoStandard } GET_FILEEX_INFO_LEVELS;
typedef struct {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime;
    DWORD nFileSizeHigh, nFileSizeLow;
    WCHAR cFileName[MAX_PATH];
} WIN32_FIND_DATAW;

/* files */
HANDLE CreateFileW(LPCWSTR name, DWORD access, DWORD share, void *sa, DWORD disposition, DWORD flags, HANDLE tmpl);
BOOL ReadFile(HANDLE h, void *buf, DWORD n, DWORD *got, void *ov);
BOOL WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *put, void *ov);
BOOL SetFilePointerEx(HANDLE h, LARGE_INTEGER dist, LARGE_INTEGER *pos, DWORD how);
BOOL GetFileSizeEx(HANDLE h, LARGE_INTEGER *size);
BOOL CloseHandle(HANDLE h);
DWORD GetFileAttributesW(LPCWSTR path);
BOOL GetFileAttributesExW(LPCWSTR path, GET_FILEEX_INFO_LEVELS lvl, void *out);
BOOL DeleteFileW(LPCWSTR path);
BOOL RemoveDirectoryW(LPCWSTR path);
typedef union { unsigned long long QuadPart; } ULARGE_INTEGER;
BOOL GetDiskFreeSpaceExW(LPCWSTR dir, ULARGE_INTEGER *avail, ULARGE_INTEGER *total, ULARGE_INTEGER *free_all);
BOOL MoveFileW(LPCWSTR from, LPCWSTR to);
BOOL MoveFileExW(LPCWSTR from, LPCWSTR to, DWORD flags);
BOOL CopyFileW(LPCWSTR from, LPCWSTR to, BOOL fail_if_exists);
HANDLE FindFirstFileW(LPCWSTR pattern, WIN32_FIND_DATAW *fd);
BOOL FindNextFileW(HANDLE h, WIN32_FIND_DATAW *fd);
BOOL FindClose(HANDLE h);
DWORD GetModuleFileNameW(void *module, WCHAR *out, DWORD n);
DWORD GetFullPathNameW(LPCWSTR in, DWORD n, WCHAR *out, WCHAR **file_part);
FILE *_wfopen(LPCWSTR path, LPCWSTR mode);
int _wfopen_s(FILE **f, LPCWSTR path, LPCWSTR mode);

/* the rest */
DWORD GetLastError(void);
DWORD GetCurrentProcessId(void);
void GetLocalTime(SYSTEMTIME *t);
int MultiByteToWideChar(UINT cp, DWORD flags, const char *in, int inn, WCHAR *out, int outn);
int WideCharToMultiByte(UINT cp, DWORD flags, LPCWSTR in, int inn, char *out, int outn, const char *def, BOOL *used);
unsigned short GetUserDefaultUILanguage(void);
#define PRIMARYLANGID(l) ((unsigned short)(l) & 0x3ff)
#define LANG_CHINESE 0x04
#define LANG_GERMAN 0x07
#define LANG_ENGLISH 0x09
#define LANG_SPANISH 0x0a
#define LANG_FRENCH 0x0c
#define LANG_ITALIAN 0x10
#define LANG_JAPANESE 0x11
#define LANG_KOREAN 0x12

/* the C runtime's _s and wide names */
#define _stricmp strcasecmp
#define _strnicmp strncasecmp
#define _wcsicmp wcscasecmp
#define strtok_s strtok_r
#define sprintf_s snprintf
#define sscanf_s sscanf
int strncpy_s(char *dst, size_t n, const char *src, size_t count);
int wcscpy_s(WCHAR *dst, size_t n, const WCHAR *src);
int wcscat_s(WCHAR *dst, size_t n, const WCHAR *src);
/* Windows' wide printf reads %s as a wide string and %hs as a narrow one; glibc's wants %ls and %s */
int h2imp_swprintf(WCHAR *out, size_t n, const WCHAR *fmt, ...);
#define swprintf_s h2imp_swprintf

/* wmain: main() in posix.c turns the UTF-8 arguments into wide ones */
int wmain(int argc, wchar_t **argv);

#endif
