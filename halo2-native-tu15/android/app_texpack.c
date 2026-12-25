/* app_texpack.c - the Android app's hi-res texture pack installer, the native half (MainActivity.java's
 * TexturePackJob is the other: it downloads the pack's parts from GitHub with resume and checks each part's
 * pinned SHA-256 and size, as the PC's halo2_texture_download.exe --install does).
 *
 * Here: the pack's parts (installer/texture_payload.iss, the same list the PC installers use, made into
 * texture_payload_app.h by android/CMakeLists.txt), and the unpacking: installer/texture_unpack.c's streaming 7z
 * reader on POSIX files (only the decoder's dictionary in memory; each file's CRC checked as it is written). A device
 * that can show it keeps the pack as it is, 4x and 8x (texpack_scale in vk_tex_pack.c; the user, 2026-12-25). For the
 * others every DDS is made smaller the moment it is written and checked: the game loads at most 2x its own size there,
 * so the levels above that are dropped (scripts/android_texpack.py
 * does the same on a PC). The 7.5 GB pack then ends up ~1.7 GB on the device and never sits there whole. */
#include <jni.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "7z.h"
#include "7zAlloc.h"
#include "7zCrc.h"
#include "7zFile.h"
#include "Lzma2Dec.h"
#include "texture_payload_app.h"

#ifndef JNIEXPORT
#define JNIEXPORT __attribute__((visibility("default")))
#endif

#define LZMA2_ID 0x21
#define IN_BUF (1 << 20)
#define OUT_BUF (4 << 20)
#define PATH_CAP 1024
unsigned texpack_scale(void);           /* vk_tex_pack.c: 0 = as it is (4x), else the most it is kept at */
static unsigned s_scale = 2;            /* for the unpacking that runs */

static const ISzAlloc g_alloc = { SzAlloc, SzFree };
static const ISzAlloc g_alloc_temp = { SzAllocTemp, SzFreeTemp };
static volatile int64_t s_done;         /* unpacked bytes (the pack's full size counts, not the smaller files) */
static volatile int s_stop;

static int stopped(void) { return __atomic_load_n(&s_stop, __ATOMIC_RELAXED); }

/* ---- the smaller DDS (as scripts/android_texpack.py) ---------------------------------------------------------- */

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static size_t level_bytes(int unit, uint32_t w, uint32_t h)
{
    return unit == 4 ? (size_t)w * h * 4 : (size_t)((w + 3) / 4) * ((h + 3) / 4) * (size_t)unit;
}

/* Rewrites path without the levels above s_scale x the size in its name; anything it does not understand stays
 * as it is (the game's loader checks it again). 0 only when the file could not be written. */
static int shrink_dds(const char *path)
{
    const char *name = strrchr(path, '/');
    uint8_t *d = NULL, *out = NULL;
    FILE *f;
    long n;
    uint32_t base_w, w, h, mips, flags, fourcc, faces = 1, skip = 0, full = 1, m, face, lv;
    size_t off = 128, pos, at;
    int unit, ok = 1;
    char tmp[PATH_CAP + 8];
    name = name ? name + 1 : path;
    if (strlen(name) < 22 || name[16] != '_' || !(base_w = (uint32_t)strtoul(name + 17, NULL, 10))) return 1;
    if (!(f = fopen(path, "rb"))) return 1;
    if (fseek(f, 0, SEEK_END) || (n = ftell(f)) < 128 || fseek(f, 0, SEEK_SET) || !(d = (uint8_t *)malloc((size_t)n)) ||
        fread(d, 1, (size_t)n, f) != (size_t)n || memcmp(d, "DDS ", 4)) {
        fclose(f);
        free(d);
        return 1;
    }
    fclose(f);
    h = rd32(d + 12);
    w = rd32(d + 16);
    mips = rd32(d + 28) ? rd32(d + 28) : 1;
    flags = rd32(d + 80);
    fourcc = rd32(d + 84);
    if ((flags & 4) && fourcc == 0x30315844u) {                         /* DX10 */
        uint32_t fmt = rd32(d + 128);
        off = 148;
        faces = (rd32(d + 136) & 4) ? 6 : 1;
        unit = (fmt >= 70 && fmt <= 72) || fmt == 79 || fmt == 80 ? 8 :
               (fmt >= 73 && fmt <= 78) || fmt == 82 || fmt == 83 || (fmt >= 97 && fmt <= 99) ? 16 : 4;
    } else {
        unit = !(flags & 4) ? 4 : (fourcc == 0x31545844u || fourcc == 0x31495441u || fourcc == 0x55344342u) ? 8 : 16;
        faces = (rd32(d + 112) & 0x200) ? 6 : 1;
    }
    for (m = w > h ? w : h; m > 1; m >>= 1) full++;
    if (mips > full) mips = full;
    while (skip + 1 < mips && (w >> skip) > base_w * s_scale) skip++;
    if (!skip) { free(d); return 1; }
    out = (uint8_t *)malloc((size_t)n);
    if (!out) { free(d); return 1; }
    memcpy(out, d, off);
    pos = off;
    at = off;
    for (face = 0; face < faces && ok; face++) {
        uint32_t lw = w, lh = h;
        for (lv = 0; lv < mips; lv++) {
            size_t b = level_bytes(unit, lw, lh);
            if (pos + b > (size_t)n) { ok = 0; break; }
            if (lv >= skip) { memcpy(out + at, d + pos, b); at += b; }
            pos += b;
            lw = lw > 1 ? lw / 2 : 1;
            lh = lh > 1 ? lh / 2 : 1;
        }
    }
    if (ok) {
        uint32_t nw = w >> skip ? w >> skip : 1, nh = h >> skip ? h >> skip : 1;
        wr32(out + 12, nh);
        wr32(out + 16, nw);
        wr32(out + 28, mips - skip);
        wr32(out + 20, unit == 4 ? nw * 4 : (uint32_t)level_bytes(unit, nw, nh));
        snprintf(tmp, sizeof tmp, "%s.tmp", path);
        if (!(f = fopen(tmp, "wb"))) ok = -1;
        else {
            if (fwrite(out, 1, at, f) != at) ok = -1;
            if (fclose(f)) ok = -1;
            if (ok == 1 && rename(tmp, path)) ok = -1;
            if (ok != 1) remove(tmp);
        }
    }
    free(d);
    free(out);
    return ok != -1;
}

