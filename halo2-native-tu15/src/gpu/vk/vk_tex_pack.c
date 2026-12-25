/* vk_tex_pack.c -- the hi-res texture pack for the Vulkan renderer (Android, Linux): tex_pack.c's loader on POSIX
 * threads and VkrImage. Same pack and rules (tex_pack.c has the naming scheme, mip_aliases.txt, the skipped
 * files); what differs:
 *   - The folder: RECOMP_TEX_PACK, else <install>/textures (H2_DIR), else "textures". RECOMP_TEX_PACK=0: off.
 *   - GPUs without BC textures (Android's): the loader threads decode BC1-5/BC7 to RGBA8, 4x (BC7) to 8x (BC1)
 *     the memory, so the size is capped: RECOMP_TEX_PACK_MAX_SCALE (default 2 on those GPUs, no cap with native
 *     BC) is the largest multiple of the game's own size a replacement is loaded at; larger files start at the
 *     first mip level that fits (a 4x pack loads at 2x, a quarter of the memory). 0 = no cap. Android: by the
 *     memory too (texpack_scale; the pack's installer asks it as well).
 *   - Memory: the images nothing uses any more go once all of them pass a share of the memory (trim).
 *   - Two loader threads read, check and decode the file; the render thread only creates the image and copies the
 *     levels in, ~3 ms of that in any 16 ms; the game's own texture is drawn until then ("pending").
 * The pack's sRGB variants load as UNORM, as on PC (the game's shaders expect the stored values). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>

#include "vk_core.h"
#include "vk_render.h"
#include "vk_bc.h"

int vkr_has_bc(void);   /* vk_core.c */
int vkr_has_etc2(void);   /* vk_core.c */

typedef struct {
    uint64_t hash;
    uint32_t w, h;
    int file;
} PackKey;

typedef struct {
    uint32_t w, h, pitch;       /* texels; bytes between rows of the data as stored */
    size_t off, bytes;          /* in data */
} PackLevel;

typedef struct {
    char *path;
    uint32_t name_w;            /* the game's size from the file name (the scale cap's base) */
    volatile int state;         /* 0 not loaded, 2 queued, 3 read (ready to create), 1 loaded, -1 unusable */
    uint8_t *data;              /* levels ready to copy in (decoded RGBA8, or BC blocks on a BC GPU) */
    PackLevel *lv;              /* faces * levels */
    VkFormat fmt;               /* the image's format */
    VkrImage *im;
    unsigned levels, w, h, cube, faces;
    uint32_t bytes;             /* of the image */
    double used;                /* when it was last looked up (ms) */
} PackFile;

/* the largest size textures are kept and loaded at, in multiples of the game's own: 0 = the pack's own (4x) */
unsigned texpack_scale(void)
{
    const char *e = getenv("RECOMP_TEX_PACK_MAX_SCALE");
    if (e && *e) return (unsigned)atoi(e);
#ifdef __ANDROID__      /* the memory is everyone's. trim() keeps the textures in bounds: held to 300 MB of them at full size, Outskirts
                         * still ran at 60 fps on an Adreno 740 (2026-12-25), so 4 GB will do (one sold with 4 shows 3.6 to 3.9).
                         * A GPU without BC needs them converted first (ETC2): up to 360 MB for a moment for the largest, so 8 GB. */
    {
        double mem = (double)sysconf(_SC_PHYS_PAGES) * (double)sysconf(_SC_PAGE_SIZE);
        return mem >= (vkr_has_bc() ? 3.3e9 : vkr_has_etc2() ? 7.0e9 : 1e30) ? 0 : 2;
    }
#else
    if (!vkr_has_bc()) return 2;
    return 0;
#endif
}

static int s_init, s_enabled;
static volatile int s_active = 1;
static PackKey *s_keys;
static int s_nkeys, s_capkeys;
static PackFile *s_files;
static int s_nfiles, s_capfiles;
static int s_log;
static unsigned s_max_scale;    /* 0: no cap */
static unsigned s_hits, s_loaded;
static char s_dir[1024];
static volatile int s_etc = -1;    /* ETC2 (below): -1 not decided yet */
static char s_etc_dir[1100];

static int key_cmp(const void *a, const void *b)
{
    const PackKey *x = (const PackKey *)a, *y = (const PackKey *)b;
    if (x->hash != y->hash) return x->hash < y->hash ? -1 : 1;
    if (x->w != y->w) return x->w < y->w ? -1 : 1;
    if (x->h != y->h) return x->h < y->h ? -1 : 1;
    return 0;
}

static void add_key(uint64_t hash, uint32_t w, uint32_t h, int file)
{
    if (s_nkeys == s_capkeys) {
        int cap = s_capkeys ? s_capkeys * 2 : 1024;
        PackKey *k = (PackKey *)realloc(s_keys, (size_t)cap * sizeof *k);
        if (!k) return;
        s_keys = k;
        s_capkeys = cap;
    }
    s_keys[s_nkeys].hash = hash;
    s_keys[s_nkeys].w = w;
    s_keys[s_nkeys].h = h;
    s_keys[s_nkeys].file = file;
    s_nkeys++;
}

