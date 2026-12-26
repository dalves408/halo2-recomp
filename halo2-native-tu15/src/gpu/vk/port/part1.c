/*
 * Vulkan render back end (Android build): d3d11_backend.c ported to call Vulkan directly through
 * vk_core (no Direct3D API underneath). The logic, fixes and comments of the PC renderer are kept;
 * where a comment says D3D11 it describes the PC renderer this was ported from. See PORT.md.
 *
 * Original header:
* Direct3D 11 render back end (RECOMP_GPU=d3d11).
 *
 * Generic parts adapted from Blood Wake's bw_d3d11.c (bloodwake-recomp at
 * e631edddfe56d22344e9f696923aeb6d78a9e7ba, MIT licence; see
 * THIRD_PARTY_NOTICES.md): surfaces, depth buffers, the texture cache, state
 * objects, the vertex ring and the combiner pixel shaders. The generic
 * physical-resolution sizing and resolve passes are adapted separately in
 * render_scale.c. Its edition, widescreen, other visual effects,
 * texture-restoration and title-specific code are not used.
 *
 * The executor (nv2a_pb_exec.c) decodes the pushbuffer and hands this back
 * end clears, screen-space batches (nv2a_backend.h) and transformed batches
 * with the full pixel-pipeline state (nv2a_backend_ext.h). Rendering is
 * GPU-authoritative:
 *   - one render target per guest colour surface and one D24S8 buffer per
 *     zeta surface; colour and eligible experimental depth buffers are
 *     seeded once from guest memory;
 *   - a texture whose address is a colour surface drawn here samples that
 *     render target directly (render to texture without readback);
 *   - other textures are decoded into a cache whose saved input is compared
 *     on every use; an explicitly enabled approximate mode keeps the older
 *     per-frame and sparse checks for performance experiments;
 *   - blend, depth-stencil, rasteriser and sampler states are cached;
 *   - vertices go through one dynamic ring buffer mapped NO_OVERWRITE.
 *
 * Correctness reference: the CPU rasteriser. The defaults reproduce its
 * rules where they are a choice: texture level 0 only, colours and fog
 * interpolated affinely, the surface clip as the only scissor, depth as the
 * title's screen z over the zeta format's range (SET_CLIP_MIN/MAX are not
 * applied). Known differences: depth is D24 rather than the CPU path's float
 * buffer, and stencil state is honoured here while the CPU path ignores it.
 *
 * Vertex programs run on the GPU (draw_vsh): each program becomes a vertex
 * shader (vsh_hlsl.c) compiled on a worker thread; until it is ready the
 * executor transforms the batch on the CPU. Vertex streams arrive as the
 * title's bytes and are converted by the input layout and the shader.
 *
 * At each flip the presented surface is resolved to guest size and read back
 * into guest memory (the executor's readback hook), so the framework's CPU
 * consumers, frame dumps and frame statistics keep working unchanged.
 *
 * RECOMP_D3D11_WARP=1 uses the WARP software device (tests, no GPU needed).
 */
#define VKR_NO_D3D 1
#include <windows.h>
#include "vk_core.h"
#include "vk_render.h"
#include <ctype.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d/d3d8_swizzle.h"
#include "kernel.h"
#include "nv2a_backend.h"
#include "nv2a_backend_ext.h"
#include "platform/host_time.h"
#include "xbox_memory_layout.h"
#include "video/gpu_present.h"
#ifdef RECOMP_DEBUG_TOOLS
#include "screenshot.h"
#ifdef H2_BUGCAPTURE
#include "bugcapture.h"
#endif
#include "tex_pack.h"
#endif
#include "d3d11_backend.h"
#include "render_scale.h"
#include "kernel/recomp_perf.h"
#include "rc_hlsl.h"
#include "volume_tex.h"
#include "shader_cache.h"
#include "texture_decode.h"
#include "vsh_hlsl.h"
#include "flash_debris.h"
#include "../perf_counters.h"

extern ptrdiff_t xbox_GetMemoryOffset(void);
#include "../settings.h"

#define GUEST(va) ((uint8_t *)((uintptr_t)(va) + xbox_GetMemoryOffset()))

enum GuestReadKind {
    GUEST_READ_SURFACE,
    GUEST_READ_DEPTH,
    GUEST_READ_TEXELS,
    GUEST_READ_PALETTE,
    GUEST_READ_KINDS
};

/* ---- Vulkan draw state ----------------------------------------------------
 *
 * The PC renderer kept fixed-function state in D3D11 state objects and bound everything on an
 * immediate context. Here the same pieces are plain Vulkan-shaped structs, cached by the renderer
 * exactly as before (so "same pointer" still means "same state"), and R below is the state the
 * next draw uses. rs_draw turns it into a pipeline key (vk_core caches the pipelines), pushes the
 * descriptors and records the draw. */
typedef struct { VkPipelineColorBlendAttachmentState a; } RBlend;
typedef struct { uint8_t test, write, op, stencil; VkStencilOpState front, back; } RDepth;
typedef struct {
    uint8_t cull;               /* VkCullModeFlags */
    uint8_t front_ccw, depth_clip, scissor, bias;
    float bias_const, bias_slope, bias_clamp;
} RRaster;
typedef struct { char name[24]; VkFormat format; uint32_t slot, offset; } RInputEl;  /* name: SEMANTIC<index> */
typedef struct { uint32_t n; RInputEl el[16]; } RLayout;
/* A constant buffer: written on the CPU, copied into the batch's ring when a draw uses it changed. */
typedef struct { uint8_t *data; uint32_t size; int dirty; VkBuffer buf; VkDeviceSize off; uint64_t serial; } RCBuf;

static struct {
    VkrDraw d;                  /* shaders, views, samplers, vertex/index buffers, viewport */
    const RBlend *blend;
    const RDepth *depth;
    const RRaster *raster;
    const RLayout *il;
    VkPrimitiveTopology topology;
    uint32_t vb_stride[16];
    RCBuf *cb[VKD_STAGES][8];
    VkRect2D scissor;           /* applied when the raster state enables scissoring */
} R;

static RCBuf *rcb_create(uint32_t size)
{
    RCBuf *cb = (RCBuf *)calloc(1, sizeof *cb);
    if (!cb) return NULL;
    cb->size = (size + 15) & ~15u;
    cb->data = (uint8_t *)calloc(1, cb->size);
    if (!cb->data) { free(cb); return NULL; }
    cb->dirty = 1;
    return cb;
}
static void rcb_release(RCBuf *cb) { if (cb) { free(cb->data); free(cb); } }
/* the CPU copy, for writing (the next draw that uses it sends it) */
static void *rcb_map(RCBuf *cb) { cb->dirty = 1; return cb->data; }
static void rcb_update(RCBuf *cb, const void *p, uint32_t n)
{
    if (n > cb->size) n = cb->size;
    memcpy(cb->data, p, n);
    cb->dirty = 1;
}
static int rcb_send(RCBuf *cb)
{
    void *p;
    /* the ring is per batch: a copy sent in an older one may be written over by now, also when this buffer was not
     * bound as the batch changed (rcb_batch_changed only sees the bound ones) */
    if (!cb->dirty && cb->buf && cb->serial == vkr_serial()) return 1;
    p = vkr_ring_alloc(cb->size, 256, &cb->buf, &cb->off);
    if (!p) return 0;
    memcpy(p, cb->data, cb->size);
    cb->dirty = 0;
    cb->serial = vkr_serial();
    return 1;
}
/* the ring is per batch: every new batch needs the data again */
static void rcb_batch_changed(void)
{
    static uint64_t serial;
    unsigned s, i;
    if (serial == vkr_serial()) return;
    serial = vkr_serial();
    for (s = 0; s < VKD_STAGES; s++)
        for (i = 0; i < 8; i++)
            if (R.cb[s][i]) R.cb[s][i]->dirty = 1;
}

static void rs_reset(void)
{
    memset(&R, 0, sizeof R);
    R.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}