/* ---- unpacking (installer/texture_unpack.c on POSIX files) ------------------------------------------------------ */

static int safe_path(const UInt16 *name, const char *dest, char *out, size_t cap)
{
    char rel[PATH_CAP];
    const char *seg;
    size_t i, n = 0;
    for (i = 0; name[i]; i++) {
        UInt16 c = name[i];
        if (c == '\\') c = '/';
        if (c < 32 || c > 126 || c == ':') return 0;        /* the pack's names are plain ASCII */
        if (n + 1 >= sizeof rel) return 0;
        rel[n++] = (char)c;
    }
    rel[n] = 0;
    if (!n || rel[0] == '/') return 0;
    for (seg = rel; seg; seg = strchr(seg, '/') ? strchr(seg, '/') + 1 : NULL)
        if (seg[0] == '.' && (seg[1] == '.' || seg[1] == '/' || !seg[1])) return 0;
    return snprintf(out, cap, "%s/%s", dest, rel) < (int)cap;
}

static void make_parents(char *path)
{
    char *p;
    for (p = strchr(path + 1, '/'); p; p = strchr(p + 1, '/')) {
        *p = 0;
        mkdir(path, 0700);
        *p = '/';
    }
}

typedef struct {
    const CSzArEx *db;
    const char *dest;
    UInt32 file, end;
    FILE *h;
    char path[PATH_CAP];
    UInt64 left;
    UInt32 crc;
    const char **err;
} Writer;

static int next_file(Writer *w)
{
    while (w->file < w->end) {
        UInt16 name[PATH_CAP];
        UInt32 i = w->file;
        if (SzArEx_GetFileNameUtf16(w->db, i, NULL) > PATH_CAP) { *w->err = "A file name in the texture pack is too long."; return 0; }
        SzArEx_GetFileNameUtf16(w->db, i, name);
        if (!safe_path(name, w->dest, w->path, sizeof w->path)) { *w->err = "The texture pack holds an unsafe file name."; return 0; }
        make_parents(w->path);
        if (SzArEx_IsDir(w->db, i)) { mkdir(w->path, 0700); w->file++; continue; }
        if (!(w->h = fopen(w->path, "wb"))) { *w->err = "A texture file could not be written."; return 0; }
        w->left = SzArEx_GetFileSize(w->db, i);
        w->crc = CRC_INIT_VAL;
        if (w->left) return 1;
        fclose(w->h);
        w->h = NULL;
        w->file++;
    }
    return 1;
}