static const PackKey *find_key(uint64_t hash, uint32_t w, uint32_t h)
{
    PackKey k;
    k.hash = hash; k.w = w; k.h = h; k.file = 0;
    return s_nkeys ? (const PackKey *)bsearch(&k, s_keys, (size_t)s_nkeys, sizeof k, key_cmp) : NULL;
}

static int parse_name(const char *name, uint64_t *hash, uint32_t *w, uint32_t *h)
{
    uint64_t v = 0;
    char *end;
    unsigned long a, b;
    int i;
    for (i = 0; i < 16; i++) {
        char c = name[i];
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return 0;
        v = v << 4 | (uint64_t)d;
    }
    if (name[16] != '_') return 0;
    a = strtoul(name + 17, &end, 10);
    if (*end != 'x' && *end != 'X') return 0;
    b = strtoul(end + 1, &end, 10);
    if (*end != '_' && *end != '.') return 0;
    if (!a || !b || a > 4096 || b > 4096) return 0;
    *hash = v; *w = (uint32_t)a; *h = (uint32_t)b;
    return 1;
}

/* as tex_pack.c pack_skip / pack_remade: the scope masks unless remade (uncompressed), smoke always */
static int pack_skip(const char *name)
{
    static const char *const skip[] = { "_scope_mask_", "_binoculars_elite", "_binoculars_human" };
    char low[512];
    size_t i, n = strlen(name);
    if (n >= sizeof low) return 0;
    for (i = 0; i <= n; i++) low[i] = (char)(name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 32 : name[i]);
    if (strstr(low, "_smoke_")) return 2;
    for (i = 0; i < sizeof skip / sizeof skip[0]; i++)
        if (strstr(low, skip[i])) return 1;
    return 0;
}

static int pack_remade(const char *path)
{
    unsigned char h[148];
    FILE *f = fopen(path, "rb");
    size_t got;
    if (!f) return 0;
    got = fread(h, 1, sizeof h, f);
    fclose(f);
    return got == sizeof h && !memcmp(h, "DDS ", 4) && !memcmp(h + 84, "DX10", 4) && (h[128] | h[129] << 8) == 28;
}

static void scan_dir(const char *dir, int depth)
{
    DIR *d;
    struct dirent *de;
    if (depth > 8 || !(d = opendir(dir))) return;
    while ((de = readdir(d)) != NULL) {
        char full[1024];
        struct stat sb;
        size_t n;
        uint64_t hash;
        uint32_t w, h;
        if (de->d_name[0] == '.') continue;
        if (snprintf(full, sizeof full, "%s/%s", dir, de->d_name) >= (int)sizeof full) continue;
        if (stat(full, &sb) != 0) continue;
        if (S_ISDIR(sb.st_mode)) { scan_dir(full, depth + 1); continue; }
        n = strlen(de->d_name);
        if (n < 5 || strcasecmp(de->d_name + n - 4, ".dds") != 0) continue;
        if (!parse_name(de->d_name, &hash, &w, &h)) continue;
        {
            int sk = pack_skip(de->d_name);
            if (sk == 2 || (sk && !pack_remade(full))) continue;
        }
        if (s_nfiles == s_capfiles) {
            int cap = s_capfiles ? s_capfiles * 2 : 1024;
            PackFile *f = (PackFile *)realloc(s_files, (size_t)cap * sizeof *f);
            if (!f) break;
            s_files = f;
            s_capfiles = cap;
        }
        memset(&s_files[s_nfiles], 0, sizeof s_files[s_nfiles]);
        if (!(s_files[s_nfiles].path = strdup(full))) continue;
        s_files[s_nfiles].name_w = w;
        add_key(hash, w, h, s_nfiles);
        s_nfiles++;
    }
    closedir(d);
}

static void dedupe_keys(void)
{
    int i, o = 0;
    qsort(s_keys, (size_t)s_nkeys, sizeof *s_keys, key_cmp);
    for (i = 0; i < s_nkeys; i++)
        if (!o || key_cmp(&s_keys[o - 1], &s_keys[i]) != 0) s_keys[o++] = s_keys[i];
    s_nkeys = o;
}

static int load_aliases(const char *dir)
{
    char path[1100], line[256];
    FILE *f;
    int added = 0, base_n = s_nkeys;
    snprintf(path, sizeof path, "%s/mip_aliases.txt", dir);
    if (!(f = fopen(path, "r"))) return 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long long a, b;
        unsigned aw, ah, bw, bh;
        const PackKey *base;
        PackKey k;
        if (sscanf(line, "%llx %u %u %llx %u %u", &a, &aw, &ah, &b, &bw, &bh) != 6) continue;
        k.hash = b; k.w = bw; k.h = bh; k.file = 0;
        base = (const PackKey *)bsearch(&k, s_keys, (size_t)base_n, sizeof k, key_cmp);
        if (!base) continue;
        add_key(a, aw, ah, base->file);
        added++;
    }
    fclose(f);
    return added;
}

