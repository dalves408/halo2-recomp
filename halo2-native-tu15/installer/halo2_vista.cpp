/* halo2_vista: builds Uplift and District, the two multiplayer maps that came only with Halo 2 for Windows Vista, as
 * Xbox maps for this game, from the player's own Halo 2 Vista disc and their installed Xbox game files.
 *
 *   halo2_vista <vista source> <xbox maps folder> <data dir> [--out <folder>]
 *
 * <vista source> is the Vista DVD's image (.iso), the drive it is in, or a folder holding its maps\ (or the maps
 * folder itself). <xbox maps folder> is the install's game_files\maps. The package goes where the game looks for
 * downloaded content, <data dir>\TDATA\4d530064\$c\4d530064000000a0\ (or --out): needle.map (Uplift),
 * street_sweeper.map (District), patch_v3.lvl (their multiplayer map list entries), ContentImage.xbx and
 * ContentMeta.xbx (signed for 16 zero bytes; the game signs it again at start, h2_content.c).
 *
 * This is the C++ port of h2v-maps/tool (Python), byte for byte: the level's own tags (scenario, BSPs, lightmaps and
 * what only Vista has) are converted from the Vista map; every other tag comes from the Xbox game's maps by name (the
 * base map first: Zanzibar for Uplift, Headlong for District); sounds the base map lacks are merged into its sound
 * gestalt. Tag layouts: h2v_layouts.h (from Assembly's plugins, GPL-3; h2v-maps/tool/gen_layouts.py).
 *
 * Progress goes to stdout as "PROGRESS done total". Exit codes: 0 ok, 2 source not found, 3 a needed file is missing,
 * 4 a map could not be converted, 6 cannot write. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <cmath>
#include <tuple>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <unordered_map>
#include <memory>
#include <algorithm>
#include <stdexcept>
#include <filesystem>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#endif
#include "h2v_layouts.h"

namespace fs = std::filesystem;
typedef std::vector<uint8_t> Bytes;

namespace {

/* ---------------------------------------------------------------------------------------------------------------- */
/* errors                                                                                                           */
struct Bad : std::runtime_error { using std::runtime_error::runtime_error; };     /* a tag that cannot be read */
struct Fatal : std::runtime_error {                                                 /* stop, with an exit code */
    int code;
    Fatal(int c, const std::string &m) : std::runtime_error(m), code(c) {}
};