static int close_file(Writer *w)
{
    UInt32 i = w->file;
    size_t n = strlen(w->path);
    int bad = fclose(w->h) != 0;
    w->h = NULL;
    if (bad) { *w->err = "A texture file could not be written (is the storage full?)."; return 0; }
    if (SzBitWithVals_Check(&w->db->CRCs, i) && CRC_GET_DIGEST(w->crc) != w->db->CRCs.Vals[i]) {
        *w->err = "A texture file failed its check while unpacking.";
        return 0;
    }
    if (n > 4 && s_scale && !strcasecmp(w->path + n - 4, ".dds") && !shrink_dds(w->path)) {
        *w->err = "A texture file could not be written (is the storage full?).";
        return 0;
    }
    w->file++;
    return 1;
}

static int write_bytes(Writer *w, const Byte *p, size_t n)
{
    while (n) {
        size_t k;
        if (!w->h) {
            if (!next_file(w)) return 0;
            if (!w->h) { *w->err = "The texture pack holds more data than its files."; return 0; }
        }
        k = (size_t)(w->left < n ? w->left : n);
        if (fwrite(p, 1, k, w->h) != k) { *w->err = "A texture file could not be written (is the storage full?)."; return 0; }
        w->crc = CrcUpdate(w->crc, p, k);
        w->left -= k;
        p += k;
        n -= k;
        __atomic_add_fetch(&s_done, (int64_t)k, __ATOMIC_RELAXED);
        if (!w->left && !close_file(w)) return 0;
    }
    return 1;
}

static int unpack_folder(const CSzArEx *db, UInt32 f, FILE *arc, const char *dest, const char **err, Byte *inbuf,
                         Byte *outbuf)
{
    const CSzAr *p = &db->db;
    const Byte *data = p->CodersData + p->FoCodersOffsets[f];
    CSzData sd;
    CSzFolder folder;
    CLzma2Dec dec;
    Writer w;
    UInt64 pack_left, unpack_left;
    SizeT in_pos = 0, in_len = 0;
    int ok = 0, finished = 0;

    sd.Data = data;
    sd.Size = p->FoCodersOffsets[f + 1] - p->FoCodersOffsets[f];
    if (SzGetNextFolderItem(&folder, &sd) != SZ_OK || folder.NumCoders != 1 || folder.NumPackStreams != 1 ||
        folder.Coders[0].MethodID != LZMA2_ID || folder.Coders[0].PropsSize != 1) {
        *err = "The texture pack uses a compression this program does not read.";
        return 0;
    }
    memset(&w, 0, sizeof w);
    w.db = db;
    w.dest = dest;
    w.file = db->FolderToFile[f];
    w.end = db->FolderToFile[f + 1];
    w.err = err;
    pack_left = p->PackPositions[p->FoStartPackStreamIndex[f] + 1] - p->PackPositions[p->FoStartPackStreamIndex[f]];
    unpack_left = SzAr_GetFolderUnpackSize(p, f);
    if (fseeko(arc, (off_t)(db->dataPos + p->PackPositions[p->FoStartPackStreamIndex[f]]), SEEK_SET)) {
        *err = "The texture archive could not be read.";
        return 0;
    }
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
            size_t want = (size_t)(pack_left < IN_BUF ? pack_left : IN_BUF), got = fread(inbuf, 1, want, arc);
            if (!got) { *err = "The texture archive could not be read."; goto out; }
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
    if (w.h || !next_file(&w) || w.file != w.end) {
        if (!*err) *err = "The texture archive is cut short.";
        goto out;
    }
    ok = 1;
out:
    if (w.h) fclose(w.h);
    Lzma2Dec_Free(&dec, &g_alloc);
    return ok;
}

static int tex_unpack(const char *archive, const char *dest, const char **err)
{
    CFileInStream in;
    CLookToRead2 look;
    CSzArEx db;
    FILE *arc = NULL;
    Byte *inbuf = NULL, *outbuf = NULL;
    UInt32 f, i;
    int ok = 0;

    *err = NULL;
    CrcGenerateTable();
    if (InFile_Open(&in.file, archive)) { *err = "The texture archive could not be opened."; return 0; }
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
    arc = fopen(archive, "rb");
    inbuf = (Byte *)malloc(IN_BUF);
    outbuf = (Byte *)malloc(OUT_BUF);
    if (!arc || !inbuf || !outbuf) { *err = "The texture archive could not be read."; goto out; }
    for (f = 0; f < db.db.NumFolders; f++)
        if (!unpack_folder(&db, f, arc, dest, err, inbuf, outbuf)) goto out;
    for (i = 0; i < db.NumFiles; i++)
        if (db.FileToFolder[i] == (UInt32)-1) {
            UInt16 name[PATH_CAP];
            char path[PATH_CAP];
            if (SzArEx_GetFileNameUtf16(&db, i, NULL) > PATH_CAP) continue;
            SzArEx_GetFileNameUtf16(&db, i, name);
            if (!safe_path(name, dest, path, sizeof path)) { *err = "The texture pack holds an unsafe file name."; goto out; }
            make_parents(path);
            if (SzArEx_IsDir(&db, i)) mkdir(path, 0700);
            else { FILE *e = fopen(path, "wb"); if (e) fclose(e); }
        }
    ok = 1;
out:
    if (arc) fclose(arc);
    free(inbuf);
    free(outbuf);
    SzArEx_Free(&db, &g_alloc);
    ISzAlloc_Free(&g_alloc, look.buf);
    File_Close(&in.file);
    return ok;
}