static void texpack_init(void)
{
    const char *e = getenv("RECOMP_TEX_PACK");
    struct stat sb;
    int aliases;
    s_init = 1;
    if (e && e[0] == '0' && !e[1]) return;
    if (e && *e) snprintf(s_dir, sizeof s_dir, "%s", e);
    else if (getenv("H2_DIR") && *getenv("H2_DIR")) snprintf(s_dir, sizeof s_dir, "%s/textures", getenv("H2_DIR"));
    else snprintf(s_dir, sizeof s_dir, "textures");
    if (stat(s_dir, &sb) != 0 || !S_ISDIR(sb.st_mode)) return;
    e = getenv("RECOMP_TEX_PACK_LOG");
    s_log = e && e[0] == '1';
    s_max_scale = texpack_scale();
    e = getenv("RECOMP_TEX_PACK_ETC");
    if (s_etc < 0) s_etc = !vkr_has_bc() && vkr_has_etc2() && !(e && e[0] == '0');
    snprintf(s_etc_dir, sizeof s_etc_dir, "%s.etc2", s_dir);
    scan_dir(s_dir, 0);
    dedupe_keys();
    aliases = load_aliases(s_dir);
    dedupe_keys();
    s_enabled = s_nfiles > 0;
    fprintf(stderr, "[TEXPACK] %d replacement texture(s), %d mip alias(es) from %s; %s, at most %ux the game's size\n",
            s_nfiles, aliases, s_dir, vkr_has_bc() ? "BC on the GPU" : s_etc == 1 ? "BC made ETC2 (bump maps 16-bit)" : "BC decoded to RGBA8", s_max_scale ? s_max_scale : 99);
    fflush(stderr);
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* ---- how much stays in memory (render thread) ---- */
static uint64_t s_live;                 /* bytes of the images made */
static void drop(PackFile *pf)
{
    vkr_image_release(pf->im);
    pf->im = NULL;
    s_live -= pf->bytes;
    pf->state = 0;
}
/* Over the limit: the images not drawn for some 10 s go; read again when they are. RECOMP_TEX_PACK_MB sets the limit, 0: none. */
void tex_pack_let_go(unsigned frames);      /* port/part3.c */
/* what the system can still give out, in bytes; 0: not known */
static uint64_t mem_available(void)
{
    char l[128];
    unsigned long long kb = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 0;
    while (fgets(l, sizeof l, f)) if (sscanf(l, "MemAvailable: %llu", &kb) == 1) break;
    fclose(f);
    return (uint64_t)kb << 10;
}
static void trim(void)
{
    static uint64_t share = 1;
    static double at, told;
    static int fixed;
    double now = now_ms();
    uint64_t most;
    int i, n = 0;
    if (share == 1) {
        const char *e = getenv("RECOMP_TEX_PACK_MB");
        uint64_t mem = 0;
#ifdef __ANDROID__
        mem = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGE_SIZE) / 4;
#else
        uint32_t k;
        for (k = 0; k < vkr.mem.memoryHeapCount; k++)
            if ((vkr.mem.memoryHeaps[k].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && vkr.mem.memoryHeaps[k].size / 2 > mem)
                mem = vkr.mem.memoryHeaps[k].size / 2;
#endif
        if (mem < (512u << 20)) mem = 512u << 20;
        fixed = e && *e;
        share = fixed ? (uint64_t)atoi(e) << 20 : mem;
        fprintf(stderr, "[TEXPACK] those not drawn go once all take over %u MB\n", (unsigned)(share >> 20));
    }
    if (!share || now - at < 1000.0) return;
    at = now;
    most = share;
#ifdef __ANDROID__
    if (!fixed) {           /* the memory is everyone's: leave the system 700 MB, or Android closes the game */
        uint64_t avail = mem_available(), room = s_live + avail;
        room = room > (700u << 20) ? room - (700u << 20) : 0;
        if (avail && room < most) most = room;
        if (most < (128u << 20)) most = 128u << 20;
    }
#else
    (void)mem_available;
#endif
    if (s_live <= most) return;
    tex_pack_let_go(600);
    for (i = 0; i < s_nfiles && s_live > most - most / 5; i++) {
        PackFile *pf = &s_files[i];
        if (pf->state == 1 && pf->im && pf->im->refs == 1 && now - pf->used > 5000.0) { drop(pf); n++; }
    }
    if (n && now - told > 10000.0) {
        told = now;
        fprintf(stderr, "[TEXPACK] %d no longer used let go: %u MB left (limit %u)\n", n, (unsigned)(s_live >> 20), (unsigned)(most >> 20));
    }
}

static volatile int s_rescan;
void texpack_rescan(void) { __atomic_store_n(&s_rescan, 1, __ATOMIC_SEQ_CST); }

int texpack_enabled(void)
{
    if (!s_active) return 0;
    if (s_rescan && __atomic_exchange_n(&s_rescan, 0, __ATOMIC_SEQ_CST) && s_init) {
        int i;
        tex_pack_let_go(0);
        if (!s_nfiles) texpack_init();
        else for (i = 0; i < s_nfiles; i++) {       /* the same pack at another size: read again as they are needed */
            int st = __atomic_load_n(&s_files[i].state, __ATOMIC_ACQUIRE);
            if (st == 1) drop(&s_files[i]);
            else if (st == -1) s_files[i].state = 0;
        }
    }
    if (!s_init) texpack_init();
    return s_enabled;
}

void texpack_set_active(int on) { s_active = on ? 1 : 0; }

/* ETC2 (vk_etc.c): on a GPU without BC, the decoded textures are compressed again, to ETC2 (0.5 bytes a texel
 * opaque, 1 with alpha) instead of being read as RGBA8 (4): on the onn (Mali-G57) at 2x, RGBA8 hi-res textures cost
 * ~14 ms of GPU a frame in bandwidth. Bump maps go to R5G6B5 instead (bump_to_565). Encoding runs
 * on the loader threads once a texture: the result is kept in <pack folder>.etc2/<name>.etc2 (its header carries
 * the source file's size, so a changed pack is encoded again). RECOMP_TEX_PACK_ETC=0 turns it off. */
void vkr_etc2_encode(const uint8_t *rgba, uint32_t pitch, uint32_t w, uint32_t h, int alpha, uint8_t *out);

/* VKR_AB_ETC test (part6.c d3d_flip): ETC2 on or off; the loaded images go (render thread) */
void texpack_set_etc(int on)
{
    int i;
    s_etc = on;
    for (i = 0; i < s_nfiles; i++)
        if (s_files[i].state == 1) drop(&s_files[i]);
}

static int is_bump(const char *path)
{
    const char *n = strrchr(path, '/');
    return strcasestr(n ? n : path, "bump") != NULL || strcasestr(n ? n : path, "_bmp") != NULL;
}

static void etc_cache_path(const PackFile *pf, char *out, size_t cap)
{
    const char *n = strrchr(pf->path, '/');
    snprintf(out, cap, "%s/%s.etc2", s_etc_dir, n ? n + 1 : pf->path);
}

#define ETC_MAGIC 0x32434548u   /* "HEC2" */
typedef struct { uint32_t magic, version; uint64_t src_size; uint32_t fmt, w, h, levels, faces, cube; uint64_t bytes; } EtcHead;

static int etc_cache_load(PackFile *pf, uint64_t src_size)
{
    char path[1400];
    EtcHead hd;
    FILE *f;
    size_t nl;
    etc_cache_path(pf, path, sizeof path);
    if (!(f = fopen(path, "rb"))) return 0;
    if (fread(&hd, sizeof hd, 1, f) != 1 || hd.magic != ETC_MAGIC || hd.version != 1 || hd.src_size != src_size ||
        !hd.levels || hd.levels > 16 || (hd.faces != 1 && hd.faces != 6)) { fclose(f); return 0; }
    nl = (size_t)hd.faces * hd.levels;
    pf->lv = (PackLevel *)calloc(nl, sizeof *pf->lv);
    pf->data = (uint8_t *)malloc(hd.bytes ? hd.bytes : 1);
    if (!pf->lv || !pf->data || fread(pf->lv, sizeof *pf->lv, nl, f) != nl || fread(pf->data, 1, hd.bytes, f) != hd.bytes) {
        fclose(f);
        free(pf->lv); free(pf->data);
        pf->lv = NULL; pf->data = NULL;
        return 0;
    }
    fclose(f);
    pf->fmt = (VkFormat)hd.fmt;
    pf->w = hd.w; pf->h = hd.h; pf->levels = hd.levels; pf->faces = hd.faces; pf->cube = hd.cube;
    return 1;
}

static void etc_cache_store(const PackFile *pf, VkFormat fmt, const PackLevel *lv, unsigned n, const uint8_t *out,
                            size_t at, uint32_t w, uint32_t h, unsigned levels, unsigned faces, uint64_t src_size)
{
    char path[1400], tmp[1410];
    EtcHead hd;
    FILE *f;
    struct statvfs room;
    /* the copies of a full-size pack come to ~8 GB: the last 1.5 GB of the storage is for the saves and the device */
    if (statvfs(s_dir, &room) == 0 && (double)room.f_bavail * (double)room.f_frsize < 1.5e9 + (double)at) return;
    memset(&hd, 0, sizeof hd);
    hd.magic = ETC_MAGIC; hd.version = 1; hd.src_size = src_size;
    hd.fmt = fmt;
    hd.w = w; hd.h = h; hd.levels = levels; hd.faces = faces; hd.cube = faces == 6; hd.bytes = at;
    etc_cache_path(pf, path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    mkdir(s_etc_dir, 0700);
    if ((f = fopen(tmp, "wb"))) {
        int ok = fwrite(&hd, sizeof hd, 1, f) == 1 && fwrite(lv, sizeof *lv, n, f) == n && fwrite(out, 1, at, f) == at;
        if (fclose(f) || !ok || rename(tmp, path)) remove(tmp);
    }
}

/* a bump map whose alpha is only encoding noise (BC7 leaves 251-255 where the game's had none) -> R5G6B5 in place,
 * and into the cache; the format, or 0 (it has a real alpha: left as RGBA8). ETC's colour modes cannot hold a normal
 * map's directions; 16 bits keep them close (the 16-bit test: hi-res GPU cost ~59 -> 45 ms on the onn). */
static VkFormat bump_to_565(uint8_t *data, PackLevel *lv, unsigned n, const PackFile *pf, uint32_t w, uint32_t h,
                            unsigned levels, unsigned faces, uint64_t src_size)
{
    unsigned i;
    uint32_t x, y;
    size_t at = 0;
    for (i = 0; i < n; i++)
        for (y = 0; y < lv[i].h; y++)
            for (x = 0; x < lv[i].w; x++)
                if (data[lv[i].off + (size_t)y * lv[i].pitch + x * 4 + 3] < 248) return (VkFormat)0;
    for (i = 0; i < n; i++) {           /* packed down in place: every level lands at or before where it was */
        const uint8_t *p = data + lv[i].off;
        uint16_t *q = (uint16_t *)(data + at);
        for (y = 0; y < lv[i].h; y++)
            for (x = 0; x < lv[i].w; x++) {
                const uint8_t *c = p + (size_t)y * lv[i].pitch + x * 4;
                *q++ = (uint16_t)(((c[0] * 31 + 127) / 255) << 11 | ((c[1] * 63 + 127) / 255) << 5 | (c[2] * 31 + 127) / 255);
            }
        lv[i].off = at;
        lv[i].pitch = lv[i].w * 2;
        lv[i].bytes = (size_t)lv[i].w * lv[i].h * 2;
        at += lv[i].bytes;
    }
    etc_cache_store(pf, VK_FORMAT_R5G6B5_UNORM_PACK16, lv, n, data, at, w, h, levels, faces, src_size);
    return VK_FORMAT_R5G6B5_UNORM_PACK16;
}

/* RGBA8 levels -> ETC2, and into the cache; the format, or 0 (left as RGBA8) */
static VkFormat to_etc2(uint8_t **data, PackLevel *lv, unsigned n, const PackFile *pf, uint32_t w, uint32_t h,
                        unsigned levels, unsigned faces, uint64_t src_size)
{
    unsigned i, alpha = 0, bs;
    uint32_t x, y;
    size_t need = 0, at = 0;
    uint8_t *out;
    for (i = 0; i < n && !alpha; i++)
        for (y = 0; y < lv[i].h && !alpha; y++)
            for (x = 0; x < lv[i].w; x++)
                if ((*data)[lv[i].off + (size_t)y * lv[i].pitch + x * 4 + 3] != 255) { alpha = 1; break; }
    bs = alpha ? 16 : 8;
    for (i = 0; i < n; i++) need += (size_t)((lv[i].w + 3) / 4) * ((lv[i].h + 3) / 4) * bs;
    if (!(out = (uint8_t *)malloc(need ? need : 1))) return (VkFormat)0;
    for (i = 0; i < n; i++) {
        uint32_t row = ((lv[i].w + 3) / 4) * bs;
        vkr_etc2_encode(*data + lv[i].off, lv[i].pitch, lv[i].w, lv[i].h, (int)alpha, out + at);
        lv[i].off = at;
        lv[i].pitch = row;
        lv[i].bytes = (size_t)row * ((lv[i].h + 3) / 4);
        at += lv[i].bytes;
    }
    free(*data);
    *data = out;
    etc_cache_store(pf, alpha ? VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK : VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK, lv, n, out, at, w,
                    h, levels, faces, src_size);
    return alpha ? VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK : VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK;
}
int texpack_active(void) { return s_active; }

/* ---- DDS -------------------------------------------------------------------------------------------------- */

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
#define FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

/* kinds: 1-5, 7 = BC<n>; 10 RGBA8, 11 BGRA8, 12 BGRX8 */
static int dxgi_kind(uint32_t f)
{
    switch (f) {
    case 70: case 71: case 72: return 1;        /* BC1 typeless/unorm/srgb */
    case 73: case 74: case 75: return 2;
    case 76: case 77: case 78: return 3;
    case 79: case 80: return 4;
    case 82: case 83: return 5;
    case 97: case 98: case 99: return 7;
    case 27: case 28: case 29: return 10;       /* R8G8B8A8 */
    case 87: case 90: case 91: return 11;       /* B8G8R8A8 */
    case 88: case 92: case 93: return 12;       /* B8G8R8X8 */
    default: return 0;
    }
}

static VkFormat bc_vk(int kind)
{
    switch (kind) {
    case 1: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case 2: return VK_FORMAT_BC2_UNORM_BLOCK;
    case 3: return VK_FORMAT_BC3_UNORM_BLOCK;
    case 4: return VK_FORMAT_BC4_UNORM_BLOCK;
    case 5: return VK_FORMAT_BC5_UNORM_BLOCK;
    default: return VK_FORMAT_BC7_UNORM_BLOCK;
    }
}

/* Reads the file and makes the levels ready to copy in: on a loader thread. */
static const char *parse_dds(PackFile *pf)
{
    uint8_t *data = NULL, *out = NULL;
    const uint8_t *hdr;
    size_t size, off, need = 0, at;
    long fsize;
    uint32_t w, h, mips, flags, fourcc, faces = 1, face, level, skip = 0, keep;
    int kind = 0, native;
    PackLevel *lv;
    FILE *f = fopen(pf->path, "rb");

    if (!f) return "cannot open";
    if (fseek(f, 0, SEEK_END) != 0 || (fsize = ftell(f)) < 128 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return "too short"; }
    size = (size_t)fsize;
    if (s_etc == 1 && !vkr_has_bc() && etc_cache_load(pf, (uint64_t)fsize)) {
        fclose(f);
        return NULL;
    }
    data = (uint8_t *)malloc(size);
    if (!data || fread(data, 1, size, f) != size) { fclose(f); free(data); return "read failed"; }
    fclose(f);
#define FAIL(msg) do { free(data); free(out); return msg; } while (0)
    if (rd32(data) != FOURCC('D', 'D', 'S', ' ') || rd32(data + 4) != 124) FAIL("not a DDS file");
    hdr = data + 4;
    h = rd32(hdr + 8);
    w = rd32(hdr + 12);
    mips = rd32(hdr + 24);
    flags = rd32(hdr + 76);
    fourcc = rd32(hdr + 80);
    if (!mips) mips = 1;
    off = 128;
    if ((flags & 4) && fourcc == FOURCC('D', 'X', '1', '0')) {
        uint32_t dim, misc, array;
        if (size < 148) FAIL("truncated DX10 header");
        kind = dxgi_kind(rd32(data + 128));
        dim = rd32(data + 132);
        misc = rd32(data + 136);
        array = rd32(data + 140);
        if (dim != 3) FAIL("not a 2D texture");
        if (misc & 4) { if (array != 1) FAIL("cube arrays are not supported"); faces = 6; }
        else if (array != 1) FAIL("texture arrays are not supported");
        off = 148;
    } else {
        if (flags & 4) {
            switch (fourcc) {
            case FOURCC('D', 'X', 'T', '1'): kind = 1; break;
            case FOURCC('D', 'X', 'T', '2'): case FOURCC('D', 'X', 'T', '3'): kind = 2; break;
            case FOURCC('D', 'X', 'T', '4'): case FOURCC('D', 'X', 'T', '5'): kind = 3; break;
            case FOURCC('A', 'T', 'I', '1'): case FOURCC('B', 'C', '4', 'U'): kind = 4; break;
            case FOURCC('A', 'T', 'I', '2'): case FOURCC('B', 'C', '5', 'U'): kind = 5; break;
            default: FAIL("unsupported FourCC");
            }
        } else if ((flags & 0x40) && rd32(hdr + 84) == 32) {
            uint32_t rmask = rd32(hdr + 88);
            if (rmask == 0x00FF0000u) kind = (flags & 1) ? 11 : 12;
            else if (rmask == 0x000000FFu) kind = 10;
            else FAIL("unsupported 32-bit channel layout");
        } else FAIL("unsupported pixel format");
        if (rd32(hdr + 108) & 0x200) {
            if ((rd32(hdr + 108) & 0xFC00) != 0xFC00) FAIL("cube map without all six faces");
            faces = 6;
        }
    }
    if (!kind) FAIL("unsupported DXGI format");
    if (!w || !h || w > 16384 || h > 16384) FAIL("bad size");
    if (mips > 16) FAIL("too many mip levels");
    {
        uint32_t full = 1, m = w > h ? w : h;
        while (m > 1) { m >>= 1; full++; }
        if (mips > full) mips = full;
    }
    /* the scale cap: start at the first level within it (keeping at least one level) */
    if (s_max_scale && pf->name_w)
        while (skip + 1 < mips && (w >> skip) > pf->name_w * s_max_scale) skip++;
    keep = mips - skip;
    native = kind <= 7 && vkr_has_bc();
    if (!(lv = (PackLevel *)calloc((size_t)faces * keep, sizeof *lv))) FAIL("out of memory");
    /* pass 1: where each level is in the file, and the output size */
    at = off;
    for (face = 0; face < faces; face++) {
        uint32_t lw = w, lh = h;
        for (level = 0; level < mips; level++) {
            size_t pitch = kind <= 7 ? (size_t)((lw + 3) / 4) * (kind == 1 || kind == 4 ? 8 : 16) : (size_t)lw * 4;
            size_t rows = kind <= 7 ? (lh + 3) / 4 : lh, bytes = pitch * rows;
            if (at + bytes > size) { free(lv); FAIL("file shorter than its mip chain"); }
            if (level >= skip) {
                PackLevel *l = &lv[face * keep + level - skip];
                l->w = lw; l->h = lh;
                l->off = at;                    /* in the file for now */
                l->pitch = (uint32_t)pitch;
                l->bytes = native || kind > 7 ? bytes : (size_t)((lw + 3) & ~3u) * ((lh + 3) & ~3u) * 4;
                need += l->bytes;
            }
            at += bytes;
            lw = lw > 1 ? lw / 2 : 1;
            lh = lh > 1 ? lh / 2 : 1;
        }
    }
    /* pass 2: the output (BC as is on a BC GPU, else RGBA8) */
    if (!(out = (uint8_t *)malloc(need ? need : 1))) { free(lv); FAIL("out of memory"); }
    at = 0;
    for (face = 0; face < faces; face++)
        for (level = 0; level < keep; level++) {
            PackLevel *l = &lv[face * keep + level];
            const uint8_t *src = data + l->off;
            uint8_t *dst = out + at;
            if (native) memcpy(dst, src, l->bytes);
            else if (kind <= 7) {
                uint32_t bw = (l->w + 3) & ~3u;
                vkd_bc_decode(kind, src, l->pitch, l->w, l->h, dst, bw * 4);
                l->pitch = bw * 4;
            } else {
                size_t i, n = (size_t)l->w * l->h;
                memcpy(dst, src, l->bytes);
                if (kind != 10)
                    for (i = 0; i < n; i++) {
                        uint8_t t = dst[i * 4];
                        dst[i * 4] = dst[i * 4 + 2];
                        dst[i * 4 + 2] = t;
                        if (kind == 12) dst[i * 4 + 3] = 255;
                    }
            }
            l->off = at;
            at += l->bytes;
        }
    free(data);
#undef FAIL
    pf->data = out;
    pf->lv = lv;
    pf->fmt = native ? bc_vk(kind) : VK_FORMAT_R8G8B8A8_UNORM;
    if (!native && s_etc == 1) {
        uint32_t ow = w >> skip ? w >> skip : 1, oh = h >> skip ? h >> skip : 1;
        VkFormat ef = is_bump(pf->path) ? bump_to_565(out, lv, faces * keep, pf, ow, oh, keep, faces, (uint64_t)size)
                                        : to_etc2(&out, lv, faces * keep, pf, ow, oh, keep, faces, (uint64_t)size);
        if (ef) pf->fmt = ef;
    }
    pf->data = out;     /* to_etc2 replaced the buffer */
    pf->levels = keep;
    pf->w = w >> skip ? w >> skip : 1;
    pf->h = h >> skip ? h >> skip : 1;
    pf->faces = faces;
    pf->cube = faces == 6;
    return NULL;
}

/* The image from the levels a loader thread made ready: on the render thread. */
static const char *create_dds(PackFile *pf)
{
    const char *err = NULL;
    uint32_t face, level;
    pf->bytes = 0;
    pf->im = vkr_image_create(pf->w, pf->h, pf->levels, pf->faces, pf->fmt, VKR_IMG_SAMPLED | (pf->cube ? VKR_IMG_CUBE : 0), 1);
    if (!pf->im) err = "image creation failed";
    else
        for (face = 0; face < pf->faces; face++)
            for (level = 0; level < pf->levels; level++) {
                const PackLevel *l = &pf->lv[face * pf->levels + level];
                vkr_image_upload(pf->im, level, face, 0, 0, l->w, l->h, pf->data + l->off, l->pitch);
                pf->bytes += (uint32_t)l->bytes;
            }
    free(pf->data);
    free(pf->lv);
    pf->data = NULL;
    pf->lv = NULL;
    return err;
}

/* ---- loader threads ----------------------------------------------------------------------------------------- */

static int s_async = -1;
static pthread_mutex_t s_q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_q_cv = PTHREAD_COND_INITIALIZER;
static int *s_q, s_q_head, s_q_tail;            /* a ring of s_nfiles + 1: a file waits in it once at most (state 2) */
static double s_budget_start, s_budget_spent;

static void *loader_thread(void *arg)
{
    (void)arg;
    for (;;) {
        PackFile *pf;
        const char *err;
        pthread_mutex_lock(&s_q_lock);
        while (s_q_head == s_q_tail) pthread_cond_wait(&s_q_cv, &s_q_lock);
        pf = &s_files[s_q[s_q_head]];
        s_q_head = (s_q_head + 1) % (s_nfiles + 1);
        pthread_mutex_unlock(&s_q_lock);
        {
            double t0 = now_ms();
            err = parse_dds(pf);
            if (s_log) fprintf(stderr, "[TEXPACK] read %s in %.1f ms\n", pf->path, now_ms() - t0);
        }
        if (err) fprintf(stderr, "[TEXPACK] %s: %s; the original texture stays\n", pf->path, err);
        __atomic_store_n(&pf->state, err ? -1 : 3, __ATOMIC_RELEASE);
    }
    return NULL;
}

static int async_on(void)
{
    if (s_async < 0) {
        const char *e = getenv("RECOMP_TEX_PACK_ASYNC");
        int i;
        s_async = !(e && e[0] == '0') && s_nfiles > 0;
        if (s_async && !(s_q = (int *)malloc(sizeof *s_q * (size_t)(s_nfiles + 1)))) s_async = 0;
        for (i = 0; s_async && i < 2; i++) {
            pthread_t t;
            if (pthread_create(&t, NULL, loader_thread, NULL) == 0) pthread_detach(t);
        }
    }
    return s_async;
}

static void enqueue(int file)
{
    pthread_mutex_lock(&s_q_lock);
    s_q[s_q_tail] = file;
    s_q_tail = (s_q_tail + 1) % (s_nfiles + 1);
    pthread_mutex_unlock(&s_q_lock);
    pthread_cond_signal(&s_q_cv);
}

/* ~3 ms of image creation in any 16 ms window */
static int budget_left(void)
{
    double t = now_ms();
    if (t - s_budget_start > 16.0) { s_budget_start = t; s_budget_spent = 0; }
    return s_budget_spent < 3.0;
}

int texpack_known(uint64_t hash, unsigned width, unsigned height)
{
    return texpack_enabled() && find_key(hash, width, height) != NULL;
}

int vkr_texpack_lookup(uint64_t hash, unsigned width, unsigned height, int cube, VkrImage **tex, unsigned *levels,
                       unsigned *lod_extra)
{
    const PackKey *k;
    PackFile *pf;
    unsigned scale, extra;
    int st;
    if (tex) *tex = NULL;
    if (levels) *levels = 0;
    if (lod_extra) *lod_extra = 0;
    if (!texpack_enabled() || !(k = find_key(hash, width, height))) return 0;
    pf = &s_files[k->file];
    pf->used = now_ms();
    st = __atomic_load_n(&pf->state, __ATOMIC_ACQUIRE);
    if (st == 0 && async_on()) {
        pf->state = 2;
        enqueue(k->file);
        return 2;
    }
    if (st == 2 || (st == 3 && !budget_left())) return 2;
    if (st == 0 || st == 3) {
        double t0 = now_ms(), t1;
        const char *err = st == 3 ? NULL : parse_dds(pf);
        if (!err) err = create_dds(pf);
        t1 = now_ms();
        s_budget_spent += t1 - t0;
        pf->state = err ? -1 : 1;
        if (err) fprintf(stderr, "[TEXPACK] %s: %s; the original texture stays\n", pf->path, err);
        else {
            s_loaded++;
            s_live += pf->bytes;
            trim();
            if (s_log)
                fprintf(stderr, "[TEXPACK] loaded %s (%ux%u, %u levels%s) in %.2f ms\n", pf->path, pf->w, pf->h,
                        pf->levels, pf->cube ? ", cube" : "", t1 - t0);
            if ((s_loaded & 255) == 0) fprintf(stderr, "[TEXPACK] %u loaded, %u MB in memory\n", s_loaded, (unsigned)(s_live >> 20));
        }
    }
    if (pf->state != 1 || !pf->im) return 0;
    if ((uint64_t)pf->w * height != (uint64_t)pf->h * width || pf->w < width || pf->w % width ||
        (pf->cube != 0) != (cube != 0)) {
        static unsigned warned;
        if (warned++ < 20)
            fprintf(stderr, "[TEXPACK] %s is %ux%u%s; the game wants %ux%u%s, skipped\n", pf->path, pf->w, pf->h,
                    pf->cube ? " cube" : "", width, height, cube ? " cube" : "");
        return 0;
    }
    scale = pf->w / width;
    if (scale & (scale - 1)) return 0;
    for (extra = 0; (1u << extra) < scale; extra++)
        ;
    vkr_image_ref(pf->im);
    *tex = pf->im;
    *levels = pf->levels;
    *lod_extra = extra;
    s_hits++;
    return 1;
}