static void rs_vs(VkrShader *s) { R.d.vs = s; }
static void rs_gs(VkrShader *s) { R.d.gs = s; }
static void rs_ps(VkrShader *s) { R.d.ps = s; }
static void rs_layout(const RLayout *il) { R.il = il; }
static void rs_topology(VkPrimitiveTopology t) { R.topology = t; }
static void rs_vb(unsigned slot, VkBuffer b, VkDeviceSize off, uint32_t stride)
{
    if (slot >= 16) return;
    R.d.vb[slot] = b;
    R.d.vb_off[slot] = off;
    R.vb_stride[slot] = stride;
}
static void rs_ib(VkBuffer b, VkDeviceSize off, VkIndexType type) { R.d.ib = b; R.d.ib_off = off; R.d.ib_type = type; }
static void rs_cb(unsigned stage, unsigned slot, RCBuf *cb) { if (slot < 8) R.cb[stage][slot] = cb; }
static void rs_srv(unsigned stage, unsigned slot, VkImageView v) { if (slot < 16) { R.d.srv[stage][slot] = v; R.d.texel[stage][slot] = VK_NULL_HANDLE; } }
static void rs_texel(unsigned stage, unsigned slot, VkBufferView v) { if (slot < 16) { R.d.texel[stage][slot] = v; R.d.srv[stage][slot] = VK_NULL_HANDLE; } }
static void rs_sampler(unsigned stage, unsigned slot, VkSampler s) { if (slot < 8) R.d.smp[stage][slot] = s; }
static void rs_blend(const RBlend *b, const float factor[4])
{
    R.blend = b;
    if (factor) memcpy(R.d.blend_const, factor, sizeof R.d.blend_const);
}
static void rs_depth(const RDepth *d, uint32_t ref) { R.depth = d; R.d.stencil_ref = ref; }
static void rs_raster(const RRaster *r) { R.raster = r; }
static void rs_viewport(float x, float y, float w, float h, float min_z, float max_z)
{
    R.d.viewport.x = x; R.d.viewport.y = y; R.d.viewport.width = w; R.d.viewport.height = h;
    R.d.viewport.minDepth = min_z; R.d.viewport.maxDepth = max_z;
}
static void rs_scissor(int32_t left, int32_t top, int32_t right, int32_t bottom)
{
    R.scissor.offset.x = left;
    R.scissor.offset.y = top;
    R.scissor.extent.width = right > left ? (uint32_t)(right - left) : 0;
    R.scissor.extent.height = bottom > top ? (uint32_t)(bottom - top) : 0;
}
/* one colour target (NULL: none) and a depth target (NULL: none); views NULL: the whole image */
static void rs_targets(VkrImage *color, VkImageView color_view, VkrImage *depth, VkImageView depth_view)
{
    vkr_set_targets(&color, &color_view, color ? 1 : 0, depth, depth_view);
}
/* a texel-buffer view (cached on nothing: the caller keeps it) */
static VkBufferView rs_texel_view(VkBuffer b, VkFormat f, VkDeviceSize off, VkDeviceSize range)
{
    VkBufferViewCreateInfo ci = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO };
    VkBufferView v = VK_NULL_HANDLE;
    ci.buffer = b;
    ci.format = f;
    ci.offset = off;
    ci.range = range;
    vkCreateBufferView(vkr.dev, &ci, NULL, &v);
    return v;
}

/* the names of vertex inputs, any case: a handful of letters, compared some dozens of times a draw */
static inline int semantic_same(const char *a, const char *b)
{
    for (;; a++, b++) {
        unsigned char x = (unsigned char)*a, y = (unsigned char)*b;
        if (x != y) {
            if (x - 'a' < 26u) x -= 32;
            if (y - 'a' < 26u) y -= 32;
            if (x != y) return 0;
        }
        if (!x) return 1;
    }
}

static int rs_prepare(void)
{
    VkrDraw *d = &R.d;
    VkrPipeKey *k = &d->key;
    uint32_t i, s, used = 0;
    if (!d->vs) return 0;
    rcb_batch_changed();
    memset(k, 0, sizeof *k);
    k->topology = (uint32_t)R.topology;
    if (R.il) {
        for (i = 0; i < R.il->n && k->nattr < 16; i++) {
            const RInputEl *e = &R.il->el[i];
            uint32_t j;
            for (j = 0; j < d->vs->info.ninputs; j++)
                if (semantic_same(d->vs->info.inputs[j].semantic, e->name)) break;
            if (j == d->vs->info.ninputs) continue;     /* the shader does not read it */
            k->attr[k->nattr].location = d->vs->info.inputs[j].location;
            k->attr[k->nattr].binding = e->slot;
            k->attr[k->nattr].format = (uint32_t)e->format;
            k->attr[k->nattr].offset = e->offset;
            k->nattr++;
            used |= 1u << e->slot;
        }
        for (i = 0; i < 16; i++)
            if (used & (1u << i)) {
                k->binding[k->nbind] = i;
                k->stride[k->nbind] = R.vb_stride[i];
                k->nbind++;
            }
    }
    if (R.raster) {
        k->cull = R.raster->cull;
        k->front_ccw = R.raster->front_ccw;
        k->depth_clamp = !R.raster->depth_clip;
        k->bias = R.raster->bias;
        if (k->bias) {
            k->bias_const = R.raster->bias_const;
            k->bias_slope = R.raster->bias_slope;
            k->bias_clamp = R.raster->bias_clamp;
        }
    } else {
        k->cull = VK_CULL_MODE_BACK_BIT;
    }
    if (R.raster && R.raster->scissor) {
        d->scissor = R.scissor;
        if (!d->scissor.extent.width || !d->scissor.extent.height) {
            /* an empty scissor rectangle draws nothing */
            return 0;
        }
    } else {
        memset(&d->scissor, 0, sizeof d->scissor);
    }
    if (R.depth) {
        k->depth_test = R.depth->test;
        k->depth_write = R.depth->write;
        k->depth_op = R.depth->op;
        k->stencil_test = R.depth->stencil;
        if (k->stencil_test) { k->front = R.depth->front; k->back = R.depth->back; }
    } else {
        k->depth_test = 1;
        k->depth_write = 1;
        k->depth_op = VK_COMPARE_OP_LESS;
    }
    for (i = 0; i < 4; i++) {
        if (R.blend) k->blend[i] = R.blend->a;
        else k->blend[i].colorWriteMask = 15;
    }
    for (s = 0; s < VKD_STAGES; s++)
        for (i = 0; i < 8; i++) {
            RCBuf *cb = R.cb[s][i];
            if (!cb) { d->cb[s][i].buf = VK_NULL_HANDLE; continue; }
            if (!rcb_send(cb)) return 0;
            d->cb[s][i].buf = cb->buf;
            d->cb[s][i].off = cb->off;
            d->cb[s][i].range = cb->size;
        }
    return 1;
}
static int rs_draw(uint32_t n, uint32_t first)
{
    return rs_prepare() && vkr_draw(&R.d, n, first);
}
static int rs_draw_indexed(uint32_t n, uint32_t first, int32_t base)
{
    return rs_prepare() && vkr_draw_indexed(&R.d, n, first, base);
}

static struct {
    int valid;
    VkrShader *ps;
    const RRaster *raster;
    const RBlend *blend;
    const RDepth *depth;
    VkSampler samplers[4];
    float factor[4];
    UINT stencil;
    /* Per-draw bindings skipped when unchanged (RECOMP_GPU_BIND_CACHE=0: always
     * set). Only trusted while valid is set; srv_valid and scissor_valid also
     * drop when a target bind or a clear changes them behind this cache. */
    VkImageView srv[4];
    int srv_valid;
    VkRect2D scissor;
    int scissor_valid;
    RCBuf *window_cb;
} s_fragment;

static int bind_cache_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_BIND_CACHE");
        on = !(e && e[0] == '0');
    }
    return on;
}

/* Vertex-program draws in a row (most of a frame) keep their input layout,
 * shaders and constant buffers bound between draws instead of setting them
 * and unbinding the geometry shader around every one: on an Intel UHD 620
 * the driver's work behind those calls was the largest single cost of the
 * GPU thread (2026-11-22). Anything else that draws on the context resets
 * this, as it resets s_fragment; the other draw paths and FXAA, scaling and
 * clears set their own geometry shader (none). */
static struct {
    int valid;
    const RLayout *il;
    VkrShader *vs;
    VkrShader *gs;
} s_pipe;

static int d3d_scale_blit(VkImageView source, UINT source_width, UINT source_height,
                         VkrImage *target, UINT target_width, UINT target_height,
                         enum GpuScaleBlitMode mode)
{
    s_fragment.valid = 0;
    s_pipe.valid = 0;
    return vkr_scale_blit(source, source_width, source_height, target, target_width,
                          target_height, (int)mode);
}
static int s_failed;
static int s_warp;
static int s_depth_texture;
static int s_stencil_alias;
static int s_direct_present;
static int s_skip_clean_readback;
/* declined batches by reason: no color surface, begin, guest sync/clip,
 * texture, combiner shader */
