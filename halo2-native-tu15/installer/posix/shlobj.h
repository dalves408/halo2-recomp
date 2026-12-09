/* SHCreateDirectoryExW and SHFileOperationW (delete only), for the Linux build of the importers (posix.c) */
#ifndef H2IMP_POSIX_SHLOBJ_H
#define H2IMP_POSIX_SHLOBJ_H
#include "windows.h"
int SHCreateDirectoryExW(HWND w, LPCWSTR path, void *sa);
#define FO_DELETE 3
#define FOF_SILENT 0x4
#define FOF_NOCONFIRMATION 0x10
#define FOF_NOERRORUI 0x400
typedef struct { HWND hwnd; UINT wFunc; LPCWSTR pFrom, pTo; unsigned short fFlags; BOOL fAnyOperationsAborted;
                 void *hNameMappings; LPCWSTR lpszProgressTitle; } SHFILEOPSTRUCTW;
int SHFileOperationW(SHFILEOPSTRUCTW *op);
#endif
