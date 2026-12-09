/* BCrypt's SHA-256 and HMAC-SHA1 through OpenSSL, for the Linux build of the importers (posix.c) */
#ifndef H2IMP_POSIX_BCRYPT_H
#define H2IMP_POSIX_BCRYPT_H
#include "windows.h"
typedef void *BCRYPT_ALG_HANDLE, *BCRYPT_HASH_HANDLE;
#define BCRYPT_SHA1_ALGORITHM L"SHA1"
#define BCRYPT_SHA256_ALGORITHM L"SHA256"
#define BCRYPT_ALG_HANDLE_HMAC_FLAG 0x8
NTSTATUS BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE *a, LPCWSTR alg, LPCWSTR impl, ULONG flags);
NTSTATUS BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE a, ULONG flags);
NTSTATUS BCryptCreateHash(BCRYPT_ALG_HANDLE a, BCRYPT_HASH_HANDLE *h, PUCHAR obj, ULONG objn, PUCHAR key, ULONG keyn, ULONG flags);
NTSTATUS BCryptHashData(BCRYPT_HASH_HANDLE h, PUCHAR data, ULONG n, ULONG flags);
NTSTATUS BCryptFinishHash(BCRYPT_HASH_HANDLE h, PUCHAR out, ULONG n, ULONG flags);
NTSTATUS BCryptDestroyHash(BCRYPT_HASH_HANDLE h);
#endif