static unsigned s_xrej[5];
static int s_xprep_texrej;          /* the last xdraw_prepare failed on a texture */
static unsigned s_texrej_skips;
/* color texture alias rejects: allocation gone, alias uncertain, sync failed,
 * dirty non-exact overlap, dirty overlap beside an exact one, strict bounds, no view */
static unsigned s_arej[7];
static uint32_t s_flip_life;
static uint32_t s_draw_life, s_draws_seen;   /* halo2_gpu_draw_count */
static double s_compile_ms_life;             /* halo2_gpu_compile_ms */
static uint64_t s_wserial;      /* color write order */
static unsigned s_order_wins;
static unsigned s_sync_order_wins;  /* perf10: raced partial overlaps superseded by a newer exact alias */
static int s_shared_ok;          /* this flip went out through the shared texture */
static int s_tex_mips;
static int s_tex_aniso;
static volatile LONG s_device_thread;
static GpuScaleConfig s_pending_scale;
static int s_scale_pending;

#ifdef BRUTEFORCE_D3D11_TESTING
static const char *s_test_fail_stage;
static unsigned s_test_fail_occurrence;

void bruteforce_d3d11_test_fail(const char *stage, unsigned occurrence)
{
    s_test_fail_stage = stage;
    s_test_fail_occurrence = occurrence;
}

static int scale_test_failure(const char *stage)
{
    if (!s_test_fail_stage || strcmp(stage, s_test_fail_stage) != 0 ||
        !s_test_fail_occurrence || --s_test_fail_occurrence)
        return 0;
    s_test_fail_stage = NULL;
    return 1;
}
#else
static int scale_test_failure(const char *stage) { (void)stage; return 0; }
#endif

/* Vulkan reports a lost device as VK_ERROR_DEVICE_LOST from submit or wait; vk_core logs it. */

/* ---- statistics ---------------------------------------------------------- */

static struct {
    unsigned draws, xdraws, tris, uploads, rtt, clears, readbacks, ps_compiles, flips;
    unsigned overlap_rtt;       /* a texture inside a surface but not at its start */
    unsigned vdraws, vraw, vfall, kup, kskip;  /* draw_vsh: drawn, raw streams, CPU, constants */
    unsigned tex_gpu, tex_cpu, tex_bc, tex_direct, tex_pitch, tex_hires;
    unsigned tex_unsupported, tex_unsupported_hits;
    unsigned tex_stale_fallback, tex_soft, tex_stale_surface;
    unsigned snap_copies, snap_shared;  /* snapshot_bound_surface: copies made, draws that shared one */
    unsigned depth_seeds, depth_samples, depth_snapshots, depth_rejected;
    unsigned stencil_samples, stencil_conversions;
    unsigned msaa_resolve_samples;
    unsigned texmode_dep;       /* draws with a bump-env / dot-product stage */
    unsigned guest_uploads, guest_conflicts;
    unsigned present_shared, present_busy;
    unsigned readback_coherent, work_batches, work_waits;
    uint64_t tex_approx_hash_bytes;
    struct { uint64_t calls, bytes, ticks; } guest_reads[GUEST_READ_KINDS];
    uint64_t texture_physical_hits, surface_physical_hits;
    uint64_t vertex_draw_ticks, vertex_prepare_ticks, texture_prepare_ticks;
    double readback_ms;
} s_st;

static unsigned s_q_reads;
static double s_q_wait_ms;
static unsigned s_rep_written, s_rep_flushes;

static double qpc_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart)
        QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static void report_validation_perf(const char *name,
                                   const BruteForceValidationPerfCounters *counters)
{
    fprintf(stderr, "[PERF] %s: %llu calls, %llu accepted, %llu rejected,"
                    " %.3f ms total; VirtualQuery %llu calls, %llu failures,"
                    " %llu regions, %.3f ms\n",
            name,
            (unsigned long long)counters->calls,
            (unsigned long long)counters->accepted,
            (unsigned long long)counters->rejected,
            bruteforce_perf_ticks_ms(counters->total_ticks),
            (unsigned long long)counters->virtual_queries,
            (unsigned long long)counters->query_failures,
            (unsigned long long)counters->regions,
            bruteforce_perf_ticks_ms(counters->query_ticks));
}

static void report_detailed_perf(void)
{
    static uint64_t previous_us;
    BruteForcePerfCounters counters;
    const BruteForceTexturePerfCounters *texture;
    uint64_t report_us;
    unsigned i;

    bruteforce_perf_counters_take(&counters);
    report_us = xbox_HostNowNs() / 1000u;
    report_validation_perf("guest_word", &counters.guest_word);
    report_validation_perf("readable_guest_range", &counters.guest_range);
    static const char *const read_names[GUEST_READ_KINDS] = {
        "color surface", "depth surface", "texels", "palette"
    };
    for (unsigned kind = 0; kind < GUEST_READ_KINDS; ++kind) {
        if (!s_st.guest_reads[kind].calls)
            continue;
        fprintf(stderr, "[PERF] ReadProcessMemory (%s): %llu calls, %llu bytes, %.3f ms\n",
                read_names[kind], (unsigned long long)s_st.guest_reads[kind].calls,
                (unsigned long long)s_st.guest_reads[kind].bytes,
                bruteforce_perf_ticks_ms(s_st.guest_reads[kind].ticks));
    }
    if (s_st.texture_physical_hits)
        fprintf(stderr, "[PERF] physical texture cache: %llu exact hits\n",
                (unsigned long long)s_st.texture_physical_hits);
    if (s_st.surface_physical_hits)
        fprintf(stderr, "[PERF] physical surface shadow: %llu exact hits\n",
                (unsigned long long)s_st.surface_physical_hits);
    if (s_st.vertex_draw_ticks)
        fprintf(stderr, "[PERF] vertex draw: %.3f ms total, %.3f ms preparing pixel state,"
                        " %.3f ms preparing textures and samplers\n",
                bruteforce_perf_ticks_ms(s_st.vertex_draw_ticks),
                bruteforce_perf_ticks_ms(s_st.vertex_prepare_ticks),
                bruteforce_perf_ticks_ms(s_st.texture_prepare_ticks));
    texture = &counters.texture;
    fprintf(stderr, "[PERF] texture cache: %llu lookups, %llu probes,"
                    " %llu key hits, %llu misses, %.3f ms scanning;"
                    " exact %llu checks, %llu hits, %llu source bytes,"
                    " %llu palette bytes, %.3f ms;"
                    " snapshots %llu copies, %llu bytes, %.3f ms;"
                    " rewrites %llu, entry evictions %llu, snapshot evictions %llu,"
                    " failed-upload discards %llu, unsupported hits %llu\n",
            (unsigned long long)texture->lookups,
            (unsigned long long)texture->probes,
            (unsigned long long)texture->key_hits,
            (unsigned long long)texture->key_misses,
            bruteforce_perf_ticks_ms(texture->lookup_ticks),
            (unsigned long long)texture->exact_checks,
            (unsigned long long)texture->exact_hits,
            (unsigned long long)texture->source_compare_bytes,
            (unsigned long long)texture->palette_compare_bytes,
            bruteforce_perf_ticks_ms(texture->exact_ticks),
            (unsigned long long)texture->snapshot_copies,
            (unsigned long long)texture->snapshot_copy_bytes,
            bruteforce_perf_ticks_ms(texture->snapshot_copy_ticks),
            (unsigned long long)texture->rewrites,
            (unsigned long long)texture->evictions,
            (unsigned long long)texture->snapshot_evictions,
            (unsigned long long)texture->discards,
            (unsigned long long)texture->unsupported_hits);
    fprintf(stderr, "[PERF-SHADER] kind=pixel-compile calls=%llu failures=%llu"
                    " elapsed_ms=%.3f window_start_us=%llu window_end_us=%llu\n",
            (unsigned long long)counters.pixel_shader_compile.calls,
            (unsigned long long)counters.pixel_shader_compile.failures,
            bruteforce_perf_ticks_ms(counters.pixel_shader_compile.ticks),
            (unsigned long long)previous_us, (unsigned long long)report_us);
    for (i = 0; i < BRUTEFORCE_PERF_MAX_CALLERS; ++i) {
        const BruteForceSubmitPerfCounter *pfb = &counters.pfb[i];
        const BruteForceSubmitPerfCounter *put = &counters.put[i];
        if (pfb->calls)
            fprintf(stderr, "[PERF-SUBMIT] kind=pfb site=%08X caller=%08X"
                            " calls=%llu elapsed_ms=%.3f window_start_us=%llu window_end_us=%llu\n",
                    pfb->site, pfb->caller, (unsigned long long)pfb->calls,
                    bruteforce_perf_ticks_ms(pfb->ticks),
                    (unsigned long long)previous_us, (unsigned long long)report_us);
        if (put->calls)
            fprintf(stderr, "[PERF-SUBMIT] kind=put site=%08X caller=%08X"
                            " calls=%llu elapsed_ms=%.3f window_start_us=%llu window_end_us=%llu\n",
                    put->site, put->caller, (unsigned long long)put->calls,
                    bruteforce_perf_ticks_ms(put->ticks),
                    (unsigned long long)previous_us, (unsigned long long)report_us);
    }
    if (counters.pfb_overflow || counters.put_overflow)
        fprintf(stderr, "[PERF-SUBMIT] caller table overflow: pfb=%llu put=%llu\n",
                (unsigned long long)counters.pfb_overflow,
                (unsigned long long)counters.put_overflow);
    previous_us = report_us;
}

