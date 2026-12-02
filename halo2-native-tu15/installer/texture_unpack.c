/* texture_unpack.c - unpacks the hi-res texture pack's 7z archives (texture_download.c --install; from Marvel vs.
 * Capcom 2's installer).
 *
 * Each of the pack's parts is a 7z with solid LZMA2 blocks (scripts/build_texture_pack.py: 64 MB dictionary). The
 * LZMA SDK's own 7z extraction decodes a whole block into memory, so here the block is decoded as a stream and its
 * bytes are written straight into the files they belong to, in the archive's order: only the decoder's dictionary is
 * held in memory. Only what build_texture_pack.py writes is accepted (LZMA2, one coder per block, plain names under one
 * folder); each file's CRC is checked as it is written. The archive's SHA-256 has been checked before this runs.
 * LZMA SDK: third_party/lzma (public domain). */
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "7z.h"
#include "7zAlloc.h"
#include "7zCrc.h"
#include "7zFile.h"
#include "Lzma2Dec.h"
#include "texture_unpack.h"

#define LZMA2_ID   0x21
#define IN_BUF     (1 << 20)
#define OUT_BUF    (4 << 20)

static const ISzAlloc g_alloc = { SzAlloc, SzFree };
static const ISzAlloc g_alloc_temp = { SzAllocTemp, SzFreeTemp };

/* A name from the archive, made a path under dest; 0 if it could leave dest. */
static int safe_path(const UInt16 *name, const wchar_t *dest, wchar_t *out, size_t cap)
{
    wchar_t rel[MAX_PATH];
    size_t i, n = 0;
    const wchar_t *seg;
    for (i = 0; name[i]; i++) {
        wchar_t c = (wchar_t)name[i];
        if (n + 1 >= MAX_PATH) return 0;
        if (c == L'/') c = L'\\';
        if (c == L':' || c < 32) return 0;
        rel[n++] = c;
    }
    rel[n] = 0;
    if (!n || rel[0] == L'\\') return 0;
    for (seg = rel; seg; seg = wcschr(seg, L'\\') ? wcschr(seg, L'\\') + 1 : NULL)
        if (seg[0] == L'.' && (seg[1] == L'.' || seg[1] == L'\\' || !seg[1])) return 0;
    return _snwprintf_s(out, cap, _TRUNCATE, L"%s\\%s", dest, rel) > 0;
}

static void make_parents(wchar_t *path)
{
    wchar_t *p;
    for (p = wcschr(path + 3, L'\\'); p; p = wcschr(p + 1, L'\\')) {
        *p = 0;
        CreateDirectoryW(path, NULL);
        *p = L'\\';
    }
}

typedef struct {
    const CSzArEx *db;
    const wchar_t *dest;
    UInt32 file, end;       /* the folder's files: [file, end) */
    HANDLE h;
    UInt64 left;
    UInt32 crc;
    volatile LONG64 *done;
    const char **err;
} Writer;

/* Open the next file of the folder that has bytes; directories and empty files on the way are made. */
static int next_file(Writer *w)
{
    while (w->file < w->end) {
        UInt16 name[MAX_PATH];
        wchar_t path[MAX_PATH * 2];
        UInt32 i = w->file;
        if (SzArEx_GetFileNameUtf16(w->db, i, NULL) > MAX_PATH) { *w->err = "A file name in the texture pack is too long."; return 0; }
        SzArEx_GetFileNameUtf16(w->db, i, name);
        if (!safe_path(name, w->dest, path, MAX_PATH * 2)) { *w->err = "The texture pack holds an unsafe file name."; return 0; }
        make_parents(path);
        if (SzArEx_IsDir(w->db, i)) { CreateDirectoryW(path, NULL); w->file++; continue; }
        w->h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (w->h == INVALID_HANDLE_VALUE) { *w->err = "A texture file could not be written."; return 0; }
        w->left = SzArEx_GetFileSize(w->db, i);
        w->crc = CRC_INIT_VAL;
        if (w->left) return 1;
        CloseHandle(w->h);
        w->h = INVALID_HANDLE_VALUE;
        w->file++;
    }
    return 1;
}

