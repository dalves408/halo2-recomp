/* The hi-res texture pack's download helper (from Marvel vs. Capcom 2's installer). Shared installer transport. Partial files survive Setup/process restarts.
 * No UI or installation state: Inno owns the wizard and consumes ASCII progress.
 * All remote bytes are untrusted until size AND pinned SHA-256 match. */
#define UNICODE
#define _UNICODE
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <wchar.h>
#include <wctype.h>

#define CAP 32768
static wchar_t url[CAP], cache[CAP], local[CAP], cancel_file[CAP], expected_hash[65];
static wchar_t partial[CAP], complete[CAP], validator[CAP];
static uint64_t expected_size;
static HANDLE parent;
static volatile LONG cancelled, phase;
static volatile LONG64 progress;
static PVOID volatile active_request;
static const char *error_text = "Download failed. Saved progress can be resumed by running Setup again.";
enum { CHECKING, WAITING, DOWNLOADING, RESUMING, VERIFYING, RESTARTING, EXTRACTING, INSTALLING };
static const char *phases[] = { "CHECKING", "WAITING", "DOWNLOADING", "RESUMING", "VERIFYING", "RESTARTING",
                                "EXTRACTING", "INSTALLING" };
static volatile LONG64 progress_total;   /* the PROGRESS line's total: the download's size, then the unpacked size */
static int ready_local;

static int stopped(void)
{
    if (InterlockedCompareExchange(&cancelled, 0, 0)) return 1;
    if ((parent && WaitForSingleObject(parent, 0) == WAIT_OBJECT_0) ||
        (cancel_file[0] && GetFileAttributesW(cancel_file) != INVALID_FILE_ATTRIBUTES)) {
        InterlockedExchange(&cancelled, 1);
        return 1;
    }
    return 0;
}

static void status(int p, uint64_t bytes)
{
    InterlockedExchange(&phase, p);
    InterlockedExchange64(&progress, (LONG64)bytes);
}

static int valid_file(const wchar_t *path)
{
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    HANDLE file = INVALID_HANDLE_VALUE;
    LARGE_INTEGER size;
    unsigned char result[32], *buffer = NULL;
    wchar_t hex[65];
    DWORD got;
    uint64_t total = 0;
    int ok = 0;
    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (file == INVALID_HANDLE_VALUE) goto done;
    if (!GetFileSizeEx(file, &size) || (uint64_t)size.QuadPart != expected_size) goto done;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) < 0 ||
        BCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0) < 0) goto done;
    buffer = malloc(1024 * 1024);
    if (!buffer) goto done;
    status(VERIFYING, 0);
    for (;;) {
        if (stopped()) goto done;
        if (!ReadFile(file, buffer, 1024 * 1024, &got, NULL)) goto done;
        if (!got) break;
        if (BCryptHashData(hash, buffer, got, 0) < 0) goto done;
        total += got;
        InterlockedExchange64(&progress, (LONG64)total);
    }
    if (BCryptFinishHash(hash, result, sizeof result, 0) < 0) goto done;
    for (int i = 0; i < 32; ++i) swprintf_s(hex + i * 2, 65 - i * 2, L"%02x", result[i]);
    ok = total == expected_size && !_wcsicmp(hex, expected_hash);
done:
    free(buffer);
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    return ok;
}

static void close_request(void)
{
    HINTERNET request = InterlockedExchangePointer(&active_request, NULL);
    if (request) WinHttpCloseHandle(request);
}

static int read_validator(wchar_t *value, DWORD count)
{
    HANDLE f = CreateFileW(validator, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    DWORD bytes = 0;
    value[0] = 0;
    if (f == INVALID_HANDLE_VALUE) return 0;
    int ok = ReadFile(f, value, (count - 1) * sizeof(wchar_t), &bytes, NULL);
    CloseHandle(f);
    if (!ok || bytes % sizeof(wchar_t)) return 0;
    value[bytes / sizeof(wchar_t)] = 0;
    /* Only a quoted strong ETag can be sent back as an HTTP header. */
    return value[0] == L'"' && !wcschr(value, L'\r') && !wcschr(value, L'\n');
}

static void save_validator(HINTERNET request)
{
    wchar_t value[2048];
    DWORD bytes = sizeof value;
    DeleteFileW(validator);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_ETAG, NULL, value, &bytes, NULL) || value[0] != L'"') return;
    HANDLE f = CreateFileW(validator, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD wrote;
        WriteFile(f, value, (DWORD)(wcslen(value) * sizeof(wchar_t)), &wrote, NULL);
        CloseHandle(f);
    }
}