/* Frames the game has completed so far (debug FPS counter, overlay.c). */
uint32_t halo2_gpu_flip_count(void) { return *(volatile uint32_t *)&s_flip_life; }

/* Draws and pixel-shader build time since start, for the frame rate's Auto
 * setting (main.c): it judges only windows that draw a scene and are not
 * building shaders. Read from another thread; a stale value is harmless. */
uint32_t halo2_gpu_draw_count(void) { return *(volatile uint32_t *)&s_draw_life; }
double halo2_gpu_compile_ms(void) { return *(volatile double *)&s_compile_ms_life; }

static void stats_flip(void)
{
    static double last;
    double now = qpc_ms();
    s_st.flips++;
    s_flip_life++;
    s_draw_life += s_st.draws - s_draws_seen;
    s_draws_seen = s_st.draws;
    if (!last)
        last = now;
    if (now - last >= 10000.0) {
        fprintf(stderr, "[GPU-D3D11] declined batches: no color surface %u, begin %u,"
                        " guest sync/clip %u, texture %u (%u not sent to the CPU), combiner %u\n",
                s_xrej[0], s_xrej[1], s_xrej[2], s_xrej[3], s_texrej_skips, s_xrej[4]);
        fprintf(stderr, "[GPU-D3D11] alias rejects: allocation %u, uncertain %u, sync %u,"
                        " dirty non-exact %u, dirty beside exact %u, bounds %u, view %u\n",
                s_arej[0], s_arej[1], s_arej[2], s_arej[3], s_arej[4], s_arej[5], s_arej[6]);
        fprintf(stderr, "[GPU-D3D11] texture fallbacks: stale cache %u, soft stage %u, stale surface %u;"
                        " dot/bump-env stage draws %u; raced overlaps won by order %u\n",
                s_st.tex_stale_fallback, s_st.tex_soft, s_st.tex_stale_surface, s_st.texmode_dep,
                s_sync_order_wins);
        {
            extern unsigned s_relayout_rb_n(void), s_relayout_rb_fail_n(void);
            extern unsigned arb_stat(int);
            extern unsigned rla_stat(int);
            fprintf(stderr, "[GPU-D3D11] relayout readbacks %u, failed %u, write-order wins %u;"
                            " delayed readbacks %u done %u dropped %u; msaa-resolve samples %u;"
                            " queued relayouts %u landed %u dropped %u early %u sync %u covered %u deferred %u behind %u\n",
                    s_relayout_rb_n(), s_relayout_rb_fail_n(), s_order_wins,
                    arb_stat(0), arb_stat(1), arb_stat(2), s_st.msaa_resolve_samples,
                    rla_stat(0), rla_stat(1), rla_stat(2), rla_stat(3), rla_stat(4), rla_stat(5), rla_stat(7), rla_stat(8));
        }
        fprintf(stderr, "[GPU-D3D11] %u flips: %u draws (%u extended, %u vertex programs"
                        " [%u raw], %u back to the CPU), %u triangles, %u uploads,"
                        " %u render-to-texture, %u overlapping, %u clears, %u pixel shaders"
                        " compiled, constants %u uploaded %u skipped, readback %.2f ms/flip,"
                        " %u visibility reads waiting %.1f ms, %u reports written"
                        " asynchronously (%u polls found one pending),"
                        " textures GPU %u CPU %u BC %u direct %u, %u stale pitches,"
                        " %u hi-res replacements, unsupported %u (%u cached),"
                        " depth seeds %u samples %u snapshots %u rejected %u,"
                        " stencil aliases %u conversions %u,"
                        " guest uploads %u conflicts %u,"
                        " shared presents %u busy %u,"
                        " readback copies %u coherent %u, GPU batches %u waits %u,"
                        " %llu approximate texture-hash bytes\n",
                s_st.flips, s_st.draws, s_st.xdraws, s_st.vdraws, s_st.vraw, s_st.vfall,
                s_st.tris, s_st.uploads, s_st.rtt, s_st.overlap_rtt, s_st.clears,
                s_st.ps_compiles, s_st.kup, s_st.kskip,
                s_st.flips ? s_st.readback_ms / s_st.flips : 0.0,
                s_q_reads, s_q_wait_ms, s_rep_written, s_rep_flushes,
                s_st.tex_gpu, s_st.tex_cpu, s_st.tex_bc, s_st.tex_direct, s_st.tex_pitch,
                s_st.tex_hires, s_st.tex_unsupported, s_st.tex_unsupported_hits,
                s_st.depth_seeds, s_st.depth_samples, s_st.depth_snapshots, s_st.depth_rejected,
                s_st.stencil_samples, s_st.stencil_conversions,
                s_st.guest_uploads, s_st.guest_conflicts,
                s_st.present_shared, s_st.present_busy,
                s_st.readbacks, s_st.readback_coherent, s_st.work_batches, s_st.work_waits,
                (unsigned long long)s_st.tex_approx_hash_bytes);
        if (g_bruteforce_perf_counters_enabled)
            report_detailed_perf();
        s_q_reads = 0;
        s_q_wait_ms = 0.0;
        s_rep_written = s_rep_flushes = 0;
        memset(&s_st, 0, sizeof s_st);
        s_draws_seen = 0;
        last = now;
    }
}

/* ---- shaders ------------------------------------------------------------- */

#define SHADER_COMPILE_FLAGS 0x5600u   /* cache key tag: SPIR-V blobs (VKD1) */

/* HLSL to a SPIR-V blob (glslang, vk_hlsl.cpp); the blob is what the disk cache keeps. */
#define BLOB_SIZE(b) (sizeof(VkdShaderBlob) + (size_t)(b)->nwords * 4)
static int compile(const char *src, size_t len, const char *name, const char *entry,
                   const char *target, VkdShaderBlob **out)
{
    char *log = NULL;
    *out = vkd_hlsl_compile(src, len, name, entry, target, &log);
    if (!*out) {
        fprintf(stderr, "[GPU-VK] shader %s/%s failed: %s\n", name, entry, log ? log : "?");
        free(log);
        return 0;
    }
    free(log);
    return 1;
}
/* a shader object from a compiled blob (NULL: none) */
static VkrShader *shader_from_blob(const void *blob, size_t size)
{
    const VkdShaderBlob *b = (const VkdShaderBlob *)blob;
    if (!b || size < sizeof *b || b->magic != VKD_SHADER_MAGIC || BLOB_SIZE(b) > size) return NULL;
    return vkr_shader_spirv(b);
}
/* compiles straight to a shader object (built-in shaders) */
static VkrShader *build_shader(const char *src, const char *name, const char *entry, const char *target)
{
    VkdShaderBlob *b = NULL;
    VkrShader *s;
    if (!compile(src, strlen(src), name, entry, target, &b)) return NULL;
    s = shader_from_blob(b, BLOB_SIZE(b));
    free(b);
    if (s && getenv("VKR_SHADER_NAMES")) fprintf(stderr, "[GPU-VK] built-in shader %llx = %s (%s)\n",
                                                 (unsigned long long)s->id, name ? name : "?", entry ? entry : "?");
    return s;
}

/* Screen-space batches (base interface): stage 0 times the diffuse colour,
 * as the CPU path's raster_indexed. */