static int close_file(Writer *w)
{
    UInt32 i = w->file;
    CloseHandle(w->h);
    w->h = INVALID_HANDLE_VALUE;
    if (SzBitWithVals_Check(&w->db->CRCs, i) && CRC_GET_DIGEST(w->crc) != w->db->CRCs.Vals[i]) {
        *w->err = "A texture file failed its check while unpacking.";
        return 0;
    }
    w->file++;
    return 1;
}

static int write_bytes(Writer *w, const Byte *p, size_t n)
{
    while (n) {
        DWORD put, k;
        if (w->h == INVALID_HANDLE_VALUE) {
            if (!next_file(w)) return 0;
            if (w->h == INVALID_HANDLE_VALUE) { *w->err = "The texture pack holds more data than its files."; return 0; }
        }
        k = (DWORD)(w->left < n ? w->left : n);
        if (!WriteFile(w->h, p, k, &put, NULL) || put != k) { *w->err = "A texture file could not be written (is the drive full?)."; return 0; }
        w->crc = CrcUpdate(w->crc, p, k);
        w->left -= k;
        p += k;
        n -= k;
        InterlockedAdd64(w->done, (LONG64)k);
        if (!w->left && !close_file(w)) return 0;
    }
    return 1;
}

/* One folder (solid block): its pack stream decoded as it is read. */
static int unpack_folder(const CSzArEx *db, UInt32 f, HANDLE arc, const wchar_t *dest, volatile LONG64 *done,
                         int (*stopped)(void), const char **err, Byte *inbuf, Byte *outbuf)
{
    const CSzAr *p = &db->db;
    const Byte *data = p->CodersData + p->FoCodersOffsets[f];
    CSzData sd;
    CSzFolder folder;
    CLzma2Dec dec;
    Writer w;
    LARGE_INTEGER at;
    UInt64 pack_left, unpack_left;
    SizeT in_pos = 0, in_len = 0;
    int ok = 0, finished = 0;

    sd.Data = data;
    sd.Size = p->FoCodersOffsets[f + 1] - p->FoCodersOffsets[f];
    if (SzGetNextFolderItem(&folder, &sd) != SZ_OK || folder.NumCoders != 1 || folder.NumPackStreams != 1
        || folder.Coders[0].MethodID != LZMA2_ID || folder.Coders[0].PropsSize != 1) {
        *err = "The texture pack uses a compression this program does not read.";
        return 0;
    }
    memset(&w, 0, sizeof w);
    w.db = db;
    w.dest = dest;
    w.file = db->FolderToFile[f];
    w.end = db->FolderToFile[f + 1];
    w.h = INVALID_HANDLE_VALUE;
    w.done = done;
    w.err = err;

    at.QuadPart = (LONGLONG)(db->dataPos + p->PackPositions[p->FoStartPackStreamIndex[f]]);
    pack_left = p->PackPositions[p->FoStartPackStreamIndex[f] + 1] - p->PackPositions[p->FoStartPackStreamIndex[f]];
    unpack_left = SzAr_GetFolderUnpackSize(p, f);
    if (!SetFilePointerEx(arc, at, NULL, FILE_BEGIN)) { *err = "The texture archive could not be read."; return 0; }

    Lzma2Dec_Construct(&dec);
    if (Lzma2Dec_Allocate(&dec, data[folder.Coders[0].PropsOffset], &g_alloc) != SZ_OK) {
        *err = "Not enough memory to unpack the texture pack.";
        return 0;
    }
    Lzma2Dec_Init(&dec);
    while (!finished) {
        SizeT out_len = OUT_BUF, used;
        ELzmaStatus st;
        if (stopped()) { *err = "Stopped."; goto out; }
        if (in_pos == in_len && pack_left) {
            DWORD want = (DWORD)(pack_left < IN_BUF ? pack_left : IN_BUF), got = 0;
            if (!ReadFile(arc, inbuf, want, &got, NULL) || !got) { *err = "The texture archive could not be read."; goto out; }
            pack_left -= got;
            in_pos = 0;
            in_len = got;
        }
        if ((UInt64)out_len > unpack_left) out_len = (SizeT)unpack_left;
        used = in_len - in_pos;
        if (Lzma2Dec_DecodeToBuf(&dec, outbuf, &out_len, inbuf + in_pos, &used, LZMA_FINISH_ANY, &st) != SZ_OK) {
            *err = "The texture archive is damaged.";
            goto out;
        }
        in_pos += used;
        if (out_len && !write_bytes(&w, outbuf, out_len)) goto out;
        unpack_left -= out_len;
        if (!unpack_left) finished = 1;
        else if (!out_len && !used && in_pos == in_len && !pack_left) { *err = "The texture archive is cut short."; goto out; }
    }
    if (w.h != INVALID_HANDLE_VALUE || !next_file(&w) || w.file != w.end) {   /* trailing empty files and folders */
        if (!*err) *err = "The texture archive is cut short.";
        goto out;
    }
    ok = 1;
out:
    if (w.h != INVALID_HANDLE_VALUE) CloseHandle(w.h);
    Lzma2Dec_Free(&dec, &g_alloc);
    return ok;
}