/* One connection. Retry reconnects through the ORIGINAL URL, including after
 * GitHub's signed redirect expires. Return 0 success, 1 transient, 3 permanent. */
static int transfer(void)
{
    URL_COMPONENTS parts = { sizeof parts };
    wchar_t host[1024], path[CAP], extra[CAP], headers[2300], etag[2048], range[256];
    HINTERNET session = NULL, connection = NULL, request = NULL;
    HANDLE file = INVALID_HANDLE_VALUE;
    LARGE_INTEGER size, zero = {0};
    DWORD code, count, length, wrote;
    uint64_t offset, begin, end, total;
    unsigned char buffer[65536];
    int result = 1;
    parts.lpszHostName = host; parts.dwHostNameLength = 1024;
    parts.lpszUrlPath = path; parts.dwUrlPathLength = CAP;
    parts.lpszExtraInfo = extra; parts.dwExtraInfoLength = CAP;
    if (!WinHttpCrackUrl(url, 0, 0, &parts) || parts.dwUserNameLength || parts.dwPasswordLength) return 3;
    if (parts.nScheme != INTERNET_SCHEME_HTTPS &&
        !(parts.nScheme == INTERNET_SCHEME_HTTP && (!wcscmp(host,L"127.0.0.1") || !wcscmp(host,L"localhost")))) {
        error_text = "An HTTPS download URL is required."; return 3;
    }
    if (wcscat_s(path, CAP, extra)) return 3;
    session = WinHttpOpen(L"Halo2Recomp-Setup/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                          WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) goto done;
    WinHttpSetTimeouts(session, 10000, 10000, 10000, 15000);
    connection = WinHttpConnect(session, host, parts.nPort, 0);
    if (!connection) goto done;
    request = WinHttpOpenRequest(connection, L"GET", path, NULL, WINHTTP_NO_REFERER,
                                 WINHTTP_DEFAULT_ACCEPT_TYPES,
                                 parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!request) goto done;
    InterlockedExchangePointer(&active_request, request);
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);
    file = CreateFileW(partial, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &size)) {
        error_text = "The download cache could not be written. Check free disk space and permissions.";
        result = 3; goto done;
    }
    offset = (uint64_t)size.QuadPart;
    if (offset >= expected_size) {
        if (!SetFilePointerEx(file, zero, NULL, FILE_BEGIN) || !SetEndOfFile(file)) goto done;
        offset = 0;
    }
    wcscpy_s(headers, 2300, L"Accept-Encoding: identity\r\n");
    if (offset) {
        swprintf_s(range, 256, L"Range: bytes=%llu-\r\n", (unsigned long long)offset);
        wcscat_s(headers, 2300, range);
        if (read_validator(etag, 2048)) {
            wcscat_s(headers, 2300, L"If-Range: "); wcscat_s(headers, 2300, etag); wcscat_s(headers, 2300, L"\r\n");
        }
    }
    status(offset ? RESUMING : DOWNLOADING, offset);
    if (offset) printf("EVENT Resume offset=%llu\n", (unsigned long long)offset);
    if (stopped() || !WinHttpSendRequest(request, headers, (DWORD)-1, NULL, 0, 0, 0) ||
        !WinHttpReceiveResponse(request, NULL)) goto done;
    count = sizeof code;
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &code, &count, NULL)) goto done;
    if (code == 206) {
        count = sizeof range;
        if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_RANGE, NULL, range, &count, NULL) ||
            swscanf_s(range, L"bytes %llu-%llu/%llu", &begin, &end, &total) != 3 ||
            begin != offset || total != expected_size || end < begin || end >= total) {
            error_text = "The server returned an invalid download range. Saved data was not appended.";
            result = 3; goto done;
        }
        /* A request for the remaining payload must return the entire remainder. */
        if (end + 1 != expected_size) { result = 3; goto done; }
    } else if (code == 200) {
        /* A server ignoring Range (or an If-Range mismatch) sent a FULL file.
         * Truncate before writing; never append the full file to a prefix. */
        if (offset) {
            if (!SetFilePointerEx(file, zero, NULL, FILE_BEGIN) || !SetEndOfFile(file)) goto done;
            offset = 0;
            status(RESTARTING, 0);
        }
    } else if (code == 416 && offset) {
        if (SetFilePointerEx(file, zero, NULL, FILE_BEGIN) && SetEndOfFile(file)) DeleteFileW(validator);
        goto done;
    } else {
        error_text = "The server did not provide the texture pack. Retry to resume the saved download.";
        goto done;
    }
    count = sizeof range;
    if (WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH, NULL, range, &count, NULL) &&
        _wcstoui64(range, NULL, 10) != expected_size - offset) {
        error_text = "The server returned an unexpected texture pack size.";
        result = 3; goto done;
    }
    save_validator(request);
    size.QuadPart = (LONGLONG)offset;
    if (!SetFilePointerEx(file, size, NULL, FILE_BEGIN)) goto done;
    while (!stopped()) {
        if (!WinHttpReadData(request, buffer, sizeof buffer, &length)) goto done;
        if (!length) break;
        if (offset + length > expected_size) { result = 3; goto done; }
        if (!WriteFile(file, buffer, length, &wrote, NULL) || wrote != length) {
            error_text = "The download cache could not be written. Check free disk space.";
            result = 3; goto done;
        }
        offset += wrote;
        InterlockedExchange64(&progress, (LONG64)offset);
    }
    if (offset == expected_size && !stopped()) result = 0;