static const char s_base_hlsl[] =
GPU_WINDOW_CLIP_HLSL
GPU_SHADOW_HLSL
"cbuffer B : register(b0) { float4 surf; float4 texinfo; float4 alpha; float4 depth; };\n"
"struct VSIn { float4 p : POSITION; float4 c : COLOR; float2 uv : TEXCOORD; };\n"
"struct PSIn { float4 p : SV_Position; float4 c : COLOR; float2 uv : TEXCOORD; };\n"
"PSIn vs_main(VSIn i) {\n"
"  PSIn o;\n"
"  float w = (i.p.w > 0.0) ? 1.0 / i.p.w : 1.0;\n"
"  float x = i.p.x * surf.z * 2.0 - 1.0;\n"
"  float y = 1.0 - i.p.y * surf.w * 2.0;\n"
"  float z = (i.p.z - depth.x) * depth.y;\n"
"  o.p = float4(x * w, y * w, z * w, w);\n"
/* reversed depth (VKR_RZ): 0.0009765625 over the depth word, per corner */
"  if (depth.z > 1.5) o.p.z = z * 16777215.0 > 0.0009765625 ? w * 0.0009765625 / (z * 16777215.0) : 0.0009765625;\n"
"  o.c = i.c;\n"
"  o.uv = i.uv * texinfo.xy;\n"
"  return o;\n"
"}\n"
"Texture2D t0 : register(t0);\n"
"SamplerState s0 : register(s0);\n"
"float4 ps_main(PSIn i) : SV_Target {\n"
"  if (!window_allows(i.p.xy)) discard;\n"
"  float4 c = i.c;\n"
"  if (texinfo.z > 0.5) {\n"
"    float4 t = t0.Sample(s0, i.uv);\n"
"    if (texinfo.w > 0.5) t = shadow_compare(depth.z > 1.5 ? min(0.0009765625 / max(t.r, 1e-30), 16777215.0)\n"
"                                            : t.r * 16777215.0, 0.0, (uint)texinfo.w - 1).xxxx;\n"
"    c *= t;\n"
"  }\n"
"  if (alpha.z > 0.5) { int v = (int)(c.a * 255.0 + 0.5), r = (int)alpha.y; int f = (int)alpha.x;\n"
"    bool ok = (f == 7) || (f == 1 && v < r) || (f == 2 && v == r) || (f == 3 && v <= r)\n"
"      || (f == 4 && v > r) || (f == 5 && v != r) || (f == 6 && v >= r);\n"
"    if (!ok) discard; }\n"
"  return c;\n"
"}\n";

typedef struct {
    float surf[4], tex[4], alpha[4], depth[4];
} BaseConsts;

/* Transformed batches (extended interface): the executor's vertices, in
 * surface pixels with 1/w, mapped to an affine image of clip space so the
 * texture coordinates interpolate perspective-correctly. */
static const char s_xvs_hlsl[] =
GPU_RC_CBUFFER
"struct VSIn { float4 p : POSITION; float4 d0 : COLOR0; float4 d1 : COLOR1;\n"
"  float4 fog : TEXCOORD4; float4 tc0 : TEXCOORD0; float4 tc1 : TEXCOORD1;\n"
"  float4 tc2 : TEXCOORD2; float4 tc3 : TEXCOORD3; };\n"
"struct VSOut { float4 p : SV_Position; noperspective float4 d0 : COLOR0;\n"
"  noperspective float4 d1 : COLOR1; noperspective float fog : FOG;\n"
"  float4 tc0 : TEXCOORD0; float4 tc1 : TEXCOORD1;\n"
"  float4 tc2 : TEXCOORD2; float4 tc3 : TEXCOORD3; float fogp : FOG1; };\n"
"VSOut vs_main(VSIn i) {\n"
"  VSOut o;\n"
"  float w = (i.p.w > 0.0) ? 1.0 / i.p.w : 1.0;\n"
"  float x = i.p.x * surf.z * 2.0 - 1.0;\n"
"  float y = 1.0 - i.p.y * surf.w * 2.0;\n"
"  float zr = (i.p.z - depth.x) * depth.y;\n"
"  float z = depth.z > 0.5 && depth.z < 1.5 ? saturate(zr) : zr;\n"
"  o.p = float4(x * w, y * w, z * w, w);\n"
/* reversed depth (VKR_RZ): 0.0009765625 over the depth word, per corner (exact for the w-buffer, which is linear on
 * screen in 1 / w), the decal bias first (rc_hlsl.c) */
"  if (depth.z > 1.5) { float v = zr; if (depth.w > 0.0) v -= clamp(v * depth.w, 2.0 / 16777215.0, 64.0 / 16777215.0);\n"
"    o.p.z = v * 16777215.0 > 0.0009765625 ? w * 0.0009765625 / (v * 16777215.0) : 0.0009765625; }\n"
"  o.d0 = i.d0; o.d1 = i.d1; o.fog = i.fog.x; o.fogp = i.fog.x;\n"
"  o.tc0 = i.tc0; o.tc1 = i.tc1; o.tc2 = i.tc2; o.tc3 = i.tc3;\n"
"  return o;\n"
"}\n";

static VkDevice s_dev;              /* vkr.dev once the renderer is ready */
static VkrShader *s_base_vs, *s_xvs;
static VkrShader *s_base_ps;
static RLayout s_base_layout_obj, s_xlayout_obj;
static const RLayout *s_base_layout, *s_xlayout;
static RCBuf *s_base_cb, *s_xcb, *s_window_cb;
static RRaster s_rs_obj, s_rs_cull_obj[2][2], s_rs_bias_obj, s_rs_cull_bias_obj[2][2];
static const RRaster *s_rs;
static const RRaster *s_rs_cull[2][2];  /* [cull back][front counter-clockwise] */
/* Depth-biased twins for blended LEQUAL draws that write no depth (Halo 2's
 * light and decal passes over already-drawn surfaces). Without the bias
 * those passes depth-fight the surface and cut off on hard, flickering
 * edges (fire glow, corridor lights; tested 2026-11-18). On by default;
 * RECOMP_GPU_DECAL_BIAS=0 disables, =<units>,<slope> tunes (default -64,-1);
 * RECOMP_GPU_DECAL_BIAS_FILE=<path> applies it only while that file exists. */
static const RRaster *s_rs_bias, *s_rs_cull_bias[2][2];

#define MAX_PS 4096     /* past this a new material is not drawn; the shipped list alone has over 1,100 keys */
typedef struct { GpuRcKey key; VkrShader *ps; } PsEntry;
static PsEntry *s_ps;
static int s_nps;
/* Hash index over s_ps (open addressing, 0 = empty, else index + 1). Every
 * draw looks its combiner shader up; a linear memcmp over hundreds of keys
 * cost about 3 ms a frame in Halo 2 gameplay. */
#define PS_INDEX_SIZE 16384
static uint16_t s_ps_index[PS_INDEX_SIZE];

static uint32_t rc_key_hash(const GpuRcKey *k)
{
    /* in memory only; eight bytes a step, since every draw comes here (vk_core.c key_hash) */
    const uint8_t *b = (const uint8_t *)k;
    uint64_t h = 0x9E3779B97F4A7C15ull, w;
    size_t i = 0;
    for (; i + 8 <= sizeof *k; i += 8) {
        memcpy(&w, b + i, 8);
        h = (h ^ w) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 32;
    }
    for (; i < sizeof *k; i++)
        h = (h ^ b[i]) * 0x100000001B3ull;
    return (uint32_t)(h ^ h >> 29);
}

/* ---- combiner shader prebuild ---------------------------------------------
 * Every combiner key the game has used is appended to <cache>\keys.bin (and a
 * release can ship a starter list as shader_keys.bin beside the game). At
 * launch, background threads compile every listed key that is not yet in the
 * persistent cache, so a shader is built before the game first needs it
 * instead of stalling that frame for 25-50 ms. The render thread never waits
 * for them: a key it needs before its turn compiles there as before. */
void halo2_install_root(char *buf, size_t n);
#define RC_KEYS_MAGIC "H2RCKEY1"
typedef struct { char magic[8]; uint32_t key_size, reserved; } RcKeysHeader;
static GpuRcKey *s_pre_keys;
static volatile LONG s_pre_n, s_pre_next, s_pre_built, s_pre_done_threads;
static volatile LONG s_pre_running, s_pre_done_keys, s_pre_background;
static LONG s_pre_threads;
static double s_pre_started;
static CRITICAL_SECTION s_keylog_lock;
static FILE *s_keylog;
static uint32_t *s_known_hash;  /* hashes of keys already in a list */
static int s_nknown, s_known_cap;

static int known_has(uint32_t h)
{
    int i;
    for (i = 0; i < s_nknown; i++)
        if (s_known_hash[i] == h)
            return 1;
    return 0;
}

static void known_add(uint32_t h)
{
    if (s_nknown == s_known_cap) {
        int cap = s_known_cap ? s_known_cap * 2 : 1024;
        uint32_t *n = (uint32_t *)realloc(s_known_hash, cap * sizeof *n);
        if (!n)
            return;
        s_known_hash = n;
        s_known_cap = cap;
    }
    s_known_hash[s_nknown++] = h;
}

