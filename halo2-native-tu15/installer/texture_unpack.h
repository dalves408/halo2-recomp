/* texture_unpack.h - the texture pack's 7z archive unpacked as a stream (texture_unpack.c). */
#pragma once
#include <windows.h>
#include "7zTypes.h"

/* Unpack archive into dest (which must exist). done counts the bytes written; total, if not NULL, gets the unpacked
 * size once the archive's header is read. stopped() is polled; returning nonzero stops it. 1 on success, else 0 with
 * *err set. */
int tex_unpack(const wchar_t *archive, const wchar_t *dest, volatile LONG64 *done, UInt64 *total,
               int (*stopped)(void), const char **err);