done:
    if (file != INVALID_HANDLE_VALUE) { FlushFileBuffers(file); CloseHandle(file); }
    close_request();
    if (connection) WinHttpCloseHandle(connection);
    if (session) WinHttpCloseHandle(session);
    return result;
}

static DWORD WINAPI run_download(void *unused)
{
    wchar_t mutex_name[128];
    HANDLE mutex;
    int result = 1, held = 0;
    (void)unused;
    if (local[0] && GetFileAttributesW(local) != INVALID_FILE_ATTRIBUTES) {
        if (valid_file(local)) { ready_local = 1; return 0; }
        if (stopped()) return 2;
        error_text = "The texture archive beside Setup does not match the required texture pack.";
        return 5;
    }
    if (SHCreateDirectoryExW(NULL, cache, NULL) != ERROR_SUCCESS && GetFileAttributesW(cache) == INVALID_FILE_ATTRIBUTES) {
        error_text = "The texture download cache could not be created."; return 3;
    }
    swprintf_s(mutex_name, 128, L"Local\\Halo2RecompTextureDownload_%s", expected_hash);
    mutex = CreateMutexW(NULL, FALSE, mutex_name);
    if (!mutex) return 3;
    status(WAITING, 0);
    while (!stopped()) {
        DWORD wait = WaitForSingleObject(mutex, 250);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) { held = 1; break; }
        if (wait == WAIT_FAILED) break;
    }
    if (!held) { CloseHandle(mutex); return stopped() ? 2 : 3; }
    if (valid_file(complete)) { result = 0; goto done; }
    if (stopped()) { result = 2; goto done; }
    DeleteFileW(complete); /* Only our hash-keyed invalid cache file. Never local input. */
    if (valid_file(partial)) { result = 0; goto promote; }
    for (int attempt = 0; attempt < 4 && !stopped(); ++attempt) {
        result = transfer();
        if (!result || result == 3) break;
        for (int tick = 0; tick < (10 << attempt) && !stopped(); ++tick) Sleep(100);
    }
    if (stopped()) { result = 2; goto done; }
    if (result) goto done;
    if (!valid_file(partial)) {
        if (stopped()) { result = 2; goto done; }
        DeleteFileW(partial); DeleteFileW(validator);
        error_text = "The downloaded texture pack failed checksum verification. Retry will start a fresh download.";
        result = 4; goto done;
    }