/* Adds a list's new keys; returns how many, -1 when missing, -2 when it is
 * from a build with another key layout. */
static int read_key_list(const wchar_t *path, GpuRcKey **keys, int *n, int *cap)
{
    FILE *f = _wfopen(path, L"rb");
    RcKeysHeader h;
    GpuRcKey k;
    int added = 0;
    if (!f)
        return -1;
    if (fread(&h, sizeof h, 1, f) != 1 || memcmp(h.magic, RC_KEYS_MAGIC, 8) ||
        h.key_size != sizeof(GpuRcKey)) {
        fclose(f);
        return -2;
    }
    while (fread(&k, sizeof k, 1, f) == 1) {
        uint32_t hash;
        gpu_rc_key_clean(&k);
        hash = rc_key_hash(&k);
        if (known_has(hash))
            continue;
        if (*n == *cap) {
            int c = *cap ? *cap * 2 : 1024;
            GpuRcKey *m = (GpuRcKey *)realloc(*keys, c * sizeof *m);
            if (!m)
                break;
            *keys = m;
            *cap = c;
        }
        (*keys)[(*n)++] = k;
        known_add(hash);
        added++;
    }
    fclose(f);
    return added;
}

/* The shaders are there: now the pipelines made of them (vk_core.c), from the list beside the game files. */
static void prewarm_pipes(void)
{
    char root[MAX_PATH], path[MAX_PATH + 32];
    halo2_install_root(root, sizeof root);
    snprintf(path, sizeof path, "%s/vk_pipes_pack.bin", root);
    vkr_pipes_prewarm(path);
}

static DWORD WINAPI rc_prebuild_worker(LPVOID arg)
{
    static const char name[] = "rc", entry[] = "ps_main", target[] = "ps_5_0";
    char *src = (char *)malloc(64 * 1024);
    int idle;
    (void)arg;
    idle = s_pre_background;
    SetThreadPriority(GetCurrentThread(),
                      idle ? THREAD_PRIORITY_IDLE : THREAD_PRIORITY_NORMAL);
    while (src) {
        LONG i = InterlockedIncrement(&s_pre_next) - 1;
        size_t len;
        VkdShaderBlob *blob = NULL;
        if (i >= s_pre_n)
            break;
        if (!idle && s_pre_background) {     /* the player went on: give way to the game */
            idle = 1;
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
        }
        len = gpu_rc_hlsl(&s_pre_keys[i], src, 64 * 1024);
        if (!len) {
            InterlockedIncrement(&s_pre_done_keys);
            continue;
        }
        if (compile(src, len, name, entry, target, &blob)) {
            gpu_pscache_store(src, len, name, entry, target, SHADER_COMPILE_FLAGS, blob, BLOB_SIZE(blob));
            InterlockedIncrement(&s_pre_built);
        }
        free(blob);
        InterlockedIncrement(&s_pre_done_keys);
    }
    free(src);
    if (InterlockedIncrement(&s_pre_done_threads) == s_pre_threads) {
        InterlockedExchange(&s_pre_running, 0);
        fprintf(stderr, "[GPU-PSCACHE] prebuild done: %ld of %ld shaders compiled in %.1f s\n",
                (long)s_pre_built, (long)s_pre_n, (qpc_ms() - s_pre_started) / 1000.0);
        prewarm_pipes();
    }
    return 0;
}

/* The shaders this PC has built that the shipped starter list does not have,
 * written into the log at each start as "[SHADER-KEY] H2K1 <base64 key>".
 * RecompLauncher sends the newest .log with a player's report, and a log is
 * what a player attaches to an issue, so every report carries the player's
 * whole collection, not one session's; scripts/merge_shader_keys.py folds
 * them into installer/shader_keys.bin for the next release. A key is only
 * the combiner state (no paths, names or hardware). At most 3000 lines. */
#define RC_KEYS_LOG_MAX 3000
static void rc_log_extra_keys(const wchar_t *mine_path, const wchar_t *seed_path)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint32_t *seed = NULL, *seen = NULL;
    int nseed = 0, cseed = 0, nseen = 0, cseen = 0, logged = 0, total = 0, i;
    RcKeysHeader h;
    GpuRcKey k;
    FILE *f;

    if (seed_path && (f = _wfopen(seed_path, L"rb")) != NULL) {
        if (fread(&h, sizeof h, 1, f) == 1 && !memcmp(h.magic, RC_KEYS_MAGIC, 8) &&
            h.key_size == sizeof(GpuRcKey))
            while (fread(&k, sizeof k, 1, f) == 1) {
                if (nseed == cseed) {
                    int c = cseed ? cseed * 2 : 1024;
                    uint32_t *m = (uint32_t *)realloc(seed, c * sizeof *m);
                    if (!m) break;
                    seed = m; cseed = c;
                }
                gpu_rc_key_clean(&k);
                seed[nseed++] = rc_key_hash(&k);
            }
        fclose(f);
    }
    if (!(f = _wfopen(mine_path, L"rb"))) {
        free(seed);
        return;
    }
    if (fread(&h, sizeof h, 1, f) != 1 || memcmp(h.magic, RC_KEYS_MAGIC, 8) ||
        h.key_size != sizeof(GpuRcKey)) {
        fclose(f);
        free(seed);
        return;
    }
    while (fread(&k, sizeof k, 1, f) == 1) {
        uint32_t hash;
        gpu_rc_key_clean(&k);
        hash = rc_key_hash(&k);
        char line[(sizeof k + 2) / 3 * 4 + 1];
        const uint8_t *b = (const uint8_t *)&k;
        size_t j, o = 0;
        int dup = 0;
        for (i = 0; i < nseed && !dup; i++) dup = seed[i] == hash;
        for (i = 0; i < nseen && !dup; i++) dup = seen[i] == hash;
        if (dup)
            continue;
        if (nseen == cseen) {
            int c = cseen ? cseen * 2 : 1024;
            uint32_t *m = (uint32_t *)realloc(seen, c * sizeof *m);
            if (!m) break;
            seen = m; cseen = c;
        }
        seen[nseen++] = hash;
        total++;
        if (logged >= RC_KEYS_LOG_MAX)
            continue;
        for (j = 0; j < sizeof k; j += 3) {
            uint32_t v = (uint32_t)b[j] << 16 | (j + 1 < sizeof k ? (uint32_t)b[j + 1] << 8 : 0) |
                         (j + 2 < sizeof k ? b[j + 2] : 0);
            line[o++] = b64[v >> 18 & 63];
            line[o++] = b64[v >> 12 & 63];
            line[o++] = j + 1 < sizeof k ? b64[v >> 6 & 63] : '=';
            line[o++] = j + 2 < sizeof k ? b64[v & 63] : '=';
        }
        line[o] = 0;
        fprintf(stderr, "[SHADER-KEY] H2K1 %s\n", line);
        logged++;
    }
    fclose(f);
    fprintf(stderr, "[SHADER-KEYS] %d shader%s built here that shader_keys.bin does not have"
                    " (%d in this log; key %u bytes)\n",
            total, total == 1 ? "" : "s", logged, (unsigned)sizeof(GpuRcKey));
    free(seed);
    free(seen);
}

/* Keeps only the listed shaders the disk cache does not have yet, then
 * builds them. With RC_PREBUILD_PAUSE or more to build -- a first start, or
 * the first after a release grew the starter list -- the overlay pauses the
 * game behind a "PREPARING SHADERS" panel (overlay.c) and every core builds
 * at normal priority; built in the background instead, two threads took a
 * 2-core laptop's intro video from 30 to 26 fps for the whole build. A few
 * build quietly on one idle-priority thread. A player who goes on from the
 * panel sends the rest to idle priority (halo2_shader_build_background). */