static uint16_t r16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t r32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static int16_t s16(const uint8_t *p) { return (int16_t)r16(p); }
static int32_t s32(const uint8_t *p) { return (int32_t)r32(p); }
static void w16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wf32(uint8_t *p, float f) { uint32_t v; memcpy(&v, &f, 4); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void w32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t align(uint64_t x, uint32_t a) { return (uint32_t)((x + a - 1) & ~(uint64_t)(a - 1)); }
static std::string hex(uint32_t v) { char b[16]; snprintf(b, sizeof b, "%x", v); return b; }
static void put(Bytes &b, const void *p, size_t n) { const uint8_t *q = (const uint8_t *)p; b.insert(b.end(), q, q + n); }
static void put32(Bytes &b, uint32_t v) { uint8_t t[4]; w32(t, v); put(b, t, 4); }
static void put16(Bytes &b, uint32_t v) { uint8_t t[2]; w16(t, v); put(b, t, 2); }

/* ---------------------------------------------------------------------------------------------------------------- */
/* files: mapped read-only (the Xbox game's maps are 4 GB together)                                                 */
struct Mapped {
    const uint8_t *p = nullptr;
    uint64_t n = 0;
#ifdef _WIN32
    HANDLE f = INVALID_HANDLE_VALUE, m = NULL;
#else
    int fd = -1;
#endif
    bool open(const fs::path &path) {
#ifdef _WIN32
        f = CreateFileW(path.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (f == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(f, &sz)) return false;
        n = (uint64_t)sz.QuadPart;
        if (!n) return true;
        m = CreateFileMappingW(f, NULL, PAGE_READONLY, 0, 0, NULL);
        if (!m) return false;
        p = (const uint8_t *)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
        return p != nullptr;
#else
        fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) return false;
        struct stat st;
        if (fstat(fd, &st)) return false;
        n = (uint64_t)st.st_size;
        if (!n) return true;
        void *v = mmap(NULL, n, PROT_READ, MAP_PRIVATE, fd, 0);
        if (v == MAP_FAILED) return false;
        p = (const uint8_t *)v;
        return true;
#endif
    }
    ~Mapped() {
#ifdef _WIN32
        if (p) UnmapViewOfFile(p);
        if (m) CloseHandle(m);
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
#else
        if (p) munmap((void *)p, n);
        if (fd >= 0) close(fd);
#endif
    }
};

struct View { const uint8_t *d = nullptr; uint64_t n = 0; };

static std::string lower(std::string s) { for (auto &c : s) c = (char)tolower((unsigned char)c); return s; }

/* ---- the Vista disc: an ISO 9660 image, or a folder ------------------------------------------------------------- */
struct VistaDisc {
    std::vector<std::unique_ptr<Mapped>> files;
    std::map<std::string, View> maps;          /* "needle.map" -> bytes */
    bool open(const fs::path &src, const std::vector<std::string> &want) {
        std::error_code ec;
        if (fs::is_directory(src, ec)) {
            fs::path dir = src;
            for (auto &e : fs::directory_iterator(src, ec))
                if (e.is_directory() && lower(e.path().filename().string()) == "maps") dir = e.path();
            for (auto &e : fs::directory_iterator(dir, ec)) {
                std::string nm = lower(e.path().filename().string());
                if (std::find(want.begin(), want.end(), nm) == want.end()) continue;
                auto m = std::make_unique<Mapped>();
                if (!m->open(e.path())) continue;
                maps[nm] = View{ m->p, m->n };
                files.push_back(std::move(m));
            }
            return true;
        }
        auto m = std::make_unique<Mapped>();
        if (!m->open(src)) return false;
        const uint8_t *d = m->p; uint64_t n = m->n;
        if (n < 17 * 2048 || memcmp(d + 16 * 2048 + 1, "CD001", 5)) throw Fatal(3, "not a Halo 2 Vista disc image (no ISO 9660 volume)");
        /* the Joliet volume (long names, UCS-2 big endian) if there is one, else the primary (8.3 names) */
        const uint8_t *root = d + 16 * 2048 + 156;
        bool joliet = false;
        for (uint64_t s = 17; (s + 1) * 2048 <= n && d[s * 2048] != 255 && s < 64; s++) {
            const uint8_t *v = d + s * 2048;
            if (v[0] == 2 && !memcmp(v + 1, "CD001", 5) && v[88] == '%' && v[89] == '/' && (v[90] == '@' || v[90] == 'C' || v[90] == 'E')) {
                root = v + 156; joliet = true; break;
            }
        }
        auto find = [&](uint32_t ext, uint32_t size, const std::string &name, uint32_t &oext, uint32_t &osize) {
            for (uint64_t o = (uint64_t)ext * 2048, end = o + size; o < end && o + 34 <= n;) {
                uint8_t len = d[o];
                if (!len) { o = (o / 2048 + 1) * 2048; continue; }
                std::string nm;
                if (joliet) for (int k = 0; k + 1 < d[o + 32]; k += 2) nm += d[o + 33 + k] ? '?' : (char)d[o + 34 + k];
                else nm.assign((const char *)d + o + 33, d[o + 32]);
                size_t semi = nm.find(';');
                if (semi != std::string::npos) nm.resize(semi);
                if (lower(nm) == name) { oext = r32(d + o + 2); osize = r32(d + o + 10); return true; }
                o += len;
            }
            return false;
        };
        uint32_t mext, msize;
        if (!find(r32(root + 2), r32(root + 10), "maps", mext, msize)) throw Fatal(3, "the disc image has no maps folder");
        for (auto &w : want) {
            uint32_t e, s;
            if (find(mext, msize, w, e, s) && (uint64_t)e * 2048 + s <= n) maps[w] = View{ d + (uint64_t)e * 2048, s };
        }
        files.push_back(std::move(m));
        return true;
    }
};

/* ---------------------------------------------------------------------------------------------------------------- */
/* inflate (zlib streams: the Vista maps' bitmaps), after Mark Adler's puff.c                                       */
struct Inflate {
    const uint8_t *in; size_t inlen, pos = 0; uint32_t bitbuf = 0; int bitcnt = 0;
    Bytes out;
    int bits(int need) {
        uint32_t v = bitbuf;
        while (bitcnt < need) {
            if (pos >= inlen) throw Bad("inflate: input ends");
            v |= (uint32_t)in[pos++] << bitcnt; bitcnt += 8;
        }
        bitbuf = v >> need; bitcnt -= need;
        return (int)(v & ((1u << need) - 1));
    }
    struct Huff { short count[16]; short symbol[288]; };
    int decode(const Huff &h) {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len < 16; len++) {
            code |= bits(1);
            int count = h.count[len];
            if (code - count < first) return h.symbol[index + (code - first)];
            index += count; first += count; first <<= 1; code <<= 1;
        }
        throw Bad("inflate: bad code");
    }
    static int construct(Huff &h, const short *length, int n) {
        for (int len = 0; len < 16; len++) h.count[len] = 0;
        for (int s = 0; s < n; s++) h.count[length[s]]++;
        if (h.count[0] == n) return 0;
        int left = 1;
        for (int len = 1; len < 16; len++) { left <<= 1; left -= h.count[len]; if (left < 0) return left; }
        short offs[16]; offs[1] = 0;
        for (int len = 1; len < 15; len++) offs[len + 1] = offs[len] + h.count[len];
        for (int s = 0; s < n; s++) if (length[s]) h.symbol[offs[length[s]]++] = (short)s;
        return left;
    }
    void codes(const Huff &lencode, const Huff &distcode) {
        static const short lbase[29] = { 3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258 };
        static const short lext[29] = { 0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0 };
        static const short dbase[30] = { 1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577 };
        static const short dext[30] = { 0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13 };
        for (;;) {
            int sym = decode(lencode);
            if (sym < 256) { out.push_back((uint8_t)sym); continue; }
            if (sym == 256) return;
            sym -= 257;
            if (sym >= 29) throw Bad("inflate: bad length");
            int len = lbase[sym] + bits(lext[sym]);
            int ds = decode(distcode);
            if (ds >= 30) throw Bad("inflate: bad distance");
            size_t dist = (size_t)dbase[ds] + bits(dext[ds]);
            if (dist > out.size()) throw Bad("inflate: distance too far");
            size_t from = out.size() - dist;
            for (int i = 0; i < len; i++) out.push_back(out[from + i]);
        }
    }
    void run() {
        if (inlen < 2 || (in[0] & 15) != 8 || ((in[0] << 8) | in[1]) % 31) throw Bad("not a zlib stream");
        pos = 2;
        int last;
        do {
            last = bits(1);
            int type = bits(2);
            if (type == 0) {
                bitbuf = 0; bitcnt = 0;
                if (pos + 4 > inlen) throw Bad("inflate: input ends");
                unsigned len = in[pos] | in[pos + 1] << 8;
                pos += 4;
                if (pos + len > inlen) throw Bad("inflate: input ends");
                out.insert(out.end(), in + pos, in + pos + len); pos += len;
            } else if (type == 1) {
                static Huff lencode, distcode; static bool made = false;
                if (!made) {
                    short l[288]; int s = 0;
                    for (; s < 144; s++) l[s] = 8;
                    for (; s < 256; s++) l[s] = 9;
                    for (; s < 280; s++) l[s] = 7;
                    for (; s < 288; s++) l[s] = 8;
                    construct(lencode, l, 288);
                    for (s = 0; s < 30; s++) l[s] = 5;
                    construct(distcode, l, 30);
                    made = true;
                }
                codes(lencode, distcode);
            } else if (type == 2) {
                static const short order[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };
                short lengths[320];
                int nlen = bits(5) + 257, ndist = bits(5) + 1, ncode = bits(4) + 4;
                if (nlen > 286 || ndist > 30) throw Bad("inflate: bad counts");
                int idx = 0;
                for (; idx < ncode; idx++) lengths[order[idx]] = (short)bits(3);
                for (; idx < 19; idx++) lengths[order[idx]] = 0;
                Huff lencode, distcode;
                if (construct(lencode, lengths, 19)) throw Bad("inflate: bad code lengths");
                idx = 0;
                while (idx < nlen + ndist) {
                    int sym = decode(lencode), len = 0;
                    if (sym < 16) { lengths[idx++] = (short)sym; continue; }
                    if (sym == 16) { if (!idx) throw Bad("inflate: repeat without length"); len = lengths[idx - 1]; sym = 3 + bits(2); }
                    else if (sym == 17) sym = 3 + bits(3);
                    else sym = 11 + bits(7);
                    if (idx + sym > nlen + ndist) throw Bad("inflate: too many lengths");
                    while (sym--) lengths[idx++] = (short)len;
                }
                int err = construct(lencode, lengths, nlen);
                if (err < 0 || (err > 0 && nlen - lencode.count[0] != 1)) throw Bad("inflate: bad literal code");
                err = construct(distcode, lengths + nlen, ndist);
                if (err < 0 || (err > 0 && ndist - distcode.count[0] != 1)) throw Bad("inflate: bad distance code");
                codes(lencode, distcode);
            } else throw Bad("inflate: bad block type");
        } while (!last);
    }
};
static Bytes inflate(const uint8_t *p, size_t n)
{
    Inflate z; z.in = p; z.inlen = n; z.run();
    return std::move(z.out);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* SHA-1, HMAC-SHA1, CRC-32                                                                                         */
struct Sha1 {
    uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    uint8_t buf[64]; size_t blen = 0; uint64_t total = 0;
    static uint32_t rol(uint32_t v, int s) { return (v << s) | (v >> (32 - s)); }
    void block(const uint8_t *p) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    void add(const void *data, size_t n) {
        const uint8_t *p = (const uint8_t *)data; total += n;
        while (n) {
            if (!blen && n >= 64) { block(p); p += 64; n -= 64; continue; }
            size_t k = std::min(n, 64 - blen);
            memcpy(buf + blen, p, k); blen += k; p += k; n -= k;
            if (blen == 64) { block(buf); blen = 0; }
        }
    }
    void done(uint8_t out[20]) {
        uint64_t bitsz = total * 8;
        uint8_t pad = 0x80; add(&pad, 1); pad = 0;
        while (blen != 56) add(&pad, 1);
        uint8_t l[8];
        for (int i = 0; i < 8; i++) l[i] = (uint8_t)(bitsz >> (56 - 8 * i));
        add(l, 8);
        for (int i = 0; i < 5; i++) { out[4 * i] = (uint8_t)(h[i] >> 24); out[4 * i + 1] = (uint8_t)(h[i] >> 16); out[4 * i + 2] = (uint8_t)(h[i] >> 8); out[4 * i + 3] = (uint8_t)h[i]; }
    }
};
static void sha1(const void *p, size_t n, uint8_t out[20]) { Sha1 s; s.add(p, n); s.done(out); }
static void hmac_sha1(const uint8_t *key, size_t klen, const uint8_t *msg, size_t n, uint8_t out[20])
{
    uint8_t k[64] = { 0 }, ip[64], op[64], inner[20];
    if (klen > 64) sha1(key, klen, k); else memcpy(k, key, klen);
    for (int i = 0; i < 64; i++) { ip[i] = k[i] ^ 0x36; op[i] = k[i] ^ 0x5c; }
    Sha1 a; a.add(ip, 64); a.add(msg, n); a.done(inner);
    Sha1 b; b.add(op, 64); b.add(inner, 20); b.done(out);
}
static uint32_t crc32_raw(const uint8_t *p, size_t n)       /* init FFFFFFFF, no final xor */
{
    static uint32_t t[256]; static bool made = false;
    if (!made) {
        for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320 ^ (c >> 1) : c >> 1; t[i] = c; }
        made = true;
    }
    uint32_t c = 0xFFFFFFFF;
    for (size_t i = 0; i < n; i++) c = t[(c ^ p[i]) & 255] ^ (c >> 8);
    return c;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* tag layouts (h2v_layouts.h)                                                                                      */
enum { T_OTHER = 0, T_BLOCK = 1, T_DATA = 2, T_TAGREF = 3, T_STRINGID = 4 };
struct Fields { const H2vField *p; int n; };
struct Plugin { uint32_t size; Fields fields; };
static Fields sub_of(const H2vField &f) { return Fields{ H2V_FIELDS + f.sub, f.nsub }; }
static const char *path_of(const H2vField &f) { return H2V_STR[f.path]; }
static bool ends_with(const char *s, const char *suf) { size_t a = strlen(s), b = strlen(suf); return a >= b && !strcmp(s + a - b, suf); }

static std::string plugin_file(const std::string &cls)
{
    std::string fn;
    for (char c : cls) fn += strchr("*<>:\"/\\|?", c) && c ? '_' : c;
    size_t a = fn.find_first_not_of(" \t\r\n"), b = fn.find_last_not_of(" \t\r\n");
    fn = a == std::string::npos ? "" : fn.substr(a, b - a + 1);
    if (fn.empty()) fn = "____";
    return fn;
}
static const Plugin &plugin(bool xbox, const std::string &cls)
{
    static std::map<std::string, Plugin> cache;
    std::string k = (xbox ? "X|" : "V|") + cls;
    auto it = cache.find(k);
    if (it != cache.end()) return it->second;
    std::string fn = plugin_file(cls);
    for (const H2vClass &c : H2V_CLASSES)
        if (!strcmp(c.game, xbox ? "Halo2Xbox" : "Halo2") && fn == c.file)
            return cache[k] = Plugin{ c.size, Fields{ H2V_FIELDS + c.first, c.n } };
    throw Bad("no layout for class " + cls);
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* maps                                                                                                             */
struct Tag { std::string cls; uint32_t datum, addr, size; std::string name; };
static std::string key_str(const std::string &cls, const std::string &name) { return cls + '|' + name; }

struct Map {
    std::string path;           /* identity (the Python tool's path) */
    const uint8_t *d; uint64_t size;
    bool vista;
    int64_t magic;
    std::vector<Tag> tags;
    std::unordered_map<std::string, int> first_any, first_sized, last_sized;
    uint32_t w(uint64_t o) const { if (o + 4 > size) throw Bad("header read out of map"); return r32(d + o); }
    int64_t off(int64_t a) const { return a - magic; }
    Map(const std::string &p, View v) : path(p), d(v.d), size(v.n) {
        if (size < 0x800) throw Fatal(3, p + ": not a Halo 2 map");
        vista = !memcmp(d + 0x12c, "11081", 5);
        uint32_t io = w(0x10);
        uint32_t cnt = w(vista ? 0x2cc : 0x2c0), to = w(vista ? 0x2d0 : 0x2c4), ix = w(vista ? 0x2d8 : 0x2cc);
        std::vector<std::string> names;
        for (uint32_t i = 0; i < cnt; i++) {
            uint32_t o = w(ix + 4ull * i);
            if (o == 0xffffffff) { names.push_back(""); continue; }
            const char *s = (const char *)d + to + o;
            names.push_back(std::string(s, strnlen(s, (size_t)(size - (to + o)))));
        }
        uint32_t ncls = w(io + 4), ntag = w(io + 0x18);
        uint64_t tt = io + 0x20 + (uint64_t)ncls * 12;
        for (uint32_t i = 0; i < ntag; i++) {
            const uint8_t *e = d + tt + 16ull * i;
            Tag t;
            t.cls = std::string{ (char)e[3], (char)e[2], (char)e[1], (char)e[0] };
            t.datum = r32(e + 4); t.addr = r32(e + 8); t.size = r32(e + 12);
            t.name = i < cnt ? names[i] : "?";
            tags.push_back(t);
        }
        if (vista) magic = (int64_t)w(0x20) - io;
        else {
            int64_t mask = (int64_t)w(io) - 0x20;
            int64_t ttf = (int64_t)w(io + 8) - mask + io;
            int64_t first = w((uint64_t)ttf + 8);
            magic = first - w(0x14) - io;
        }
        for (size_t i = 0; i < tags.size(); i++) {
            std::string k = key_str(tags[i].cls, tags[i].name);
            first_any.emplace(k, (int)i);
            if (tags[i].size) { first_sized.emplace(k, (int)i); last_sized[k] = (int)i; }
        }
    }
};

/* ---------------------------------------------------------------------------------------------------------------- */
/* tag trees                                                                                                        */
struct BKey {
    const Map *m; uint32_t ptr, cnt, es;
    bool operator<(const BKey &o) const {
        if (m != o.m) return m < o.m;
        if (ptr != o.ptr) return ptr < o.ptr;
        if (cnt != o.cnt) return cnt < o.cnt;
        return es < o.es;
    }
};
struct Node;
typedef std::shared_ptr<Node> NodeP;
typedef std::vector<NodeP> List;
struct Node {
    Bytes data;
    std::map<uint32_t, List> blocks;
    std::map<uint32_t, Bytes> datas;
    std::map<uint32_t, BKey> bkey;
};
static NodeP deep_copy(const NodeP &n, bool strip)
{
    auto x = std::make_shared<Node>();
    x->data = n->data; x->datas = n->datas;
    if (!strip) x->bkey = n->bkey;
    for (auto &kv : n->blocks) {
        List &l = x->blocks[kv.first];
        for (auto &e : kv.second) l.push_back(deep_copy(e, strip));
    }
    return x;
}

static NodeP read(const Map &m, int64_t addr, uint32_t size, Fields fl)
{
    int64_t o = m.off(addr);
    if (o < 0 || (uint64_t)o + size > m.size) throw Bad("struct out of map " + hex((uint32_t)addr));
    auto n = std::make_shared<Node>();
    n->data.assign(m.d + o, m.d + o + size);
    for (int i = 0; i < fl.n; i++) {
        const H2vField &f = fl.p[i];
        if (f.type == T_DATA) {
            uint32_t sz = r32(&n->data[f.off]), ptr = r32(&n->data[f.off + 4]);
            if (sz) {
                if (sz > 0x4000000) throw Bad(std::string(path_of(f)) + " dataref size");
                int64_t dof = m.off(ptr);
                if (dof < 0 || (uint64_t)dof + sz > m.size) throw Bad(std::string(path_of(f)) + " dataref out of map");
                n->datas[f.off].assign(m.d + dof, m.d + dof + sz);
            }
            continue;
        }
        if (f.type != T_BLOCK) continue;
        uint32_t cnt = r32(&n->data[f.off]), ptr = r32(&n->data[f.off + 4]);
        if (!cnt) continue;
        if (cnt > 200000) throw Bad(std::string(path_of(f)) + " count");
        n->bkey[f.off] = BKey{ &m, ptr, cnt, f.esize };
        List &l = n->blocks[f.off];
        for (uint32_t k = 0; k < cnt; k++) l.push_back(read(m, (int64_t)ptr + (int64_t)k * f.esize, f.esize, sub_of(f)));
    }
    return n;
}
static NodeP read_tag(const Map &m, const Tag &t)
{
    const Plugin &p = plugin(!m.vista, t.cls);
    return read(m, t.addr, p.size, p.fields);
}
template <class F> static void walk(const NodeP &node, Fields fl, F &&fn)
{
    for (int i = 0; i < fl.n; i++) {
        const H2vField &f = fl.p[i];
        if (f.type == T_BLOCK) {
            auto it = node->blocks.find(f.off);
            if (it != node->blocks.end()) for (auto &e : it->second) walk(e, sub_of(f), fn);
        } else fn(node, f);
    }
}
static std::vector<uint32_t> refs(const Map &m, const Tag &t)
{
    const Plugin &p = plugin(!m.vista, t.cls);
    NodeP node = read_tag(m, t);
    std::vector<uint32_t> out;
    walk(node, p.fields, [&](const NodeP &n, const H2vField &f) {
        if (f.type == T_TAGREF) {
            uint32_t dt = r32(&n->data[f.off + (f.nogroup ? 0 : 4)]);
            if (dt != 0xffffffff) out.push_back(dt);
        }
    });
    return out;
}

/* Vista tag trees -> the Xbox layout, by field names (convert.py) */
static const std::set<std::string> OVERRIDDEN = { "bitm", "shad", "spas", "vrtx", "scnr", "sbsp", "jmad", "hudg", "vehi", "skin", "wgit", "wigl", "DECR", "PRTM" };
static NodeP convert(const NodeP &v, Fields vf, Fields xf, uint32_t xsize)
{
    auto x = std::make_shared<Node>();
    x->data.assign(xsize, 0);
    std::unordered_map<std::string, const H2vField *> vk;
    for (int i = 0; i < vf.n; i++) vk[H2V_STR[vf.p[i].key]] = &vf.p[i];
    for (int i = 0; i < xf.n; i++) {
        const H2vField &X = xf.p[i];
        auto it = vk.find(H2V_STR[X.key]);
        if (it == vk.end()) continue;
        const H2vField &V = *it->second;
        if (X.type == T_BLOCK) {
            if (V.type != T_BLOCK) continue;
            auto b = v->blocks.find(V.off);
            if (b != v->blocks.end() && !b->second.empty()) {
                List &l = x->blocks[X.off];
                for (auto &e : b->second) l.push_back(convert(e, sub_of(V), sub_of(X), X.esize));
                auto k = v->bkey.find(V.off);
                if (k != v->bkey.end()) x->bkey[X.off] = k->second;
                w32(&x->data[X.off], (uint32_t)b->second.size());
            }
            continue;
        }
        if (X.type == T_DATA) {
            auto d = v->datas.find(V.off);
            if (d != v->datas.end()) x->datas[X.off] = d->second;
            w32(&x->data[X.off], d != v->datas.end() ? (uint32_t)d->second.size() : 0);
            continue;
        }
        uint32_t n = std::min(X.size, V.size);
        if (n && V.off + n <= v->data.size() && X.off + n <= x->data.size()) memcpy(&x->data[X.off], &v->data[V.off], n);
    }
    return x;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* the pool: the Xbox game's maps                                                                                   */
static const char *const XBOX_MAPS[] = {
    "00a_introduction.map", "01a_tutorial.map", "01b_spacestation.map", "03a_oldmombasa.map", "03b_newmombasa.map",
    "04a_gasgiant.map", "04b_floodlab.map", "05a_deltaapproach.map", "05b_deltatowers.map", "06a_sentinelwalls.map",
    "06b_floodzone.map", "07a_highcharity.map", "07b_forerunnership.map", "08a_deltacliffs.map", "08b_deltacontrol.map",
    "ascension.map", "beavercreek.map", "burial_mounds.map", "coagulation.map", "colossus.map", "cyclotron.map",
    "foundation.map", "headlong.map", "lockout.map", "mainmenu.map", "midship.map", "shared.map",
    "single_player_shared.map", "waterworks.map", "zanzibar.map",
};
struct XboxGame {
    std::vector<std::unique_ptr<Mapped>> files;
    std::map<std::string, std::unique_ptr<Map>> maps;
    std::map<std::string, View> raw;
    void open(const fs::path &dir) {
        for (const char *nm : XBOX_MAPS) {
            auto f = std::make_unique<Mapped>();
            fs::path p = dir / nm;
            std::error_code ec;
            if (!fs::exists(p, ec))      /* a game from another region's disc keeps its campaign maps in Voices/<Language> */
                for (const char *lang : { "Spanish", "German" }) {
                    fs::path v = fs::absolute(dir, ec) / ".." / ".." / "Voices" / lang / nm;
                    if (fs::exists(v, ec)) { p = v; break; }
                }
            if (!f->open(p) || !f->n) throw Fatal(3, std::string("the game's ") + nm + " is missing (" + p.string() + ")");
            raw[nm] = View{ f->p, f->n };
            maps[nm] = std::make_unique<Map>(std::string("X/") + nm, View{ f->p, f->n });
            files.push_back(std::move(f));
        }
    }
};

struct Pool {
    XboxGame &g;
    std::vector<std::string> order;
    std::unordered_map<std::string, std::string> where;
    std::unordered_map<std::string, std::string> tails;
    Pool(XboxGame &game, const std::string &base) : g(game) {
        order.push_back(base);
        std::vector<std::string> rest;
        for (const char *nm : XBOX_MAPS) if (base != nm) rest.push_back(nm);
        std::sort(rest.begin(), rest.end());
        order.insert(order.end(), rest.begin(), rest.end());
        for (auto &n : order)
            for (auto &t : get(n).tags)
                if (t.size || t.cls == "sbsp" || t.cls == "ltmp") where.emplace(key_str(t.cls, t.name), n);
        for (auto &t : get(base).tags)
            if (t.cls == "snd!" && t.size) tails[tail3(t.name)] = t.name;
    }
    static std::string tail3(const std::string &name) {      /* the last 3 parts of a tag path */
        std::vector<std::string> parts; size_t s = 0;
        for (;;) {
            size_t b = name.find('\\', s);
            parts.push_back(name.substr(s, b == std::string::npos ? std::string::npos : b - s));
            if (b == std::string::npos) break;
            s = b + 1;
        }
        std::string out;
        for (size_t i = parts.size() > 3 ? parts.size() - 3 : 0; i < parts.size(); i++) { if (!out.empty() || i > (parts.size() > 3 ? parts.size() - 3 : 0)) out += '\\'; out += parts[i]; }
        return out;
    }
    Map &get(const std::string &n) { return *g.maps.at(n); }
};

/* ---------------------------------------------------------------------------------------------------------------- */
/* the builder                                                                                                      */
struct Key { std::string cls, name; };
struct GNode { Key key; std::string src; Map *map; const Tag *tag; };   /* src: "vista" or the Xbox map's name */

static const std::map<std::string, std::string> SUBST = {
    { "stem|shaders\\shader_templates\\opaque\\tex_bump_no_alpha", "shaders\\shader_templates\\opaque\\tex_bump" },
    { "stem|shaders\\shader_templates\\opaque\\tex_bump_illum_no_specular", "shaders\\shader_templates\\opaque\\tex_bump_illum" },
    { "stem|shaders\\shader_templates\\transparent\\sky_one_add_illum_detail", "shaders\\shader_templates\\transparent\\one_add_illum_detail" },
};
static Key subst(const Key &k)
{
    auto it = SUBST.find(key_str(k.cls, k.name));
    return it == SUBST.end() ? k : Key{ k.cls, it->second };
}

static const uint32_t VBASE = 0x80061000;
struct Out {
    Bytes b;
    uint32_t pad(uint32_t a = 0x200) { b.resize(align(b.size(), a), 0); return (uint32_t)b.size(); }
    uint32_t add(const uint8_t *p, size_t n, uint32_t a = 0x200) { uint32_t o = pad(a); b.insert(b.end(), p, p + n); return o; }
    uint32_t add(const Bytes &d, uint32_t a = 0x200) { return add(d.data(), d.size(), a); }
};

struct TagOut { std::string cls, name; uint32_t datum; NodeP node; const GNode *n; Fields fields; uint32_t size; };

static const uint32_t MAP_VERSION = 2;      /* 2: simulation table in order */
struct Builder {
    XboxGame &X;
    Map &V, &VS;
    std::map<std::string, View> &vraw;      /* the Vista disc's mainmenu.map / shared.map */
    std::string base_name;
    Pool pool;
    Map &base;
    std::vector<std::unique_ptr<GNode>> nodes_store;
    std::vector<GNode *> order;
    std::unordered_map<std::string, int> idx;         /* key -> new index */
    std::vector<std::string> strings;
    std::unordered_map<std::string, uint32_t> string_at;
    std::map<const Map *, std::vector<std::string>> strcache;
    Out out;
    Bytes lowdetail; uint32_t lowdetail_n;
    std::map<std::tuple<const Map *, uint32_t, int64_t>, uint32_t> raw_memo;
    std::map<std::string, uint64_t> stats;

    Builder(XboxGame &x, Map &v, Map &vs, std::map<std::string, View> &vr, const std::string &base_)
        : X(x), V(v), VS(vs), vraw(vr), base_name(base_), pool(x, base_), base(pool.get(base_)) {
        resolve();
        for (auto *n : order)
            if (n->src == "vista" && (n->key.cls == "stem" || n->key.cls == "spas" || n->key.cls == "pixl" || n->key.cls == "vrtx"))
                throw Fatal(4, "PC shader code would go into the map: " + n->key.name);
        for (size_t i = 0; i < order.size(); i++) idx[key_str(order[i]->key.cls, order[i]->key.name)] = (int)i;
        for (auto &a : aliases) { auto it = idx.find(a.second); if (it != idx.end()) idx[a.first] = it->second; }
        strings = strings_of(base);
        for (size_t i = 0; i < strings.size(); i++) string_at[strings[i]] = (uint32_t)i;
        out.b.assign(base.d, base.d + 0x800);
        uint32_t lo = base.w(0x158), lsz = base.w(0x15c);
        lowdetail.assign(base.d + lo, base.d + lo + lsz); lowdetail_n = base.w(0x154);
    }

    /* ---- stage A: which tags, from where (graph.py) */
    std::unordered_map<std::string, std::string> aliases;
    void resolve() {
        std::unordered_map<std::string, bool> have;
        auto want = [&](Key key, auto &self) -> void {
            key = subst(key);
            std::string ks = key_str(key.cls, key.name);
            if (have.count(ks)) return;
            if (key.cls == "snd!" && !pool.where.count(ks)) {
                auto t = pool.tails.find(Pool::tail3(key.name));
                if (t != pool.tails.end()) {
                    have[ks] = true; aliases[ks] = key_str("snd!", t->second);
                    self(Key{ "snd!", t->second }, self);
                    return;
                }
            }
            auto n = std::make_unique<GNode>();
            n->key = key;
            if (key.cls == "scnr" || key.cls == "sbsp" || key.cls == "ltmp" || !pool.where.count(ks)) {
                auto a = V.first_sized.find(ks);
                if (a != V.first_sized.end()) { n->src = "vista"; n->map = &V; n->tag = &V.tags[a->second]; }
                else {
                    auto b = VS.last_sized.find(ks);
                    if (b == VS.last_sized.end()) { stats["missing " + key.cls]++; return; }
                    n->src = "vista"; n->map = &VS; n->tag = &VS.tags[b->second];
                }
            } else {
                std::string mn = pool.where[ks];
                Map &m = pool.get(mn);
                n->src = mn; n->map = &m; n->tag = &m.tags[m.first_any.at(ks)];
            }
            have[ks] = true;
            order.push_back(n.get()); nodes_store.push_back(std::move(n));
        };
        want(Key{ "scnr", V.tags[0].name }, want);
        want(Key{ "matg", "globals\\globals" }, want);
        for (size_t i = 0; i < order.size(); i++) {
            GNode *n = order[i];
            if (!n->tag->size) continue;
            std::vector<uint32_t> rs;
            try { rs = refs(*n->map, *n->tag); }
            catch (Bad &e) { printf("  read failed %s %s: %s\n", n->key.cls.c_str(), n->key.name.c_str(), e.what()); continue; }
            for (uint32_t dt : rs) {
                uint32_t k = dt & 0xffff;
                if (k >= n->map->tags.size()) continue;
                const Tag &t = n->map->tags[k];
                want(Key{ t.cls, t.name }, want);
            }
        }
    }

    /* ---- numbering */
    static uint32_t datum(uint32_t i) { return (((0xE174 + i) & 0xffff) << 16) | i; }
    const std::vector<std::string> &strings_of(const Map &m) {
        auto it = strcache.find(&m);
        if (it != strcache.end()) return it->second;
        std::vector<std::string> &L = strcache[&m];
        uint32_t c = m.w(m.vista ? 0x170 : 0x164), ix = m.w(m.vista ? 0x178 : 0x16c), tb = m.w(m.vista ? 0x17c : 0x170);
        for (uint32_t i = 0; i < c; i++) {
            const char *s = (const char *)m.d + tb + m.w(ix + 4ull * i);
            L.push_back(std::string(s, strnlen(s, (size_t)(m.size - (s - (const char *)m.d)))));
        }
        return L;
    }
    uint32_t string_id(const std::string &text) {
        auto it = string_at.find(text);
        uint32_t i;
        if (it == string_at.end()) { i = (uint32_t)strings.size(); string_at[text] = i; strings.push_back(text); }
        else i = it->second;
        return ((uint32_t)text.size() << 24) | i;
    }
    bool key_of(const Map &m, uint32_t dt, Key &k) {
        if (dt == 0xffffffff) return false;
        uint32_t i = dt & 0xffff;
        if (i >= m.tags.size()) return false;
        k = subst(Key{ m.tags[i].cls, m.tags[i].name });
        return true;
    }
    uint32_t new_datum(const Map &m, uint32_t dt) {
        Key k;
        if (!key_of(m, dt, k)) return 0xffffffff;
        auto it = idx.find(key_str(k.cls, k.name));
        if (it == idx.end()) { stats["ref dropped " + k.cls]++; return 0xffffffff; }
        return datum((uint32_t)it->second);
    }
    void remap(const Map &m, const NodeP &node, Fields fl) {
        const std::vector<std::string> &S = strings_of(m);
        walk(node, fl, [&](const NodeP &n, const H2vField &f) {
            if (f.type == T_TAGREF) {
                uint8_t *p = &n->data[f.off + (f.nogroup ? 0 : 4)];
                uint32_t dt = r32(p);
                if (dt != 0xffffffff) w32(p, new_datum(m, dt));
            } else if (f.type == T_STRINGID) {
                uint8_t *p = &n->data[f.off];
                uint32_t v = r32(p);
                if (v) { uint32_t i = v & 0xffffff; w32(p, i < S.size() ? string_id(S[i]) : 0); }
            }
        });
    }

    /* The object types a network game names by number (Simulation Definition Table). The host finds a type in it with a
     * binary search on the tag's id, so it must be in id order, as in every shipped map; the ids are new here. Out of
     * order, the types it misses are sent as "none" and no other machine can join the match. */
    static void sort_simulation_table(const NodeP &scnr) {
        auto it = scnr->blocks.find(0x3D8);
        if (it != scnr->blocks.end())
            std::stable_sort(it->second.begin(), it->second.end(),
                             [](const NodeP &a, const NodeP &b) { return s32(a->data.data()) < s32(b->data.data()); });
    }

    /* ---- raw data */
    View vista_file(const GNode &n, uint32_t loc) {
        if (loc == 0) return View{ n.map->d, n.map->size };
        const char *nm = loc == 1 ? "mainmenu.map" : loc == 2 ? "shared.map" : "single_player_shared.map";
        auto it = vraw.find(nm);
        if (it == vraw.end()) throw Fatal(3, std::string("the Vista disc's ") + nm + " is needed");
        return it->second;
    }
    uint32_t add_lowdetail(const uint8_t *p, size_t n) {
        uint32_t o = (uint32_t)lowdetail.size();
        lowdetail.insert(lowdetail.end(), p, p + n);
        lowdetail.resize(align(lowdetail.size(), 0x80), 0); lowdetail_n++;
        return o;
    }
    uint32_t xbox_copy(const Map &m, uint32_t off, int64_t size, uint32_t a = 0x200) {
        if (off == 0xffffffff || size <= 0) return off;
        auto mk = std::make_tuple(&m, off, size);
        auto it = raw_memo.find(mk);
        if (it != raw_memo.end()) return it->second;
        uint32_t loc = off >> 30, o = off & 0x3fffffff, r;
        if (loc == 1 || loc == 2) r = off;
        else if (loc) {
            View s = X.raw.at("single_player_shared.map");
            if ((uint64_t)o + size > s.n) throw Bad("raw out of single_player_shared");
            r = out.add(s.d + o, (size_t)size, a); stats["raw copied from sp shared"] += size;
        } else {
            if ((uint64_t)off + size > m.size) throw Bad("raw out of map");
            r = out.add(m.d + off, (size_t)size, a); stats["raw copied bytes"] += size;
        }
        raw_memo[mk] = r;
        return r;
    }
    void xbox_raw(const GNode &n, const NodeP &node, const Plugin &px) {
        const Map &m = *n.map; const std::string &cls = n.key.cls;
        if (cls == "bitm") {
            for (auto &e : node->blocks[0x44]) {
                for (int i = 0; i < 6; i++) {
                    uint8_t *p = &e->data[0x1c + 4 * i];
                    w32(p, xbox_copy(m, r32(p), s32(&e->data[0x34 + 4 * i])));
                }
                uint32_t lo = r32(&e->data[0x60]); int32_t ls = s32(&e->data[0x64]);
                if (ls > 0 && lo != 0xffffffff) {
                    uint64_t b0 = m.w(0x158);
                    w32(&e->data[0x60], add_lowdetail(m.d + b0 + lo, ls));
                }
            }
            if (node->blocks[0x44].empty()) node->blocks.erase(0x44);
            return;
        }
        if (cls == "ugh!") {
            auto it = node->blocks.find(0x40);
            if (it != node->blocks.end())
                for (auto &e : it->second) w32(&e->data[0], xbox_copy(m, r32(&e->data[0]), r32(&e->data[4]) & 0x3fffff));   /* 0x200 like all raw: the engine reads sound in 512-byte steps (4-byte starts played as loud crackle) */
        }
        if (cls == "matg") {
            for (uint32_t b0 = 0x188; b0 < 0x284; b0 += 0x1c) {
                uint8_t *p = &node->data[b0 + 8];
                uint32_t num = r32(p), dsz = r32(p + 4), rco = r32(p + 8), dco = r32(p + 12);
                if (num) w32(&node->data[b0 + 0x10], xbox_copy(m, rco, (int64_t)num * 8));
                if (dsz) w32(&node->data[b0 + 0x14], xbox_copy(m, dco, dsz));
            }
        }
        if (cls == "jmad") {
            auto it = node->blocks.find(0xAC);
            if (it != node->blocks.end())
                for (auto &e : it->second) w32(&e->data[8], xbox_copy(m, r32(&e->data[8]), s32(&e->data[4])));
            return;
        }
        walk(node, px.fields, [&](const NodeP &nd, const H2vField &f) {
            if (ends_with(path_of(f), "Resource Block Offset"))
                w32(&nd->data[f.off], xbox_copy(m, r32(&nd->data[f.off]), s32(&nd->data[f.off + 4])));
        });
    }

    /* ---- Vista bitmaps (rawconv.py) */
    struct LmGroups { std::map<int, int> page_pal; std::vector<std::vector<uint32_t>> pals; std::set<std::string> names; };
    std::map<const Map *, LmGroups> lm_cache;
    const LmGroups &lm_groups(const Map &m) {
        auto it = lm_cache.find(&m);
        if (it != lm_cache.end()) return it->second;
        LmGroups G;
        for (auto &t : m.tags) {
            if (t.cls != "ltmp" || !t.size) continue;
            NodeP n = read_tag(m, t);
            auto gi = n->blocks.find(0x80);
            if (gi == n->blocks.end()) continue;
            for (auto &g : gi->second) {
                G.pals.clear();
                auto pi = g->blocks.find(0x8);
                if (pi != g->blocks.end())
                    for (auto &p : pi->second) {
                        std::vector<uint32_t> v(p->data.size() / 4);
                        for (size_t k = 0; k < v.size(); k++) v[k] = r32(&p->data[4 * k]);
                        G.pals.push_back(v);
                    }
                uint32_t dt = r32(&g->data[0x1c]);
                if (dt != 0xffffffff && (dt & 0xffff) < m.tags.size()) G.names.insert(m.tags[dt & 0xffff].name);
                for (uint32_t o : { 0x28u, 0x48u }) {
                    auto ei = g->blocks.find(o);
                    if (ei == g->blocks.end()) continue;
                    for (auto &e : ei->second) {
                        int bi = s16(&e->data[0]), pal = e->data[2];
                        if (bi >= 0) G.page_pal.emplace(bi, pal);
                    }
                }
            }
        }
        return lm_cache[&m] = G;
    }
    static int dxt_size(int fmt) { return fmt == 14 ? 8 : (fmt == 15 || fmt == 16) ? 16 : 0; }
    static int bpp(int fmt) {
        switch (fmt) {
        case 0: case 1: case 2: case 17: case 18: return 1;
        case 3: case 6: case 8: case 9: case 22: case 23: return 2;
        case 10: case 11: return 4;
        }
        throw Fatal(4, "bitmap format " + std::to_string(fmt));
    }
    static uint64_t level_size(int fmt, int w, int h, int d = 1) {
        if (dxt_size(fmt)) return (uint64_t)std::max(1, (w + 3) / 4) * std::max(1, (h + 3) / 4) * dxt_size(fmt) * d;
        return (uint64_t)w * h * d * bpp(fmt);
    }
    static bool pow2(int v) { return v > 0 && !(v & (v - 1)); }
    static int bit_length(uint32_t v) { int n = 0; while (v) { n++; v >>= 1; } return n; }
    static std::vector<uint32_t> swizzle_index(int w, int h) {
        std::vector<uint32_t> ox(w, 0), oy(h, 0);
        int bit = 0, xb = 0, yb = 0, ww = w, hh = h;
        while (ww > 1 || hh > 1) {
            if (ww > 1) { for (int x = 0; x < w; x++) ox[x] |= ((x >> xb) & 1u) << bit; bit++; xb++; ww >>= 1; }
            if (hh > 1) { for (int y = 0; y < h; y++) oy[y] |= ((y >> yb) & 1u) << bit; bit++; yb++; hh >>= 1; }
        }
        std::vector<uint32_t> idx((size_t)w * h);
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) idx[(size_t)y * w + x] = oy[y] | ox[x];
        return idx;
    }
    static Bytes swizzle(const uint8_t *data, size_t len, int w, int h, int bpp_) {
        if (len < (size_t)w * h * bpp_) throw Fatal(4, "bitmap level too short");
        Bytes out((size_t)w * h * bpp_);
        auto idx = swizzle_index(w, h);
        for (size_t i = 0; i < idx.size(); i++) memcpy(&out[(size_t)idx[i] * bpp_], data + i * bpp_, bpp_);
        return out;
    }
    static Bytes dxt1_flat(const std::vector<uint8_t> &rgba, int w, int h) {
        Bytes out;
        for (int by = 0; by < std::max(h, 4); by += 4)
            for (int bx = 0; bx < std::max(w, 4); bx += 4) {
                int64_t s[3] = { 0, 0, 0 }; int n = 0;
                for (int y = by; y < std::min(by + 4, h); y++)
                    for (int x = bx; x < std::min(bx + 4, w); x++, n++)
                        for (int c = 0; c < 3; c++) s[c] += rgba[((size_t)y * w + x) * 4 + c];
                int r = (int)(s[0] / n), g = (int)(s[1] / n), b = (int)(s[2] / n);
                uint32_t c = (uint32_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
                put16(out, c); put16(out, c); put32(out, 0);
            }
        return out;
    }
    static std::vector<uint8_t> box_resize(const uint8_t *img, int w, int h, int lw, int lh) {   /* img: RGBA rows */
        std::vector<uint8_t> out((size_t)lw * lh * 4);
        for (int y = 0; y < lh; y++) {
            int y0 = (int)((int64_t)y * h / lh), y1 = std::max(y0 + 1, (int)((int64_t)(y + 1) * h / lh));
            for (int x = 0; x < lw; x++) {
                int x0 = (int)((int64_t)x * w / lw), x1 = std::max(x0 + 1, (int)((int64_t)(x + 1) * w / lw));
                int64_t s[4] = { 0, 0, 0, 0 }, n = 0;
                for (int yy = y0; yy < y1; yy++) for (int xx = x0; xx < x1; xx++, n++)
                    for (int c = 0; c < 4; c++) s[c] += img[((size_t)yy * w + xx) * 4 + c];
                for (int c = 0; c < 4; c++) out[((size_t)y * lw + x) * 4 + c] = (uint8_t)(s[c] / n);
            }
        }
        return out;
    }
    void lightmap_page(const GNode &n, const NodeP &e, int page, const Bytes &raw, int w, int h) {
        const LmGroups &G = lm_groups(*n.map);
        auto pp = G.page_pal.find(page);
        int pi = pp == G.page_pal.end() ? -1 : pp->second;
        if (pi < 0 || pi >= (int)G.pals.size()) { stats["lightmap page without palette"]++; pi = 0; }
        if (G.pals.empty()) throw Fatal(4, "lightmap without palettes");
        const std::vector<uint32_t> &pal = G.pals[pi];
        size_t np_ = (size_t)w * h;
        if (raw.size() < np_ * 4) throw Fatal(4, "lightmap page too short");
        Bytes idx(np_);
        std::unordered_map<uint32_t, uint8_t> memo;
        for (size_t i = 0; i < np_; i++) {
            uint32_t px = r32(&raw[4 * i]), rgb = px & 0xffffff;
            auto it = memo.find(rgb);
            if (it != memo.end()) { idx[i] = it->second; continue; }
            int r = (px >> 16) & 255, g = (px >> 8) & 255, b = px & 255;
            int64_t best = -1; int bi = 0;
            for (size_t k = 0; k < pal.size(); k++) {
                int dr = r - (int)((pal[k] >> 16) & 255), dg = g - (int)((pal[k] >> 8) & 255), db = b - (int)(pal[k] & 255);
                int64_t d = (int64_t)dr * dr + (int64_t)dg * dg + (int64_t)db * db;
                if (best < 0 || d < best) { best = d; bi = (int)k; }
            }
            memo[rgb] = idx[i] = (uint8_t)bi;
        }
        Bytes data = pow2(w) && pow2(h) ? swizzle(idx.data(), idx.size(), w, h, 1) : idx;
        data.resize(align(data.size(), 0x80), 0);
        uint32_t nw = out.add(data);
        stats["lightmap pages to P8"]++;
        w32(&e->data[0x1c], nw); for (int i = 1; i < 6; i++) w32(&e->data[0x1c + 4 * i], 0xffffffff);
        w32(&e->data[0x34], (uint32_t)data.size()); for (int i = 1; i < 6; i++) w32(&e->data[0x34 + 4 * i], 0);
        w16(&e->data[0xc], 18); w16(&e->data[0xe], 0x1209);
        w16(&e->data[0x14], 0);
        e->data[0x16] = 3;
        int lw = std::max(4, w / 64), lh = std::max(4, h / 64);
        std::vector<uint8_t> rgba(np_ * 4);
        for (size_t i = 0; i < np_; i++) {
            rgba[4 * i] = raw[4 * i + 2]; rgba[4 * i + 1] = raw[4 * i + 1]; rgba[4 * i + 2] = raw[4 * i]; rgba[4 * i + 3] = raw[4 * i + 3];
        }
        auto small = box_resize(rgba.data(), w, h, lw, lh);
        Bytes ld = dxt1_flat(small, lw, lh);
        w32(&e->data[0x60], add_lowdetail(ld.data(), ld.size())); w32(&e->data[0x64], (uint32_t)ld.size());
        w16(&e->data[0x68], 14); w16(&e->data[0x6a], (uint32_t)lw); w16(&e->data[0x6c], (uint32_t)lh); w16(&e->data[0x6e], 1);
        /* +0x58: the mip level the low-detail picture stands for. The texture cache streams the real pixels in only
           while it is above +0x16 x 0.01 (+ bias); left 0, the engine draws the low-detail picture for good */
        int r = std::max(w, h) / std::max(lw, lh), l = 0; while (r > 1) { r >>= 1; l++; }
        wf32(&e->data[0x58], (float)l);
    }
    void vista_bitmap(const GNode &n, const NodeP &e, int page) {
        int w = s16(&e->data[4]), h = s16(&e->data[6]), depth = (int8_t)e->data[8];
        int typ = r16(&e->data[0xa]), fmt = r16(&e->data[0xc]);
        int mips = s16(&e->data[0x14]);
        uint32_t off = r32(&e->data[0x1c]); int32_t csize = s32(&e->data[0x34]);
        depth = std::max(1, depth);
        if (off == 0xffffffff || csize <= 0) { stats["bitmap without pixels"]++; return; }
        View src = vista_file(n, off >> 30);
        uint32_t o = off & 0x3fffffff;
        if ((uint64_t)o + csize > src.n) throw Fatal(4, "bitmap pixels out of the Vista file");
        Bytes raw = inflate(src.d + o, (size_t)csize);
        if ((fmt == 10 || fmt == 11) && typ == 0 && lm_groups(*n.map).names.count(n.key.name))
            return lightmap_page(n, e, page, raw, w, h);
        int faces = typ == 2 ? 6 : 1;
        bool linear = !(pow2(w) && pow2(h));
        std::vector<std::vector<std::pair<size_t, size_t>>> per_face;   /* (offset, length) in raw */
        size_t p = 0;
        for (int f = 0; f < faces; f++) {
            std::vector<std::pair<size_t, size_t>> lv;
            int ww = w, hh = h, dd = depth;
            for (int i = 0; i <= mips; i++) {
                uint64_t sz = level_size(fmt, ww, hh, dd);
                size_t a = std::min(p, raw.size()), b = (size_t)std::min<uint64_t>(p + sz, raw.size());
                lv.push_back({ a, b - a }); p += (size_t)sz;
                ww = std::max(1, ww / 2); hh = std::max(1, hh / 2); dd = std::max(1, dd / 2);
            }
            per_face.push_back(lv);
        }
        if (p != raw.size()) stats["bitmap size mismatch"]++;
        int xmips = linear ? mips : bit_length((uint32_t)std::max(std::max(w, h), depth)) - 1;
        Bytes ob;
        for (auto &lv : per_face) {
            int ww = w, hh = h, dd = depth;
            for (int i = 0; i <= xmips; i++) {
                uint64_t sz = level_size(fmt, ww, hh, dd);
                Bytes data;
                if (i < (int)lv.size()) data.assign(raw.begin() + lv[i].first, raw.begin() + lv[i].first + lv[i].second);
                else {
                    auto &last = lv.back();
                    size_t unit = dxt_size(fmt) ? dxt_size(fmt) : bpp(fmt);
                    size_t take = std::min(unit, last.second);
                    for (uint64_t k = 0; k < sz / unit + 1 && data.size() < sz; k++)
                        data.insert(data.end(), raw.begin() + last.first, raw.begin() + last.first + take);
                    if (data.size() > sz) data.resize((size_t)sz);
                }
                if (!dxt_size(fmt) && !linear && dd == 1) data = swizzle(data.data(), data.size(), ww, hh, bpp(fmt));
                if (!dxt_size(fmt) && linear && dd == 1) {   /* NV2A linear rows: 64-byte pitch (stock map shots) */
                    size_t rb = (size_t)ww * bpp(fmt), pitch = align(rb, 64);
                    if (pitch != rb) {
                        Bytes pd(pitch * (size_t)hh, 0);
                        for (int r = 0; r < hh; r++)
                            if ((size_t)r * rb < data.size())
                                memcpy(&pd[(size_t)r * pitch], &data[(size_t)r * rb], std::min(rb, data.size() - (size_t)r * rb));
                        data.swap(pd);
                    }
                }
                ob.insert(ob.end(), data.begin(), data.end());
                ww = std::max(1, ww / 2); hh = std::max(1, hh / 2); dd = std::max(1, dd / 2);
            }
            ob.resize(align(ob.size(), 0x80), 0);
        }
        uint32_t nw = out.add(ob);
        stats["bitmap bytes"] += ob.size();
        w32(&e->data[0x1c], nw); for (int i = 1; i < 6; i++) w32(&e->data[0x1c + 4 * i], 0xffffffff);
        w32(&e->data[0x34], (uint32_t)ob.size()); for (int i = 1; i < 6; i++) w32(&e->data[0x34 + 4 * i], 0);
        w16(&e->data[0x14], (uint32_t)xmips);
        e->data[0x16] = 11;   /* nonzero on every in-map texture of the stock maps (see +0x58 below); 11 is the most common */
        w16(&e->data[0xe], linear ? 0x290 : dxt_size(fmt) ? 0x203 : 0x1209);
        if (linear) {   /* stock linear textures (menu map shots): no low-detail picture, +0x58 = 0 */
            memset(&e->data[0x60], 0, 16);
            wf32(&e->data[0x58], 0.0f);
            return;
        }
        int lvl = 0, ww = w, hh = h; uint64_t lo = 0;
        while (std::max(ww, hh) > 8 && lvl < xmips) {
            int dl = depth >> lvl; if (!dl) dl = 1;
            lo += level_size(fmt, ww, hh, dl); ww = std::max(1, ww / 2); hh = std::max(1, hh / 2); lvl++;
        }
        uint64_t lsz = level_size(fmt, ww, hh);
        size_t a = (size_t)std::min<uint64_t>(lo, ob.size()), b = (size_t)std::min<uint64_t>(lo + lsz, ob.size());
        w32(&e->data[0x60], add_lowdetail(ob.data() + a, b - a)); w32(&e->data[0x64], (uint32_t)lsz);
        w16(&e->data[0x68], (uint32_t)fmt); w16(&e->data[0x6a], (uint32_t)ww); w16(&e->data[0x6c], (uint32_t)hh); w16(&e->data[0x6e], 1);
        wf32(&e->data[0x58], (float)lvl);   /* the low-detail picture's mip level (see lightmap_page) */
    }

    /* ---- Vista geometry (geomconv.py) */
    static uint32_t dec3n1(float x, float y, float z) {
        auto q = [](float v, float s) -> int64_t {
            if (std::isnan(v)) return INT64_MIN;
            v = std::min(std::max(v, -1.0f), 1.0f);
            return (int64_t)std::nearbyint(v * s);
        };
        return (uint32_t)((q(x, 1023.0f) & 0x7ff) | ((q(y, 1023.0f) & 0x7ff) << 11) | ((q(z, 511.0f) & 0x3ff) << 22));
    }
    static Bytes dec3n(const uint8_t *p, size_t nfloat) {
        Bytes o;
        for (size_t i = 0; i + 3 <= nfloat; i += 3) put32(o, dec3n1(fl(p + 4 * i), fl(p + 4 * i + 4), fl(p + 4 * i + 8)));
        return o;
    }
    static float fl(const uint8_t *p) { uint32_t v = r32(p); float f; memcpy(&f, &v, 4); return f; }
    static int16_t q16(float v, bool trunc) {
        float t = v * 32767.0f;
        t = trunc ? std::trunc(t) : std::floor(t);
        if (std::isnan(t)) return 0;
        t = std::min(std::max(t, -32768.0f), 32767.0f);
        return (int16_t)t;
    }
    struct VB { int type, stride; Bytes data; };
    static VB conv_vb(int vt, const Bytes &d, bool model) {
        size_t nf = d.size() / 4;
        auto i16s = [&](bool trunc) { Bytes o; for (size_t i = 0; i < nf; i++) put16(o, (uint16_t)q16(fl(&d[4 * i]), trunc)); return o; };
        if (vt == 0x01) return model ? VB{ 0x02, 6, i16s(false) } : VB{ 0x01, 12, d };
        if (vt == 0x02 && model) {
            Bytes o;
            for (size_t v = 0; v + 16 <= d.size(); v += 16) {
                for (int k = 0; k < 3; k++) put16(o, (uint16_t)q16(fl(&d[v + 4 * k]), false));
                o.push_back(d[v + 12]); o.push_back(d[v + 13]);
            }
            return VB{ 0x04, 8, o };
        }
        if (vt == 0x17) return model ? VB{ 0x19, 4, i16s(false) } : VB{ 0x18, 8, d };
        if (vt == 0x19) return VB{ 0x1b, 12, dec3n(d.data(), nf) };
        if (vt == 0x1d) return VB{ 0x1f, 4, i16s(true) };
        if (vt == 0x2f) return VB{ 0x30, 4, dec3n(d.data(), nf) };
        if (vt == 0x35 && d.size() % 48 == 0) {
            Bytes o;
            for (size_t v = 0; v < d.size(); v += 48) {
                const uint8_t *a = &d[v];
                put(o, a, 12);
                put32(o, dec3n1(fl(a + 12), fl(a + 16), fl(a + 20)));
                put32(o, dec3n1(fl(a + 24), fl(a + 28), fl(a + 32)));
                put16(o, (uint16_t)q16(fl(a + 36), false)); put16(o, (uint16_t)q16(fl(a + 40), false));
                put(o, a + 44, 4);
            }
            return VB{ 0x37, 28, o };
        }
        if (vt == 0x33) {
            Bytes o;
            for (size_t v = 0; v + 32 <= d.size(); v += 32) {
                const uint8_t *a = &d[v];
                put(o, a, 12);
                put16(o, (uint16_t)q16(fl(a + 12), false)); put16(o, (uint16_t)q16(fl(a + 16), false));
                put(o, a + 28, 4);
            }
            return VB{ 0x35, 20, o };
        }
        throw Fatal(4, "vertex type " + hex((uint32_t)vt));
    }
    struct Res { int typ, b1, loc, loc2, prm; int32_t size; uint32_t off; };
    static Bytes convert_block(const uint8_t *blk, size_t blen, uint32_t sec, std::vector<Res> &res, const std::string &path,
                               const std::string &cls, bool model, uint32_t &rdsz) {
        if (blen < 8 || memcmp(blk, "hklb", 4)) throw Fatal(4, "geometry block without blkh");
        size_t base = 4 + (size_t)sec + 4;
        if (base > blen) throw Fatal(4, "geometry block too short");
        Bytes head(blk, blk + base);
        std::vector<Bytes> datas;
        for (auto &r : res) {
            size_t a = std::min(base + r.off, blen), b = std::min<size_t>(base + r.off + (size_t)std::max(r.size, 0), blen);
            datas.push_back(Bytes(blk + a, blk + std::max(a, b)));
        }
        bool water = path.find("Water") != std::string::npos, decorator = path.find("Decorator") != std::string::npos;
        std::map<int, int> vtypes; int res_desc = -1;
        for (size_t k = 0; k < res.size(); k++) {
            auto &r = res[k];
            if ((r.typ == 0 && r.loc == 56 && r.prm == 32 && !water) || (r.typ == 0 && r.loc == 56 && water)) {
                for (size_t j = 0; j < datas[k].size() / 32; j++) vtypes[(int)j] = datas[k][32 * j];
                res_desc = (int)k; break;
            }
        }
        int bdesc = -1;
        if (cls == "ltmp") for (size_t k = 0; k < res.size(); k++) if (res[k].typ == 0 && res[k].loc == 0) { bdesc = (int)k; break; }
        std::map<int, int> btypes;
        if (bdesc >= 0) for (size_t j = 0; j < datas[bdesc].size() / 32; j++) btypes[(int)j] = datas[bdesc][32 * j];
        std::map<int, std::pair<int, int>> newdesc, newb;
        for (size_t k = 0; k < res.size(); k++) {
            int typ = res[k].typ, loc = res[k].loc, prm = res[k].prm;
            if (typ == 2 && loc == 56 && !water) {
                auto it = vtypes.find(prm);
                if (it == vtypes.end()) throw Fatal(4, "no descriptor for vertex buffer " + std::to_string(prm));
                VB v = conv_vb(it->second, datas[k], model); datas[k] = v.data; newdesc[prm] = { v.type, v.stride };
            } else if (typ == 2 && decorator) {
                size_t o = 8 + (size_t)loc;
                VB v = conv_vb(head.at(o), datas[k], false); datas[k] = v.data;
                head[o] = (uint8_t)v.type; head[o + 1] = (uint8_t)v.stride;
            } else if (typ == 2 && cls == "ltmp") {
                auto it = btypes.find(prm);
                int vt = it == btypes.end() ? -1 : it->second;
                if (vt == 0x2f) { datas[k] = dec3n(datas[k].data(), datas[k].size() / 4); newb[prm] = { 0x30, 4 }; }
                else if (vt == 0x2e) {
                    Bytes o; for (size_t i = 0; i + 4 <= datas[k].size(); i += 4) put(o, &datas[k][i], 3);
                    datas[k] = o; newb[prm] = { 0x2f, 3 };
                } else throw Fatal(4, "lightmap bucket vertex buffer " + std::to_string(prm));
            } else if (typ == 0 && loc == 32 && water) {
                const Bytes &d = datas[k];
                if (d.size() % 12) throw Fatal(4, "water indices not in triangle pairs");
                Bytes o;
                for (size_t i = 0; i < d.size(); i += 12) {
                    uint16_t t[6]; for (int j = 0; j < 6; j++) t[j] = r16(&d[i + 2 * j]);
                    if (t[3] != t[2] || t[4] != t[1]) throw Fatal(4, "water not in quads");
                    put16(o, t[0]); put16(o, t[1]); put16(o, t[5]); put16(o, t[2]);
                }
                datas[k] = o;
                w32(&head.at(8 + loc), (uint32_t)(o.size() / 2));
            }
        }
        if (res_desc >= 0 && !newdesc.empty())
            for (auto &kv : newdesc) { datas[res_desc].at(32 * kv.first) = (uint8_t)kv.second.first; datas[res_desc].at(32 * kv.first + 1) = (uint8_t)kv.second.second; }
        if (bdesc >= 0 && !newb.empty())
            for (auto &kv : newb) { datas[bdesc].at(32 * kv.first) = (uint8_t)kv.second.first; datas[bdesc].at(32 * kv.first + 1) = (uint8_t)kv.second.second; }
        Bytes area;
        std::vector<Res> nr;
        for (size_t k = 0; k < res.size(); k++) {
            if (res[k].typ == 1) area.resize(area.size() + ((16 - (base + area.size() + 4) % 16) % 16), 0);
            put(area, "crsr", 4);
            uint32_t off = (uint32_t)area.size();
            area.insert(area.end(), datas[k].begin(), datas[k].end());
            area.resize(align(area.size(), 4), 0);
            Res r = res[k]; r.size = (int32_t)datas[k].size(); r.off = off; nr.push_back(r);
        }
        Bytes tail;
        if (!res.empty()) {
            size_t at = std::min<size_t>(base + res.back().off + (size_t)std::max(res.back().size, 0), blen);
            while (at < blen && blk[at] == 0) at++;
            tail.assign(blk + at, blk + blen);
        } else tail.assign(blk + base, blk + blen);
        Bytes nw = head;
        nw.insert(nw.end(), area.begin(), area.end());
        nw.insert(nw.end(), tail.begin(), tail.end());
        int64_t overhead = (int64_t)blen - r32(blk + 4);
        rdsz = (uint32_t)((int64_t)nw.size() - overhead);
        w32(&nw[4], rdsz);
        res = nr;
        return nw;
    }
    void geom_convert(const GNode &n, const NodeP &node, const Plugin &px) {
        const std::string &cls = n.key.cls;
        bool model = false;
        if (cls == "mode")
            for (int i = 0; i < px.fields.n; i++)
                if (!strcmp(path_of(px.fields.p[i]), "/Compression Info")) {
                    auto it = node->blocks.find(px.fields.p[i].off);
                    if (it != node->blocks.end() && !it->second.empty()) {
                        const uint8_t *c = it->second[0]->data.data();
                        model = fl(c + 4) > fl(c) && fl(c + 12) > fl(c + 8) && fl(c + 20) > fl(c + 16);
                    }
                    break;
                }
        holders(n, node, px.fields, cls, model);
    }
    void holders(const GNode &n, const NodeP &node, Fields fl, const std::string &cls, bool model) {
        for (int i = 0; i < fl.n; i++) {
            const H2vField &f = fl.p[i];
            if (f.type != T_BLOCK) continue;
            Fields sub = sub_of(f);
            const H2vField *ro = nullptr, *rf = nullptr;
            for (int k = 0; k < sub.n && !ro; k++) if (ends_with(path_of(sub.p[k]), "Resource Block Offset")) ro = &sub.p[k];
            if (ro) for (int k = 0; k < sub.n && !rf; k++) if (sub.p[k].type == T_BLOCK && ends_with(path_of(sub.p[k]), "/Resources")) rf = &sub.p[k];
            auto it = node->blocks.find(f.off);
            if (it == node->blocks.end()) continue;
            for (auto &e : it->second) {
                if (ro && rf) one_block(n, e, ro->off, rf->off, path_of(f), cls, model);
                holders(n, e, sub, cls, model);
            }
        }
    }
    void one_block(const GNode &n, const NodeP &e, uint32_t ro, uint32_t rf, const std::string &path, const std::string &cls, bool model) {
        uint32_t off = r32(&e->data[ro]); int32_t size = s32(&e->data[ro + 4]); uint32_t sec = r32(&e->data[ro + 8]);
        if (off == 0xffffffff || size <= 0) return;
        View src = vista_file(n, off >> 30);
        uint32_t o = off & 0x3fffffff;
        size_t blen = (size_t)std::min<uint64_t>((uint64_t)size, src.n > o ? src.n - o : 0);
        std::vector<Res> res;
        auto ri = e->blocks.find(rf);
        if (ri != e->blocks.end())
            for (auto &r : ri->second) {
                const uint8_t *p = r->data.data();
                res.push_back(Res{ p[0], p[1], s16(p + 2), s16(p + 4), s16(p + 6), s32(p + 8), r32(p + 12) });
            }
        uint32_t rdsz;
        Bytes nw = convert_block(src.d + o, blen, sec, res, path, cls, model, rdsz);
        if (ri != e->blocks.end())
            for (size_t k = 0; k < res.size(); k++) {
                uint8_t *p = ri->second[k]->data.data();
                p[0] = (uint8_t)res[k].typ; p[1] = (uint8_t)res[k].b1; w16(p + 2, (uint16_t)res[k].loc); w16(p + 4, (uint16_t)res[k].loc2);
                w16(p + 6, (uint16_t)res[k].prm); w32(p + 8, (uint32_t)res[k].size); w32(p + 12, res[k].off);
            }
        uint32_t at = out.add(nw);
        w32(&e->data[ro], at); w32(&e->data[ro + 4], (uint32_t)nw.size()); w32(&e->data[ro + 8], sec); w32(&e->data[ro + 12], rdsz);
        stats["geometry blocks " + cls]++;
    }

    /* ---- shaders (shaders.py): the postprocess definition from an Xbox shader of the same template */
    std::map<std::string, std::vector<std::pair<Map *, const Tag *>>> by_tmpl; bool donors_indexed = false;
    std::map<std::string, const H2vConst *> cm;
    void merge_shader(NodeP &node, const std::string &tmpl) {
        static const uint32_t OFFS[10] = { 0x04, 0x0C, 0x14, 0x3C, 0x44, 0x4C, 0x54, 0x5C, 0x64, 0x6C };
        static const uint32_t ANIM[7] = { 0x3C, 0x44, 0x4C, 0x54, 0x5C, 0x64, 0x6C };
        const uint32_t PP = 0x20;
        auto vi = node->blocks.find(PP);
        if (vi == node->blocks.end() || vi->second.empty()) { stats["shader without postprocess"]++; return; }
        NodeP vpp = vi->second[0];
        auto cnt = [](const NodeP &n, uint32_t o) { auto it = n->blocks.find(o); return it == n->blocks.end() ? 0 : (int)it->second.size(); };
        std::map<uint32_t, int> want;
        for (uint32_t o : OFFS) want[o] = cnt(vpp, o);
        if (!donors_indexed) {
            for (auto &name : pool.order) {
                Map &m = pool.get(name);
                for (auto &t : m.tags) {
                    if (t.cls != "shad" || !t.size) continue;
                    uint32_t dt = r32(m.d + m.off(t.addr) + 4);
                    if (dt == 0xffffffff || (dt & 0xffff) >= m.tags.size()) continue;
                    by_tmpl[m.tags[dt & 0xffff].name].push_back({ &m, &t });
                }
            }
            donors_indexed = true;
        }
        int best = -1; Map *dm = nullptr; NodeP dn;
        auto bt = by_tmpl.find(tmpl);
        if (bt != by_tmpl.end())
            for (size_t i = 0; i < bt->second.size() && i < 400; i++) {
                NodeP c = read_tag(*bt->second[i].first, *bt->second[i].second);
                auto pp = c->blocks.find(PP);
                if (pp == c->blocks.end() || pp->second.empty()) continue;
                int score = 0;
                for (uint32_t o : OFFS) if (cnt(pp->second[0], o) == want[o]) score++;
                if (cnt(pp->second[0], 0x04) == want[0x04]) score += 5;
                if (best < 0 || score > best) { best = score; dm = bt->second[i].first; dn = c; }
                if (score == 15) break;
            }
        if (!dn) throw Fatal(4, "no Xbox shader with template " + tmpl);
        const Plugin &px = plugin(true, "shad");
        remap(*dm, dn, px.fields);
        NodeP dpp = deep_copy(dn->blocks[PP][0], false);
        std::set<uint32_t> changed;
        if (cm.empty()) for (const H2vConst &c : H2V_CONSTMAP) cm[c.key] = &c;
        auto get = [](const NodeP &n, uint32_t o) { auto it = n->blocks.find(o); return it == n->blocks.end() ? List() : it->second; };
        for (uint32_t o : { 0x04u, 0x0Cu, 0x14u }) {
            auto ci = cm.find(tmpl + "|" + hex(o));
            const H2vConst *e = ci == cm.end() ? nullptr : ci->second;
            List Vl = get(vpp, o), D = get(dpp, o);
            if (e && e->pairs && e->fit >= 0.7 * e->pairs && (int)Vl.size() == e->vista && (int)D.size() == e->xbox) {
                List nl;
                for (int j = 0; j < e->nmap; j++) nl.push_back(e->map[j] >= 0 ? Vl.at(e->map[j]) : D.at(j));
                dpp->blocks[o] = nl; changed.insert(o);
                stats["shader consts " + hex(o) + ": learned order"]++;
            } else if (Vl.size() == D.size()) {
                dpp->blocks[o] = Vl; changed.insert(o);
                stats["shader consts " + hex(o) + ": Vista order (template not learned)"]++;
            } else if (o == 0x04 && Vl.size() < D.size()) {
                List nl = Vl; nl.insert(nl.end(), D.begin() + Vl.size(), D.end());
                dpp->blocks[o] = nl; changed.insert(o);
                stats["shader bitmaps: Vista + Xbox tail"]++;
            } else stats["shader consts " + hex(o) + ": Xbox donor values"]++;
        }
        bool same = true;
        for (uint32_t o : ANIM) if (want[o] != cnt(dpp, o)) same = false;
        if (same) {
            for (uint32_t o : ANIM) {
                auto it = vpp->blocks.find(o);
                if (it != vpp->blocks.end()) dpp->blocks[o] = it->second;
                else dpp->blocks.erase(o);
                changed.insert(o);
            }
            stats["shader anim: Vista values"]++;
        } else stats["shader anim: Xbox donor values"]++;
        for (uint32_t o : changed) dpp->bkey.erase(o);
        node->blocks[PP] = List{ dpp };
    }

    /* ---- one tag as an Xbox-layout tree in the new numbering (build.py tag_tree) */
    NodeP tag_tree(const GNode &n, const Plugin *&pxo) {
        const std::string &cls = n.key.cls;
        const Plugin &px = plugin(true, cls);
        pxo = &px;
        NodeP node;
        if (n.src == "vista") {
            NodeP t = read_tag(*n.map, *n.tag);
            if (OVERRIDDEN.count(cls)) {
                const Plugin &pv = plugin(false, cls);
                node = convert(t, pv.fields, px.fields, px.size);
            } else node = t;
            remap(*n.map, node, px.fields);
            if (cls == "shad") {
                Key tk;
                bool ok = key_of(*n.map, r32(&t->data[4]), tk);
                merge_shader(node, ok ? tk.name : "");
            }
            if (cls == "bitm") {
                auto it = node->blocks.find(0x44);
                if (it != node->blocks.end()) for (size_t i = 0; i < it->second.size(); i++) vista_bitmap(n, it->second[i], (int)i);
            } else if (cls == "mode" || cls == "sbsp" || cls == "ltmp" || cls == "DECR" || cls == "scnr" || cls == "PRTM")
                geom_convert(n, node, px);
            if (cls == "scnr") sort_simulation_table(node);
        } else {
            node = read_tag(*n.map, *n.tag);
            remap(*n.map, node, px.fields);
            xbox_raw(n, node, px);
        }
        return node;
    }

    /* ---- sounds the base map's gestalt lacks (sndmerge.py) */
    std::map<const Map *, NodeP> gestalts;
    NodeP gestalt_of(const Map &m) {
        auto it = gestalts.find(&m);
        if (it != gestalts.end()) return it->second;
        for (auto &t : m.tags)
            if (t.cls == "ugh!" && t.size) {
                NodeP g = read_tag(m, t);
                remap(m, g, plugin(true, "ugh!").fields);
                return gestalts[&m] = g;
            }
        throw Fatal(4, "no sound gestalt in " + m.path);
    }
    uint32_t snd_raw(const GNode &n, uint32_t off, int64_t size, uint32_t a) {
        if (off == 0xffffffff || size <= 0) return off;
        auto mk = std::make_tuple((const Map *)n.map, off, size);
        auto it = raw_memo.find(mk);
        if (it != raw_memo.end()) return it->second;
        uint32_t loc = off >> 30, o = off & 0x3fffffff;
        View src;
        if (n.src == "vista") src = vista_file(n, loc);
        else {
            if (loc == 1 || loc == 2) { raw_memo[mk] = off; return off; }
            src = loc ? X.raw.at("single_player_shared.map") : View{ n.map->d, n.map->size };
        }
        if ((uint64_t)o + size > src.n) throw Fatal(4, "sound data out of its file");
        stats["sound bytes copied"] += size;
        return raw_memo[mk] = out.add(src.d + o, (size_t)size, a);
    }
    static int append(NodeP &G, uint32_t off, const NodeP &e, NodeP *x = nullptr) {
        List &l = G->blocks[off];
        NodeP c = deep_copy(e, true);
        l.push_back(c);
        if (x) *x = c;
        return (int)l.size() - 1;
    }
    static int check8(int i) { if (i > 127) throw Fatal(4, "sound gestalt: more than 127 entries in an 8-bit index"); return i; }
    void snd_add(NodeP &G, const NodeP &S, const NodeP &snd, const GNode &n) {
        enum { PLAY = 0, SCALE = 8, NAMES = 0x10, PRP = 0x18, PR = 0x20, PERM = 0x28, CUSTOM = 0x30, RTF = 0x38, CHUNK = 0x40, PROMO = 0x48, EXTRA = 0x50 };
        auto el = [&](uint32_t o, int i) -> const NodeP & {
            auto it = S->blocks.find(o);
            if (it == S->blocks.end() || i < 0 || i >= (int)it->second.size()) throw Fatal(4, "sound gestalt index out of range");
            return it->second[i];
        };
        uint8_t *d = snd->data.data();
        int play = s16(d + 6), first = s16(d + 8), cnt = (int8_t)d[0xA], scale = (int8_t)d[0xB], promo = (int8_t)d[0xC];
        int custom = (int8_t)d[0xD], extra = s16(d + 0xE);
        if (play >= 0) w16(d + 6, (uint16_t)append(G, PLAY, el(PLAY, play)));
        if (scale >= 0) d[0xB] = (uint8_t)check8(append(G, SCALE, el(SCALE, scale)));
        if (promo >= 0) d[0xC] = (uint8_t)check8(append(G, PROMO, el(PROMO, promo)));
        if (custom >= 0) d[0xD] = (uint8_t)check8(append(G, CUSTOM, el(CUSTOM, custom)));
        if (extra >= 0) {
            NodeP x; int i = append(G, EXTRA, el(EXTRA, extra), &x);
            uint32_t ro = r32(&x->data[8]); int32_t rs = s32(&x->data[12]);
            if (ro != 0xffffffff && rs > 0) w32(&x->data[8], snd_raw(n, ro, rs, 0x200));
            w16(d + 0xE, (uint16_t)i);
        }
        if (first < 0 || cnt <= 0) return;
        int newfirst = (int)G->blocks[PR].size();
        for (int k = 0; k < cnt; k++) {
            NodeP pr; append(G, PR, el(PR, first + k), &pr);
            uint8_t *p = pr->data.data();
            int name = s16(p), prp = s16(p + 2), enc = s16(p + 4), pf = s16(p + 8), pc = s16(p + 10);
            if (name >= 0) name = append(G, NAMES, el(NAMES, name));
            if (prp >= 0) prp = append(G, PRP, el(PRP, prp));
            List &rt = G->blocks[RTF];
            int rtf = (int)rt.size() * 8;
            for (int q = 0; q < (std::max(pc, 1) + 7) / 8; q++) { auto b = std::make_shared<Node>(); b->data.assign(1, 0); rt.push_back(b); }
            int npf = (int)G->blocks[PERM].size();
            for (int j = 0; j < std::max(pc, 0); j++) {
                NodeP pe; append(G, PERM, el(PERM, pf + j), &pe);
                uint8_t *q = pe->data.data();
                int pn = s16(q), fc = s16(q + 0xC), cc = s16(q + 0xE);
                if (pn >= 0) w16(q, (uint16_t)append(G, NAMES, el(NAMES, pn)));
                int nfc = (int)G->blocks[CHUNK].size();
                for (int c = 0; c < std::max(cc, 0); c++) {
                    NodeP ch; append(G, CHUNK, el(CHUNK, fc + c), &ch);
                    uint32_t o = r32(&ch->data[0]), sz = r32(&ch->data[4]);
                    w32(&ch->data[0], snd_raw(n, o, sz & 0x3fffff, 0x200));
                }
                w16(q + 0xC, (uint16_t)(cc > 0 ? nfc : fc));
            }
            w16(p, (uint16_t)name); w16(p + 2, (uint16_t)prp); w16(p + 4, (uint16_t)enc); w16(p + 6, (uint16_t)rtf);
            w16(p + 8, (uint16_t)(pc > 0 ? npf : pf)); w16(p + 10, (uint16_t)pc);
        }
        for (uint32_t o : { (uint32_t)PR, (uint32_t)PERM, (uint32_t)CHUNK, (uint32_t)NAMES })
            if (G->blocks[o].size() > 32767) throw Fatal(4, "sound gestalt too large");
        w16(d + 8, (uint16_t)newfirst);
    }
    void snd_merge(std::vector<TagOut> &tags) {
        TagOut *ug = nullptr;
        for (auto &t : tags) if (t.cls == "ugh!") { ug = &t; break; }
        if (!ug || !ug->node) return;
        NodeP G = ug->node;
        G->bkey.clear();
        for (auto &t : tags) {
            if (t.cls != "snd!" || !t.n || !t.node) continue;
            if (t.n->src == base_name) continue;
            NodeP S = gestalt_of(*t.n->map);
            snd_add(G, S, t.node, *t.n);
            stats["sounds merged into the gestalt"]++;
        }
        /* blocks the merge created empty stay out of the writer's way as in Python (an empty list writes 0, 0) */
    }

    /* ---- the map file (writer.py) */
    struct Meta {
        uint32_t addr; Bytes buf; std::map<BKey, uint32_t> memo;
        explicit Meta(uint32_t a) : addr(a) {}
        uint32_t alloc(uint32_t size, uint32_t a = 4) {
            buf.resize(align(buf.size(), a), 0);
            uint32_t at = addr + (uint32_t)buf.size(); buf.resize(buf.size() + size, 0); return at;
        }
        uint32_t emit(const NodeP &node, Fields fl, uint32_t size, uint32_t at = 0, bool have_at = false) {
            if (!have_at) at = alloc(size);
            Bytes data(node->data.begin(), node->data.begin() + std::min<size_t>(size, node->data.size()));
            data.resize(size, 0);
            for (int i = 0; i < fl.n; i++) {
                const H2vField &f = fl.p[i];
                if (f.type == T_BLOCK) {
                    auto bi = node->blocks.find(f.off);
                    const List *es = bi == node->blocks.end() ? nullptr : &bi->second;
                    auto ki = node->bkey.find(f.off);
                    const BKey *key = ki == node->bkey.end() ? nullptr : &ki->second;
                    if (es && !es->empty() && key && memo.count(*key)) {
                        w32(&data[f.off], (uint32_t)es->size()); w32(&data[f.off + 4], memo[*key]);
                    } else if (es && !es->empty()) {
                        uint32_t al = 4;
                        if (key) al = key->ptr % 16 == 0 ? 16 : key->ptr % 8 == 0 ? 8 : 4;
                        /* lightmap palettes: the GPU reads them from their own address, which SET_TEXTURE_PALETTE takes in
                         * bits 6-31. 16 bytes off sets a reserved bit, and a real Xbox stops with a GPU error (#55). */
                        if (ends_with(path_of(f), "/Section Palette") || ends_with(path_of(f), "/Writable Palettes")) al = 64;
                        uint32_t first = alloc(f.esize * (uint32_t)es->size(), al);
                        if (key) memo[*key] = first;
                        for (size_t k = 0; k < es->size(); k++) emit((*es)[k], sub_of(f), f.esize, first + (uint32_t)k * f.esize, true);
                        w32(&data[f.off], (uint32_t)es->size()); w32(&data[f.off + 4], first);
                    } else { w32(&data[f.off], 0); w32(&data[f.off + 4], 0); }
                } else if (f.type == T_DATA) {
                    auto di = node->datas.find(f.off);
                    if (di != node->datas.end() && !di->second.empty()) {
                        uint32_t p = alloc((uint32_t)di->second.size(), 16);
                        memcpy(&buf[p - addr], di->second.data(), di->second.size());
                        w32(&data[f.off], (uint32_t)di->second.size()); w32(&data[f.off + 4], p);
                    } else { w32(&data[f.off], 0); w32(&data[f.off + 4], 0); }
                }
            }
            memcpy(&buf[at - addr], data.data(), size);
            return at;
        }
    };
    static uint32_t xor_checksum(const Bytes &b) {
        uint32_t x = 0;
        for (size_t i = 0x800; i + 4 <= b.size(); i += 4) x ^= r32(&b[i]);
        return x;
    }
    Bytes write_map(std::vector<TagOut> &tags, std::vector<std::pair<TagOut *, TagOut *>> &bsps, int si, int gi,
                    const std::string &name, const std::string &scenario_name) {
        const uint8_t *d = base.d;
        Bytes sblock;
        for (auto &st : strings) { Bytes s(st.begin(), st.begin() + std::min<size_t>(st.size(), 127)); s.resize(128, 0); sblock.insert(sblock.end(), s.begin(), s.end()); }
        uint32_t sb = out.add(sblock);
        Bytes table, sidx;
        for (auto &st : strings) { put32(sidx, (uint32_t)table.size()); put(table, st.data(), st.size()); table.push_back(0); }
        uint32_t si_ = out.add(sidx), stt = out.add(table);
        Bytes names, nidx;
        for (auto &t : tags) { put32(nidx, (uint32_t)names.size()); put(names, t.name.data(), t.name.size()); names.push_back(0); }
        uint32_t ft = out.add(names), fi = out.add(nidx);
        uint32_t bio = base.w(0x10), bptr = r32(d + bio), bcnt = r32(d + bio + 4);
        std::vector<Bytes> base_rows; std::vector<std::string> classes;
        for (uint32_t i = 0; i < bcnt; i++) {
            const uint8_t *r = d + bio + (bptr - VBASE) + 12ull * i;
            base_rows.push_back(Bytes(r, r + 12));
            classes.push_back(std::string{ (char)r[3], (char)r[2], (char)r[1], (char)r[0] });
        }
        std::set<std::string> extra;
        for (auto &t : tags) if (std::find(classes.begin(), classes.end(), t.cls) == classes.end()) extra.insert(t.cls);
        classes.insert(classes.end(), extra.begin(), extra.end());
        uint32_t index_size = align(0x20 + 12 * classes.size() + 16 * tags.size(), 0x1000);
        uint32_t bsp_addr = VBASE + index_size;
        struct Blk { uint32_t file, size, addr; };
        std::vector<Blk> blocks;
        for (auto &pr : bsps) {
            Meta m(bsp_addr);
            uint32_t head = m.alloc(0x10);
            const Plugin &ps = plugin(true, "sbsp");
            if (!pr.first || !pr.first->node) throw Fatal(4, "a structure BSP could not be converted");
            uint32_t a_s = m.emit(pr.first->node, ps.fields, ps.size), a_l = 0;
            if (pr.second && pr.second->node) { const Plugin &pl = plugin(true, "ltmp"); a_l = m.emit(pr.second->node, pl.fields, pl.size); }
            m.buf.resize(align(m.buf.size(), 0x1000), 0);
            uint8_t *h = &m.buf[head - bsp_addr];
            w32(h, (uint32_t)m.buf.size()); w32(h + 4, a_s); w32(h + 8, a_l); memcpy(h + 12, "psbs", 4);
            blocks.push_back(Blk{ out.add(m.buf), (uint32_t)m.buf.size(), bsp_addr });
        }
        uint32_t max_bsp = 0;
        for (auto &b : blocks) max_bsp = std::max(max_bsp, b.size);
        uint32_t tag_base = bsp_addr + max_bsp;
        Meta m(tag_base);
        std::vector<uint32_t> addrs;
        for (auto &t : tags) {
            if (!t.node || t.cls == "sbsp" || t.cls == "ltmp") { addrs.push_back(0); continue; }
            uint32_t a = m.alloc(t.size, 16); m.emit(t.node, t.fields, t.size, a, true); addrs.push_back(a);
        }
        uint32_t end = tag_base + (uint32_t)m.buf.size();
        uint32_t sa = addrs[si];
        uint32_t cnt = r32(&m.buf[sa - tag_base + 0x210]), ptr = r32(&m.buf[sa - tag_base + 0x214]);
        if (cnt != blocks.size()) throw Fatal(4, "structure BSP count");
        for (size_t i = 0; i < blocks.size(); i++) {
            uint8_t *p = &m.buf[ptr - tag_base + 0x44 * i];
            w32(p, blocks[i].file); w32(p + 4, blocks[i].size); w32(p + 8, blocks[i].addr);
        }
        uint32_t tdsz = align(m.buf.size(), 0x1000);
        m.buf.resize(tdsz, 0);
        Bytes index(index_size, 0);
        w32(&index[0], VBASE + 0x20); w32(&index[4], (uint32_t)classes.size()); w32(&index[8], VBASE + 0x20 + 12 * (uint32_t)classes.size());
        w32(&index[12], tags[si].datum); w32(&index[16], tags[gi].datum); w32(&index[20], 0); w32(&index[24], (uint32_t)tags.size());
        memcpy(&index[28], "sgat", 4);
        for (size_t i = 0; i < classes.size(); i++) {
            uint8_t *r = &index[0x20 + 12 * i];
            if (i < base_rows.size()) { memcpy(r, base_rows[i].data(), 12); continue; }
            const std::string &c = classes[i];
            r[0] = c[3]; r[1] = c[2]; r[2] = c[1]; r[3] = c[0];
            memset(r + 4, 0xff, 8);
        }
        memcpy(&index[0x14], d + bio + 0x14, 4);
        for (size_t i = 0; i < tags.size(); i++) {
            uint8_t *r = &index[0x20 + 12 * classes.size() + 16 * i];
            const std::string &c = tags[i].cls;
            r[0] = c[3]; r[1] = c[2]; r[2] = c[1]; r[3] = c[0];
            w32(r + 4, tags[i].datum);
            uint32_t a = addrs[i], sz = 0;
            if (a) {
                uint32_t nxt = end;
                for (size_t j = i + 1; j < tags.size(); j++) if (addrs[j]) { nxt = addrs[j]; break; }
                sz = nxt - a;
            }
            w32(r + 8, a); w32(r + 12, sz);
        }
        uint32_t mo = out.add(index);
        out.b.insert(out.b.end(), m.buf.begin(), m.buf.end());
        Bytes &b = out.b;
        w32(&b[0x8], (uint32_t)b.size());
        w32(&b[0x10], mo); w32(&b[0x14], index_size); w32(&b[0x18], tdsz); w32(&b[0x1c], index_size + max_bsp + tdsz);
        w32(&b[0x160], sb); w32(&b[0x164], (uint32_t)strings.size()); w32(&b[0x168], (uint32_t)table.size()); w32(&b[0x16c], si_); w32(&b[0x170], stt);
        memset(&b[0x198], 0, 0x24); memcpy(&b[0x198], name.data(), std::min<size_t>(name.size(), 0x23));
        memset(&b[0x1bc], 0, 0x100); memcpy(&b[0x1bc], scenario_name.data(), std::min<size_t>(scenario_name.size(), 0xff));
        w32(&b[0x2c0], (uint32_t)tags.size()); w32(&b[0x2c4], ft); w32(&b[0x2c8], (uint32_t)names.size()); w32(&b[0x2cc], fi);
        return std::move(out.b);
    }

    /* ---- build.py build() */
    Bytes build(const std::string &name, const std::string &scenario_name, void (*progress)(int, int)) {   /* (tags done, tags) */
        std::vector<TagOut> tags;
        for (size_t i = 0; i < order.size(); i++) {
            GNode *n = order[i];
            const Plugin *px = nullptr;
            NodeP node;
            try { node = tag_tree(*n, px); }
            catch (Bad &e) { printf("  failed %s %s: %s\n", n->key.cls.c_str(), n->key.name.c_str(), e.what()); node = nullptr; px = nullptr; }
            tags.push_back(TagOut{ n->key.cls, n->key.name, datum((uint32_t)i), node, n, px ? px->fields : Fields{ nullptr, 0 }, px ? px->size : 0 });
            if (progress && i % 64 == 0) progress((int)i, (int)order.size());
        }
        snd_merge(tags);
        int si = 0, gi = idx.at(key_str("matg", "globals\\globals"));
        std::vector<std::pair<TagOut *, TagOut *>> pairs;
        NodeP sc = tags[si].node;
        if (!sc) throw Fatal(4, "the scenario could not be converted");
        auto bi = sc->blocks.find(0x210);
        if (bi != sc->blocks.end())
            for (auto &e : bi->second) {
                uint32_t sb = r32(&e->data[0x14]), lt = r32(&e->data[0x1C]);
                pairs.push_back({ sb != 0xffffffff ? &tags.at(sb & 0xffff) : nullptr, lt != 0xffffffff ? &tags.at(lt & 0xffff) : nullptr });
            }
        uint32_t ld = out.add(lowdetail);
        Bytes b = write_map(tags, pairs, si, gi, name, scenario_name);
        w32(&b[0x154], lowdetail_n); w32(&b[0x158], ld); w32(&b[0x15c], (uint32_t)lowdetail.size());
        /* the version of the built map, in the padding at the end: the checksum, which the players' games compare,
         * then differs from the 1.2.4 maps, whose object numbers are not these */
        if (r32(&b[b.size() - 4])) throw Fatal(4, "no room for the map version");
        w32(&b[b.size() - 4], MAP_VERSION);
        w32(&b[0x2d0], 0); w32(&b[0x2d0], xor_checksum(b));
        return b;
    }
};

/* ---------------------------------------------------------------------------------------------------------------- */
/* the package (pack.py)                                                                                            */
static const char *OFFERING = "4d530064000000a0";
static const char *PACK_NAME = "Halo 2 Vista Maps";

struct Preview { std::vector<uint8_t> bgra; int w = 0, h = 0; };
static Bytes lvl_entry(const Map &m, const Bytes &built, std::map<std::string, View> &vraw, Preview &img)
{
    NodeP sc = read_tag(m, m.tags[0]);
    auto a = sc->blocks.find(0x398);
    if (a == sc->blocks.end() || a->second.empty()) throw Fatal(4, "the scenario has no multiplayer level data");
    auto b = a->second[0]->blocks.find(0x10);
    if (b == a->second[0]->blocks.end() || b->second.empty()) throw Fatal(4, "the scenario has no multiplayer level data");
    const Bytes &el = b->second[0]->data;
    if (el.size() < 0xC64) throw Fatal(4, "multiplayer level data too short");
    int32_t mid = s32(&el[0]); uint32_t bm = r32(&el[8]);
    const std::string &path = m.tags[0].name;
    Bytes e(0x2D400, 0);
    w32(&e[0], 3); w32(&e[4], 0); w32(&e[8], 1);
    memcpy(&e[0xC], path.data(), std::min<size_t>(path.size(), 0x100));
    memcpy(&e[0x10C], &built[0x2D0], 4);
    w32(&e[0x110], (uint32_t)mid); w32(&e[0x114], 0xffffffff);
    memcpy(&e[0x118], &el[0xC], 0x240);
    memcpy(&e[0x358], &el[0x24C], 0x900);
    memcpy(&e[0xC58], &el[0xC4C], 0x18);
    /* the preview: the level data bitmap's first image, 440 x 414 A8R8G8B8 (zlib) -> 220 x 207 */
    if ((bm & 0xffff) >= m.tags.size()) throw Fatal(4, "no preview bitmap");
    NodeP bt = read_tag(m, m.tags[bm & 0xffff]);
    auto bi = bt->blocks.find(0x44);
    if (bi == bt->blocks.end() || bi->second.empty()) throw Fatal(4, "no preview bitmap");
    const Bytes &be = bi->second[0]->data;
    int w = s16(&be[4]), h = s16(&be[6]), fmt = s16(&be[0xc]);
    uint32_t off = r32(&be[0x1c]); int32_t csz = s32(&be[0x34]);
    uint32_t loc = off >> 30, o = off & 0x3fffffff;
    View src = loc == 0 ? View{ m.d, m.size } : vraw.at(loc == 1 ? "mainmenu.map" : "shared.map");
    if (fmt != 11) throw Fatal(4, "preview bitmap format " + std::to_string(fmt));
    if (w != 440 || h != 414) throw Fatal(4, "preview size " + std::to_string(w) + "x" + std::to_string(h));
    if ((uint64_t)o + csz > src.n || csz <= 0) throw Fatal(4, "preview out of its file");
    Bytes raw = inflate(src.d + o, (size_t)csz);
    if (raw.size() < (size_t)w * h * 4) throw Fatal(4, "preview too short");
    img.bgra.assign(raw.begin(), raw.begin() + (size_t)w * h * 4); img.w = w; img.h = h;
    uint8_t *p = &e[0xC70];
    for (int y = 0; y < 207; y++)
        for (int x = 0; x < 220; x++)
            for (int c = 0; c < 4; c++) {
                uint32_t s = 0;
                for (int dy = 0; dy < 2; dy++) for (int dx = 0; dx < 2; dx++) s += raw[((size_t)(2 * y + dy) * w + 2 * x + dx) * 4 + c];
                *p++ = (uint8_t)((s + 2) / 4);
            }
    w32(&e[4], crc32_raw(e.data(), e.size()));
    return e;
}
static Bytes content_image(const Preview &img)
{
    Bytes out(0x800 + 0x4000, 0xad);
    uint8_t *h = out.data();
    memcpy(h, "XPR0", 4); w32(h + 4, 0x800 + 0x4000); w32(h + 8, 0x800); w16(h + 12, 1); w16(h + 14, 4);
    w32(h + 16, 0); w32(h + 20, 0); w32(h + 24, 0x06610629); w32(h + 28, 0); w32(h + 32, 0xffffffff);
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            int sy = y * img.h / 64, sx = x * img.w / 64;
            uint32_t v = 0; int b = 0;
            for (int bit = 0; bit < 7; bit++) {
                if ((1 << bit) < 64) { v |= ((x >> bit) & 1u) << b; b++; }
                if ((1 << bit) < 64) { v |= ((y >> bit) & 1u) << b; b++; }
            }
            uint8_t *q = &out[0x800 + 4 * v];
            memcpy(q, &img.bgra[((size_t)sy * img.w + sx) * 4], 4);
            q[3] = 255;
        }
    return out;
}
static Bytes content_meta(const std::vector<std::pair<std::string, const Bytes *>> &files)
{
    std::string t = "[default]\r\nName=\"" + std::string(PACK_NAME) + "\"\r\n";
    for (const char *l : { "EN", "JA", "DE", "FR", "ES", "IT", "KO", "TW" }) t += "[" + std::string(l) + "]\r\nName=\"" + PACK_NAME + "\"\r\n";
    Bytes text = { 0xff, 0xfe };
    for (char c : t) { text.push_back((uint8_t)c); text.push_back(0); }
    std::vector<int> ord(files.size());
    for (size_t i = 0; i < ord.size(); i++) ord[i] = (int)i;
    std::stable_sort(ord.begin(), ord.end(), [&](int a, int b) { return lower(files[a].first) < lower(files[b].first); });
    std::vector<Bytes> recs;
    for (int i : ord) {
        const std::string &nm = files[i].first; uint32_t sz = (uint32_t)files[i].second->size();
        Bytes r;
        put16(r, 0); put16(r, 0); put16(r, 1); put16(r, (uint32_t)nm.size()); put32(r, sz); put32(r, 0); put32(r, sz); put16(r, (uint32_t)i);
        put(r, nm.data(), nm.size());
        r.resize(align(r.size(), 4), 0);
        recs.push_back(r);
    }
    std::vector<uint32_t> offs; uint32_t at = 0;
    for (auto &r : recs) { offs.push_back(at); at += (uint32_t)r.size(); }
    Bytes tree;
    for (size_t k = 0; k < recs.size(); k++) {
        Bytes r = recs[k];
        w16(&r[2], k + 1 < recs.size() ? offs[k + 1] : 0);
        tree.insert(tree.end(), r.begin(), r.end());
    }
    Bytes hashes;
    for (auto &f : files) { uint8_t h[20]; sha1(f.second->data(), f.second->size(), h); put(hashes, h, 20); }
    Bytes sec2;
    put32(sec2, (uint32_t)files.size()); put32(sec2, 0); put32(sec2, 12 + (uint32_t)hashes.size());
    sec2.insert(sec2.end(), hashes.begin(), hashes.end()); sec2.insert(sec2.end(), tree.begin(), tree.end());
    uint32_t s1 = 0x88, s2 = (s1 + (uint32_t)text.size() + 0x1f) & ~0x1fu;
    uint32_t total = (s2 + (uint32_t)sec2.size() + 0x1ff) & ~0x1ffu;
    Bytes b(total, 0);
    memcpy(&b[0x14], "XCSF", 4); w32(&b[0x18], 0x88); w32(&b[0x1c], 1); w32(&b[0x20], 1); w32(&b[0x24], 0x4d530064);
    w32(&b[0x28], (uint32_t)strtoul(OFFERING + 8, NULL, 16)); w32(&b[0x2c], 0x4d530064); w32(&b[0x30], 0xffffffff);
    w32(&b[0x34], s1); w32(&b[0x38], (uint32_t)text.size()); sha1(text.data(), text.size(), &b[0x3c]);
    w32(&b[0x50], s2); w32(&b[0x54], (uint32_t)sec2.size()); sha1(sec2.data(), sec2.size(), &b[0x58]);
    memcpy(&b[s1], text.data(), text.size()); memcpy(&b[s2], sec2.data(), sec2.size());
    uint8_t zero[16] = { 0 }, tid[4], key[20];
    w32(tid, 0x4d530064);
    hmac_sha1(zero, 16, tid, 4, key);
    hmac_sha1(key, 20, &b[0x14], b.size() - 0x14, &b[0]);
    return b;
}

/* progress in bytes of the two maps (their tested sizes), as Setup shows it ("x of y MB") */
static const uint64_t MAP_BYTES[2] = { 59901440, 76943872 };
static void progress(uint64_t done, uint64_t total) { printf("PROGRESS %llu %llu\n", (unsigned long long)done, (unsigned long long)total); fflush(stdout); }
/* the maps as built and played on 2026-12-17 from the USA Vista disc (Rev 1) and the Xbox game at title update 1.5 */
/* the Vista map files the build reads, by content (any image, drive or folder that holds these files is the same) */
static const struct { const char *name, *sha1; } VISTA_FILES[] = {
    { "needle.map", "d558963c5d1d4db7d17f3ce2644e47efbc09cac8" },
    { "street_sweeper.map", "a04dce65ae90ceb2d6b1db40603414f153fe94eb" },
    { "shared.map", "4b7d0918bf3eb597720c13502b4b1c722ff6df5b" },
    { "mainmenu.map", "8230517063a1fda858288155d523ce734481d285" },
};
static const char *const TESTED_SHA1[2] = { "942edd3a8d0181fd5bf694d5d2245cc597feefb8", "def6ba79de03ce1d815816d6c34f46e73bc31801" };
/* A few models carry addresses of Bungie's own tools' memory, left in the shipped maps and read by nobody; each region's
 * disc has others. A game set up from the Spanish or German disc (issue #63) gets the USA/Europe disc's here, or its two
 * maps would have another checksum than every other player's and could not be played together. */
static const struct { uint32_t at, value; } TOOL_ADDRESSES[2][24] = {
    { /* needle.map */
      { 0x35eba58, 0x0bdee1e0 }, { 0x35eba80, 0x0bdee240 }, { 0x35ebb24, 0x0bdee340 }, { 0x35ed4b8, 0x0bfe52b0 },
      { 0x35ed4dc, 0x0bfe52d0 }, { 0x35eef58, 0x0bebad50 }, { 0x35eef7c, 0x0bebad70 }, { 0x35eefe8, 0x0bebade0 },
      { 0x35ef00c, 0x0bebae00 }, { 0x35ef078, 0x0bebae70 }, { 0x35ef09c, 0x0bebae90 }, { 0x35ef0ec, 0x0bb3e6a8 },
      { 0x373e968, 0x1254bd00 }, { 0x373e990, 0x1254bd60 }, { 0x373ea34, 0x1241fba0 }, { 0x3740c78, 0x12674610 },
      { 0x3740ca0, 0x12674670 }, { 0x3740d44, 0x1255e270 }, { 0x3741b48, 0x12673350 }, { 0x3741b70, 0x126733b0 },
      { 0x3741c14, 0x126734b0 }, { 0x37421b8, 0x12338890 }, { 0x37421e0, 0x123388f0 }, { 0x3742284, 0x123389f0 },
    },
    { /* street_sweeper.map */
      { 0x4616e68, 0x0e3c1540 }, { 0x4616e90, 0x0e3c15a0 }, { 0x4616f34, 0x0e3c16a0 }, { 0x461d858, 0x0bab58c0 },
      { 0x461d880, 0x0bab5a20 }, { 0x461d924, 0x0bab5b40 }, { 0x461e6a8, 0x0babcd30 }, { 0x461e6d0, 0x0babce90 },
      { 0x461e774, 0x0bd21000 }, { 0x4621e78, 0x0db9c100 }, { 0x4621e9c, 0x0db9c120 }, { 0x4621f08, 0x0db9c190 },
      { 0x4621f2c, 0x0db9c1b0 }, { 0x4621f7c, 0x0db98e98 }, { 0x4625af8, 0x0ce17ab0 }, { 0x4625b1c, 0x0ce17ad0 },
      { 0x4626038, 0x0ce57500 }, { 0x462605c, 0x0ce57520 }, { 0x462d258, 0x0be42620 }, { 0x462d280, 0x0be42680 },
      { 0x462d324, 0x0be42780 }, { 0x47f04e8, 0x0be4a750 }, { 0x47f0510, 0x0be4a8b0 }, { 0x47f05b4, 0x0be4aa30 },
    },
};


static bool write_file(const fs::path &p, const Bytes &b)
{
    fs::path tmp = p; tmp += ".part";
#ifdef _WIN32
    FILE *f = _wfopen(tmp.wstring().c_str(), L"wb");
#else
    FILE *f = fopen(tmp.c_str(), "wb");
#endif
    if (!f) return false;
    bool ok = fwrite(b.data(), 1, b.size(), f) == b.size();
    ok = fclose(f) == 0 && ok;
    std::error_code ec;
    if (ok) { fs::rename(tmp, p, ec); ok = !ec; }
    if (!ok) fs::remove(tmp, ec);
    return ok;
}

static std::string sha1_hex(const Bytes &b)
{
    uint8_t h[20]; sha1(b.data(), b.size(), h);
    std::string s; char t[3];
    for (int i = 0; i < 20; i++) { snprintf(t, 3, "%02x", h[i]); s += t; }
    return s;
}
static void same_as_usa(Bytes &b, int j, uint32_t (*sum)(const Bytes &), const char *tested) {
    Bytes c = b;
    for (auto &a : TOOL_ADDRESSES[j]) {
        if (a.at + 4 > c.size()) return;
        w32(&c[a.at], a.value);
    }
    w32(&c[0x2d0], 0); w32(&c[0x2d0], sum(c));
    if (sha1_hex(c) == tested) { b = std::move(c); printf("   the USA/Europe disc's addresses put in\n"); }
}

static int run(const fs::path &vsrc, const fs::path &xdir, const fs::path &outdir)
{
    struct Job { const char *vista, *base, *label; };
    static const Job jobs[] = { { "needle.map", "zanzibar.map", "Uplift" }, { "street_sweeper.map", "headlong.map", "District" } };
    VistaDisc disc;
    if (!disc.open(vsrc, { "needle.map", "street_sweeper.map", "shared.map", "mainmenu.map" }))
        throw Fatal(2, "cannot open " + vsrc.string());
    for (const char *nm : { "needle.map", "street_sweeper.map", "shared.map", "mainmenu.map" })
        if (!disc.maps.count(nm)) throw Fatal(3, std::string("the Vista disc's maps\\") + nm + " was not found in " + vsrc.string());
    /* the files themselves are checked, not the image: every dump of the disc holds the same map files */
    int unknown = 0;
    for (auto &vf : VISTA_FILES) {
        View v = disc.maps[vf.name];
        uint8_t h[20]; sha1(v.d, (size_t)v.n, h);
        std::string hx; char t[3];
        for (int i = 0; i < 20; i++) { snprintf(t, 3, "%02x", h[i]); hx += t; }
        bool ok = hx == vf.sha1;
        unknown += !ok;
        printf("  Vista maps\\%s: %s\n", vf.name, ok ? "the known file" : ("NOT the known file (sha1 " + hx + "): another version; the build is untested").c_str());
    }
    if (unknown) printf("WARNING %d of the Vista disc's map files differ from the tested ones\n", unknown);
    fflush(stdout);
    XboxGame game;
    game.open(xdir);
    std::map<std::string, View> vraw = { { "mainmenu.map", disc.maps["mainmenu.map"] }, { "shared.map", disc.maps["shared.map"] } };
    Map VS("V/shared.map", disc.maps["shared.map"]);
    std::vector<std::pair<std::string, Bytes>> built;
    std::vector<Bytes> entries;
    Preview first_img;
    for (int j = 0; j < 2; j++) {
        printf("building %s (%s on %s)\n", jobs[j].label, jobs[j].vista, jobs[j].base); fflush(stdout);
        Map V(std::string("V/") + jobs[j].vista, disc.maps[jobs[j].vista]);
        if (!V.vista) throw Fatal(3, std::string(jobs[j].vista) + " is not a Halo 2 Vista map");
        Builder B(game, V, VS, vraw, jobs[j].base);
        std::string name = std::string(jobs[j].vista).substr(0, strlen(jobs[j].vista) - 4);
        static int stage; stage = j;
        Bytes b = B.build(name, B.order[0]->key.name, [](int d, int t) {
            progress((stage ? MAP_BYTES[0] : 0) + MAP_BYTES[stage] * (uint64_t)d / (uint64_t)std::max(t, 1), MAP_BYTES[0] + MAP_BYTES[1]);
        });
        for (auto &kv : B.stats) printf("   %llu %s\n", (unsigned long long)kv.second, kv.first.c_str());
        if (sha1_hex(b) != TESTED_SHA1[j]) same_as_usa(b, j, Builder::xor_checksum, TESTED_SHA1[j]);
        std::string h = sha1_hex(b);
        printf("  %s: %zu bytes, sha1 %s (%s)\n", jobs[j].vista, b.size(), h.c_str(),
               h == TESTED_SHA1[j] ? "the same as the tested build" : "NOT the tested build: another disc or game version");
        if (b.size() > 77425152) throw Fatal(4, std::string(jobs[j].vista) + " came out larger than the game loads");
        Preview img;
        entries.push_back(lvl_entry(V, b, vraw, img));
        if (!j) first_img = img;
        built.push_back({ jobs[j].vista, std::move(b) });
    }
    progress(MAP_BYTES[0] + MAP_BYTES[1], MAP_BYTES[0] + MAP_BYTES[1]);
    Bytes lvl; put32(lvl, 3); put32(lvl, (uint32_t)entries.size());
    for (auto &e : entries) lvl.insert(lvl.end(), e.begin(), e.end());
    Bytes image = content_image(first_img);
    std::vector<std::pair<std::string, const Bytes *>> files;
    for (auto &b : built) files.push_back({ b.first, &b.second });
    files.push_back({ "patch_v3.lvl", &lvl });
    files.push_back({ "ContentImage.xbx", &image });
    Bytes meta = content_meta(files);
    std::error_code ec;
    fs::create_directories(outdir, ec);
    for (auto &f : files) {
        if (!write_file(outdir / f.first, *f.second)) throw Fatal(6, "cannot write " + (outdir / f.first).string());
        printf("  wrote %s (%zu bytes, sha1 %s)\n", f.first.c_str(), f.second->size(), sha1_hex(*f.second).c_str());
    }
    if (!write_file(outdir / "ContentMeta.xbx", meta)) throw Fatal(6, "cannot write ContentMeta.xbx");
    printf("  wrote ContentMeta.xbx (%zu bytes, sha1 %s)\n", meta.size(), sha1_hex(meta).c_str());
    return 0;
}

} /* namespace */

static int main_paths(int argc, std::vector<fs::path> &a)
{
    if (argc < 4) {
        fprintf(stderr, "usage: halo2_vista <vista disc image, drive or folder> <xbox maps folder> <data dir> [--out <folder>]\n");
        return 1;
    }
    fs::path out = a[3] / "TDATA" / "4d530064" / "$c" / OFFERING;
    for (int i = 4; i + 1 < argc; i++) if (a[i] == "--out") out = a[i + 1];
    try { return run(a[1], a[2], out); }
    catch (Fatal &e) { printf("ERROR %s\n", e.what()); fprintf(stderr, "halo2_vista: %s\n", e.what()); return e.code; }
    catch (std::exception &e) { printf("ERROR %s\n", e.what()); fprintf(stderr, "halo2_vista: %s\n", e.what()); return 4; }
}

#ifdef _WIN32
int wmain(int argc, wchar_t **argv)
{
    std::vector<fs::path> a;
    for (int i = 0; i < argc; i++) a.push_back(fs::path(argv[i]));
    return main_paths(argc, a);
}
#else
int main(int argc, char **argv)
{
    std::vector<fs::path> a;
    for (int i = 0; i < argc; i++) a.push_back(fs::path(argv[i]));
    return main_paths(argc, a);
}
#endif