promote:
    if (!MoveFileExW(partial, complete, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { result = 3; goto done; }
    DeleteFileW(validator);
done:
    ReleaseMutex(mutex); CloseHandle(mutex);
    return (DWORD)result;
}

/* ---- --install <game folder>: the whole job, for config.exe and the game's F1 menu --------------------------------
 * The pack pinned at build time (texture_payload.h, from installer/texture_payload.iss) is downloaded part by part into
 * the game's data\Downloads\<part's SHA-256> (resumable), each part checked, every part unpacked into a staging folder
 * beside textures (texture_unpack.c), the result checked like Setup's TextureInstalledPackCurrent (the pinned
 * manifest, the file count and every file's size), and swapped in; then the downloads are deleted. The same steps and
 * checks as Setup's (texture_download_code.iss). A textures folder that is an earlier official revision is deleted
 * (they are never kept); anything else there is kept as textures.previous-<n>. */
#include "texture_payload.h"
#include "texture_unpack.h"

static wchar_t game[CAP];
static int install_current;   /* the pack was already there */
static volatile LONG64 progress_base;   /* the parts before this one, added to the PROGRESS line while downloading */

static int file_sha256(const wchar_t *path, wchar_t hex[65])
{
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    unsigned char buf[65536], out[32];
    DWORD got;
    int ok = 0;
    if (f == INVALID_HANDLE_VALUE) return 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) >= 0 &&
        BCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0) >= 0) {
        ok = 1;
        while (ok && ReadFile(f, buf, sizeof buf, &got, NULL) && got)
            ok = BCryptHashData(hash, buf, got, 0) >= 0;
        ok = ok && BCryptFinishHash(hash, out, 32, 0) >= 0;
    }
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    if (ok) for (int i = 0; i < 32; ++i) swprintf_s(hex + i * 2, 65 - i * 2, L"%02x", out[i]);
    return ok;
}

/* dir (a textures folder) holds this pack: its manifest.txt is the pinned one, with the pinned number of lines
 * ("<sha256> <size> <path>"), and every file it lists is there at its size. */
static int pack_is_current(const wchar_t *dir)
{
    wchar_t path[CAP], hex[65], rel[CAP];
    char line[1024];
    FILE *m;
    unsigned lines = 0;
    int ok = 1;
    if (swprintf_s(path, CAP, L"%s\\manifest.txt", dir) < 0 || !file_sha256(path, hex)) return 0;
    if (_wcsicmp(hex, TP_MANIFEST_SHA256)) return 0;
    if (_wfopen_s(&m, path, L"rb") || !m) return 0;
    while (ok && fgets(line, sizeof line, m)) {
        unsigned long long size;
        char *sp, *name, *end;
        WIN32_FILE_ATTRIBUTE_DATA a;
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!n) continue;
        lines++;
        if (n < 68 || line[64] != ' ') { ok = 0; break; }
        size = _strtoui64(line + 65, &end, 10);
        if (*end != ' ' || !end[1]) { ok = 0; break; }
        name = end + 1;
        for (sp = name; *sp; sp++) if (*sp == '/') *sp = '\\';
        if (!MultiByteToWideChar(CP_UTF8, 0, name, -1, rel, CAP)) { ok = 0; break; }
        if (swprintf_s(path, CAP, L"%s\\%s", dir, rel) < 0 ||
            !GetFileAttributesExW(path, GetFileExInfoStandard, &a) ||
            (((unsigned long long)a.nFileSizeHigh << 32) | a.nFileSizeLow) != size)
            ok = 0;
    }
    fclose(m);
    return ok && lines == TP_FILE_COUNT;
}

/* an earlier official revision (texture_payload.iss TextureOlderManifests): ours, and never kept */
static int pack_is_older(const wchar_t *dir)
{
    wchar_t path[CAP], hex[65];
    if (swprintf_s(path, CAP, L"%s\\manifest.txt", dir) < 0 || !file_sha256(path, hex)) return 0;
    return wcsstr(TP_OLDER_MANIFESTS, hex) != NULL;
}

static void del_tree(const wchar_t *dir)
{
    wchar_t pat[CAP], sub[CAP];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    if (swprintf_s(pat, CAP, L"%s\\*", dir) < 0) return;
    h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            if (swprintf_s(sub, CAP, L"%s\\%s", dir, fd.cFileName) < 0) continue;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                del_tree(sub);
            else {
                SetFileAttributesW(sub, FILE_ATTRIBUTE_NORMAL);
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(sub); else DeleteFileW(sub);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir);
}

static int stopped_cb(void) { return stopped(); }