#define RC_PREBUILD_PAUSE 20
static DWORD WINAPI rc_prebuild_scan(LPVOID arg)
{
    static const char name[] = "rc", entry[] = "ps_main", target[] = "ps_5_0";
    char *src = (char *)malloc(64 * 1024);
    LONG i, keep = 0;
    int threads;
    SYSTEM_INFO si;
    (void)arg;
    for (i = 0; src && i < s_pre_n; i++) {
        size_t len = gpu_rc_hlsl(&s_pre_keys[i], src, 64 * 1024);
        if (len && !gpu_pscache_has(src, len, name, entry, target, SHADER_COMPILE_FLAGS))
            s_pre_keys[keep++] = s_pre_keys[i];
    }
    free(src);
    GetSystemInfo(&si);
    if (keep >= RC_PREBUILD_PAUSE) {
        threads = (int)si.dwNumberOfProcessors;
        if (threads > 8) threads = 8;
    } else {
        threads = 1;
        InterlockedExchange(&s_pre_background, 1);
    }
    if (threads < 1) threads = 1;
    fprintf(stderr, "[GPU-PSCACHE] %ld shaders to build (%ld already built), %d thread%s%s\n",
            (long)keep, (long)(s_pre_n - keep), threads, threads == 1 ? "" : "s",
            keep >= RC_PREBUILD_PAUSE ? ", game paused" : " in the background");
    InterlockedExchange(&s_pre_n, keep);
    if (!keep) {
        InterlockedExchange(&s_pre_running, 0);
        prewarm_pipes();
        return 0;
    }
    s_pre_threads = threads;
    for (i = 0; i < threads; i++) {
        HANDLE t = CreateThread(NULL, 0, rc_prebuild_worker, NULL, 0, NULL);
        if (t)
            CloseHandle(t);
        else
            InterlockedDecrement(&s_pre_threads);
    }
    if (!s_pre_threads)
        InterlockedExchange(&s_pre_running, 0);
    return 0;
}

/* For the overlay's "PREPARING SHADERS" panel: 1 while shaders are being
 * built and the game should wait for them (not once sent to the background);
 * *done of *total built so far. */
int halo2_shader_build_status(int *done, int *total)
{
    LONG n = s_pre_n, d = s_pre_done_keys;
    if (done) *done = (int)(d < n ? d : n);
    if (total) *total = (int)n;
    return s_pre_running && !s_pre_background && n >= RC_PREBUILD_PAUSE;
}

/* The player went on: what is left builds at idle priority behind the game. */
void halo2_shader_build_background(void)
{
    InterlockedExchange(&s_pre_background, 1);
}

static void rc_prebuild_start(void)
{
    const wchar_t *dir = gpu_pscache_directory();
    wchar_t path[MAX_PATH + 64], wroot[MAX_PATH], seed_path[MAX_PATH + 64] = L"";
    char root[MAX_PATH];
    GpuRcKey *keys = NULL;
    int n = 0, cap = 0, mine, seed = -1, threads, i;
    SYSTEM_INFO si;

    if (!dir)
        return;
    InitializeCriticalSection(&s_keylog_lock);
    _snwprintf_s(path, MAX_PATH + 64, _TRUNCATE, L"%ls\\keys.bin", dir);
    mine = read_key_list(path, &keys, &n, &cap);
    halo2_install_root(root, sizeof root);
    if (MultiByteToWideChar(CP_ACP, 0, root, -1, wroot, MAX_PATH)) {
        _snwprintf_s(seed_path, MAX_PATH + 64, _TRUNCATE, L"%ls\\shader_keys.bin", wroot);
        seed = read_key_list(seed_path, &keys, &n, &cap);
        {   /* the shipped vertex shaders (and any other cache entries) recorded in play */
            wchar_t pack[MAX_PATH + 64];
            _snwprintf_s(pack, MAX_PATH + 64, _TRUNCATE, L"%ls\\shader_vs_pack.bin", wroot);
            gpu_pscache_import_pack(pack);
        }
    }
    if (seed < 0)
        seed = 0;
    /* Our own list: append to it, or start it when missing or from another build. */
    s_keylog = _wfopen(path, mine >= 0 ? L"ab" : L"wb");
    if (s_keylog && mine < 0) {
        RcKeysHeader h;
        memset(&h, 0, sizeof h);
        memcpy(h.magic, RC_KEYS_MAGIC, 8);
        h.key_size = sizeof(GpuRcKey);
        fwrite(&h, sizeof h, 1, s_keylog);
    }
    if (s_keylog)                /* the starter list's keys join ours */
        for (i = n - seed; i < n; i++)
            fwrite(&keys[i], sizeof keys[i], 1, s_keylog);
    if (s_keylog)
        fflush(s_keylog);
    fprintf(stderr, "[GPU-PSCACHE] %d known combiner shaders (%d from shader_keys.bin)\n",
            n, seed);
    rc_log_extra_keys(path, seed_path[0] ? seed_path : NULL);
    if (!n) {
        free(keys);
        return;
    }
    (void)si; (void)threads; (void)i;
    s_pre_keys = keys;
    s_pre_n = n;
    s_pre_started = qpc_ms();
    InterlockedExchange(&s_pre_running, 1);
    {
        HANDLE t = CreateThread(NULL, 0, rc_prebuild_scan, NULL, 0, NULL);
        if (t)
            CloseHandle(t);
        else
            InterlockedExchange(&s_pre_running, 0);
    }
}

/* A key the render thread just built: add it to the list for next launch. */
static void rc_key_record(const GpuRcKey *k)
{
    uint32_t h;
    if (!s_keylog)
        return;
    h = rc_key_hash(k);
    EnterCriticalSection(&s_keylog_lock);
    if (!known_has(h)) {
        known_add(h);
        fwrite(k, sizeof *k, 1, s_keylog);
        fflush(s_keylog);
    }
    LeaveCriticalSection(&s_keylog_lock);
}

static VkrShader *get_rc_shader(const GpuRcKey *k)
{
    double t0;
    int hit, have_ckey = 0;
    unsigned char ckey[32] = { 0 };
    static char src[64 * 1024];
    static const char name[] = "rc", entry[] = "ps_main", target[] = "ps_5_0";
    size_t len, cached_size = 0;
    void *cached = NULL;
    VkdShaderBlob *blob = NULL;
    VkrShader *ps = NULL;
    double started;
    uint64_t perf_started;
    int perf = g_bruteforce_perf_counters_enabled;
    int i;

    {
        uint32_t slot = rc_key_hash(k) & (PS_INDEX_SIZE - 1);
        for (; s_ps_index[slot]; slot = (slot + 1) & (PS_INDEX_SIZE - 1)) {
            i = s_ps_index[slot] - 1;
            if (!memcmp(&s_ps[i].key, k, sizeof *k))
                return s_ps[i].ps;
        }
    }
    if (s_nps == MAX_PS)
        return NULL;
    len = gpu_rc_hlsl(k, src, sizeof src);
    if (!len)
        return NULL;
    {   /* debug: RECOMP_DEBUG_RC_DUMP=<dir> saves each new combiner shader's HLSL */
        const char *dd = getenv("RECOMP_DEBUG_RC_DUMP");
        if (dd && *dd) {
            char p[512];
            FILE *f;
            snprintf(p, sizeof p, "%s\\rc_%03d_%08X_%08X_%08X.hlsl", dd, s_nps,
                     k->control, k->final0, k->final1);
            f = fopen(p, "wb");
            if (f) { fwrite(src, 1, len, f); fclose(f); }
        }
    }
    started = qpc_ms();
    t0 = vkr_t0();
    hit = gpu_pscache_load(src, len, name, entry, target, SHADER_COMPILE_FLAGS, &cached, &cached_size);
    have_ckey = gpu_pscache_last_key(ckey);
    vkr_t1(VKR_T_CACHE, t0);
    if (hit) {
        ps = shader_from_blob(cached, cached_size);
        free(cached);
        if (!ps)
            fprintf(stderr, "[GPU-PSCACHE] cached shader rejected; recompiling\n");
    }
    if (!ps) {
        started = qpc_ms();
        perf_started = perf ? bruteforce_perf_clock() : 0;
        if (g_rpz_on > 0) rpz_count(RPZ_SHADER_COMPILE, 1);
        t0 = vkr_t0();
        hit = compile(src, len, name, entry, target, &blob);
        vkr_t1(VKR_T_COMPILE, t0);
        if (!hit) {
            if (perf)
                bruteforce_perf_record_pixel_shader_compile(
                    0, bruteforce_perf_clock() - perf_started);
            return NULL;
        }
        ps = shader_from_blob(blob, BLOB_SIZE(blob));
        if (!ps) {
            if (perf)
                bruteforce_perf_record_pixel_shader_compile(
                    0, bruteforce_perf_clock() - perf_started);
            fprintf(stderr, "[GPU-VK] combiner shader module failed\n");
            free(blob);
            return NULL;
        }
        if (perf)
            bruteforce_perf_record_pixel_shader_compile(
                1, bruteforce_perf_clock() - perf_started);
        s_st.ps_compiles++;
        s_compile_ms_life += qpc_ms() - started;
        if (gpu_pscache_enabled()) {
            fprintf(stderr, "[GPU-PSCACHE] compiled in %.3f ms\n", qpc_ms() - started);
            gpu_pscache_store(src, len, name, entry, target, SHADER_COMPILE_FLAGS,
                              blob, BLOB_SIZE(blob));
        }
        free(blob);
    }
    ps->has_ckey = have_ckey;
    memcpy(ps->ckey, ckey, sizeof ps->ckey);
    s_ps[s_nps].key = *k;
    s_ps[s_nps].ps = ps;
    {
        uint32_t slot = rc_key_hash(k) & (PS_INDEX_SIZE - 1);
        while (s_ps_index[slot])
            slot = (slot + 1) & (PS_INDEX_SIZE - 1);
        s_ps_index[slot] = (uint16_t)(s_nps + 1);
    }
    s_nps++;
    rc_key_record(k);
    return ps;
}