/* ---- JNI (MainActivity.TexturePackJob) --------------------------------------------------------------------------- */

/* "version extracted_bytes\nurl sha256 bytes\n..." */
JNIEXPORT jstring JNICALL Java_org_halo2recomp_game_MainActivity_nativeTexPackParts(JNIEnv *env, jclass c)
{
    char out[4096];
    size_t n;
    int i;
    (void)c;
    n = (size_t)snprintf(out, sizeof out, "%s %llu\n", TP_VERSION, (unsigned long long)TP_EXTRACTED_BYTES);
    for (i = 0; i < TP_PARTS && n < sizeof out; i++)
        n += (size_t)snprintf(out + n, sizeof out - n, "%s %s %llu\n", TP_URLS[i], TP_SHAS[i], (unsigned long long)TP_BYTES[i]);
    return (*env)->NewStringUTF(env, out);
}

JNIEXPORT jstring JNICALL Java_org_halo2recomp_game_MainActivity_nativeInstallDir(JNIEnv *env, jclass c)
{
    (void)c;
    return (*env)->NewStringUTF(env, getenv("H2_DIR") ? getenv("H2_DIR") : "");
}

/* the size this device gets the pack at: 4 or 2 times the game's own */
JNIEXPORT jint JNICALL Java_org_halo2recomp_game_MainActivity_nativeTexScale(JNIEnv *env, jclass c)
{
    unsigned s = texpack_scale();
    (void)env; (void)c;
    return s == 0 || s >= 4 ? 4 : 2;
}

/* Unpacks one part into dest; NULL when done, else why not. */
JNIEXPORT jstring JNICALL Java_org_halo2recomp_game_MainActivity_nativeTexUnpack(JNIEnv *env, jclass c, jstring archive,
                                                                              jstring dest)
{
    const char *a = (*env)->GetStringUTFChars(env, archive, NULL), *d = (*env)->GetStringUTFChars(env, dest, NULL);
    const char *err = NULL;
    int ok;
    (void)c;
    __atomic_store_n(&s_stop, 0, __ATOMIC_RELAXED);
    s_scale = texpack_scale();
    ok = a && d && tex_unpack(a, d, &err);
    fprintf(stderr, "[TEXPACK] unpacked %s (%s): %s\n", a ? a : "?", s_scale ? "made smaller" : "full size", ok ? "ok" : (err ? err : "failed"));
    if (a) (*env)->ReleaseStringUTFChars(env, archive, a);
    if (d) (*env)->ReleaseStringUTFChars(env, dest, d);
    return ok ? NULL : (*env)->NewStringUTF(env, err ? err : "The texture pack could not be unpacked.");
}

JNIEXPORT jlong JNICALL Java_org_halo2recomp_game_MainActivity_nativeTexUnpacked(JNIEnv *env, jclass c, jboolean reset)
{
    (void)env; (void)c;
    if (reset) __atomic_store_n(&s_done, 0, __ATOMIC_RELAXED);
    return (jlong)__atomic_load_n(&s_done, __ATOMIC_RELAXED);
}

JNIEXPORT void JNICALL Java_org_halo2recomp_game_MainActivity_nativeTexStop(JNIEnv *env, jclass c)
{
    (void)env; (void)c;
    __atomic_store_n(&s_stop, 1, __ATOMIC_RELAXED);
}

/* the pack is in place: the game reads the folder before its next texture (vk_tex_pack.c) */
void texpack_rescan(void);
JNIEXPORT void JNICALL Java_org_halo2recomp_game_MainActivity_nativeTexInstalled(JNIEnv *env, jclass c)
{
    (void)env; (void)c;
    fprintf(stderr, "[TEXPACK] the pack was installed\n");
    texpack_rescan();
}