/* Point the download globals (url, hash, size, cache folder and its files) at part i. */
static int use_part(int i)
{
    if (wcscpy_s(url, CAP, TP_URLS[i]) || wcscpy_s(expected_hash, 65, TP_SHAS[i])) return 0;
    expected_size = TP_BYTES[i];
    ready_local = 0;
    local[0] = 0;
    return swprintf_s(cache, CAP, L"%s\\data\\Downloads\\%s", game, expected_hash) > 0 &&
           swprintf_s(partial, CAP, L"%s\\texture.bin.part", cache) > 0 &&
           swprintf_s(complete, CAP, L"%s\\texture.bin", cache) > 0 &&
           swprintf_s(validator, CAP, L"%s\\texture.bin.etag", cache) > 0;
}

static unsigned long long fsize64(const wchar_t *p)
{
    WIN32_FILE_ATTRIBUTE_DATA a;
    return GetFileAttributesExW(p, GetFileExInfoStandard, &a)
           ? ((unsigned long long)a.nFileSizeHigh << 32) | a.nFileSizeLow : 0;
}

static DWORD WINAPI run_install(void *unused)
{
    wchar_t pack[CAP], stage[CAP], staged[CAP], backup[CAP], done_parts[TP_PARTS][CAP];
    const char *err = NULL;
    static char space_text[200];
    HANDLE lock;
    DWORD code;
    int old_moved = 0, keep_old = 0, i;
    unsigned long long need = TP_EXTRACTED_BYTES + (256ull << 20), base = 0;
    ULARGE_INTEGER avail;
    (void)unused;

    lock = CreateMutexW(NULL, TRUE, L"Local\\Halo2RecompTextureInstall");
    if (!lock) return 3;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(lock);
        error_text = "The texture pack is already being installed.";
        return 3;
    }
    swprintf_s(pack, CAP, L"%s\\textures", game);
    status(CHECKING, 0);
    if (pack_is_current(pack)) { install_current = 1; code = 0; goto out; }

    /* room for what is still to download, and for the unpacked pack */
    for (i = 0; i < TP_PARTS; i++) {
        if (!use_part(i)) { code = 6; goto out; }
        if (fsize64(complete) != TP_BYTES[i]) need += TP_BYTES[i] - fsize64(partial);
    }
    if (GetDiskFreeSpaceExW(game, &avail, NULL, NULL) && avail.QuadPart < need) {
        snprintf(space_text, sizeof space_text, "Not enough free space: the texture pack needs about %.1f GB free on "
                 "this drive (%.1f GB is free).", need / 1e9, avail.QuadPart / 1e9);
        error_text = space_text;
        code = 3;
        goto out;
    }

    /* download and check every part; PROGRESS counts all of them */
    for (i = 0; i < TP_PARTS; i++) {
        use_part(i);
        InterlockedExchange64(&progress_base, (LONG64)base);
        InterlockedExchange64(&progress_total, (LONG64)TP_DOWNLOAD_BYTES);
        code = run_download(NULL);
        if (code) goto out;
        wcscpy_s(done_parts[i], CAP, complete);
        base += TP_BYTES[i];
    }
    InterlockedExchange64(&progress_base, 0);

    swprintf_s(stage, CAP, L"%s\\.texture-stage-%lu", game, GetCurrentProcessId());
    swprintf_s(staged, CAP, L"%s\\textures", stage);
    swprintf_s(backup, CAP, L"%s.previous-%lu", pack, GetCurrentProcessId());
    del_tree(stage);
    if (!CreateDirectoryW(stage, NULL)) { error_text = "The game folder could not be written to."; code = 3; goto out; }
    InterlockedExchange64(&progress_total, (LONG64)TP_EXTRACTED_BYTES);
    status(EXTRACTING, 0);
    for (i = 0; i < TP_PARTS; i++)          /* each part is its own 7z, all under textures\ */
        if (!tex_unpack(done_parts[i], stage, &progress, NULL, stopped_cb, &err)) {
            del_tree(stage);
            if (stopped()) { code = 2; goto out; }
            error_text = err ? err : "The texture pack could not be unpacked.";
            code = 4;
            goto out;
        }
    status(INSTALLING, 0);
    if (!pack_is_current(staged)) {
        del_tree(stage);
        error_text = "The unpacked texture pack failed its check.";
        code = 4;
        goto out;
    }
    if (GetFileAttributesW(pack) != INVALID_FILE_ATTRIBUTES) {
        keep_old = !pack_is_older(pack);     /* not one of ours (an unfinished copy, the player's own): kept */
        if (!MoveFileW(pack, backup)) {
            del_tree(stage);
            error_text = "The old textures folder could not be moved (is a file in it open?).";
            code = 3;
            goto out;
        }
        old_moved = 1;
    }
    if (!MoveFileW(staged, pack)) {
        if (old_moved) MoveFileW(backup, pack);
        del_tree(stage);
        error_text = "The texture pack could not be moved into the game folder.";
        code = 3;
        goto out;
    }
    del_tree(stage);
    if (old_moved && !keep_old) del_tree(backup);
    /* The downloads are not needed any more (Setup's default too). */
    for (i = 0; i < TP_PARTS; i++) {
        use_part(i);
        DeleteFileW(complete);
        DeleteFileW(partial);
        DeleteFileW(validator);
        RemoveDirectoryW(cache);
    }
    code = 0;