/* ---- device -------------------------------------------------------------- */

static void park_clear(void);
static void msaa_query_device(void);
static void layout_el(RLayout *l, const char *name, VkFormat f, uint32_t slot, uint32_t off)
{
    RInputEl *e = &l->el[l->n++];
    size_t n = strlen(name);    /* per draw: a plain copy, not snprintf (1% of the GPU thread on the X55) */
    if (n >= sizeof e->name) n = sizeof e->name - 1;
    memcpy(e->name, name, n);
    e->name[n] = 0;
    e->format = f;
    e->slot = slot;
    e->offset = off;
}

static int ensure_device_for_scale(int scale_requested)
{
    if (s_failed)
        return 0;
    if (s_dev)
        return !scale_requested || vkr_scale_init();
    s_failed = 1;               /* until everything below has worked */
    if (!vkr_init()) {
        fprintf(stderr, "[GPU-VK] no Vulkan device\n");
        return 0;
    }
    InterlockedExchange(&s_device_thread, (LONG)GetCurrentThreadId());
    gpu_vsh_rz = vkr_rz();      /* reversed depth (needs the device's formats): before the first vertex shader */
    msaa_query_device();
    rs_reset();
    s_base_vs = build_shader(s_base_hlsl, "base", "vs_main", "vs_5_0");
    s_base_ps = build_shader(s_base_hlsl, "base", "ps_main", "ps_5_0");
    s_xvs = build_shader(s_xvs_hlsl, "xvs", "vs_main", "vs_5_0");
    /* base: POSITION float4 | COLOR bgra8 | TEXCOORD float2 */
    s_base_layout_obj.n = 0;
    layout_el(&s_base_layout_obj, "POSITION0", VK_FORMAT_R32G32B32A32_SFLOAT, 0, 0);
    layout_el(&s_base_layout_obj, "COLOR0", VK_FORMAT_B8G8R8A8_UNORM, 0, 16);
    layout_el(&s_base_layout_obj, "TEXCOORD0", VK_FORMAT_R32G32_SFLOAT, 0, 20);
    s_base_layout = &s_base_layout_obj;
    /* Nv2aXVertex: x y z rhw | d0 | d1 | fog pad[3] | tc[4]. */
    s_xlayout_obj.n = 0;
    layout_el(&s_xlayout_obj, "POSITION0", VK_FORMAT_R32G32B32A32_SFLOAT, 0, 0);
    layout_el(&s_xlayout_obj, "COLOR0", VK_FORMAT_R32G32B32A32_SFLOAT, 0, 16);
    layout_el(&s_xlayout_obj, "COLOR1", VK_FORMAT_R32G32B32A32_SFLOAT, 0, 32);
    layout_el(&s_xlayout_obj, "TEXCOORD4", VK_FORMAT_R32G32B32A32_SFLOAT, 0, 48);
    layout_el(&s_xlayout_obj, "TEXCOORD0", VK_FORMAT_R32G32B32A32_SFLOAT, 0, 64);
    layout_el(&s_xlayout_obj, "TEXCOORD1", VK_FORMAT_R32G32B32A32_SFLOAT, 0, 80);
    layout_el(&s_xlayout_obj, "TEXCOORD2", VK_FORMAT_R32G32B32A32_SFLOAT, 0, 96);
    layout_el(&s_xlayout_obj, "TEXCOORD3", VK_FORMAT_R32G32B32A32_SFLOAT, 0, 112);
    s_xlayout = &s_xlayout_obj;

    s_base_cb = rcb_create(sizeof(BaseConsts));
    s_xcb = rcb_create((sizeof(GpuRcConsts) + 15) & ~15u);
    s_window_cb = rcb_create(9 * 16);

    memset(&s_rs_obj, 0, sizeof s_rs_obj);
    s_rs_obj.cull = VK_CULL_MODE_NONE;  /* the executor culls, as the CPU path */
    s_rs_obj.depth_clip = 0;            /* the executor clips at the near plane; far
                                         * geometry is clamped, which Halo 2's distant
                                         * scenery relies on (tested 2026-11-18) */
    s_rs_obj.scissor = 1;
    s_rs = &s_rs_obj;
    {
        int back, ccw;
        for (back = 0; back < 2; back++)
            for (ccw = 0; ccw < 2; ccw++) {
                s_rs_cull_obj[back][ccw] = s_rs_obj;
                s_rs_cull_obj[back][ccw].cull = back ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_BIT;
                s_rs_cull_obj[back][ccw].front_ccw = (uint8_t)ccw;
                s_rs_cull[back][ccw] = &s_rs_cull_obj[back][ccw];
            }
    }
    if (!(getenv("RECOMP_GPU_DECAL_BIAS") && getenv("RECOMP_GPU_DECAL_BIAS")[0] == '0')) {
        int back, ccw, units = -64;
        float slope = -1.0f;
        const char *e = getenv("RECOMP_GPU_DECAL_BIAS");
        if (e)
            sscanf(e, "%d,%f", &units, &slope);
        /* D3D's DepthBias counts units of the depth format's resolution, as Vulkan's constant factor does */
        s_rs_bias_obj = s_rs_obj;
        s_rs_bias_obj.bias = 1;
        s_rs_bias_obj.bias_const = (float)units;
        s_rs_bias_obj.bias_slope = slope;
        s_rs_bias = &s_rs_bias_obj;
        for (back = 0; back < 2; back++)
            for (ccw = 0; ccw < 2; ccw++) {
                s_rs_cull_bias_obj[back][ccw] = s_rs_bias_obj;
                s_rs_cull_bias_obj[back][ccw].cull = back ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_BIT;
                s_rs_cull_bias_obj[back][ccw].front_ccw = (uint8_t)ccw;
                s_rs_cull_bias[back][ccw] = &s_rs_cull_bias_obj[back][ccw];
            }
        fprintf(stderr, "[DECALBIAS] armed: units %d slope %g\n", units, slope);
    }

    s_ps = (PsEntry *)calloc(MAX_PS, sizeof *s_ps);
    if (!s_base_vs || !s_base_ps || !s_xvs || !s_base_cb || !s_xcb || !s_window_cb || !s_ps)
        goto failed;
    if (scale_requested && (scale_test_failure("resolve-init") || !vkr_scale_init())) {
        fprintf(stderr, "[GPU-SCALE] resolve initialization failed; configuration not committed\n");
        goto failed;
    }
    s_dev = vkr.dev;
    s_failed = 0;
    fprintf(stderr, "[GPU-VK] %s ready\n", vkr_device_name());
    return 1;

failed:
    /* a Vulkan device that cannot run the renderer stays unused: the null back end takes over */
    fprintf(stderr, "[GPU-VK] renderer initialization failed\n");
    InterlockedExchange(&s_device_thread, 0);
    return 0;
}

static int ensure_device(void)
{
    if (s_scale_pending) {
        if (!ensure_device_for_scale(s_pending_scale.requested)) {
            fprintf(stderr, "[GPU-SCALE] Vulkan initialization failed;"
                            " retaining prior configuration\n");
            return 0;
        }
        if (!gpu_scale_commit_config(&s_pending_scale)) {
            fprintf(stderr, "[GPU-SCALE] cannot commit the scale configuration\n");
            return 0;
        }
        s_scale_pending = 0;
        return 1;
    }
    return ensure_device_for_scale(gpu_scale_requested());
}

#ifdef BRUTEFORCE_D3D11_TESTING
int bruteforce_d3d11_test_initialize_device(void) { return ensure_device(); }
uint32_t bruteforce_d3d11_test_device_thread(void)
{
    return (uint32_t)InterlockedCompareExchange(&s_device_thread, 0, 0);
}
#endif

/* ---- surfaces ------------------------------------------------------------ */

#define MAX_SURF 32