int tex_unpack(const wchar_t *archive, const wchar_t *dest, volatile LONG64 *done, UInt64 *total,
               int (*stopped)(void), const char **err)
{
    CFileInStream in;
    CLookToRead2 look;
    CSzArEx db;
    HANDLE arc = INVALID_HANDLE_VALUE;
    Byte *inbuf = NULL, *outbuf = NULL;
    UInt32 f, i;
    int ok = 0;

    *err = NULL;
    CrcGenerateTable();
    if (InFile_OpenW(&in.file, archive)) { *err = "The texture archive could not be opened."; return 0; }
    FileInStream_CreateVTable(&in);
    LookToRead2_CreateVTable(&look, False);
    look.buf = (Byte *)ISzAlloc_Alloc(&g_alloc, 1 << 18);
    look.bufSize = 1 << 18;
    look.realStream = &in.vt;
    LookToRead2_INIT(&look);
    SzArEx_Init(&db);
    if (!look.buf || SzArEx_Open(&db, &look.vt, &g_alloc, &g_alloc_temp) != SZ_OK) {
        *err = "The texture archive is damaged.";
        goto out;
    }
    if (total) {
        *total = 0;
        for (i = 0; i < db.NumFiles; i++) *total += SzArEx_GetFileSize(&db, i);
    }
    arc = CreateFileW(archive, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    inbuf = (Byte *)malloc(IN_BUF);
    outbuf = (Byte *)malloc(OUT_BUF);
    if (arc == INVALID_HANDLE_VALUE || !inbuf || !outbuf) { *err = "The texture archive could not be read."; goto out; }
    for (f = 0; f < db.db.NumFolders; f++)
        if (!unpack_folder(&db, f, arc, dest, done, stopped, err, inbuf, outbuf)) goto out;
    for (i = 0; i < db.NumFiles; i++) {            /* files outside every folder: folders and empty files */
        if (db.FileToFolder[i] == (UInt32)-1) {
            UInt16 name[MAX_PATH];
            wchar_t path[MAX_PATH * 2];
            if (SzArEx_GetFileNameUtf16(&db, i, NULL) > MAX_PATH) continue;
            SzArEx_GetFileNameUtf16(&db, i, name);
            if (!safe_path(name, dest, path, MAX_PATH * 2)) { *err = "The texture pack holds an unsafe file name."; goto out; }
            make_parents(path);
            if (SzArEx_IsDir(&db, i)) CreateDirectoryW(path, NULL);
            else CloseHandle(CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL));
        }
    }
    ok = 1;
out:
    if (arc != INVALID_HANDLE_VALUE) CloseHandle(arc);
    free(inbuf);
    free(outbuf);
    SzArEx_Free(&db, &g_alloc);
    ISzAlloc_Free(&g_alloc, look.buf);
    File_Close(&in.file);
    return ok;
}