out:
    ReleaseMutex(lock);
    CloseHandle(lock);
    return code;
}

int wmain(int argc, wchar_t **argv)
{
    DWORD parent_id = 0, code;
    int install = 0;
    for (int i = 1; i < argc; ++i) {
        if (i + 1 >= argc) return 6;
        wchar_t *value = argv[++i];
        if (!wcscmp(argv[i-1], L"--url")) { if (wcscpy_s(url, CAP, value)) return 6; }
        else if (!wcscmp(argv[i-1], L"--cache")) { if (wcscpy_s(cache, CAP, value)) return 6; }
        else if (!wcscmp(argv[i-1], L"--local")) { if (wcscpy_s(local, CAP, value)) return 6; }
        else if (!wcscmp(argv[i-1], L"--cancel")) { if (wcscpy_s(cancel_file, CAP, value)) return 6; }
        else if (!wcscmp(argv[i-1], L"--sha256")) { if (wcscpy_s(expected_hash, 65, value)) return 6; }
        else if (!wcscmp(argv[i-1], L"--bytes")) expected_size = _wcstoui64(value, NULL, 10);
        else if (!wcscmp(argv[i-1], L"--parent")) parent_id = wcstoul(value, NULL, 10);
        else if (!wcscmp(argv[i-1], L"--install")) { if (wcscpy_s(game, CAP, value)) return 6; install = 1; }
        else return 6;
    }
    if (install) {
        size_t n = wcslen(game);
        while (n > 3 && (game[n - 1] == L'\\' || game[n - 1] == L'/')) game[--n] = 0;
        if (!n) return 6;
    } else {
        if (!url[0] || !cache[0] || !expected_size || wcslen(expected_hash) != 64) return 6;
        for (int i = 0; i < 64; ++i) if (!iswxdigit(expected_hash[i])) return 6;
        if (swprintf_s(partial, CAP, L"%s\\texture.bin.part", cache) < 0 ||
            swprintf_s(complete, CAP, L"%s\\texture.bin", cache) < 0 ||
            swprintf_s(validator, CAP, L"%s\\texture.bin.etag", cache) < 0) return 6;
        progress_total = (LONG64)expected_size;
    }
    if (parent_id) {
        parent = OpenProcess(SYNCHRONIZE, FALSE, parent_id);
        if (!parent) return 2;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    HANDLE worker = CreateThread(NULL, 0, install ? run_install : run_download, NULL, 0, NULL);
    if (!worker) return 3;
    while (WaitForSingleObject(worker, 250) == WAIT_TIMEOUT) {
        if (stopped()) close_request();
        LONG p = InterlockedCompareExchange(&phase, 0, 0);
        printf("PROGRESS %llu %llu %s\n",
               (unsigned long long)(InterlockedCompareExchange64(&progress, 0, 0) +
                                    InterlockedCompareExchange64(&progress_base, 0, 0)),
               (unsigned long long)InterlockedCompareExchange64(&progress_total, 0, 0), phases[p]);
    }
    GetExitCodeThread(worker, &code);
    CloseHandle(worker);
    if (parent) CloseHandle(parent);
    if (!code && install) printf("DONE %s\n", install_current ? "current" : "installed");
    else if (!code) printf("READY %s\n", ready_local ? "local" : "cache");
    else if (code == 2) printf("ERROR Download stopped. Saved progress will be resumed next time.\n");
    else printf("ERROR %s\n", error_text);
    return (int)code;
}
