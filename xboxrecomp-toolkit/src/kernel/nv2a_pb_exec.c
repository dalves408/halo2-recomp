/**
 * Execute the parts of the title's pushbuffer that produce visible pixels.
 *
 * The title builds NV2A commands in guest RAM and advances DMA_PUT; without
 * something consuming them the framebuffer stays whatever it was, which is how
 * a fully booted title renders a black screen. This walks the same command
 * stream nv2a_pb_scan.c surveys and carries out the subset that decides what is
 * on screen: which surface is being drawn into, and clearing it.
 *
 * It also rasterises geometry, but only the part that can be drawn honestly:
 * batches whose attribute 0 is already in screen space, flat-shaded, straight
 * into the same guest framebuffer the clear writes. Titles draw their UI, HUD
 * and 2D overlays that way, so it is the first geometry to appear. Batches that
 * need a vertex program executed are counted and skipped rather than drawn
 * somewhere wrong -- see raster_batch(). Texturing, depth and vertex programs
 * are still a renderer, not a command decoder; the upgrade path is the D3D11
 * translator in src/nv2a/nv2a_pgraph_d3d11.c.
 *
 * Everything this does not handle is counted and ranked by
 * nv2a_pb_exec_report(), so what remains is a list rather than a guess.
 *
 * Enabled with RECOMP_PB_EXEC. RECOMP_RASTER_TEST draws one known triangle
 * after every clear, which separates "the pixel path is broken" from "the title
 * has not given us any vertices". RECOMP_FB_DUMP=<prefix> writes the surface to
 * <prefix>NNN.bmp, so the result can be looked at without a display.
 */
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "kernel.h"   /* XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE */
#include "xbox_memory_layout.h"   /* xbox_Nv2aFrameCounterFlip */
#include "nv2a_flip_hold.h"
#include "recomp_perf.h"
#include "recomp_clip.h"            /* RECOMP_CLIP test clips */
#include "platform/host_time.h"   /* xbox_HostNowNs */
#if !defined(_WIN32)
#include <pthread.h>              /* the raster worker pool */
#include <unistd.h>               /* sysconf(_SC_NPROCESSORS_ONLN) */
#endif
/* The swizzle decoder the D3D8 layer already uses -- one implementation of
 * Morton order, not a second one that can disagree with it. */
#include "../d3d/d3d8_swizzle.h"
#include "nv2a_vsh_interp.h"
#include "nv2a_combiner.h"
#include "nv2a_backend.h"
#include "nv2a_backend_ext.h"
#include "nv2a_window_clip.h"
#include "nv2a_texture_sample.h"
#include "nv2a_frame_stats.h"
#include "nv2a_census.h"
#include "nv2a_gpu_audit.h"

/* the audit switch is read once (a call per method was 4% of the command thread on a Raspberry Pi) */
static int s_audit_on = -1;
#define GPU_AUDIT(call) do { if (s_audit_on < 0 ? (s_audit_on = nv2a_gpu_audit_enabled()) : s_audit_on) { call; } } while (0)
#if defined(_WIN32)
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include "../video/present_provenance.h"
#define NV_TLS __declspec(thread)
#else
#define NV_TLS __thread
#endif
#if defined(__GNUC__) || defined(__clang__)
#define NV_NOINLINE __attribute__((noinline))
#else
#define NV_NOINLINE __declspec(noinline)
#endif

extern ptrdiff_t xbox_GetMemoryOffset(void);
extern void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch);
extern void xbox_FramebufferWindowSetAA(uint32_t sy);
extern uint32_t xbox_Nv2aFenceWordVa(void);
extern int nv2a_pb_dma_walk(void);   /* nv2a_pb_scan.c: RECOMP_PB_WALK=dma */
extern void xbox_FramebufferWindowStart(void);
extern uint32_t g_xbox_image_lo, g_xbox_image_hi;
#if defined(_WIN32)
extern void xbox_FramebufferWindowPresentTagged(uint32_t, uint32_t,
                                                 const RecompPresentTag *);
#endif

/* Would writing this surface land on the title's own image?
 *
 * NV097_SET_SURFACE_COLOR_OFFSET is an offset within the colour DMA object,
 * not a guest virtual address, and this executor has always used it as one.
 * That is harmless while the two happen to agree and catastrophic when they do
 * not: the Xbox Dashboard names surface 0x00088000 at 1280x960x4, so clearing
 * it wrote 4.9 MB of opaque black from 0x00088000 to 0x00538000 -- straight
 * over its own code, its D3D context at 0x000BBFC0 and the register-block
 * pointer at 0x000BE2C4. The symptom was a title that submitted one perfect
 * frame and then spun forever in a pushbuffer-full loop, three layers away,
 * with every D3D global reading 0xFF000000: the clear colour.
 *
 * So refuse, and say so. Getting the address right needs the DMA object base
 * this ignores (NV097_SET_CONTEXT_DMA_COLOR); until that exists, writing
 * nothing is strictly better than writing over the guest, and a title that
 * cannot draw is easier to debug than one that has been overwritten.
 */
static int guest_span_ok(uint64_t addr, uint32_t bytes);

static int surface_hits_image(uint32_t base, uint32_t bytes)
{
    if (!bytes)
        return 0;
    /* The thread stacks sit just above the image. No surface lives there, so
     * a DMA offset that reads as a VA in that range is just as wrong as one
     * that lands on the image. */
    if (base < XBOX_HEAP_BASE && (uint64_t)base + bytes > XBOX_STACK_BASE)
        return 1;
    /* And anything that is not guest memory at all: a clear wrote to
     * 0xC532311B, an offset that names no memory the guest owns. */
    if (!guest_span_ok(base, bytes))
        return 1;
    if (!g_xbox_image_hi)
        return 0;
    return base < g_xbox_image_hi && base + bytes > g_xbox_image_lo;
}

/* Where a DMA-object offset actually lives.
 *
 * NV097_SET_SURFACE_COLOR_OFFSET is an offset inside the colour DMA object,
 * and for a framebuffer that object covers physical memory -- so the offset
 * is a physical address, not a guest VA. Those are the same number in this
 * runtime, which is why treating it as a VA works until it does not: on
 * hardware the image is mapped at VA 0x00010000 from arbitrary physical
 * pages, so a framebuffer at physical 0x84000 does not overlap it. Here it
 * would.
 *
 * The title tells us which it is by where it allocated. Half-Life 2's
 * framebuffer comes from MmAllocateContiguousMemory, which this runtime
 * serves from the window at XBOX_CONTIG_BASE, so physical P is visible at
 * XBOX_CONTIG_BASE + P -- clear of the image, and the same bytes the title's
 * own writes and the framebuffer window reach.
 *
 * So: use the offset as a VA when that is credible, and fall back to the
 * physical mirror exactly when it is not. Titles whose surfaces already sit
 * in ordinary RAM (Wreckless renders to the tiled alias of physical
 * 0x01954000) keep the first path and are unaffected.
 */
static uint32_t dma_resolve(uint32_t offset)
{
    extern uint32_t xbox_ContiguousAllocatedBytes(void);

    /* Did this runtime hand the offset out as contiguous memory? Then the
     * bytes live in the window, and that is not a guess: the arena is a bump
     * allocator from XBOX_CONTIG_BASE, so everything below its high-water
     * mark is memory some MmAllocateContiguousMemory call returned. The
     * title's own writes go through the window, so the executor's must too.
     *
     * Checking this BEFORE the image test is the whole point. The image test
     * only catches an offset that would land on the title's code, and whether
     * it does is an accident of where the image happens to end: Half-Life 2's
     * colour surface is physical 0x00A6C000, which clears the image by 700 KB.
     * So it looked like an ordinary VA, and the executor cleared 1.2 MB of
     * black straight through the guest heap -- which faulted the title three
     * frames later on a pointer that had been overwritten, while the real
     * framebuffer at 0x80A6C000 stayed untouched and the screen stayed black. */
    if (offset < xbox_ContiguousAllocatedBytes())
        return XBOX_CONTIG_BASE + offset;
    if (!surface_hits_image(offset, 1))
        return offset;
    if ((uint64_t)offset < XBOX_CONTIG_SIZE)
        return XBOX_CONTIG_BASE + offset;
    return offset;                         /* nothing better to offer */
}

static int surface_write_refused(uint32_t base, uint32_t bytes, const char *what)
{
    static int said;

    if (!surface_hits_image(base, bytes))
        return 0;
    if (!said) {
        said = 1;
        fprintf(stderr,
                "  [GPU] REFUSING to %s surface 0x%08X..0x%08X: that overlaps "
                "the loaded image (0x%08X..0x%08X), a thread stack, or is "
                "outside guest memory.\n"
                "  [GPU]   SET_SURFACE_COLOR_OFFSET is a DMA-object offset, not "
                "a guest VA, and this executor treats it as one. Writing here "
                "would destroy the title's own code and globals.\n",
                what, base, base + bytes, g_xbox_image_lo, g_xbox_image_hi);
        fflush(stderr);
    }
    return 1;
}

/* NV097 methods this executor acts on. */
/* Blending. The pair this title programs, read from its own pushbuffer
 * rather than guessed: BLEND_ENABLE written 1168 times and left on,
 * SFACTOR 0x0302 (SRC_ALPHA) and DFACTOR 0x0303 (ONE_MINUS_SRC_ALPHA).
 * ALPHA_TEST_ENABLE is written 390 times and left at zero, so this is
 * blending and not an alpha test. */
#define NV097_SET_BLEND_ENABLE            0x0304
#define NV097_SET_CULL_FACE_ENABLE        0x0308
#define NV097_SET_CULL_FACE               0x039C
#define NV097_SET_FRONT_FACE              0x03A0
#define NV097_SET_BLEND_FUNC_SFACTOR      0x0344
#define NV097_SET_BLEND_FUNC_DFACTOR      0x0348
#define NV_BLEND_SRC_ALPHA                0x0302
#define NV_BLEND_ONE_MINUS_SRC_ALPHA      0x0303
#define NV097_SET_BLEND_COLOR             0x034C
#define NV097_SET_BLEND_EQUATION          0x0350

enum {
    NV_PROGRAM_NEAR_LEGACY,
    NV_PROGRAM_NEAR_ZERO,
    NV_PROGRAM_NEAR_HUD,
};

#define NV097_SET_SURFACE_CLIP_HORIZONTAL 0x0200
#define NV097_SET_SURFACE_CLIP_VERTICAL   0x0204
#define NV097_SET_SURFACE_FORMAT          0x0208
#define NV097_SET_SURFACE_PITCH           0x020C
#define NV097_SET_SURFACE_COLOR_OFFSET    0x0210
#define NV097_SET_WINDOW_CLIP_TYPE        0x02B4
#define NV097_SET_WINDOW_CLIP_HORIZONTAL 0x02C0
#define NV097_SET_WINDOW_CLIP_VERTICAL   0x02E0
#define NV097_SET_COLOR_CLEAR_VALUE       0x1D90
#define NV097_CLEAR_SURFACE               0x1D94
#define NV097_SET_VERTEX_DATA_ARRAY_OFFSET 0x1720   /* +i*4, 16 attributes */
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT 0x1760   /* +i*4 */
#define NV097_SET_BEGIN_END               0x17FC
#define NV097_SET_TEXTURE_OFFSET          0x1B00   /* +i*0x40 */
#define NV097_SET_TEXTURE_FORMAT          0x1B04
#define NV097_SET_TEXTURE_PALETTE         0x1B20   /* offset | size<<2 | dma */
#define NV097_SET_TEXTURE_ADDRESS         0x1B08
#define NV097_SET_TEXTURE_CONTROL1        0x1B10
#define NV097_SET_TEXTURE_IMAGE_RECT      0x1B1C
/* The buffer flip. A title double-buffers by telling the GPU which buffer
 * the CRTC reads and which it draws into, advancing the write index and
 * then stalling until the flip has happened. Ignoring these means the
 * stall never clears: Half-Life 2's loader submits its initialisation,
 * asks for a flip, and waits for it in a loop that makes no kernel calls
 * and burns no dispatch, which reads as a hang with no cause.
 *
 * The flip completes here at once, because there is no scanout to be in the
 * middle of; what the console's stall did to the title (wait for the vblank
 * the swap asked for) is the flip hold's job: FLIP_STALL arms it, and the
 * ack loop holds the next walk until the guest's vblank count allows the
 * flip (nv2a_flip_hold.h). The swap's interval comes from the NO_OPERATION
 * D3D pushes before it, software method 1. */
#define NV097_NO_OPERATION                0x0100
#define NV097_SET_FLIP_READ               0x0120
#define NV097_SET_FLIP_WRITE              0x0124
#define NV097_SET_FLIP_MODULO             0x0128
#define NV097_FLIP_INCREMENT_WRITE        0x012C
#define NV097_FLIP_STALL                  0x0130
#define NV097_ARRAY_ELEMENT16             0x1800
#define NV097_ARRAY_ELEMENT32             0x1808
/* Draw a run of vertices straight out of the arrays, with no index list:
 * bits 0..23 are the first vertex, bits 24..31 the count minus one. It may
 * appear several times inside one BEGIN_END to draw a longer run. */
#define NV097_DRAW_ARRAYS                 0x1810
#define NV097_INLINE_ARRAY                0x1818
/* Immediate-mode vertices. SET_VERTEX3F/4F carry the position, and writing
 * its last component completes a vertex using whatever the SET_VERTEX_DATA*
 * registers currently hold for the other attributes. This is how Half-Life
 * 2's Xbox loader and the game's own 2D drawing submit every quad -- neither
 * uses INLINE_ARRAY -- so without these the executor saw SET_BEGIN_END pairs
 * with nothing attached and reported `draws 0` while a million and a half
 * textured quads a minute went past it. */
#define NV097_SET_VERTEX3F                0x1500   /* +0..0x08, 3 floats */
#define NV097_SET_VERTEX4F                0x1518   /* +0..0x0C, 4 floats */
#define NV097_SET_VERTEX_DATA2F_M         0x1880   /* + attr*8,  2 floats */
#define NV097_SET_VERTEX_DATA4F_M         0x1A00   /* + attr*16, 4 floats */
#define NV097_SET_VERTEX_DATA4UB          0x1940   /* + attr*4,  4 x u8 */
#define NV097_SET_VERTEX_DATA2S           0x1900   /* + attr*4,  2 x s16 */
#define NV097_SET_VERTEX_DATA4S_M         0x1980   /* + attr*8,  4 x s16 */

/* One immediate vertex, as this file packs it for the shared draw path:
 * position float4, diffuse D3DCOLOR, texcoord0 float2. */
/* An immediate-mode vertex: all 16 attributes as float4. */
#define IMM_VERTEX_DWORDS (NV_VERTEX_ATTRS * 4)

#define NV097_CLEAR_COLOR_MASK            0xF0   /* R,G,B,A bits */

/* One vertex attribute stream, as the title describes it. Attribute 0 is
 * position; the rest are colours, texture coordinates and so on. */
typedef struct {
    uint32_t offset;      /* guest address of element 0 */
    uint32_t type;        /* NV097 data type nibble */
    uint32_t size;        /* components per element */
    uint32_t stride;      /* bytes between elements */
} VertexAttr;

#define NV_VERTEX_ATTRS 16
#define NV_MAX_INDICES  65536
#define NV_MAX_INLINE   65536           /* dwords of INLINE_ARRAY per batch */

/* Texture stage 0, decoded from what the title programmed.
 *
 * Only stage 0: it is the only one the dashboard configures, and a stage
 * nothing writes to is a stage nothing can be sampled from. The rest arrive
 * as unhandled methods and are counted as such, which is how the next title
 * that needs them will say so. */
typedef struct {
    uint32_t offset;                    /* guest address of texel (0,0)  */
    uint32_t width, height;             /* from IMAGE_RECT               */
    uint32_t pitch;                     /* bytes per row, from CONTROL1  */
    uint32_t color;                     /* NV097 colour-format code      */
    uint32_t addr_u, addr_v;            /* wrap mode per axis            */
    uint32_t palette;                   /* guest address of the CLUT, P8 */
    uint32_t palette_entries;           /* zero means legacy 256 entries */
    uint32_t levels;                    /* mip levels, from FORMAT       */
    uint32_t filter;                    /* SET_TEXTURE_FILTER            */
    uint32_t border;                    /* SET_TEXTURE_BORDER_COLOR      */
    int      border_color;              /* FORMAT: BORDER reads `border` */
    int      cube;                      /* FORMAT: six faces, not one    */
    int      valid;
} Texture;

static struct {
    VertexAttr attr[NV_VERTEX_ATTRS];
    uint32_t   prim;                    /* SET_BEGIN_END parameter, 0 = ended */
    uint32_t   idx[NV_MAX_INDICES];     /* DRAW_ARRAYS starts are 24-bit */
    uint32_t   idx_count;
    /* INLINE_ARRAY payload: vertices written straight into the pushbuffer
     * instead of into a buffer the title points at. Same vertex format, a
     * different place to read them from. */
    uint32_t   inline_buf[NV_MAX_INLINE];
    uint32_t   inline_count;
    /* Current values of the immediate-mode attributes, and how many complete
     * vertices they have produced in this batch. */
    /* Immediate mode: every attribute's current value, as the SET_VERTEX
     * methods leave it. Writing attribute 0 (position) emits a vertex. */
    float      imm_attr[NV_VERTEX_ATTRS][4];
    uint16_t   imm_used;                /* attributes written since BEGIN */
    uint32_t   imm_count;
    int        inline_active;
    uint32_t   draws, verts, nonzero_draws;
    float      min_x, max_x, min_y, max_y;
    uint32_t color_offset, color_base, pitch, format;
    /* The surface the last batch actually drew into. A double-buffered title
     * has already pointed color_offset at the next buffer and cleared it by
     * the time the flip arrives, so dumping the current one dumps the frame
     * that has not been drawn yet -- which is how a correctly rendered
     * sequence came out as 12 black BMPs. */
    uint32_t drawn_offset;
    /* ...and the shape of that surface. A title also draws into small
     * render targets (Burnout 3: 128x128 shadow/reflection maps, pitch 512),
     * often after the main scene, so "last surface drawn" alone picked one of
     * those and read it with the framebuffer's pitch: horizontal noise. The
     * biggest surface drawn since the last flip is the one being presented. */
    uint32_t drawn_pitch, drawn_x, drawn_y, drawn_w, drawn_h, drawn_bpp;
    int drawn_stale;      /* set at a flip: the next draw starts a new frame */
    uint64_t pixels;
    uint32_t pixel_max;   /* brightest value any pixel write carried */
    uint32_t clip_x, clip_w, clip_y, clip_h;       /* real (anti-aliased) pixels */
    uint32_t clip_raw_h, clip_raw_v;    /* SET_SURFACE_CLIP_* as sent: logical */
    Nv2aWindowClip window_clip;
    int window_clip_enabled;
    struct {
        uint32_t enabled, face, front, programmed;
    } cull;
    int software_cull_enabled;
    int program_near_mode;
    float    aa_sx, aa_sy;              /* anti-aliasing scale of the surface */
    uint32_t clear_color;
    uint32_t clears, unhandled_total;
    uint32_t flip_read, flip_write, flip_modulo, flips;
    uint32_t tris_drawn, tris_culled, tris_skipped_offscreen, batches_untransformed;
    /* Why a batch came out flat. "Untextured" has two causes that look
     * identical on screen and want opposite fixes: the batch carried no
     * texture coordinates, or it did and the stage was not usable. */
    uint32_t batches_textured, batches_no_uv, batches_no_tex;
    uint32_t blend_enable, blend_sfactor, blend_dfactor;
    uint32_t blend_equation, blend_color;
    uint32_t color_mask;        /* SET_COLOR_MASK: A<<24 R<<16 G<<8 B */
    /* Visibility tests (D3D's Begin/EndVisibilityTest): pixels that pass the
     * depth test while counting is on, reported by GET_REPORT. */
    uint32_t zpass_enable, zpass_count, reports;
    uint32_t blend_pairs[16];   /* sfactor<<16 | dfactor seen, for the report */
    int blend_npairs;
    Texture  texs[4];                   /* one per texture stage */
    /* Register combiners and the per-pixel state around them. rc_seen: the
     * title has programmed the combiners, so they decide every pixel's
     * colour; until then the old "stage 0 texel * diffuse" stands in. */
    Nv2aCombiner rc;
    int      rc_seen;
    uint32_t clip_plane_mode;           /* SET_SHADER_CLIP_PLANE_MODE */
    uint32_t alpha_test, alpha_func, alpha_ref;
    uint32_t fog_enable, fog_mode, fog_color;
    float    fog_param[2];
    /* Vertex programs (nv2a_vsh_interp.c) and the depth buffer, which
     * together are what a 3D scene needs and a 2D one never used. */
    uint32_t xf_mode;                   /* TRANSFORM_EXECUTION_MODE: 2 = program */
    uint32_t batches_program, verts_program, tris_behind;
    /* Where program-path triangles go, so "nothing drew" has a reason. */
    uint32_t xf_degenerate, xf_offscreen, xf_drawn;
    uint64_t xf_depth_fail, xf_pixels;
    float xf_min[3], xf_max[3];
    uint32_t xf_fmt[16];  /* attribute formats seen: type | size<<4 | slot<<8 */
    int xf_nfmt, xf_seeded;
    uint32_t depth_test, depth_func, depth_mask;
    uint32_t zeta_offset, zstencil_clear;
    /* SET_CLEAR_RECT_HORIZONTAL / _VERTICAL (x0 | x1 << 16, inclusive):
     * the area CLEAR_SURFACE covers on a swizzled surface (clear_surface).
     * clear_rect_set: bit 0 horizontal, bit 1 vertical sent; the rect
     * applies once both have been. */
    uint32_t clear_rect_h, clear_rect_v;
    int clear_rect_set;
    /* Fixed-function transform: the composite matrix (world * view *
     * projection * viewport, as D3D uploads it) and whether the title has
     * sent one. The viewport offset is the constant-file entry c[59]. */
    float    composite[16];
    int      composite_set;
    uint32_t batches_ffp;
} s_gpu;

/* The last value written to every Kelvin method, as the GPU's register file
 * would hold it. State the executor does not model explicitly (lights,
 * material colours, cull and clip state handed to a back end) is read from
 * here. */
static uint32_t s_reg[0x2000 / 4];
static float reg_f(uint32_t method)
{
    float f;
    memcpy(&f, &s_reg[method / 4], 4);
    return f;
}

int nv2a_backend_clear_rect(uint32_t r[4])
{
    if (s_gpu.clear_rect_set != 3)
        return 0;
    r[0] = s_gpu.clear_rect_h & 0xFFFFu;
    r[1] = s_gpu.clear_rect_v & 0xFFFFu;
    r[2] = (s_gpu.clear_rect_h >> 16) + 1u;
    r[3] = (s_gpu.clear_rect_v >> 16) + 1u;
    return 1;
}

/* Where BACK_END_WRITE_SEMAPHORE_RELEASE lands; see nv2a_backend.h. */
#if defined(_WIN32)
static volatile LONG s_sem_va;
void nv2a_pb_set_semaphore_target(uint32_t guest_va)
{
    InterlockedExchange(&s_sem_va, (LONG)guest_va);
}
static uint32_t semaphore_target(void)
{
    return (uint32_t)InterlockedCompareExchange(&s_sem_va, 0, 0);
}
#else
static uint32_t s_sem_va;
void nv2a_pb_set_semaphore_target(uint32_t guest_va)
{
    __atomic_store_n(&s_sem_va, guest_va, __ATOMIC_RELEASE);
}
static uint32_t semaphore_target(void)
{
    return __atomic_load_n(&s_sem_va, __ATOMIC_ACQUIRE);
}
#endif

static int (*s_semaphore_handler)(uint32_t value);

void nv2a_pb_set_semaphore_handler(int (*handle)(uint32_t value))
{
    s_semaphore_handler = handle;
}

static int (*s_software_method_handler)(uint32_t value);

void nv2a_pb_set_software_method_handler(int (*handle)(uint32_t value))
{
    s_software_method_handler = handle;
}

/* Unhandled methods, ranked. The interesting output is not that something was
 * skipped but which things dominate, because that is the order to implement
 * them in. */
#define PB_EXEC_MAX_UNHANDLED 2048
typedef struct { uint32_t method, count, last_param; } PbUnhandled;
static PbUnhandled s_unhandled[PB_EXEC_MAX_UNHANDLED];
static int s_unhandled_count;

/* Every texture-stage register, as the title last set it.
 * Texturing is not implemented yet; knowing which formats and sizes a title
 * actually programs is what decides which ones are worth implementing. */
#define NV_TEX_FIRST 0x1B00
#define NV_TEX_LAST  0x1BFC
static uint32_t s_tex_reg[(NV_TEX_LAST - NV_TEX_FIRST) / 4 + 1];
static uint8_t  s_tex_set[(NV_TEX_LAST - NV_TEX_FIRST) / 4 + 1];

/* Formats whose dimensions come from the format word and whose coordinates
 * arrive normalised, rather than from a pitch and SET_TEXTURE_IMAGE_RECT with
 * coordinates in texels. Swizzled and block-compressed are both in this group,
 * and every place that used to test only for swizzled needs the pair. */
static int tex_size_from_format(uint32_t fmt)
{
    return d3d8_format_is_swizzled(fmt) || d3d8_format_dxt_block_bytes(fmt);
}

static void tex_update_valid(Texture *t)
{
    t->valid = t->offset && t->width && t->height
            && (tex_size_from_format(t->color) || t->pitch);
}

static void record_tex_reg(uint32_t method, uint32_t param)
{
    s_tex_reg[(method - NV_TEX_FIRST) / 4] = param;
    s_tex_set[(method - NV_TEX_FIRST) / 4] = 1;
    /* A pitch is a linear texture's property. A swizzled one has no rows and
     * so no pitch, and requiring one here refused every swizzled texture --
     * which is nearly all of them, since swizzled is the Xbox default. That
     * left the title's own textures unsampled and every textured quad drawn in
     * flat vertex colour. */
    tex_update_valid(&s_gpu.texs[0]);
}

/* Every distinct texture a batch was drawn with, and how many batches used it.
 *
 * The per-draw verbose print shows the first few draws of the first frame,
 * which is enough to see that texturing works at all and not enough to answer
 * "is a font page ever bound". This is the same shape as the unhandled-method
 * table below it: a small set, ranked, printed with the rest of the report. */
#define PB_EXEC_MAX_TEXTURES 64
typedef struct {
    uint32_t offset, color, width, height, batches;
} PbTexUse;
static PbTexUse s_tex_use[PB_EXEC_MAX_TEXTURES];
static int s_tex_use_count;

/* Defined below, next to the sampler it goes through. */
static void dump_texture_bmp(uint32_t seq);

/* Repeat dumps are numbered from well past the first-use sequence, so a
 * listing sorts them after the textures they came from and no first-use file
 * is ever overwritten by one. */
#define TEX_DUMP_SEQ_BASE 1000u
#define TEX_DUMP_SEQ_MAX  40u

static void note_texture_use(void)
{
    int i;

    if (!s_gpu.texs[0].valid)
        return;
    for (i = 0; i < s_tex_use_count; i++) {
        if (s_tex_use[i].offset == s_gpu.texs[0].offset
         && s_tex_use[i].color  == s_gpu.texs[0].color) {
            s_tex_use[i].batches++;
            /* Dump a surface that is redrawn, every Nth time it is bound.
             *
             * First use alone cannot tell a decode error that is wrong in
             * every frame from one that accumulates across them. A block
             * transform that is wrong is wrong on its own, in the keyframe
             * as much as anywhere; motion compensation that is wrong starts
             * from a clean keyframe and smears further with each predicted
             * frame after it. In a single frame the two look identical, and
             * in a sequence they look nothing alike -- so the sequence is
             * what has to be captured.
             *
             * It belongs on this side of the return: a video surface keeps
             * one address for the whole film, so after the first frame it is
             * only ever found here, and the first-use dump below never fires
             * for it again. RECOMP_TEX_DUMP_EVERY=<n> sets the interval, and
             * RECOMP_TEX_DUMP still names the files. */
            {
                static int every = -1;
                static unsigned binds, seq;
                if (every < 0) {
                    const char *e = getenv("RECOMP_TEX_DUMP_EVERY");
                    every = e ? atoi(e) : 0;
                }
                if (every > 0 && ++binds % (unsigned)every == 0
                    && seq < TEX_DUMP_SEQ_MAX)
                    dump_texture_bmp(TEX_DUMP_SEQ_BASE + seq++);
            }
            return;
        }
    }
    if (s_tex_use_count < PB_EXEC_MAX_TEXTURES) {
        s_tex_use[s_tex_use_count].offset  = s_gpu.texs[0].offset;
        s_tex_use[s_tex_use_count].color   = s_gpu.texs[0].color;
        s_tex_use[s_tex_use_count].width   = s_gpu.texs[0].width;
        s_tex_use[s_tex_use_count].height  = s_gpu.texs[0].height;
        s_tex_use[s_tex_use_count].batches = 1;
        s_tex_use_count++;
        dump_texture_bmp((uint32_t)s_tex_use_count - 1);
    }
}

/* Slot + 1 of each method in s_unhandled: this runs for every method the
 * executor does not model, millions of times a second, so no search. The
 * report sorts s_unhandled and rebuilds the slots afterwards. */
static uint16_t s_unhandled_slot[0x2000 / 4];

static void note_unhandled(uint32_t subch, uint32_t method, uint32_t param)
{
    uint16_t *slot = &s_unhandled_slot[(method & 0x1FFC) / 4];

    GPU_AUDIT(nv2a_gpu_audit_unhandled(subch, method));
    nv2a_census_add("unhandled_method", method, 0);
    s_gpu.unhandled_total++;
    if (*slot) {
        s_unhandled[*slot - 1].count++;
        s_unhandled[*slot - 1].last_param = param;
        return;
    }
    if (s_unhandled_count < PB_EXEC_MAX_UNHANDLED) {
        s_unhandled[s_unhandled_count].method = method;
        s_unhandled[s_unhandled_count].count = 1;
        s_unhandled[s_unhandled_count].last_param = param;
        s_unhandled_count++;
        *slot = (uint16_t)s_unhandled_count;
    }
}

/* Is [addr, addr + bytes) inside memory the guest owns? That is ordinary RAM
 * from 0, and the contiguous window at XBOX_CONTIG_BASE. The index of a vertex
 * comes from the title's pushbuffer, 32 bits of it, so after a desync it can
 * be anything; this is the one place every vertex read passes through. */
static int guest_span_ok(uint64_t addr, uint32_t bytes)
{
    uint64_t end = addr + bytes;

    if (end <= (uint64_t)XBOX_CONTIG_SIZE)
        return 1;
    return addr >= XBOX_CONTIG_BASE
        && end <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE;
}

/* Bytes one element of attribute `a` occupies, as fetch_attr reads it. */
static uint32_t attr_elem_bytes(const VertexAttr *a)
{
    uint32_t n = a->size < 4 ? a->size : 4;

    switch (a->type) {
    case 0: case 6: return 4;
    case 1: case 5: return 2u * n;
    case 4:         return n;
    default:        return 4u * n;
    }
}

/* Read attribute `a` of vertex `index` as floats. Only the float and the
 * normalised-byte types appear in practice; anything else returns 0 so a
 * caller sees a degenerate vertex rather than reading past the array. */
static int fetch_attr(const VertexAttr *a, uint32_t index, float out[4])
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    const uint8_t *p;
    uint32_t i;

    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    if (!a->size || !a->stride)
        return 0;
    if (s_gpu.inline_active) {
        /* The batch arrived as INLINE_ARRAY, so `offset` is a byte offset into
         * the buffered payload rather than a guest address -- and 0 is a legal
         * one there, which is why the offset test is on the other side of this
         * branch. */
        size_t at = (size_t)a->offset + (size_t)index * a->stride;
        if (at + 4 > (size_t)s_gpu.inline_count * 4)
            return 0;
        p = (const uint8_t *)s_gpu.inline_buf + at;
    } else {
        uint64_t at = (uint64_t)a->offset + (uint64_t)index * a->stride;

        if (!a->offset || !guest_span_ok(at, attr_elem_bytes(a)))
            return 0;
        p = mem + at;
    }

    switch (a->type) {
    case 0:                                  /* D3DCOLOR */
        /* A DWORD 0xAARRGGBB, so little-endian bytes are B,G,R,A -- not the
         * component order of every other format here. Returned as R,G,B,A so
         * callers need not know which format the title chose. */
        out[0] = (float)p[2] / 255.0f;
        out[1] = (float)p[1] / 255.0f;
        out[2] = (float)p[0] / 255.0f;
        out[3] = (float)p[3] / 255.0f;
        return 1;
    case 2:                                  /* float */
        for (i = 0; i < a->size && i < 4; i++)
            out[i] = ((const float *)p)[i];
        return 1;
    case 4:                                  /* unsigned byte, normalised */
        for (i = 0; i < a->size && i < 4; i++)
            out[i] = (float)p[i] / 255.0f;
        return 1;
    /* The formats 3D geometry uses and screen-space quads never did. */
    case 1:                                  /* signed short, normalised */
        for (i = 0; i < a->size && i < 4; i++)
            out[i] = (float)((const int16_t *)p)[i] / 32767.0f;
        return 1;
    case 5:                                  /* signed short, as is */
        for (i = 0; i < a->size && i < 4; i++)
            out[i] = (float)((const int16_t *)p)[i];
        return 1;
    case 6: {                                /* packed 11:11:10 normal */
        uint32_t v = *(const uint32_t *)p;
        out[0] = (float)((int32_t)(v << 21) >> 21) / 1023.0f;
        out[1] = (float)((int32_t)(v << 10) >> 21) / 1023.0f;
        out[2] = (float)((int32_t)v >> 22) / 511.0f;
        return 1;
    }
    default:
        return 0;
    }
}

static uint32_t surface_bpp(void);

/* Swap-chain buffers: surfaces a flip has presented as both the last surface
 * drawn and the current color surface. Halo 2's loading screen draws its
 * frame into the swap buffer, then goes on to update a same-sized effect
 * buffer (82C1B000) that it feeds back next frame; "the biggest surface
 * drawn, latest wins" then presented the effect buffer, which never holds
 * the HALO 2 logo or the text lines. A same-sized surface that is not a swap
 * buffer no longer displaces one. RECOMP_FLIP_SWAP_PREFER=0 restores the old
 * choice. */
#define SWAP_BUFS 4
static uint32_t s_swap_buf[SWAP_BUFS];
static int swap_prefer(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RECOMP_FLIP_SWAP_PREFER"); on = !(e && e[0] == '0'); }
    return on;
}
static int is_swap_buf(uint32_t offset)
{
    int i;
    for (i = 0; offset && i < SWAP_BUFS; ++i)
        if (s_swap_buf[i] == offset)
            return 1;
    return 0;
}
static void learn_swap_buf(uint32_t offset)
{
    int i;
    if (!offset || is_swap_buf(offset))
        return;
    for (i = SWAP_BUFS - 1; i > 0; --i)
        s_swap_buf[i] = s_swap_buf[i - 1];
    s_swap_buf[0] = offset;
}

static void note_drawn(void)
{
    if (!s_gpu.drawn_stale && s_gpu.drawn_offset
        && s_gpu.clip_w * s_gpu.clip_h < s_gpu.drawn_w * s_gpu.drawn_h)
        return;
    if (!s_gpu.drawn_stale && s_gpu.drawn_offset && swap_prefer()
        && s_gpu.drawn_offset != s_gpu.color_offset
        && is_swap_buf(s_gpu.drawn_offset) && !is_swap_buf(s_gpu.color_offset)
        && s_gpu.clip_w * s_gpu.clip_h <= s_gpu.drawn_w * s_gpu.drawn_h)
        return;
    s_gpu.drawn_stale = 0;
    s_gpu.drawn_offset = s_gpu.color_offset;
    s_gpu.drawn_pitch = s_gpu.pitch;
    s_gpu.drawn_bpp = surface_bpp();
    s_gpu.drawn_x = s_gpu.clip_x; s_gpu.drawn_y = s_gpu.clip_y;
    s_gpu.drawn_w = s_gpu.clip_w; s_gpu.drawn_h = s_gpu.clip_h;
}

static uint32_t surface_bpp(void)
{
    /* The surface format says it outright (NV097_SET_SURFACE_FORMAT_COLOR).
     * Deriving it from pitch / clip width -- the only way before -- is right
     * only while the clip spans the whole surface: Burnout 3 narrows the clip
     * to a 250-pixel window to draw its option values, 2560 / 250 came out as
     * 10 bytes a pixel, and every such text quad was refused. */
    switch (s_gpu.format & 0xF) {
    case 0x1: case 0x2: case 0x3: case 0xA:
        return 2;
    case 0x4: case 0x5: case 0x6: case 0x7: case 0x8:
        return 4;
    case 0x9:
        return 1;
    default:
        break;
    }
    /* The pitch and the clip width together give the pixel size, which is more
     * reliable than decoding the format field: the format's colour code is
     * only meaningful alongside a type the title also sets, while the pitch is
     * always exactly how many bytes a row occupies. */
    if (!s_gpu.clip_w)
        return 0;
    return s_gpu.pitch / s_gpu.clip_w;
}


/* Write the current surface out as a 24-bit BMP.
 *
 * A framebuffer window needs someone watching it. A file does not, which makes
 * this the only way to check what a title actually rendered on a machine you
 * are not sitting at -- and the only way to put a picture in a bug report.
 *
 * ponytail: bottom-up 24bpp BMP, no palette, no compression. That is the one
 * format every viewer reads and it is 30 lines; PNG would need a dependency.
 */
/* Set while RECOMP_FB_DUMP_FLIPS is dumping every flip: the report and
 * after-draw dumps stand down then, or they would put duplicate frames into
 * the sequence. */
static int s_flip_dumping;

static int flip_dump_with_id(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *value = getenv("RECOMP_FB_DUMP_FLIP_ID");
        if (value && *value && strcmp(value, "0") != 0 &&
            strcmp(value, "1") != 0) {
            fprintf(stderr, "[GPU] RECOMP_FB_DUMP_FLIP_ID must be 0 or 1\n");
            abort();
        }
        enabled = value && strcmp(value, "1") == 0;
    }
    return enabled;
}

static int flip_dump_only(void)
{
    static int enabled = -1;
    if (flip_dump_with_id())
        return 1;
    if (enabled < 0) {
        const char *value = getenv("RECOMP_FB_DUMP_FLIPS_ONLY");
        enabled = value && *value && strcmp(value, "0") != 0;
    }
    return enabled;
}

static void dump_surface_bmp(uint32_t flip_id)
{
    const char *prefix = getenv("RECOMP_FB_DUMP");
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    int drawn = s_gpu.drawn_offset != 0;
    uint32_t offset = drawn ? s_gpu.drawn_offset : s_gpu.color_offset;
    uint32_t pitch = drawn ? s_gpu.drawn_pitch : s_gpu.pitch;
    uint32_t cx = drawn ? s_gpu.drawn_x : s_gpu.clip_x;
    uint32_t cy = drawn ? s_gpu.drawn_y : s_gpu.clip_y;
    static int seq;
    char path[512];
    uint32_t w = drawn ? s_gpu.drawn_w : s_gpu.clip_w;
    uint32_t h = drawn ? s_gpu.drawn_h : s_gpu.clip_h, y, x;
    uint32_t bpp = drawn ? s_gpu.drawn_bpp : surface_bpp();
    uint32_t row_bytes, pad, filesz;
    uint8_t hdr[54];
    FILE *f;

    if (!prefix || !w || !h || (bpp != 2 && bpp != 4) || !offset) {
        if (flip_id) {
            fprintf(stderr, "[GPU] cannot capture flip %u: invalid framebuffer\n", flip_id);
            abort();
        }
        return;
    }

    if (flip_id) {
        uint64_t padded_row = ((uint64_t)w * 3 + 3) & ~(uint64_t)3;
        uint64_t source_row = ((uint64_t)cx + w) * bpp;
        uint64_t source_rows = (uint64_t)cy + h;
        uint32_t base = dma_resolve(offset);
        if (padded_row > UINT32_MAX - 54 ||
            h > (UINT32_MAX - 54) / padded_row) {
            fprintf(stderr, "[GPU] cannot capture flip %u: framebuffer is too large\n", flip_id);
            abort();
        }
        if (!pitch || source_row > pitch || source_rows > UINT32_MAX / pitch ||
            !guest_span_ok(base, (uint32_t)(source_rows * pitch))) {
            fprintf(stderr, "[GPU] cannot capture flip %u: invalid framebuffer span\n", flip_id);
            abort();
        }
    }

    row_bytes = w * 3;
    pad = (4 - (row_bytes & 3)) & 3;
    filesz = 54 + (row_bytes + pad) * h;

    if (flip_id) {
        int n = snprintf(path, sizeof path, "%s%010u.bmp", prefix, flip_id);
        if (n < 0 || (size_t)n >= sizeof path) {
            fprintf(stderr, "[GPU] cannot capture flip %u: dump path is too long\n", flip_id);
            abort();
        }
    } else {
        snprintf(path, sizeof path, "%s%05d.bmp", prefix, seq);
    }
    seq++;
    f = fopen(path, flip_id ? "wbx" : "wb");
    if (!f) {
        if (flip_id) {
            fprintf(stderr, "[GPU] cannot create framebuffer dump for flip %u: %s\n",
                    flip_id, path);
            abort();
        }
        return;
    }

    memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &filesz, 4);
    hdr[10] = 54;
    hdr[14] = 40;
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    hdr[26] = 1;
    hdr[28] = 24;
    fwrite(hdr, 1, sizeof hdr, f);

    /* BMP rows run bottom-up. */
    for (y = h; y-- > 0; ) {
        const uint8_t *row = mem + dma_resolve(offset)
                           + (size_t)(cy + y) * pitch;
        for (x = 0; x < w; x++) {
            uint8_t bgr[3];
            if (bpp == 4) {
                uint32_t v = ((const uint32_t *)row)[cx + x];
                bgr[0] = (uint8_t)(v);
                bgr[1] = (uint8_t)(v >> 8);
                bgr[2] = (uint8_t)(v >> 16);
            } else {
                uint16_t v = ((const uint16_t *)row)[cx + x];
                bgr[0] = (uint8_t)(( v        & 0x1F) << 3);
                bgr[1] = (uint8_t)(((v >>  5) & 0x3F) << 2);
                bgr[2] = (uint8_t)(((v >> 11) & 0x1F) << 3);
            }
            fwrite(bgr, 1, 3, f);
        }
        if (pad) {
            static const uint8_t zero[3] = {0, 0, 0};
            fwrite(zero, 1, pad, f);
        }
    }
    {
        int failed = ferror(f);
        if (fclose(f) != 0)
            failed = 1;
        if (flip_id && failed) {
            fprintf(stderr, "[GPU] failed to write framebuffer dump for flip %u: %s\n",
                    flip_id, path);
            abort();
        }
    }
    if (seq == 1)
        fprintf(stderr, "  [GPU] framebuffer dump: %s (%ux%u from 0x%08X %ubpp)\n",
                path, w, h, s_gpu.color_offset, bpp);
}

/* Defined below, next to the rest of the rasteriser; the clear path uses it
 * for RECOMP_RASTER_TEST. */
static void raster_triangle(const float a[2], const float b[2],
                            const float c[2], uint32_t argb,
                            const float uv[3][2]);

/* The surface rectangle in real pixels.
 *
 * SET_SURFACE_CLIP_* is in logical pixels; with anti-aliasing on, the surface
 * is larger by the AA factor in SET_SURFACE_FORMAT bits 12-15 (0 = 1x1,
 * 1 = 2x1 "center corner 2", 2 = 2x2 "square offset 4"), and so are the
 * coordinates a vertex program or the composite matrix produces. X-Men
 * Legends renders its 640x480 menu into a 1280x960 surface (pitch 5120),
 * which read as an 8-bytes-per-pixel surface and drew nothing until this was
 * applied. */
static void surface_apply_clip(void)
{
    uint32_t aa = (s_gpu.format >> 12) & 0xF;
    uint32_t sx = aa ? 2 : 1, sy = aa == 2 ? 2 : 1;

    s_gpu.aa_sx = (float)sx;
    s_gpu.aa_sy = (float)sy;

    s_gpu.clip_x = (s_gpu.clip_raw_h & 0xFFFF) * sx;
    s_gpu.clip_w = ((s_gpu.clip_raw_h >> 16) & 0xFFFF) * sx;
    s_gpu.clip_y = (s_gpu.clip_raw_v & 0xFFFF) * sy;
    s_gpu.clip_h = ((s_gpu.clip_raw_v >> 16) & 0xFFFF) * sy;
}

/* ---- Render back end (nv2a_backend.h) ------------------------------- */

static const Nv2aBackend *s_backend;
static void (*s_backend_present_sync)(void);

/* The extended entry (nv2a_backend_ext.h), used for transformed batches
 * while a base back end is registered. */
static const Nv2aBackendExt *s_xbackend;

/* Culling and the programmable near plane are applied by the executor
 * before an extended back end sees a CPU-transformed triangle, and passed
 * to draw_vsh for the GPU to apply; a base back end gets neither. */
static void check_software_backend(const Nv2aBackend *backend)
{
    int extended = s_xbackend != NULL;

    if (s_gpu.window_clip_enabled && backend && backend->draw &&
        !(extended && (s_xbackend->capabilities & NV2A_BACKEND_CAP_WINDOW_CLIP))) {
        fprintf(stderr, "[GPU] RECOMP_WINDOW_CLIP requires the software rasterizer;"
                        " registered render back ends do not receive window clip state\n");
        abort();
    }
    if (s_gpu.software_cull_enabled && backend && backend->draw && !extended) {
        fprintf(stderr, "[GPU] RECOMP_CULL_FACE requires the software rasterizer;"
                        " registered render back ends are unsupported\n");
        abort();
    }
    if (s_gpu.program_near_mode != NV_PROGRAM_NEAR_LEGACY
            && backend && backend->draw && !extended) {
        fprintf(stderr, "[GPU] RECOMP_PROGRAM_NEAR_ZERO requires the software rasterizer"
                        " or a capable extended render back end\n");
        abort();
    }
}

void nv2a_backend_register_with_present_sync(const Nv2aBackend *backend,
                                             void (*present_sync)(void))
{
    check_software_backend(backend);
    s_backend = backend;
    s_backend_present_sync = backend ? present_sync : NULL;
}

void nv2a_backend_register(const Nv2aBackend *backend)
{
    nv2a_backend_register_with_present_sync(backend, NULL);
}

/* Once per pass of the NV2A thread, busy or idle (xbox_memory_layout.c). */
void nv2a_pb_exec_poll(void)
{
    if (s_xbackend && s_xbackend->poll)
        s_xbackend->poll();
}

void nv2a_backend_ext_register(const Nv2aBackendExt *backend)
{
    s_xbackend = backend;
    check_software_backend(s_backend);
}

uint32_t nv2a_backend_reg(uint32_t method)
{
    return s_reg[(method & 0x1FFCu) / 4];
}

static int backend_draws(void)
{
    return s_backend && s_backend->draw;
}

static inline int window_clip_allows(int x, int y)
{
    return !s_gpu.window_clip_enabled ||
           nv2a_window_clip_allows(&s_gpu.window_clip, (uint32_t)x, (uint32_t)y,
                                   s_gpu.aa_sx > 1.5f, s_gpu.aa_sy > 1.5f);
}

static inline int software_cull_active(void)
{
    return s_gpu.software_cull_enabled && s_gpu.cull.enabled &&
           s_gpu.cull.programmed == 3;
}

static inline int software_cull_rejects(float area)
{
    int front;

    if (!software_cull_active())
        return 0;
    if (s_gpu.cull.face == 0x408u)
        return 1;
    /* Framebuffer Y increases downwards: positive area is clockwise. */
    front = (area > 0.0f) == (s_gpu.cull.front == 0x900u);
    return (s_gpu.cull.face == 0x404u) == front;
}

static void current_surface(Nv2aSurface *out)
{
    out->color_va        = dma_resolve(s_gpu.color_offset);
    out->width           = s_gpu.clip_w;
    out->height          = s_gpu.clip_h;
    out->clip_x          = s_gpu.clip_x;
    out->clip_y          = s_gpu.clip_y;
    out->pitch           = s_gpu.pitch;
    out->bytes_per_pixel = surface_bpp();
    out->aa_sx           = s_gpu.aa_sx > 1.5f ? 2 : 1;
    out->aa_sy           = s_gpu.aa_sy > 1.5f ? 2 : 1;
    out->window_clip     = s_gpu.window_clip;
    out->window_clip_enabled = s_gpu.window_clip_enabled;
}

/* Render state in the NV2A's own values, gathered from what the executor
 * tracks and from the register mirror for what it does not (culling, the
 * depth range). */
static void current_render_state(Nv2aRenderState *r)
{
    r->blend_enable      = s_gpu.blend_enable;
    r->blend_src         = s_gpu.blend_sfactor;
    r->blend_dst         = s_gpu.blend_dfactor;
    r->blend_eq          = s_gpu.blend_equation;
    r->blend_color       = s_gpu.blend_color;
    r->alpha_test_enable = s_gpu.alpha_test;
    r->alpha_func        = s_gpu.alpha_func;
    r->alpha_ref         = s_gpu.alpha_ref;
    r->depth_test_enable = s_gpu.depth_test;
    r->depth_func        = s_gpu.depth_func;
    r->depth_write       = s_gpu.depth_mask;
    r->color_mask        = s_gpu.color_mask;
    r->cull_enable       = s_reg[0x0308 / 4];        /* SET_CULL_FACE_ENABLE */
    r->cull_face         = s_reg[0x039C / 4];        /* SET_CULL_FACE */
    r->front_face        = s_reg[0x03A0 / 4];        /* SET_FRONT_FACE */
    r->zeta_va           = s_gpu.zeta_offset ? dma_resolve(s_gpu.zeta_offset) : 0;
    r->depth_min         = reg_f(0x0394);            /* SET_CLIP_MIN */
    r->depth_max         = reg_f(0x0398);            /* SET_CLIP_MAX */
    r->stencil_enable    = s_reg[0x032C / 4];        /* SET_STENCIL_TEST_ENABLE */
    r->stencil_write_mask = s_reg[0x0360 / 4];       /* SET_STENCIL_MASK */
    r->stencil_func      = s_reg[0x0364 / 4];        /* SET_STENCIL_FUNC */
    r->stencil_ref       = s_reg[0x0368 / 4];        /* SET_STENCIL_FUNC_REF */
    r->stencil_func_mask = s_reg[0x036C / 4];        /* SET_STENCIL_FUNC_MASK */
    r->stencil_fail      = s_reg[0x0370 / 4];        /* SET_STENCIL_OP_FAIL */
    r->stencil_zfail     = s_reg[0x0374 / 4];        /* SET_STENCIL_OP_ZFAIL */
    r->stencil_zpass     = s_reg[0x0378 / 4];        /* SET_STENCIL_OP_ZPASS */
}

static int sample_texture(uint32_t u, uint32_t v, uint32_t *argb);

static int snapshot_spans_overlap(const void *a, size_t a_bytes,
                                  const void *b, size_t b_bytes)
{
    uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
    return x <= y ? y - x < a_bytes : x - y < b_bytes;
}

int nv2a_backend_decode_p8_data(const Nv2aTexture *tex,
                                const void *indices, size_t index_bytes,
                                const void *palette, size_t palette_bytes,
                                uint32_t *argb_out, size_t output_texels)
{
    const uint8_t *src = (const uint8_t *)indices;
    const uint8_t *pal = (const uint8_t *)palette;
    uint32_t entries, x, y;
    size_t count, i;

    if (!tex || tex->color != 0x0B || !src || !pal || !argb_out ||
        !tex->width || !tex->height || tex->width > 4096 || tex->height > 4096 ||
        (tex->width & (tex->width - 1)) || (tex->height & (tex->height - 1)))
        return 0;
    entries = nv2a_p8_palette_entries(tex->palette_entries);
    count = (size_t)tex->width * tex->height;
    if (!entries || index_bytes < count || palette_bytes < (size_t)entries * 4 ||
        output_texels < count ||
        snapshot_spans_overlap(src, count, argb_out, count * sizeof *argb_out) ||
        snapshot_spans_overlap(pal, (size_t)entries * 4, argb_out,
                               count * sizeof *argb_out))
        return 0;
    for (i = 0; i < count; ++i)
        if (src[i] >= entries)
            return 0;
    for (y = 0; y < tex->height; ++y)
        for (x = 0; x < tex->width; ++x) {
            size_t index = swizzle_offset(x, y, tex->width, tex->height);
            memcpy(&argb_out[(size_t)y * tex->width + x],
                   pal + (size_t)src[index] * 4, 4);
        }
    return 1;
}

static int decode_p8_guest(const Nv2aTexture *tex, uint32_t *out)
{
    uintptr_t offset = (uintptr_t)xbox_GetMemoryOffset();
    uint32_t entries = nv2a_p8_palette_entries(tex->palette_entries);
    size_t count, pal_bytes;
    uint8_t *snapshot;
    int ok;

    if (!entries || !tex->palette || !tex->width || !tex->height ||
        tex->width > 4096 || tex->height > 4096 ||
        (tex->width & (tex->width - 1)) || (tex->height & (tex->height - 1)))
        return 0;
    count = (size_t)tex->width * tex->height;
    pal_bytes = (size_t)entries * 4;
    if (!guest_span_ok(tex->offset, (uint32_t)count) ||
        !guest_span_ok(tex->palette, (uint32_t)pal_bytes) ||
        offset > UINTPTR_MAX - tex->offset || offset > UINTPTR_MAX - tex->palette ||
        count > UINTPTR_MAX - (offset + tex->offset) ||
        pal_bytes > UINTPTR_MAX - (offset + tex->palette))
        return 0;
    snapshot = (uint8_t *)malloc(count + pal_bytes);
    if (!snapshot)
        return 0;
#if defined(_WIN32)
    {
        SIZE_T read = 0;
        ok = ReadProcessMemory(GetCurrentProcess(), (const void *)(offset + tex->offset),
                               snapshot, count, &read) && read == count;
        read = 0;
        ok = ok && ReadProcessMemory(GetCurrentProcess(), (const void *)(offset + tex->palette),
                                     snapshot + count, pal_bytes, &read) && read == pal_bytes;
    }
#else
    memcpy(snapshot, (const void *)(offset + tex->offset), count);
    memcpy(snapshot + count, (const void *)(offset + tex->palette), pal_bytes);
    ok = 1;
#endif
    if (ok)
        ok = nv2a_backend_decode_p8_data(tex, snapshot, count, snapshot + count,
                                         pal_bytes, out, count);
    free(snapshot);
    return ok;
}

int nv2a_backend_decode_texture(const Nv2aTexture *tex, uint32_t *argb_out)
{
    Texture saved = s_gpu.texs[0];
    uint32_t x, y;
    int ok = 1;

    if (!tex || !argb_out)
        return 0;
    if (tex->color == 0x0B)
        return decode_p8_guest(tex, argb_out);
    s_gpu.texs[0].offset = tex->offset;
    s_gpu.texs[0].width  = tex->width;
    s_gpu.texs[0].height = tex->height;
    s_gpu.texs[0].pitch  = tex->pitch;
    s_gpu.texs[0].color  = tex->color;
    s_gpu.texs[0].addr_u = 3;
    s_gpu.texs[0].addr_v = 3;
    s_gpu.texs[0].palette = tex->palette;
    s_gpu.texs[0].palette_entries = tex->palette_entries;
    s_gpu.texs[0].levels = 1;
    s_gpu.texs[0].filter = 0;
    s_gpu.texs[0].cube   = 0;
    s_gpu.texs[0].valid  = 1;
    for (y = 0; y < tex->height && ok; y++)
        for (x = 0; x < tex->width; x++)
            if (!sample_texture(x, y, &argb_out[(size_t)y * tex->width + x])) {
                ok = 0;
                break;
            }
    s_gpu.texs[0] = saved;
    return ok;
}

/* Swizzled colour surfaces (SURFACE_FORMAT type 2, log2 width/height in bits
 * 16-19/24-27): render-to-texture. The pixel at (x, y) lives at the same
 * Morton offset a swizzled texture of that size uses, so the texture sampler
 * reads back what was drawn. Written row-major instead, every render target a
 * title samples later comes back scrambled -- SSX 3 draws six 128x128 rider
 * shadow maps per frame and projects them onto the snow. s_swz_* are set with
 * the surface, before the batch's pixels. RECOMP_SWIZZLED_RT=0 writes
 * row-major. */
static int s_swz_on;
static uint32_t s_swz_mx, s_swz_my;

static void surface_swizzle_update(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *e = getenv("RECOMP_SWIZZLED_RT");
        enabled = !(e && e[0] == '0');
    }
    s_swz_on = enabled && ((s_gpu.format >> 8) & 0xF) == 2;
    if (s_swz_on)
        xbox_swizzle_masks(1u << ((s_gpu.format >> 16) & 0xF),
                           1u << ((s_gpu.format >> 24) & 0xF),
                           &s_swz_mx, &s_swz_my);
}

static void clear_surface(uint32_t param)
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    uint32_t bpp = surface_bpp();
    uint32_t y, x;

    /* A back end clears colour and/or depth/stencil itself (flags are the
     * CLEAR_SURFACE bits: Z 0x1, stencil 0x2, colour 0xF0). */
    if (s_backend && s_backend->clear) {
        Nv2aSurface surf;
        Nv2aRenderState rs;

        if (!s_gpu.color_offset || !s_gpu.pitch || !s_gpu.clip_h || bpp == 0)
            return;
        current_surface(&surf);
        current_render_state(&rs);
        s_backend->clear(&surf, &rs, param, s_gpu.clear_color,
                         s_gpu.zstencil_clear);
        s_gpu.clears++;
        return;
    }
    if (!(param & NV097_CLEAR_COLOR_MASK))
        return;                            /* depth/stencil only */
    if (!s_gpu.color_offset || !s_gpu.pitch || !s_gpu.clip_h || bpp == 0)
        return;
    {
        uint32_t base = dma_resolve(s_gpu.color_offset);
        if (surface_write_refused(base,
                                  (s_gpu.clip_y + s_gpu.clip_h) * s_gpu.pitch,
                                  "clear"))
            return;
        s_gpu.color_base = base;
    }

    surface_swizzle_update();
    if (s_swz_on) {
        /* The clear covers CLEAR_RECT, not the surface clip: SSX 3 clears
         * its 128x128 shadow maps whole but draws them through a 124x124
         * clip, and samples them clamped -- the ring the clip leaves must be
         * the clear colour, or everything outside a shadow is dark. */
        uint8_t *base = mem + s_gpu.color_base;
        uint32_t sw = 1u << ((s_gpu.format >> 16) & 0xF);
        uint32_t sh = 1u << ((s_gpu.format >> 24) & 0xF);
        uint32_t x0 = s_gpu.clip_x, x1 = s_gpu.clip_x + s_gpu.clip_w;
        uint32_t y0 = s_gpu.clip_y, y1 = s_gpu.clip_y + s_gpu.clip_h;
        uint16_t v16 = (uint16_t)(((s_gpu.clear_color >> 8) & 0xF800)
                                | ((s_gpu.clear_color >> 5) & 0x07E0)
                                | ((s_gpu.clear_color >> 3) & 0x001F));
        if ((s_gpu.clear_rect_set & 3) == 3) {
            x0 = s_gpu.clear_rect_h & 0xFFFF; x1 = (s_gpu.clear_rect_h >> 16) + 1;
            y0 = s_gpu.clear_rect_v & 0xFFFF; y1 = (s_gpu.clear_rect_v >> 16) + 1;
        }
        if (x1 > sw) x1 = sw;
        if (y1 > sh) y1 = sh;
        for (y = y0; y < y1; y++)
            for (x = x0; x < x1; x++) {
                size_t i = swizzle_deposit(x, s_swz_mx) | swizzle_deposit(y, s_swz_my);
                if (bpp == 4)
                    ((uint32_t *)base)[i] = s_gpu.clear_color;
                else if (bpp == 2)
                    ((uint16_t *)base)[i] = v16;
            }
    } else
    for (y = 0; y < s_gpu.clip_h; y++) {
        uint8_t *row = mem + s_gpu.color_base
                     + (size_t)(s_gpu.clip_y + y) * s_gpu.pitch;
        if (bpp == 4) {
            uint32_t *p = (uint32_t *)row + s_gpu.clip_x;
            for (x = 0; x < s_gpu.clip_w; x++)
                p[x] = s_gpu.clear_color;
        } else if (bpp == 2) {
            /* The clear value is always given as A8R8G8B8; a 16-bit surface
             * takes the same colour reduced to 5:6:5. */
            uint16_t v = (uint16_t)(((s_gpu.clear_color >> 8) & 0xF800)
                                  | ((s_gpu.clear_color >> 5) & 0x07E0)
                                  | ((s_gpu.clear_color >> 3) & 0x001F));
            uint16_t *p = (uint16_t *)row + s_gpu.clip_x;
            for (x = 0; x < s_gpu.clip_w; x++)
                p[x] = v;
        }
    }
    s_gpu.clears++;
    /* Progress markers, interleaved with everything else in the log. The
     * summary says drawing stopped; only a marker next to the surrounding
     * activity says what the title was doing when it stopped. */
    if ((s_gpu.clears % 100) == 0)
        fprintf(stderr, "  [GPU] clear #%u\n", s_gpu.clears);
    /* Distinct clear colours actually used. "Cleared to black" and "the clear
     * never ran" look identical in the framebuffer, and only one of them is a
     * bug -- so record what was asked for, not just how often. */
    {
        static uint32_t seen[8];
        static int n;
        int i;
        for (i = 0; i < n; i++)
            if (seen[i] == s_gpu.clear_color) break;
        if (i == n && n < 8) {
            seen[n++] = s_gpu.clear_color;
            fprintf(stderr, "  [GPU] clear colour 0x%08X -> surface 0x%08X"
                            " (%ubpp)\n",
                    s_gpu.clear_color, s_gpu.color_offset, surface_bpp());
        }
    }

    /* Prove the pixel path end to end, independent of whether the title has
     * given us any geometry yet.
     *
     * "Nothing on screen" has three very different causes -- the surface
     * address or pitch is wrong, the rasteriser is broken, or the title's
     * vertex buffers are empty -- and they are indistinguishable from a black
     * window. RECOMP_RASTER_TEST draws one known triangle into the surface
     * just cleared, so a visible triangle rules out the first two and leaves
     * only the third. On Wreckless it is the third: attribute 0 decodes
     * correctly (float, size 2, stride 16) and the buffer it points at stays
     * zero.
     *
     * ponytail: bring-up aid, not a feature. It costs one branch per clear. */
    static int raster_test = -1;
    if (raster_test < 0)
        raster_test = getenv("RECOMP_RASTER_TEST") != NULL;
    if (raster_test) {
        static int announced;
        /* Every clear, not once: the title clears each frame and double-buffers,
         * so a triangle drawn a single time is erased before anyone sees it. */
        if (s_gpu.clip_w && s_gpu.clip_h) {
            float a[2], b[2], c[2];
            a[0] = s_gpu.clip_w * 0.5f; a[1] = s_gpu.clip_h * 0.15f;
            b[0] = s_gpu.clip_w * 0.85f; b[1] = s_gpu.clip_h * 0.85f;
            c[0] = s_gpu.clip_w * 0.15f; c[1] = s_gpu.clip_h * 0.85f;
            raster_triangle(a, b, c, 0xFFFF00FFu, NULL);  /* magenta: never a clear colour */
            if (announced++ == 0)
            fprintf(stderr, "  [GPU] raster self-test: triangle (%.0f,%.0f)"
                            " (%.0f,%.0f) (%.0f,%.0f) into 0x%08X %ubpp\n",
                    a[0], a[1], b[0], b[1], c[0], c[1],
                    s_gpu.color_offset, surface_bpp());
        }
    }

    /* Show the surface actually being drawn into. A title that double-buffers
     * renders into the back buffer, so following AvSetDisplayMode's address
     * would show the one nothing is writing. */
    /* The window has to read where the pixels actually are, which is the
     * resolved address rather than the DMA-object offset. */
    /* Only until the title flips. Following the draw surface on every scan
     * shows the buffer being written right now, half a frame at a time; past
     * the first flip the window is repointed at the finished one instead. */
    if (s_gpu.flips == 0) {
        xbox_FramebufferWindowSet(dma_resolve(s_gpu.color_offset), s_gpu.pitch);
        xbox_FramebufferWindowSetAA(s_gpu.aa_sy > 1.5f ? 2 : 1);
    }

    /* And open the window, rather than waiting for AvSetDisplayMode to do it.
     *
     * That was the only caller, so a title which draws before setting a display
     * mode -- or never sets one at all -- got no window however much it
     * rendered. The Xbox Dashboard clears a 1280x960 surface at 0x00088000 on
     * its first frame and had not called AvSetDisplayMode by then, so
     * RECOMP_FB_WINDOW=1 was set, the executor knew the address and the pitch,
     * and nothing appeared.
     *
     * Here is the better trigger anyway: this runs when a surface address is
     * known to be real, because a clear just used it. Idempotent and gated on
     * RECOMP_FB_WINDOW, so the cost is one interlocked compare per clear. */
    xbox_FramebufferWindowStart();
}


/* ── Rasteriser ──────────────────────────────────────────────────────────
 *
 * Fills triangles straight into the guest framebuffer, the same memory
 * clear_surface() writes and the framebuffer window already shows. That is the
 * whole reason it is done on the CPU rather than through D3D: nothing new has
 * to be plumbed for the result to be visible.
 *
 * ponytail: flat-shaded, no depth buffer, no texturing, no perspective
 * correction, and only batches whose attribute 0 is already in screen space.
 * A title running a vertex program hands over object-space positions that mean
 * nothing without executing the program, so those batches are counted and
 * skipped rather than drawn somewhere wrong. Upgrade path is the D3D11
 * translator in src/nv2a/nv2a_pgraph_d3d11.c once vertex programs are
 * translated; this exists to get the first geometry on screen for every title,
 * which in practice is UI, HUD and 2D overlays -- all pre-transformed.
 */

/* One texel, in the title's own format.
 *
 * The codes are the NV097 colour field, which is the Xbox D3DFMT_ enum --
 * src/d3d/d3d8_xbox.h is the table, and it is the table to check against
 * rather than recollection: 0x1E is LIN_X8R8G8B8 and not, as this first read
 * it, a byte-reversed BGRA. Getting that one wrong turned an opaque black
 * render target into a screen of pure blue, which is the kind of wrong that
 * looks like content.
 *
 * Only the linear (LIN_) formats are read. A swizzled texture stores its
 * texels in Morton order rather than in rows, so reading one as if it had a
 * pitch does not give a slightly wrong colour, it gives a different image --
 * and inventing that image is exactly what this is not for. An unsupported
 * format samples nothing and the caller keeps the vertex colour, which is
 * visibly wrong rather than quietly wrong.
 *
 * Nearest texel, whatever SET_TEXTURE_FILTER asked for, unless the title opts
 * in to RECOMP_TEX_BILINEAR or RECOMP_TEX_ANISO (tex_filter_config below).
 */
/* Off the edge of the texture, the way the title asked for.
 *
 * Refusing to sample instead is not neutral: it hands the caller back the
 * vertex colour, so a pass whose coordinates reach the last texel by half a
 * texel gets a bright line down the edge of the screen. The dashboard's
 * resolve does exactly that -- its last column and last row, 1119 pixels of
 * white on a black frame, from a rounding step at the boundary.
 */
static uint32_t expand(uint32_t v, uint32_t bits)
{
    return d3d8_expand_channel(v, bits);
}

/* The linear format that decodes the same texels as a swizzled one.
 *
 * Swizzling changes where a texel lives, not what it says: A8R8G8B8 (0x06) and
 * LIN_A8R8G8B8 (0x12) are the same four bytes in the same order. So the whole
 * difference is the address calculation, and one of those lets every format
 * below serve both. Pairs read off the table in d3d8_xbox.h rather than
 * recalled -- the comment above this one is about getting exactly that wrong. */
static uint32_t linear_twin(uint32_t fmt)
{
    switch (fmt) {
    case 0x00: return 0x13;                /* L8        -> LIN_L8        */
    case 0x01: return 0x1B;                /* AY8       -> LIN_AY8       */
    case 0x02: return 0x10;                /* A1R5G5B5  -> LIN_A1R5G5B5  */
    case 0x03: return 0x1C;                /* X1R5G5B5  -> LIN_X1R5G5B5  */
    case 0x04: return 0x1D;                /* A4R4G4B4  -> LIN_A4R4G4B4  */
    case 0x05: return 0x11;                /* R5G6B5    -> LIN_R5G6B5    */
    case 0x06: return 0x12;                /* A8R8G8B8  -> LIN_A8R8G8B8  */
    case 0x07: return 0x1E;                /* X8R8G8B8  -> LIN_X8R8G8B8  */
    case 0x19: return 0x1F;                /* A8        -> LIN_A8        */
    case 0x1A: return 0x20;                /* A8Y8      -> LIN_A8Y8      */
    default:   return fmt;                 /* already linear, or unhandled */
    }
}

/* Sample texel (u, v) of stage texture `t`; `face` offsets a cube map. */
static uint32_t texture_load16(const uint8_t *p)
{
    uint16_t value;
    memcpy(&value, p, sizeof value);
    return value;
}

static uint32_t texture_load32(const uint8_t *p)
{
    uint32_t value;
    memcpy(&value, p, sizeof value);
    return value;
}

/* software drawing only; inlined, its thread variable was looked up for every method */
static NV_NOINLINE int sample_tex_mem(const Texture *t, const uint8_t *mem,
                          uint32_t face_offset, uint32_t u, uint32_t v,
                          uint32_t *argb)
{
    const uint8_t *p;
    uint32_t fmt, base = t->offset + face_offset;

    if (!t->valid)
        return 0;
    /* BORDER (4) with FORMAT's border source set to "colour": texels outside
     * the image read SET_TEXTURE_BORDER_COLOR. Projected shadow maps rely on
     * it -- clamped instead, everything outside the projection takes the
     * edge texel and the shadow's frustum is drawn as a dark wedge.
     * (Coordinates are signed in unsigned: a negative one is >= the size.) */
    if (t->border_color
        && ((t->addr_u == 4 && u >= t->width) || (t->addr_v == 4 && v >= t->height))) {
        *argb = t->border;
        return 1;
    }
    u = nv2a_texture_wrap_coord(u, t->width,  t->addr_u);
    v = nv2a_texture_wrap_coord(v, t->height, t->addr_v);

    fmt = t->color;
    if (d3d8_format_dxt_block_bytes(fmt)) {
        /* Decoded blocks, direct-mapped by address. Every texel of a DXT
         * texture decodes its whole 4x4 block, and bilinear reads four
         * neighbours that nearly always share one -- this was a tenth of
         * the executor's time. Keyed on the block's bytes as well as its
         * address, so a texture rewritten in place (a render target reused,
         * a streamed mip) never returns stale texels.
         * ponytail: single-threaded executor, so a plain static table. */
        static NV_TLS struct { uintptr_t key; uint32_t fmt; uint64_t raw[2];
                        uint32_t px[16]; } cache[4096];
        uint32_t bb = d3d8_format_dxt_block_bytes(fmt);
        uint32_t bx = u >> 2, by = v >> 2, bw = (t->width + 3) >> 2;
        const uint8_t *blk = mem + base + ((size_t)by * bw + bx) * bb;
        uintptr_t key = (uintptr_t)blk;
        size_t slot = nv2a_texture_dxt_slot(key, bb);
        uint64_t raw[2] = {0, 0};
        memcpy(raw, blk, bb);
        if (cache[slot].key != key || cache[slot].fmt != fmt
            || cache[slot].raw[0] != raw[0] || cache[slot].raw[1] != raw[1]) {
            uint32_t i;
            for (i = 0; i < 16; i++)
                d3d8_dxt_decode_texel(mem + base, fmt, bx * 4 + (i & 3),
                                      by * 4 + (i >> 2), t->width,
                                      &cache[slot].px[i]);
            cache[slot].key = key;
            cache[slot].fmt = fmt;
            cache[slot].raw[0] = raw[0];
            cache[slot].raw[1] = raw[1];
        }
        *argb = cache[slot].px[(v & 3) * 4 + (u & 3)];
        return 1;
    }
    if (d3d8_format_is_swizzled(fmt)) {
        /* Morton order: a texel's index is interleaved from x and y instead of
         * v*pitch + u, so index from the base of the image. The switch below
         * casts to each format's own width, which makes that index a texel
         * index for every one of them. */
        fmt = linear_twin(fmt);
        p = mem + base;
        u = swizzle_offset(u, v, t->width, t->height);
    } else {
        p = mem + base + (size_t)v * t->pitch;
    }

    switch (fmt) {

    /* 32-bit, alpha-red-green-blue in the dword. */
    case 0x12:                                      /* LIN_A8R8G8B8 */
        *argb = texture_load32(p + (size_t)u * 4);
        return 1;
    case 0x1E:                                      /* LIN_X8R8G8B8 */
        *argb = texture_load32(p + (size_t)u * 4) | 0xFF000000u;
        return 1;

    /* 8-bit palette index, swizzled. Burnout 3 draws its logo and frontend
     * header art this way; without a case every such quad came out as the
     * unsupported-format fill, a white box where the logo should be. */
    case 0x0B: {                                    /* SZ_I8_A8R8G8B8 */
        uint32_t entries = nv2a_p8_palette_entries(t->palette_entries);
        uint32_t index = p[u];
        uint64_t address = (uint64_t)t->palette + (uint64_t)index * 4;
        if (!t->palette || !entries || index >= entries || !guest_span_ok(address, 4))
            return 0;
        memcpy(argb, mem + (size_t)address, 4);
        return 1;
    }

    /* 32-bit, other channel orders. The name gives the byte order from the
     * top of the dword down, so each is a permutation of the same four. */
    case 0x3F: {                                    /* LIN_A8B8G8R8 */
        uint32_t t = texture_load32(p + (size_t)u * 4);
        *argb = (t & 0xFF00FF00u) | ((t & 0xFF) << 16) | ((t >> 16) & 0xFF);
        return 1;
    }
    case 0x40: {                                    /* LIN_B8G8R8A8 */
        uint32_t t = texture_load32(p + (size_t)u * 4);
        *argb = ((t & 0xFFu) << 24)                 /* A, from the bottom */
              | (((t >>  8) & 0xFFu) << 16)         /* R */
              | (((t >> 16) & 0xFFu) <<  8)         /* G */
              |  ((t >> 24) & 0xFFu);               /* B, from the top */
        return 1;
    }
    case 0x41: {                                    /* LIN_R8G8B8A8 */
        uint32_t t = texture_load32(p + (size_t)u * 4);
        *argb = ((t & 0xFFu) << 24) | (t >> 8);
        return 1;
    }

    /* 16-bit. */
    case 0x10: {                                    /* LIN_A1R5G5B5 */
        uint32_t t = texture_load16(p + (size_t)u * 2);
        *argb = ((t & 0x8000u) ? 0xFF000000u : 0u)
              | (expand((t >> 10) & 0x1F, 5) << 16)
              | (expand((t >>  5) & 0x1F, 5) <<  8)
              |  expand( t        & 0x1F, 5);
        return 1;
    }
    case 0x1C: {                                    /* LIN_X1R5G5B5 */
        uint32_t t = texture_load16(p + (size_t)u * 2);
        *argb = 0xFF000000u
              | (expand((t >> 10) & 0x1F, 5) << 16)
              | (expand((t >>  5) & 0x1F, 5) <<  8)
              |  expand( t        & 0x1F, 5);
        return 1;
    }
    case 0x11: {                                    /* LIN_R5G6B5 */
        uint32_t t = texture_load16(p + (size_t)u * 2);
        *argb = 0xFF000000u
              | (expand((t >> 11) & 0x1F, 5) << 16)
              | (expand((t >>  5) & 0x3F, 6) <<  8)
              |  expand( t        & 0x1F, 5);
        return 1;
    }
    case 0x1D: {                                    /* LIN_A4R4G4B4 */
        uint32_t t = texture_load16(p + (size_t)u * 2);
        *argb = (expand((t >> 12) & 0x0F, 4) << 24)
              | (expand((t >>  8) & 0x0F, 4) << 16)
              | (expand((t >>  4) & 0x0F, 4) <<  8)
              |  expand( t        & 0x0F, 4);
        return 1;
    }

    /* 8-bit. */
    case 0x13: {                                    /* LIN_L8 */
        uint32_t t = p[u];
        *argb = 0xFF000000u | (t << 16) | (t << 8) | t;
        return 1;
    }
    case 0x1F:                                      /* LIN_A8 */
        *argb = ((uint32_t)p[u] << 24) | 0x00FFFFFFu;
        return 1;
    case 0x1B:                                      /* LIN_AY8 */
        *argb = (uint32_t)p[u] * 0x01010101u;
        return 1;
    case 0x20: {                                    /* LIN_A8Y8 */
        uint32_t value = texture_load16(p + (size_t)u * 2);
        *argb = ((value & 0xFF00u) << 16) | ((value & 0xFFu) * 0x010101u);
        return 1;
    }

    /* 4:2:2 packed YUV, two texels per four bytes.
     *
     * This is how a title hands over a decoded video frame, and without it
     * the frame falls through to `default` -- which returns 0, so the caller
     * paints the quad's vertex colour and the movie is a flat rectangle.
     *
     * The chroma pair is shared between an even texel and the one after it,
     * so the group is found by masking the bottom bit of the index. BT.601,
     * the same coefficients the D3D8 upload path converts with, so the two
     * paths agree rather than each having its own idea of the colour. */
    case 0x24:                                      /* LC_CR8YB8CB8YA8, YUY2 */
    case 0x25: {                                    /* LC_YB8CR8YA8CB8, UYVY */
        uint32_t yoff = (fmt == 0x24) ? 0u : 1u;
        const uint8_t *g = p + (size_t)(u & ~1u) * 2;
        int c  = (int)g[(u & 1u) ? 2 + yoff : yoff] - 16;
        int cu = (int)g[1 - yoff] - 128;
        int cv = (int)g[3 - yoff] - 128;
        int r = (298 * c + 409 * cv + 128) >> 8;
        int gg = (298 * c - 100 * cu - 208 * cv + 128) >> 8;
        int b = (298 * c + 516 * cu + 128) >> 8;
        if (r < 0) r = 0;
        if (r > 255) r = 255;
        if (gg < 0) gg = 0;
        if (gg > 255) gg = 255;
        if (b < 0) b = 0;
        if (b > 255) b = 255;
        *argb = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)gg << 8)
              | (uint32_t)b;
        return 1;
    }

    default:
        return 0;
    }
}

static int sample_tex(const Texture *t, uint32_t face_offset,
                      uint32_t u, uint32_t v, uint32_t *argb)
{
    return sample_tex_mem(t, (const uint8_t *)xbox_GetMemoryOffset(),
                          face_offset, u, v, argb);
}

int nv2a_backend_decode_texture_data(const Nv2aTexture *tex,
                                     const void *data, size_t data_bytes,
                                     uint32_t *argb_out, size_t output_texels)
{
    Texture t;
    uint32_t fmt, bpp = 0, block, x, y;
    size_t count;
    uint64_t required, row;
    int swizzled;

    if (!tex || !data || !argb_out || !tex->width || !tex->height ||
        tex->width > 4096 || tex->height > 4096)
        return 0;
    count = (size_t)tex->width * tex->height;
    if (output_texels < count)
        return 0;
    fmt = tex->color;
    block = d3d8_format_dxt_block_bytes(fmt);
    swizzled = !block && d3d8_format_is_swizzled(fmt);
    if (swizzled &&
        swizzle_offset(tex->width - 1, tex->height - 1,
                       tex->width, tex->height) >= count)
        return 0;
    if (block) {
        required = (uint64_t)((tex->width + 3) / 4) *
                   ((tex->height + 3) / 4) * block;
    } else {
        switch (linear_twin(fmt)) {
        case 0x12: case 0x1E: case 0x3F: case 0x40: case 0x41: bpp = 4; break;
        case 0x10: case 0x1C: case 0x11: case 0x1D: case 0x20: bpp = 2; break;
        case 0x13: case 0x1B: case 0x1F: bpp = 1; break;
        case 0x24: case 0x25:
            if (swizzled) return 0;
            if (!tex->pitch) return 0;
            row = (uint64_t)((tex->width + 1) & ~1u) * 2;
            required = (uint64_t)(tex->height - 1) * tex->pitch + row;
            goto sized;
        default: return 0;
        }
        row = (uint64_t)tex->width * bpp;
        if (swizzled)
            required = count * bpp;
        else {
            if (!tex->pitch) return 0;
            required = (uint64_t)(tex->height - 1) * tex->pitch + row;
        }
    }
sized:
   if (data_bytes < required ||
       snapshot_spans_overlap(data, (size_t)required, argb_out,
                              count * sizeof *argb_out))
       return 0;
    memset(&t, 0, sizeof t);
    t.width = tex->width;
    t.height = tex->height;
    t.pitch = tex->pitch;
    t.color = fmt;
    t.addr_u = t.addr_v = 3;
    t.valid = 1;
    for (y = 0; y < t.height; y++)
        for (x = 0; x < t.width; x++)
            if (!sample_tex_mem(&t, (const uint8_t *)data, 0, x, y,
                                &argb_out[(size_t)y * t.width + x]))
                return 0;
    return 1;
}

static int sample_texture(uint32_t u, uint32_t v, uint32_t *argb)
{
    return sample_tex(&s_gpu.texs[0], 0, u, v, argb);
}

/* Write a bound texture out as a BMP, through the sampler rather than around it.
 *
 * "Which texture is this" is not answerable from an address and a format, and
 * it is the question behind most of the ones that matter -- is that a font
 * page or an icon atlas, did the swizzle decode, is the alpha inverted. Going
 * through sample_texture means the file shows exactly what the rasteriser
 * sees, so a decode bug appears here rather than only as a wrong-looking
 * triangle.
 *
 * ponytail: RGB only, alpha dropped. A glyph page is alpha and would come out
 * black, so alpha is composited onto mid-grey to stay legible; that is a
 * viewing choice, not a decode. One file per distinct texture, first use only.
 */
static void dump_texture_bmp(uint32_t seq)
{
    const char *prefix = getenv("RECOMP_TEX_DUMP");
    uint32_t w = s_gpu.texs[0].width, h = s_gpu.texs[0].height, x, y;
    uint32_t row_bytes, pad, filesz;
    uint8_t hdr[54];
    char path[512];
    FILE *f;

    if (!prefix || !w || !h || w > 4096 || h > 4096)
        return;
    row_bytes = w * 3;
    pad = (4 - (row_bytes & 3)) & 3;
    filesz = 54 + (row_bytes + pad) * h;

    snprintf(path, sizeof path, "%s%02u_%08X_fmt%02X.bmp",
             prefix, seq, s_gpu.texs[0].offset, s_gpu.texs[0].color);
    f = fopen(path, "wb");
    if (!f)
        return;
    memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &filesz, 4);
    hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, sizeof hdr, f);

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            uint32_t argb = 0, a;
            uint8_t px[3];
            if (!sample_texture(x, h - 1 - y, &argb))
                argb = 0;
            a = (argb >> 24) & 0xFFu;
            /* over mid-grey, so an alpha-only page is visible either way */
            px[0] = (uint8_t)(((argb & 0xFFu) * a + 128u * (255u - a)) / 255u);
            px[1] = (uint8_t)((((argb >> 8) & 0xFFu) * a + 128u * (255u - a)) / 255u);
            px[2] = (uint8_t)((((argb >> 16) & 0xFFu) * a + 128u * (255u - a)) / 255u);
            fwrite(px, 1, 3, f);
        }
        if (pad) {
            static const uint8_t zero[3] = {0, 0, 0};
            fwrite(zero, 1, pad, f);
        }
    }
    fclose(f);
    fprintf(stderr, "  [TEXDUMP] %s (%ux%u fmt 0x%02X)\n",
            path, w, h, s_gpu.texs[0].color);
    fflush(stderr);
}

/* The surface, resolved once per batch.
 *
 * dma_resolve consults the contiguous arena's high-water mark and
 * surface_hits_image walks the image range; both were being done per pixel
 * -- dma_resolve twice -- which cost more than the rasterisation they
 * guarded. Neither answer can change inside a batch, because the colour
 * offset arrives as a method and a method cannot arrive mid-triangle.
 *
 * This is not a micro-optimisation for its own sake: the loader's video
 * paces on frames actually presented, so the rasteriser's throughput is the
 * playback rate. */
static uint8_t *s_surface;          /* host address of surface row 0 */

/* Element index of pixel (x, y) in the current colour surface, relative to
 * the `row` it sets: the row itself, or the surface base for a swizzled one. */
static inline size_t surface_index(int x, int y, uint8_t **row)
{
    if (s_swz_on) {
        *row = s_surface;
        return swizzle_deposit((uint32_t)x, s_swz_mx)
             | swizzle_deposit((uint32_t)y, s_swz_my);
    }
    *row = s_surface + (size_t)y * s_gpu.pitch;
    return (size_t)x;
}

static int surface_begin_batch(const uint8_t *mem)
{
    uint32_t base = dma_resolve(s_gpu.color_offset);

    surface_swizzle_update();

    if (surface_hits_image(base, (s_gpu.clip_y + s_gpu.clip_h) * s_gpu.pitch))
        return 0;
    s_surface = (uint8_t *)mem + base;
    return 1;
}

static uint32_t pack_color(const float c[4]);

/* One GL blend factor, per channel (r g b a). */
static void blend_factor(uint32_t f, const float s[4], const float d[4],
                         float out[4])
{
    int k;
    for (k = 0; k < 4; k++) {
        float c = (float)((s_gpu.blend_color >> (k == 3 ? 24 : 16 - 8 * k))
                          & 0xFF) / 255.0f;
        switch (f) {
        case 0x0000: out[k] = 0.0f;            break;   /* ZERO                */
        case 0x0001: out[k] = 1.0f;            break;   /* ONE                 */
        case 0x0300: out[k] = s[k];            break;   /* SRC_COLOR           */
        case 0x0301: out[k] = 1.0f - s[k];     break;
        case 0x0302: out[k] = s[3];            break;   /* SRC_ALPHA           */
        case 0x0303: out[k] = 1.0f - s[3];     break;
        case 0x0304: out[k] = d[3];            break;   /* DST_ALPHA           */
        case 0x0305: out[k] = 1.0f - d[3];     break;
        case 0x0306: out[k] = d[k];            break;   /* DST_COLOR           */
        case 0x0307: out[k] = 1.0f - d[k];     break;
        case 0x0308: out[k] = k == 3 ? 1.0f : fminf(s[3], 1.0f - d[3]); break;
        case 0x8001: out[k] = c;               break;   /* CONSTANT_COLOR      */
        case 0x8002: out[k] = 1.0f - c;        break;
        case 0x8003: out[k] = (float)(s_gpu.blend_color >> 24) / 255.0f; break;
        case 0x8004: out[k] = 1.0f - (float)(s_gpu.blend_color >> 24) / 255.0f; break;
        default:     out[k] = f ? 1.0f : 0.0f; break;
        }
    }
}

static void put_pixel(uint8_t *mem, uint32_t bpp, int x, int y, uint32_t argb)
{
    uint8_t *row;
    size_t xi;

    (void)mem;
    if (x < (int)s_gpu.clip_x || x >= (int)(s_gpu.clip_x + s_gpu.clip_w))
        return;
    if (y < (int)s_gpu.clip_y || y >= (int)(s_gpu.clip_y + s_gpu.clip_h))
        return;
    /* A swizzled target is 1<<log on a side, whatever the clip says: past
     * it the swizzle index wraps onto other texels (xemu bounds it too). */
    if (s_swz_on && ((uint32_t)x >> ((s_gpu.format >> 16) & 0xF)
                     || (uint32_t)y >> ((s_gpu.format >> 24) & 0xF)))
        return;
    s_gpu.pixels++;
    if ((argb & 0x00FFFFFFu) > (s_gpu.pixel_max & 0x00FFFFFFu))
        s_gpu.pixel_max = argb;
    xi = surface_index(x, y, &row);

    /* Blending, with the GL factor set and equations the NV2A takes.
     *
     * Only SRC_ALPHA / ONE_MINUS_SRC_ALPHA used to be honoured and every other
     * pair was written opaque. Menus never noticed; a race does: Burnout 3
     * finishes its 3D frame with screen-space passes that modulate or add
     * over the scene, and written opaque they paint the whole view over. */
    if (s_gpu.blend_enable
        && !(s_gpu.blend_sfactor == 1 && s_gpu.blend_dfactor == 0)) {
        uint32_t dst = 0xFF000000u;
        float sc[4], dc[4], sf[4], df[4], out[4];
        int k;
        if (bpp == 4) {
            dst = ((const uint32_t *)row)[xi];
        } else if (bpp == 2) {
            uint32_t t = ((const uint16_t *)row)[xi];
            dst = 0xFF000000u | ((t & 0xF800u) << 8) | ((t & 0x07E0u) << 5)
                | ((t & 0x001Fu) << 3);
        }
        for (k = 0; k < 4; k++) {           /* r g b a, 0..1 */
            int sh = k == 3 ? 24 : 16 - 8 * k;
            sc[k] = (float)((argb >> sh) & 0xFF) / 255.0f;
            dc[k] = (float)((dst  >> sh) & 0xFF) / 255.0f;
        }
        blend_factor(s_gpu.blend_sfactor, sc, dc, sf);
        blend_factor(s_gpu.blend_dfactor, sc, dc, df);
        for (k = 0; k < 4; k++) {
            float a = sc[k] * sf[k], b = dc[k] * df[k];
            switch (s_gpu.blend_equation) {
            case 0x800A: out[k] = a - b; break;               /* SUBTRACT     */
            case 0x800B: out[k] = b - a; break;               /* REV_SUBTRACT */
            case 0x8007: out[k] = fminf(sc[k], dc[k]); break; /* MIN          */
            case 0x8008: out[k] = fmaxf(sc[k], dc[k]); break; /* MAX          */
            default:     out[k] = a + b; break;               /* ADD          */
            }
        }
        argb = pack_color(out);
    }

    if (s_gpu.color_mask != 0x01010101u) {
        uint32_t keep = 0, old;
        if (!(s_gpu.color_mask & 0x01000000u)) keep |= 0xFF000000u;
        if (!(s_gpu.color_mask & 0x00010000u)) keep |= 0x00FF0000u;
        if (!(s_gpu.color_mask & 0x00000100u)) keep |= 0x0000FF00u;
        if (!(s_gpu.color_mask & 0x00000001u)) keep |= 0x000000FFu;
        if (keep == 0xFFFFFFFFu)
            return;
        if (bpp == 4) {
            old = ((const uint32_t *)row)[xi];
        } else {
            uint32_t t = ((const uint16_t *)row)[xi];
            old = ((t & 0xF800u) << 8) | ((t & 0x07E0u) << 5) | ((t & 0x001Fu) << 3);
        }
        argb = (argb & ~keep) | (old & keep);
    }
    if (bpp == 4) {
        ((uint32_t *)row)[xi] = argb;
    } else if (bpp == 2) {
        ((uint16_t *)row)[xi] = (uint16_t)(((argb >> 8) & 0xF800)
                                        | ((argb >> 5) & 0x07E0)
                                        | ((argb >> 3) & 0x001F));
    }
}

/* Texture filtering for the CPU rasteriser. Both switches are per-title
 * opt-ins: off, the default, keeps the nearest texel for every title.
 *
 *   RECOMP_TEX_BILINEAR=1    four taps, blended
 *   RECOMP_TEX_ANISO=8|16    up to that many bilinear taps along the longer
 *                            texel gradient of the triangle; implies bilinear.
 *                            Any other value leaves it off.
 *
 * ponytail: no mip levels, so a minified texture is not blurred by level, only
 * averaged along its stretched axis. Add the level choice when a title needs it. */
static void tex_filter_config(int *bilinear, int *aniso)
{
    static int b = -1, n = -1;

    if (b < 0) {
        const char *e = getenv("RECOMP_TEX_BILINEAR");
        b = e && strcmp(e, "0") != 0;
    }
    if (n < 0) {
        const char *e = getenv("RECOMP_TEX_ANISO");
        int v = e ? atoi(e) : 0;
        n = v >= 16 ? 16 : v >= 8 ? 8 : 0;
    }
    *aniso = n;
    *bilinear = b || n;
}

/* Adds the bilinear blend around (su, sv), texel units, to acc[] (one sum per
 * ARGB channel, 65536 per tap). 0: a tap sampled nothing, so the caller keeps
 * the vertex colour. A tap off the edge goes through sample_tex, which wraps,
 * mirrors, clamps or reads the border colour as the title asked. */
static int bilinear_accum(float su, float sv, uint32_t acc[4])
{
    const Texture *t = &s_gpu.texs[0];
    float fx = su - 0.5f, fy = sv - 0.5f;
    int32_t x0 = (int32_t)floorf(fx), y0 = (int32_t)floorf(fy);
    uint32_t wx = (uint32_t)((fx - (float)x0) * 256.0f);
    uint32_t wy = (uint32_t)((fy - (float)y0) * 256.0f);
    uint32_t c[4], w[4], i, ch;

    if (wx > 255) wx = 255;
    if (wy > 255) wy = 255;
    if (!sample_tex(t, 0, (uint32_t)x0,       (uint32_t)y0,       &c[0])
     || !sample_tex(t, 0, (uint32_t)(x0 + 1), (uint32_t)y0,       &c[1])
     || !sample_tex(t, 0, (uint32_t)x0,       (uint32_t)(y0 + 1), &c[2])
     || !sample_tex(t, 0, (uint32_t)(x0 + 1), (uint32_t)(y0 + 1), &c[3]))
        return 0;
    w[0] = (256 - wx) * (256 - wy);
    w[1] = wx * (256 - wy);
    w[2] = (256 - wx) * wy;
    w[3] = wx * wy;
    for (ch = 0; ch < 4; ch++)
        for (i = 0; i < 4; i++)
            acc[ch] += ((c[i] >> (8 * ch)) & 0xFFu) * w[i];
    return 1;
}

/* The average of `taps` bilinear blends gathered in acc[]. */
static uint32_t filter_result(const uint32_t acc[4], uint32_t taps)
{
    uint32_t total = taps << 16, out = 0, ch;

    for (ch = 0; ch < 4; ch++)
        out |= ((acc[ch] + total / 2) / total) << (8 * ch);
    return out;
}

/* Taps for one pixel, from its texel gradients gx = (du, dv) per screen x and
 * gy per screen y. The longer one is the major axis and the shorter one sets
 * how stretched the footprint is. The taps spread over the major gradient,
 * centred on the pixel: start + i * step for i < the returned count. */
static uint32_t aniso_footprint(const float gx[2], const float gy[2],
                                uint32_t max_taps, float start[2], float step[2])
{
    float lx = sqrtf(gx[0] * gx[0] + gx[1] * gx[1]);
    float ly = sqrtf(gy[0] * gy[0] + gy[1] * gy[1]);
    const float *major = lx >= ly ? gx : gy;
    float longer = lx >= ly ? lx : ly, shorter = lx >= ly ? ly : lx;
    uint32_t n = 1;

    if (longer > 1e-6f) {
        float ratio = shorter > 1e-6f ? longer / shorter : (float)max_taps;
        n = ratio >= (float)max_taps ? max_taps : (uint32_t)ceilf(ratio);
        if (n < 1) n = 1;
    }
    step[0] = major[0] / (float)n;
    step[1] = major[1] / (float)n;
    start[0] = -0.5f * major[0] + 0.5f * step[0];
    start[1] = -0.5f * major[1] + 0.5f * step[1];
    return n;
}

/* The same for a triangle whose screen-to-texel mapping is affine: the
 * footprint is then the same everywhere in it, so it is worked out once.
 * `area` is the triangle's signed edge-function area. */
static uint32_t aniso_taps(const float a[2], const float b[2], const float c[2],
                           const float uv[3][2], float area, uint32_t max_taps,
                           float start[2], float step[2])
{
    float e1x = b[0] - a[0], e1y = b[1] - a[1];
    float e2x = c[0] - a[0], e2y = c[1] - a[1];
    float du1 = uv[1][0] - uv[0][0], du2 = uv[2][0] - uv[0][0];
    float dv1 = uv[1][1] - uv[0][1], dv2 = uv[2][1] - uv[0][1];
    float gx[2] = { (du1 * e2y - du2 * e1y) / area, (dv1 * e2y - dv2 * e1y) / area };
    float gy[2] = { (du2 * e1x - du1 * e2x) / area, (dv2 * e1x - dv1 * e2x) / area };

    return aniso_footprint(gx, gy, max_taps, start, step);
}

/* Half-space fill. Barycentric edge functions rather than scanline slopes:
 * the same test decides both windings, so a title that emits clockwise
 * triangles does not silently render nothing. */
static void raster_triangle(const float a[2], const float b[2],
                            const float c[2], uint32_t argb,
                            const float uv[3][2])
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    uint32_t bpp = surface_bpp();
    float area;
    int minx, maxx, miny, maxy, x, y;
    int textured = uv && s_gpu.texs[0].valid;
    int bilinear = 0, aniso = 0;
    uint32_t taps = 1;
    float tap_start[2] = {0.0f, 0.0f}, tap_step[2] = {0.0f, 0.0f};

    if (bpp != 4 && bpp != 2) {
        GPU_AUDIT(nv2a_gpu_audit_rejection(NV2A_AUDIT_INVALID_SURFACE_FORMAT));
        return;
    }

    area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
    if (area == 0.0f) {
        GPU_AUDIT(nv2a_gpu_audit_rejection(NV2A_AUDIT_SCREEN_DEGENERATE));
        return;                            /* degenerate */
    }
    if (software_cull_rejects(area)) {
        s_gpu.tris_culled++;
        return;
    }

    if (textured) {
        tex_filter_config(&bilinear, &aniso);
        if (aniso)
            taps = aniso_taps(a, b, c, uv, area, (uint32_t)aniso, tap_start, tap_step);
    }

    /* Where this batch writes. The same check the per-pixel path made, made
     * once: a surface address landing on the title's own image is no safer
     * one pixel at a time than 4.9 MB at once. */
    if (!surface_begin_batch(mem)) {
        GPU_AUDIT(nv2a_gpu_audit_rejection(NV2A_AUDIT_SURFACE_REFUSED));
        return;
    }

    minx = (int)floorf(fminf(a[0], fminf(b[0], c[0])));
    maxx = (int)ceilf (fmaxf(a[0], fmaxf(b[0], c[0])));
    miny = (int)floorf(fminf(a[1], fminf(b[1], c[1])));
    maxy = (int)ceilf (fmaxf(a[1], fmaxf(b[1], c[1])));

    if (minx < (int)s_gpu.clip_x) minx = (int)s_gpu.clip_x;
    if (miny < (int)s_gpu.clip_y) miny = (int)s_gpu.clip_y;
    if (maxx > (int)(s_gpu.clip_x + s_gpu.clip_w)) maxx = (int)(s_gpu.clip_x + s_gpu.clip_w);
    if (maxy > (int)(s_gpu.clip_y + s_gpu.clip_h)) maxy = (int)(s_gpu.clip_y + s_gpu.clip_h);
    if (minx >= maxx || miny >= maxy) {
        s_gpu.tris_skipped_offscreen++;
        return;
    }

    for (y = miny; y < maxy; y++) {
        for (x = minx; x < maxx; x++) {
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            float w0 = (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
            float w1 = (c[0] - b[0]) * (py - b[1]) - (c[1] - b[1]) * (px - b[0]);
            float w2 = (a[0] - c[0]) * (py - c[1]) - (a[1] - c[1]) * (px - c[0]);
            if (!((w0 >= 0 && w1 >= 0 && w2 >= 0)
               || (w0 <= 0 && w1 <= 0 && w2 <= 0)))
                continue;
            if (!window_clip_allows(x, y))
                continue;
            if (textured) {
                /* Barycentric, straight from the edge functions already
                 * computed: w1 is the area opposite a, w2 opposite b, w0
                 * opposite c, and the three sum to the whole triangle.
                 *
                 * No perspective divide. These are screen-space vertices with
                 * no w to divide by -- which is exactly the case a full-screen
                 * pass is, and the only case that reaches here. */
                uint32_t texel;
                float su = (w1 * uv[0][0] + w2 * uv[1][0] + w0 * uv[2][0]) / area;
                float sv = (w1 * uv[0][1] + w2 * uv[1][1] + w0 * uv[2][1]) / area;
                if (bilinear) {
                    /* Filtered: a negative coordinate is a tap off the edge
                     * and must reach sample_tex's addressing, not be clamped. */
                    uint32_t acc[4] = {0, 0, 0, 0}, i;
                    for (i = 0; i < taps; i++)
                        if (!bilinear_accum(su + tap_start[0] + (float)i * tap_step[0],
                                            sv + tap_start[1] + (float)i * tap_step[1], acc))
                            break;
                    if (i == taps) {
                        put_pixel(mem, bpp, x, y, filter_result(acc, taps));
                        continue;
                    }
                    put_pixel(mem, bpp, x, y, argb);
                    continue;
                }
                if (su < 0.0f) su = 0.0f;
                if (sv < 0.0f) sv = 0.0f;
                if (sample_texture((uint32_t)su, (uint32_t)sv, &texel)) {
                    put_pixel(mem, bpp, x, y, texel);
                    continue;
                }
            }
            put_pixel(mem, bpp, x, y, argb);
        }
    }
    s_gpu.tris_drawn++;
    note_drawn();
}

/* Attribute 3 is diffuse colour in every NV2A layout that sets one. Absent it,
 * white -- a visible wrong colour beats an invisible correct one during
 * bring-up. */
/* Which attribute carries the colour.
 *
 * Slot 3 is diffuse by convention and titles that follow it are read straight
 * from there. Half-Life 2 does not: its vertex is position, colour, texcoord
 * at stride 24, and the colour arrives in slot 5. So fall back to the format
 * rather than the slot number -- D3DCOLOR is the one attribute type that is
 * only ever a colour, which makes it a stronger signal than the convention. */
static const VertexAttr *color_attr(void)
{
    uint32_t a;

    if (s_gpu.attr[3].offset && s_gpu.attr[3].stride)
        return &s_gpu.attr[3];
    for (a = 0; a < NV_VERTEX_ATTRS; a++)
        if (s_gpu.attr[a].type == 0 && s_gpu.attr[a].size == 4
                && s_gpu.attr[a].offset && s_gpu.attr[a].stride)
            return &s_gpu.attr[a];
    return &s_gpu.attr[3];
}

/* Attribute 9 is texture coordinate 0 in the NV2A vertex layout, the same way
 * 0 is position and 3 is diffuse -- for a title that follows the convention.
 *
 * Half-Life 2 does not, in either place. Its menu and HUD vertex is position,
 * colour, texcoord at stride 24, with the colour in slot 5 and the texcoords
 * in slot 7, so reading slot 9 found nothing and every batch drew untextured.
 * That is invisible rather than wrong-looking: the menu paints a full-screen
 * quad and then draws its text over it, and with no sampling both come out
 * white, so the screen is blank white and nothing suggests the text was ever
 * drawn.
 *
 * Falling back to the format works because the three attributes of such a
 * vertex are distinguishable: position is float3, colour is D3DCOLOR, and a
 * float2 is a texture coordinate and nothing else.
 *
 * ponytail: takes the first float2 it finds, so a title with two texcoord sets
 * gets stage 0's -- which is what this single-texture rasteriser samples
 * anyway. Multi-texture wants the D3D11 translator, not another heuristic. */
static const VertexAttr *texcoord_attr(void)
{
    uint32_t a;

    if (s_gpu.attr[9].offset && s_gpu.attr[9].stride)
        return &s_gpu.attr[9];
    for (a = 0; a < NV_VERTEX_ATTRS; a++)
        if (s_gpu.attr[a].type == 2 && s_gpu.attr[a].size == 2
                && s_gpu.attr[a].offset && s_gpu.attr[a].stride)
            return &s_gpu.attr[a];
    return &s_gpu.attr[9];
}

/* Texel coordinates, whichever convention the title used.
 *
 * The two are not interchangeable and the format decides which is in force: a
 * swizzled texture is addressed in [0,1], a linear one in texels. Both are
 * scaled to texels here so that everything downstream -- the barycentric
 * interpolation and the sampler -- works in one unit.
 *
 * This mattered the moment swizzled formats became samplable. Normalised
 * coordinates truncated to a texel index land on texel 0 for any coordinate
 * below 1.0, so a whole quad sampled a single texel and came out flat: the
 * background painted one near-black colour, which looks like a texture that
 * decoded wrong rather than one that was never indexed. */
static int fetch_texcoord(uint32_t index, float out[2])
{
    float t[4];

    if (!fetch_attr(texcoord_attr(), index, t))
        return 0;
    out[0] = t[0];
    out[1] = t[1];
    if (tex_size_from_format(s_gpu.texs[0].color)) {
        out[0] *= (float)s_gpu.texs[0].width;
        out[1] *= (float)s_gpu.texs[0].height;
    }
    return 1;
}

static uint32_t vertex_color(uint32_t index)
{
    float c[4];

    if (!fetch_attr(color_attr(), index, c))
        return 0xFFFFFFFFu;
    return ((uint32_t)(c[3] * 255.0f) << 24)
         | ((uint32_t)(c[0] * 255.0f) << 16)
         | ((uint32_t)(c[1] * 255.0f) <<  8)
         |  (uint32_t)(c[2] * 255.0f);
}

/* ---- Fixed-function transform and lighting --------------------------------
 *
 * With TRANSFORM_EXECUTION_MODE on "fixed" (not "program") and a composite
 * matrix uploaded, attribute 0 is an object-space position and the hardware
 * computes
 *     clip[i] = sum_j M[4i+j] * pos[j]
 * with the 16 floats in the order the methods deliver them (translation in
 * M[3], M[7], M[11]; X-Men Legends' menu matrix ends in the row 0 0 0 1), then
 *     screen = clip.xyz / clip.w + viewport offset (c[59]).
 * The composite matrix carries the viewport scale for the *logical* surface;
 * with anti-aliasing the result is scaled up to the real surface.
 *
 * The result is handed on in the same shape a vertex program produces
 * (Nv2aVshOutput, position already in screen space, w the clip w), so a
 * fixed-function batch shares the program path's near-plane clipping,
 * texturing, combiners and depth buffer.
 *
 * ponytail: no texture-coordinate generation or texture matrices (texture
 * coordinates are taken from the attribute streams as they are), no fog
 * coordinate, no specular, no point sprites. */

/* Is this batch transformed by the fixed-function unit? Inline-array batches
 * are left to the screen-space path, as they were before. */
static int batch_is_ffp(void)
{
    return s_gpu.composite_set && (s_gpu.xf_mode & 3) != 2
        && !s_gpu.inline_active;
}

/* Fixed-function vertex lighting (SET_LIGHTING_ENABLE).
 *
 * With lighting on, the diffuse colour the combiners see is computed per
 * vertex from the normal and up to eight lights; the vertex's own colour
 * stream is ignored unless SET_COLOR_MATERIAL routes it in. Using the colour
 * stream anyway is what drew every lit mesh -- characters, streets -- black.
 *
 * XDK D3D pre-multiplies material into the light colours and folds
 * emission + material ambient * global ambient into SCENE_AMBIENT_COLOR, so
 * the hardware sum is simply
 *   colour = scene_ambient + sum_i atten_i * (ambient_i + diffuse_i * max(0, N.L_i))
 * with alpha from SET_MATERIAL_ALPHA. Everything is in eye space.
 *
 * ponytail: normals go through the model-view matrix itself rather than the
 * inverse transpose (exact for rotations and uniform scale), no specular, no
 * spot cones, no back-face colours, no skinning. Add them when a mesh looks
 * wrong rather than dark. */
#define NV_LIGHTS 8

/* RECOMP_STRIP_ALT_WINDING, off by default: emit every odd triangle of a
 * triangle strip with its first two vertices swapped, so all of a strip's
 * triangles wind the same way, as a strip does on hardware. Left alone the
 * executor emits (i, i+1, i+2) for every i, so a back end that culls or lights
 * two-sided from the winding drops or back-lights every second triangle. */
static int strip_alt_winding(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("RECOMP_STRIP_ALT_WINDING");
        on = e && strcmp(e, "0") != 0;
    }
    return on;
}

/* RECOMP_FFP_FLIP_NORMALS: a compatibility option, off by default. See
 * lit_color(). */
static int ffp_flip_normals(void)
{
    static int on = -1;

    if (on < 0)
        on = getenv("RECOMP_FFP_FLIP_NORMALS") != NULL;
    return on;
}

static int lit_color(uint32_t index, float out[4])
{
    const float *mv = (const float *)&s_reg[0x0480 / 4];
    float pos[4], nrm[4], vc[4], e[3], n[3], len;
    uint32_t mask = s_reg[0x03BC / 4], colmat = s_reg[0x0298 / 4];
    int i, have_vc;

    if (!s_reg[0x0314 / 4] || !s_gpu.attr[2].size)
        return 0;
    if (!fetch_attr(&s_gpu.attr[0], index, pos)
     || !fetch_attr(&s_gpu.attr[2], index, nrm))
        return 0;
    have_vc = fetch_attr(color_attr(), index, vc);

    for (i = 0; i < 3; i++) {
        e[i] = mv[4 * i] * pos[0] + mv[4 * i + 1] * pos[1]
             + mv[4 * i + 2] * pos[2] + mv[4 * i + 3];
        n[i] = mv[4 * i] * nrm[0] + mv[4 * i + 1] * nrm[1]
             + mv[4 * i + 2] * nrm[2];
    }
    len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (len > 1e-8f) { n[0] /= len; n[1] /= len; n[2] /= len; }
    /* Optional (RECOMP_FFP_FLIP_NORMALS): light the side the viewer sees.
     * Some meshes carry normals that face away from the camera (X-Men
     * Legends' streets and sidewalks: authentic file data, drawn with culling
     * off), and lighting them as stored leaves only the light's ambient term
     * -- black ground. Flipping a normal that points away from the eye is
     * two-sided lighting with the back material equal to the front one.
     * This is NOT hardware behaviour: it applies even when the title left
     * two-sided lighting off (NV097_SET_TWO_SIDE_LIGHT_EN, method 0x17C4,
     * which X-Men Legends writes as 0), and how the hardware makes such a mesh
     * look right is not established. So it is a compatibility option a game
     * project turns on for meshes it has seen need it, and off otherwise, so
     * it cannot change how any other title is lit.
     * ponytail: per vertex, not per face; exact for flat ground, a vertex on
     * a silhouette may pick the other side. */
    if (ffp_flip_normals() && n[0] * e[0] + n[1] * e[1] + n[2] * e[2] > 0.0f) {
        n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2];
    }

    out[0] = reg_f(0x0A10); out[1] = reg_f(0x0A14); out[2] = reg_f(0x0A18);
    for (i = 0; i < NV_LIGHTS; i++) {
        uint32_t kind = (mask >> (2 * i)) & 3, b = 0x1000 + (uint32_t)i * 0x80;
        float l[3], att = 1.0f, ndl, amb[3], dif[3];
        int k;

        if (!kind)
            continue;
        if (kind == 1) {                                    /* infinite */
            l[0] = reg_f(b + 0x34); l[1] = reg_f(b + 0x38); l[2] = reg_f(b + 0x3C);
        } else {                                            /* local / spot */
            float d;
            l[0] = reg_f(b + 0x5C) - e[0];
            l[1] = reg_f(b + 0x60) - e[1];
            l[2] = reg_f(b + 0x64) - e[2];
            d = sqrtf(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]);
            if (d > reg_f(b + 0x24) && reg_f(b + 0x24) > 0.0f)
                continue;                                   /* out of range */
            if (d > 1e-8f) { l[0] /= d; l[1] /= d; l[2] /= d; }
            att = reg_f(b + 0x68) + reg_f(b + 0x6C) * d + reg_f(b + 0x70) * d * d;
            att = att > 1e-8f ? 1.0f / att : 1.0f;
        }
        ndl = n[0] * l[0] + n[1] * l[1] + n[2] * l[2];
        if (ndl < 0.0f) ndl = 0.0f;
        for (k = 0; k < 3; k++) {
            amb[k] = reg_f(b + 0x00 + 4 * k);
            dif[k] = reg_f(b + 0x0C + 4 * k);
            /* COLOR_MATERIAL: 1 in the ambient (bits 2-3) or diffuse (bits
             * 4-5) field takes that material colour from the vertex. */
            if (have_vc && ((colmat >> 2) & 3) == 1) amb[k] *= vc[k];
            if (have_vc && ((colmat >> 4) & 3) == 1) dif[k] *= vc[k];
            out[k] += att * (amb[k] + dif[k] * ndl);
        }
    }
    out[3] = (have_vc && ((colmat >> 4) & 3) == 1) ? vc[3] : reg_f(0x03B4);
    for (i = 0; i < 4; i++)
        out[i] = out[i] < 0.0f ? 0.0f : out[i] > 1.0f ? 1.0f : out[i];
    return 1;
}

/* One fixed-function vertex, in the shape a vertex program produces. */
static int ffp_vertex(uint32_t index, Nv2aVshOutput *out)
{
    const float *m = s_gpu.composite, *off = nv2a_vsh_constant(59);
    float in[4], clip[4], c[4], w;
    uint32_t st;
    int i;

    if (!fetch_attr(&s_gpu.attr[0], index, in))
        return 0;
    for (i = 0; i < 4; i++)
        clip[i] = m[4 * i] * in[0] + m[4 * i + 1] * in[1]
                + m[4 * i + 2] * in[2] + m[4 * i + 3] * in[3];
    /* A vertex behind the camera (w < 0) is kept: the clipper cuts it at the
     * near plane, and rejecting it dropped every batch that reached behind
     * the eye -- X-Men Legends' street and sidewalk meshes, which extend past
     * a top-down camera. Only w = 0 has no image. */
    w = clip[3];
    if (fabsf(w) <= 1e-6f)
        return 0;

    memset(out, 0, sizeof *out);
    out->pos[0] = (clip[0] / w + off[0]) * s_gpu.aa_sx;
    out->pos[1] = (clip[1] / w + off[1]) * s_gpu.aa_sy;
    out->pos[2] = clip[2] / w + off[2];
    out->pos[3] = w;

    if (!lit_color(index, c) && !fetch_attr(color_attr(), index, c))
        c[0] = c[1] = c[2] = c[3] = 1.0f;
    for (i = 0; i < 4; i++)
        out->d0[i] = c[i] < 0.0f ? 0.0f : c[i] > 1.0f ? 1.0f : c[i];

    fetch_attr(texcoord_attr(), index, out->tex[0]);
    for (st = 1; st < 4; st++)
        fetch_attr(&s_gpu.attr[9 + st], index, out->tex[st]);
    return 1;
}

/* An untransformed batch drawn as if it were screen space smears a few pixels
 * into the corner, so the batch has to be classified before it is rasterised.
 *
 * This used to demand that every vertex land inside the surface, which is a
 * different question and the wrong one: geometry that extends past the
 * viewport is ordinary, and clipping it is raster_triangle's job (it clamps
 * its span to the clip rect). The dashboard is exactly the case that exposed
 * it -- a full-screen pass drawn as one oversized triangle, vertices at
 * (-0.5,-0.5), (2*w,-0.5), (-0.5,2*h), all correct and all rejected.
 *
 * What actually separates the two is scale. Object-space positions are model
 * units, a handful either side of the origin; screen-space ones are measured
 * in pixels of a surface hundreds of pixels wide. So: the batch has to be able
 * to touch the surface at all, and it has to be bigger than object space.
 *
 * ponytail: a genuinely tiny screen-space sprite reads as object space and is
 * skipped. It is counted as skipped rather than silently dropped, and the
 * unambiguous answer needs the vertex-program state, which is not tracked yet.
 */
#define OBJECT_SPACE_SPAN 8.0f

/* The surface's anti-aliasing scale, never below 1, for positions that arrive
 * in logical pixels (pre-transformed vertices) and must land in real ones. */
static float aa_scale_x(void) { return s_gpu.aa_sx > 1.0f ? s_gpu.aa_sx : 1.0f; }
static float aa_scale_y(void) { return s_gpu.aa_sy > 1.0f ? s_gpu.aa_sy : 1.0f; }

static int batch_is_screen_space(void)
{
    float p[4], lo_x, hi_x, lo_y, hi_y;
    uint32_t i;

    if (!s_gpu.clip_w || !s_gpu.clip_h || !s_gpu.idx_count)
        return 0;
    if (!fetch_attr(&s_gpu.attr[0], s_gpu.idx[0], p))
        return 0;
    lo_x = hi_x = p[0];
    lo_y = hi_y = p[1];
    for (i = 1; i < s_gpu.idx_count; i++) {
        if (!fetch_attr(&s_gpu.attr[0], s_gpu.idx[i], p))
            return 0;
        if (p[0] < lo_x) lo_x = p[0];
        if (p[0] > hi_x) hi_x = p[0];
        if (p[1] < lo_y) lo_y = p[1];
        if (p[1] > hi_y) hi_y = p[1];
    }

    /* Entirely off the surface: nothing to draw under either reading. The
     * positions are in logical pixels and the clip rect is in real ones. */
    if (hi_x * aa_scale_x() < (float)s_gpu.clip_x
     || lo_x * aa_scale_x() > (float)(s_gpu.clip_x + s_gpu.clip_w)
     || hi_y * aa_scale_y() < (float)s_gpu.clip_y
     || lo_y * aa_scale_y() > (float)(s_gpu.clip_y + s_gpu.clip_h))
        return 0;

    /* Small enough to be model units rather than pixels. */
    if (hi_x - lo_x < OBJECT_SPACE_SPAN && hi_y - lo_y < OBJECT_SPACE_SPAN)
        return 0;

    return 1;
}

/* NV097 primitive types.
 *
 * These are the operand of SET_BEGIN_END, where 0 is END and the list starts
 * at 1. They were each one too low, so every title's geometry was decomposed
 * as the primitive below the one it asked for -- a strip as a fan, a fan as
 * quads, and TRIANGLES, the one case whose vertex count must be a multiple
 * of three, as a strip.
 *
 * The vertex order says which numbering is right without taking a table on
 * trust: a strip arrives in Z order and a fan in cyclic order, and they only
 * line up with the primitive under this one. */
#define NV_PRIM_POINTS         1
#define NV_PRIM_LINES          2
#define NV_PRIM_LINE_LOOP      3
#define NV_PRIM_LINE_STRIP     4
#define NV_PRIM_TRIANGLES      5
#define NV_PRIM_TRIANGLE_STRIP 6
#define NV_PRIM_TRIANGLE_FAN   7
#define NV_PRIM_QUADS          8
#define NV_PRIM_QUAD_STRIP     9
#define NV_PRIM_POLYGON        10

/* How many post-draw captures to keep: enough to see whether the geometry
 * is stable from frame to frame, few enough not to fill a directory. */
#define FB_DUMP_AFTER_DRAW 8
static int s_drawn_dumps;

static void dump_surface_bmp(uint32_t flip_id);

/* A fixed-function batch without texture coordinates is drawn untextured, as
 * the screen-space path does, whatever stale texture the stage still holds. */
static int s_xf_no_tex;

/* Triangles bound for a back end: collected for the whole batch, handed over
 * in one draw() call by backend_flush(). Whatever feeds them -- the program
 * and fixed-function paths here, or the screen-space path below -- the back
 * end only ever sees surface pixels. Past the cap the rest of the batch is
 * dropped. */
#define NV_BACKEND_MAX_VERTS (NV_MAX_INDICES * 3)
static Nv2aVertex *s_bverts;     /* about 5.5 MB: allocated by the first vertex */
static uint32_t   s_bcount;

static float s_xf_o[3];
static int xf_near_clip_enabled(void);

static Nv2aVertex *backend_slot(void)
{
    if (!s_bverts
        && !(s_bverts = (Nv2aVertex *)calloc(NV_BACKEND_MAX_VERTS, sizeof *s_bverts))) {
        GPU_AUDIT(nv2a_gpu_audit_backend(NV2A_AUDIT_BASE_STAGING_DROP, 3));
        return NULL;
    }
    if (s_bcount + 3 > NV_BACKEND_MAX_VERTS) {
        GPU_AUDIT(nv2a_gpu_audit_backend(NV2A_AUDIT_BASE_STAGING_DROP, 3));
        return NULL;
    }
    return &s_bverts[s_bcount];
}

static void backend_from_xf(const Nv2aVshOutput *v, Nv2aVertex *o)
{
    float su = 1.0f, sv = 1.0f;

    if (tex_size_from_format(s_gpu.texs[0].color)) {
        su = (float)s_gpu.texs[0].width;
        sv = (float)s_gpu.texs[0].height;
    }
    o->x = v->pos[0];
    o->y = v->pos[1];
    o->z = v->pos[2];
    o->rhw = 1.0f / v->pos[3];
    o->diffuse = pack_color(v->d0);
    o->u = v->tex[0][0] * su;
    o->v = v->tex[0][1] * sv;
}

/* `textured`: the batch carried texture coordinates, so the bound texture is
 * part of it. */
static void backend_flush(int textured)
{
    Nv2aSurface surf;
    Nv2aRenderState rs;
    Nv2aTexture tex;
    Nv2aBatch batch;

    if (!s_bcount)
        return;
    current_surface(&surf);
    current_render_state(&rs);
    batch.vertices = s_bverts;
    batch.count = s_bcount;
    batch.texture = NULL;
    batch.state = &rs;
    if (textured && s_gpu.texs[0].valid) {
        tex.offset = s_gpu.texs[0].offset;
        tex.width  = s_gpu.texs[0].width;
        tex.height = s_gpu.texs[0].height;
        tex.pitch  = s_gpu.texs[0].pitch;
        tex.color  = s_gpu.texs[0].color;
        tex.addr_u = s_gpu.texs[0].addr_u;
        tex.addr_v = s_gpu.texs[0].addr_v;
        tex.levels = tex_size_from_format(tex.color) ? s_gpu.texs[0].levels : 1;
        tex.filter = s_gpu.texs[0].filter;
        tex.palette = s_gpu.texs[0].palette;
        tex.palette_entries = s_gpu.texs[0].palette_entries;
        batch.texture = &tex;
    }
    s_backend->draw(&surf, &batch);
    GPU_AUDIT(nv2a_gpu_audit_backend(NV2A_AUDIT_BASE_SUBMITTED, s_bcount));
    s_gpu.tris_drawn += s_bcount / 3;
    s_bcount = 0;
    note_drawn();
}

/* The extended path's vertices: everything the CPU path's per-pixel loop
 * reads (xf_rows), per vertex. */
static Nv2aXVertex *s_xverts;
static uint32_t s_xcount;
static float fog_factor(float d);

static Nv2aXVertex *xbackend_slot(void)
{
    if (!s_xverts
        && !(s_xverts = (Nv2aXVertex *)calloc(NV_BACKEND_MAX_VERTS, sizeof *s_xverts))) {
        GPU_AUDIT(nv2a_gpu_audit_backend(NV2A_AUDIT_EXTENDED_STAGING_DROP, 3));
        return NULL;
    }
    if (s_xcount + 3 > NV_BACKEND_MAX_VERTS) {
        GPU_AUDIT(nv2a_gpu_audit_backend(NV2A_AUDIT_EXTENDED_STAGING_DROP, 3));
        return NULL;
    }
    return &s_xverts[s_xcount];
}

static void xbackend_from_xf(const Nv2aVshOutput *v, Nv2aXVertex *o)
{
    o->x = v->pos[0];
    o->y = v->pos[1];
    o->z = v->pos[2];
    o->rhw = 1.0f / v->pos[3];
    memcpy(o->d0, v->d0, sizeof o->d0);
    memcpy(o->d1, v->d1, sizeof o->d1);
    o->fog = fog_factor(v->fog[0]);
    o->pad[0] = o->pad[1] = o->pad[2] = 0.0f;
    memcpy(o->tc, v->tex, sizeof o->tc);
}

static void copy_texture(const Texture *t, Nv2aTexture *o)
{
    o->offset = t->offset;
    o->width  = t->width;
    o->height = t->height;
    o->pitch  = t->pitch;
    o->color  = t->color;
    o->addr_u = t->addr_u;
    o->addr_v = t->addr_v;
    o->levels = tex_size_from_format(t->color) ? t->levels : 1;
    o->filter = t->filter;
    o->palette = t->palette;
    o->palette_entries = t->palette_entries;
    o->border_src = (uint32_t)t->border_color;
    o->border = t->border;
}

/* The batch state an extended back end needs besides the vertices. */
static void fill_xbatch(Nv2aXBatch *xb, const Nv2aRenderState *rs)
{
    static int no_rc = -1;
    int st;

    if (no_rc < 0)
        no_rc = getenv("RECOMP_NO_COMBINERS") != NULL;
    memset(xb, 0, sizeof *xb);
    xb->state = rs;
    xb->rc = s_gpu.rc_seen && !no_rc ? &s_gpu.rc : NULL;
    for (st = 0; st < 4; st++) {
        const Texture *t = &s_gpu.texs[st];
        unsigned ctl0 = (0x1B0C + (unsigned)st * 0x40 - NV_TEX_FIRST) / 4;
        if (!t->valid)
            continue;
        /* SET_TEXTURE_CONTROL0 bit 30, ENABLE: a stage the title switched off has no texture and reads 0, as
         * on the NV2A and in xemu (which binds nothing there), even with its address still set (2026-11-28). */
        if (s_tex_set[ctl0] && !(s_tex_reg[ctl0] & (1u << 30)))
            continue;
        copy_texture(t, &xb->tex[st]);
        xb->tex_valid[st] = 1;
        xb->tex_normalized[st] = tex_size_from_format(t->color) != 0;
        xb->tex_cube[st] = (uint8_t)t->cube;
    }
    /* FOG_COLOR is R in bits 0-7, the reverse of a D3DCOLOR. */
    nv2a_rc_unpack(s_gpu.fog_color, xb->fogc);
    { float r = xb->fogc[2]; xb->fogc[2] = xb->fogc[0]; xb->fogc[0] = r; }
    xb->clip_plane_mode = s_gpu.clip_plane_mode;
    xb->alpha_func = s_gpu.alpha_func;
    xb->alpha_ref = s_gpu.alpha_ref;
    xb->near_z = s_xf_o[2];
    xb->near_clip = xf_near_clip_enabled();
}

static void xbackend_flush(void)
{
    Nv2aSurface surf;
    Nv2aRenderState rs;
    Nv2aXBatch xb;

    if (!s_xcount)
        return;
    current_surface(&surf);
    current_render_state(&rs);
    fill_xbatch(&xb, &rs);
    xb.vertices = s_xverts;
    xb.count = s_xcount;
    s_xbackend->draw(&surf, &xb);
    GPU_AUDIT(nv2a_gpu_audit_backend(NV2A_AUDIT_EXTENDED_SUBMITTED, s_xcount));
    s_gpu.tris_drawn += s_xcount / 3;
    s_xcount = 0;
    note_drawn();
}

/* One triangle by vertex index: gather position and, if the batch has one,
 * texture coordinate 0. A vertex whose position cannot be read is not drawn;
 * a batch whose texcoords cannot be read is drawn untextured rather than not
 * at all, so a missing coordinate stream costs the colour and not the shape.
 */
static void raster_indexed(uint32_t i0, uint32_t i1, uint32_t i2, uint32_t argb)
{
    float p[3][4], uv[3][2];
    int textured, j;

    if (!fetch_attr(&s_gpu.attr[0], i0, p[0])
     || !fetch_attr(&s_gpu.attr[0], i1, p[1])
     || !fetch_attr(&s_gpu.attr[0], i2, p[2])) {
        GPU_AUDIT(nv2a_gpu_audit_rejection(NV2A_AUDIT_POSITION_FETCH_FAILED));
        return;
    }
    for (j = 0; j < 3; j++) {                        /* logical -> real pixels */
        p[j][0] *= aa_scale_x();
        p[j][1] *= aa_scale_y();
    }

    textured = fetch_texcoord(i0, uv[0])
            && fetch_texcoord(i1, uv[1])
            && fetch_texcoord(i2, uv[2]);

    if (backend_draws()) {                 /* a back end rasterises */
        Nv2aVertex *o = backend_slot();
        const uint32_t ix[3] = { i0, i1, i2 };
        int k;

        if (!o)
            return;
        for (k = 0; k < 3; k++) {
            o[k].x = p[k][0];
            o[k].y = p[k][1];
            o[k].z = p[k][2];
            o[k].rhw = p[k][3];
            o[k].diffuse = vertex_color(ix[k]);
            o[k].u = textured ? uv[k][0] : 0.0f;
            o[k].v = textured ? uv[k][1] : 0.0f;
        }
        s_bcount += 3;
        return;
    }
    raster_triangle(p[0], p[1], p[2], argb,
                    textured ? (const float (*)[2])uv : NULL);
}

/* ---- 3D: vertex programs and depth -------------------------------------
 *
 * A batch drawn while TRANSFORM_EXECUTION_MODE says "program" carries
 * model-space positions. Each vertex is run through the title's own vertex
 * program (nv2a_vsh_interp.c), whose oPos output on Xbox D3D is already
 * screen space -- the runtime appends the viewport transform and the divide
 * by w -- with the clip-space w left in oPos.w. So the rasteriser gets pixel
 * coordinates and a depth, and w for perspective-correct texturing.
 *
 * ponytail: no clipping. A triangle with any vertex behind the eye (w <= 0)
 * is dropped rather than clipped, which loses the slivers that cross the near
 * plane; road right under the camera is where that shows. Clip in
 * homogeneous space if it matters. */

/* Depth buffers, host-side, one per zeta surface the title uses. The real one
 * lives in guest memory in a tiled format nothing here decodes, and nothing
 * the title does reads it back, so a float buffer per zeta offset is enough. */
#define NV_ZBUF_W 1280   /* 640x480 at 2x2 anti-aliasing */
#define NV_ZBUF_H 1024
static struct { uint32_t offset; float *z; } s_zbufs[4];
static int s_ftrace;            /* frame trace: 0 idle, 2 tracing, 3 done */
static int s_zbuf_next;

static float zclear_value(void)
{
    /* Zeta format in SURFACE_FORMAT bits 4-7: 1 is Z16, 2 is Z24S8. */
    uint32_t zf = (s_gpu.format >> 4) & 0xF;
    return zf == 1 ? (float)(s_gpu.zstencil_clear & 0xFFFF)
                   : (float)(s_gpu.zstencil_clear >> 8);
}

static float *zbuf_current(int create)
{
    int i;
    size_t k;

    for (i = 0; i < 4; i++)
        if (s_zbufs[i].z && s_zbufs[i].offset == s_gpu.zeta_offset)
            return s_zbufs[i].z;
    if (!create)
        return NULL;
    i = s_zbuf_next++ & 3;
    if (!s_zbufs[i].z)
        s_zbufs[i].z = (float *)malloc(sizeof(float) * NV_ZBUF_W * NV_ZBUF_H);
    if (!s_zbufs[i].z)
        return NULL;
    s_zbufs[i].offset = s_gpu.zeta_offset;
    for (k = 0; k < (size_t)NV_ZBUF_W * NV_ZBUF_H; k++)
        s_zbufs[i].z[k] = 3.4e38f;
    return s_zbufs[i].z;
}

static void zbuf_clear(void)
{
    float *z = zbuf_current(1), v = zclear_value();
    size_t k;
    if (z)
        for (k = 0; k < (size_t)NV_ZBUF_W * NV_ZBUF_H; k++)
            z[k] = v;
}

static int depth_pass(float z, float stored)
{
    switch (s_gpu.depth_func) {                   /* GL enums, as the NV2A */
    case 0x200: return 0;
    case 0x201: return z <  stored;
    case 0x202: return z == stored;
    case 0x203: return z <= stored;
    case 0x204: return z >  stored;
    case 0x205: return z != stored;
    case 0x206: return z >= stored;
    default:    return 1;
    }
}

static uint32_t pack_color(const float c[4])
{
    int i;
    uint32_t b[4];
    for (i = 0; i < 4; i++) {
        float f = c[i] < 0.0f ? 0.0f : (c[i] > 1.0f ? 1.0f : c[i]);
        b[i] = (uint32_t)(f * 255.0f + 0.5f);
    }
    return (b[3] << 24) | (b[0] << 16) | (b[1] << 8) | b[2];
}

static uint32_t modulate(uint32_t t, const float c[4])
{
    float f[4];
    f[0] = (float)((t >> 16) & 0xFF) / 255.0f * c[0];
    f[1] = (float)((t >> 8) & 0xFF) / 255.0f * c[1];
    f[2] = (float)(t & 0xFF) / 255.0f * c[2];
    f[3] = (float)(t >> 24) / 255.0f * c[3];
    return pack_color(f);
}

/* Bytes one texel of a (non-DXT) format takes, for cube-face strides. */
static uint32_t tex_texel_bytes(uint32_t fmt)
{
    switch (fmt) {
    case 0x00: case 0x01: case 0x0B: case 0x13: case 0x19: case 0x1F:
        return 1;
    case 0x02: case 0x03: case 0x04: case 0x05: case 0x10: case 0x11:
    case 0x1C: case 0x1D:
        return 2;
    default:
        return 4;
    }
}

/* Bytes between cube faces: one face with all its mip levels, rounded up to
 * the NV2A's 128-byte face alignment (xemu texture.c). */
static uint32_t tex_face_stride(const Texture *t)
{
    uint32_t w = t->width, h = t->height, lv, total = 0;
    uint32_t block = d3d8_format_dxt_block_bytes(t->color);
    uint32_t levels = t->levels ? t->levels : 1;

    if (!tex_size_from_format(t->color))
        return (t->pitch * t->height + 127u) & ~127u;
    for (lv = 0; lv < levels; lv++) {
        uint32_t lw = (w >> lv) ? (w >> lv) : 1, lh = (h >> lv) ? (h >> lv) : 1;
        total += block ? ((lw + 3) / 4) * ((lh + 3) / 4) * block
                       : lw * lh * tex_texel_bytes(t->color);
    }
    return (total + 127u) & ~127u;
}

/* One texel at normalised (swizzled/DXT) or texel (linear) coordinates, as
 * floats. An unusable stage reads white, so a missing texture multiplies
 * through instead of blacking the pixel out. */
static void rc_tent(const Texture *t, uint32_t face, float u, float v,
                    float out[4])
{
    uint32_t texel;
    float fu = u - 0.5f, fv = v - 0.5f, wu, wv, c[4][4];
    int32_t iu = (int32_t)floorf(fu), iv = (int32_t)floorf(fv), k, j;

    wu = fu - (float)iu;
    wv = fv - (float)iv;
    for (k = 0; k < 4; k++) {
        if (sample_tex(t, face, (uint32_t)(iu + (k & 1)),
                       (uint32_t)(iv + (k >> 1)), &texel))
            nv2a_rc_unpack(texel, c[k]);
        else
            c[k][0] = c[k][1] = c[k][2] = c[k][3] = 1.0f;
    }
    for (j = 0; j < 4; j++)
        out[j] = (c[0][j] * (1.0f - wu) + c[1][j] * wu) * (1.0f - wv)
               + (c[2][j] * (1.0f - wu) + c[3][j] * wu) * wv;
}

/* `g`, when not NULL, is this pixel's gradient of (u, v): du/dx, dv/dx, du/dy,
 * dv/dy, in the units u and v are given in. RECOMP_TEX_ANISO uses it. */
static void rc_texel(const Texture *t, uint32_t face, float u, float v,
                     const float *g, float out[4])
{
    uint32_t texel, mag = (t->filter >> 24) & 0xF, min = (t->filter >> 16) & 0xFF;
    int bilinear, aniso;
    float gs[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    tex_filter_config(&bilinear, &aniso);
    if (tex_size_from_format(t->color)) {
        u *= (float)t->width;
        v *= (float)t->height;
        if (g) {
            gs[0] = g[0] * (float)t->width;  gs[1] = g[1] * (float)t->height;
            gs[2] = g[2] * (float)t->width;  gs[3] = g[3] * (float)t->height;
            g = gs;
        }
    }
    /* RECOMP_TEX_ANISO (per-title opt-in): bilinear taps along the footprint,
     * whatever filter the title asked for. */
    if (aniso && g) {
        float gx[2] = { g[0], g[1] }, gy[2] = { g[2], g[3] }, start[2], step[2];
        float sum[4] = {0.0f, 0.0f, 0.0f, 0.0f}, tap[4];
        uint32_t n = aniso_footprint(gx, gy, (uint32_t)aniso, start, step), i;
        int j;
        for (i = 0; i < n; i++) {
            rc_tent(t, face, u + start[0] + (float)i * step[0],
                    v + start[1] + (float)i * step[1], tap);
            for (j = 0; j < 4; j++)
                sum[j] += tap[j];
        }
        for (j = 0; j < 4; j++)
            out[j] = sum[j] / (float)n;
        return;
    }
    /* TENT (bilinear) when the title asks for it, magnifying or minifying:
     * a 64x32 sky gradient stretched over the screen is blocks with nearest
     * texels and a gradient with four. MAG 2 is tent; MIN 2 is tent at LOD 0
     * and 4/6 the tent mip modes. RECOMP_TEX_BILINEAR (per-title opt-in)
     * asks for it for every texture.
     * ponytail: level 0 only, no mip selection -- minified textures shimmer.
     * Add LOD from the screen-space derivative when that shows. */
    if (bilinear || mag == 2 || min == 2 || min == 4 || min == 6) {
        rc_tent(t, face, u, v, out);
        return;
    }
    if (sample_tex(t, face, (uint32_t)(int32_t)floorf(u),
                   (uint32_t)(int32_t)floorf(v), &texel))
        nv2a_rc_unpack(texel, out);
    else
        out[0] = out[1] = out[2] = out[3] = 1.0f;
}

/* What texture stage `st` contributes, by its SHADER_STAGE_PROGRAM mode
 * (xemu psh.c). Returns 0 when a clip-plane stage kills the pixel. */
static int rc_stage_fetch(int st, const float c[4], const float *cx,
                          const float *cy, float out[4])
{
    const Texture *t = &s_gpu.texs[st];
    uint32_t mode = (s_gpu.rc.stage_program >> (st * 5)) & 0x1F, j;
    float q = c[3] != 0.0f ? c[3] : 1.0f;

    switch (mode) {
    case 0:                                       /* NONE */
        out[0] = out[1] = out[2] = 0.0f; out[3] = 1.0f;
        return 1;
    case 1: case 2:                               /* PROJECT2D / 3D */
        if (cx && cy) {                           /* neighbours: the gradient */
            float qx = cx[3] != 0.0f ? cx[3] : 1.0f, qy = cy[3] != 0.0f ? cy[3] : 1.0f;
            float u = c[0] / q, v = c[1] / q;
            float g[4] = { cx[0] / qx - u, cx[1] / qx - v,
                           cy[0] / qy - u, cy[1] / qy - v };
            rc_texel(t, 0, u, v, g, out);
            return 1;
        }
        rc_texel(t, 0, c[0] / q, c[1] / q, NULL, out);
        return 1;
    case 3: {                                     /* CUBEMAP */
        float x = c[0], y = c[1], z = c[2];
        float ax = fabsf(x), ay = fabsf(y), az = fabsf(z), ma, sc, tc;
        uint32_t face;
        if (!t->cube) {
            rc_texel(t, 0, c[0], c[1], NULL, out);
            return 1;
        }
        if (ax >= ay && ax >= az) {
            face = x > 0 ? 0 : 1; ma = ax; sc = x > 0 ? -z : z; tc = -y;
        } else if (ay >= az) {
            face = y > 0 ? 2 : 3; ma = ay; sc = x; tc = y > 0 ? z : -z;
        } else {
            face = z > 0 ? 4 : 5; ma = az; sc = z > 0 ? x : -x; tc = -y;
        }
        if (ma == 0.0f)
            ma = 1.0f;
        rc_texel(t, face * tex_face_stride(t), (sc / ma + 1.0f) * 0.5f,
                 (tc / ma + 1.0f) * 0.5f, NULL, out);
        return 1;
    }
    case 4:                                       /* PASSTHRU */
        for (j = 0; j < 4; j++)
            out[j] = c[j] < 0.0f ? 0.0f : (c[j] > 1.0f ? 1.0f : c[j]);
        return 1;
    case 5:                                       /* CLIPPLANE */
        out[0] = out[1] = out[2] = out[3] = 0.0f;
        for (j = 0; j < 4; j++) {
            int ge = (s_gpu.clip_plane_mode >> (st * 4 + j)) & 1;
            if (ge ? c[j] >= 0.0f : c[j] < 0.0f)
                return 0;
        }
        return 1;
    default:
        /* ponytail: bump-env and dot-product modes read zero; they are water
         * and bump effects -- add them when a title's look depends on one. */
        out[0] = out[1] = out[2] = out[3] = 0.0f;
        return 1;
    }
}

/* The fixed-function fog unit, per vertex, from the program's oFog.x
 * (xemu vsh.c). Fog disabled reads as factor 1: no fog. */
static float fog_factor(float d)
{
    float f, px = s_gpu.fog_param[0], py = s_gpu.fog_param[1];
    if (!s_gpu.fog_enable)
        return 1.0f;
    switch (s_gpu.fog_mode) {
    case 0x800: case 0x802:                       /* EXP, EXP_ABS */
        f = px + exp2f(d * py * 16.0f) - 1.5f;
        break;
    case 0x801: case 0x803:                       /* EXP2, EXP2_ABS */
        f = px + exp2f(-d * d * py * py * 32.0f) - 1.5f;
        break;
    default:                                      /* LINEAR, LINEAR_ABS */
        f = px + d * py - 1.0f;
        break;
    }
    if (s_gpu.fog_mode == 0x802 || s_gpu.fog_mode == 0x803
        || s_gpu.fog_mode == 0x804)
        f = fabsf(f);
    if (f != f)
        f = 1.0f;
    return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}

static int alpha_test_pass(float a)
{
    int v = (int)(a * 255.0f + 0.5f), r = (int)(s_gpu.alpha_ref & 0xFF);
    switch (s_gpu.alpha_func) {
    case 0x200: return 0;                         /* NEVER    */
    case 0x201: return v <  r;                    /* LESS     */
    case 0x202: return v == r;                    /* EQUAL    */
    case 0x203: return v <= r;                    /* LEQUAL   */
    case 0x204: return v >  r;                    /* GREATER  */
    case 0x205: return v != r;                    /* NOTEQUAL */
    case 0x206: return v >= r;                    /* GEQUAL   */
    default:    return 1;                         /* ALWAYS   */
    }
}

/* Everything a triangle's pixels need, computed once per triangle, so the
 * pixel loop can run over any subset of rows on any thread. */
typedef struct {
    uint8_t *mem;
    uint32_t bpp;
    const Nv2aVshOutput *va, *vb, *vc;
    const float *a, *b, *c;
    float iw[3], uv[3][2], stc[3][4][4], vfog[3], fogc[4], inv_area;
    float dl[3][2];                  /* d(l0,l1,l2)/dx and /dy, for texel gradients */
    float *zb;
    int minx, maxx, miny, maxy, use_rc, textured;
} XfTri;

typedef struct { uint64_t depth_fail, pixels; uint32_t zpass; } XfCount;

/* Perspective-correct 1/w at the barycentrics (l0, l1, l2) moved one pixel
 * right (axis 0) or down (axis 1), and the matching barycentrics. */
static float xf_step_l(const XfTri *T, float l0, float l1, float l2, int axis,
                       float *m0, float *m1, float *m2)
{
    *m0 = l0 + T->dl[0][axis];
    *m1 = l1 + T->dl[1][axis];
    *m2 = l2 + T->dl[2][axis];
    return *m0 * T->iw[0] + *m1 * T->iw[1] + *m2 * T->iw[2];
}

/* Texture coordinate of stage `st` one pixel over, as the pixel loop makes it. */
static void xf_tc_step(const XfTri *T, int st, float l0, float l1, float l2,
                       int axis, float out[4])
{
    float m0, m1, m2, pw = xf_step_l(T, l0, l1, l2, axis, &m0, &m1, &m2);
    int j;

    for (j = 0; j < 4; j++)
        out[j] = (m0 * T->stc[0][st][j] + m1 * T->stc[1][st][j]
                + m2 * T->stc[2][st][j]) / pw;
}

/* The same for the fixed-function uv. */
static void xf_uv_step(const XfTri *T, float l0, float l1, float l2, int axis,
                       float *u, float *v)
{
    float m0, m1, m2, pw = xf_step_l(T, l0, l1, l2, axis, &m0, &m1, &m2);

    *u = (m0 * T->uv[0][0] + m1 * T->uv[1][0] + m2 * T->uv[2][0]) / pw;
    *v = (m0 * T->uv[0][1] + m1 * T->uv[1][1] + m2 * T->uv[2][1]) / pw;
}

/* Rows y0, y0+step, ... < maxy of triangle T. */
static void xf_rows(const XfTri *T, int y0, int step, XfCount *cnt)
{
    const float *a = T->a, *b = T->b, *c = T->c;
    const Nv2aVshOutput *va = T->va, *vb = T->vb, *vc = T->vc;
    int x, y, k, bilinear, aniso;

    tex_filter_config(&bilinear, &aniso);
    for (y = y0; y < T->maxy; y += step) {
        for (x = T->minx; x < T->maxx; x++) {
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            float w0 = (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
            float w1 = (c[0] - b[0]) * (py - b[1]) - (c[1] - b[1]) * (px - b[0]);
            float w2 = (a[0] - c[0]) * (py - c[1]) - (a[1] - c[1]) * (px - c[0]);
            float l0, l1, l2, z, col[4], pw;
            uint32_t argb;
            if (!((w0 >= 0 && w1 >= 0 && w2 >= 0)
               || (w0 <= 0 && w1 <= 0 && w2 <= 0)))
                continue;
            if (!window_clip_allows(x, y))
                continue;
            /* w1 is opposite a, w2 opposite b, w0 opposite c. */
            l0 = w1 * T->inv_area; l1 = w2 * T->inv_area; l2 = w0 * T->inv_area;
            z = l0 * a[2] + l1 * b[2] + l2 * c[2];
            {
                float *zp = T->zb ? &T->zb[(size_t)y * NV_ZBUF_W + x] : NULL;
                int shade = (s_gpu.color_mask & 0x01010101u) || s_gpu.alpha_test;
                /* Depth test, then shade, then alpha test, and only then the
                 * depth write: an alpha-tested texel that is cut away must
                 * not leave its depth behind (foliage, fences). */
                if (zp && s_gpu.depth_test && !depth_pass(z, *zp)) {
                    cnt->depth_fail++;
                    continue;
                }
                argb = 0;
                if (shade) {
                    for (k = 0; k < 4; k++)
                        col[k] = l0 * va->d0[k] + l1 * vb->d0[k] + l2 * vc->d0[k];
                    pw = l0 * T->iw[0] + l1 * T->iw[1] + l2 * T->iw[2];
                    if (T->use_rc) {
                        float d1[4], fog[4], t[4][4], out[4], tc[4];
                        int st, j, keep = 1;
                        for (k = 0; k < 4; k++)
                            d1[k] = l0 * va->d1[k] + l1 * vb->d1[k] + l2 * vc->d1[k];
                        fog[0] = T->fogc[0]; fog[1] = T->fogc[1]; fog[2] = T->fogc[2];
                        fog[3] = l0 * T->vfog[0] + l1 * T->vfog[1] + l2 * T->vfog[2];
                        for (st = 0; st < 4 && keep; st++) {
                            if (!((s_gpu.rc.stage_program >> (st * 5)) & 0x1F)) {
                                t[st][0] = t[st][1] = t[st][2] = 0.0f;
                                t[st][3] = 1.0f;
                                continue;
                            }
                            for (j = 0; j < 4; j++)
                                tc[j] = (l0 * T->stc[0][st][j] + l1 * T->stc[1][st][j]
                                       + l2 * T->stc[2][st][j]) / pw;
                            if (aniso) {
                                /* The same coordinate one pixel right and one
                                 * down: the difference is the gradient. */
                                float tcx[4], tcy[4];
                                xf_tc_step(T, st, l0, l1, l2, 0, tcx);
                                xf_tc_step(T, st, l0, l1, l2, 1, tcy);
                                keep = rc_stage_fetch(st, tc, tcx, tcy, t[st]);
                            } else {
                                keep = rc_stage_fetch(st, tc, NULL, NULL, t[st]);
                            }
                        }
                        if (!keep)
                            continue;
                        nv2a_rc_eval(&s_gpu.rc, col, d1, fog,
                                     (const float (*)[4])t, out);
                        if (s_gpu.alpha_test && !alpha_test_pass(out[3]))
                            continue;
                        argb = pack_color(out);
                    } else {
                        argb = pack_color(col);
                        if (T->textured) {
                            uint32_t texel;
                            float tu, tv;
                            tu = (l0 * T->uv[0][0] + l1 * T->uv[1][0] + l2 * T->uv[2][0]) / pw;
                            tv = (l0 * T->uv[0][1] + l1 * T->uv[1][1] + l2 * T->uv[2][1]) / pw;
                            if (bilinear) {
                                uint32_t acc[4] = {0, 0, 0, 0}, n = 1, i;
                                float tap0[2] = {0.0f, 0.0f}, dtap[2] = {0.0f, 0.0f};
                                if (aniso) {
                                    float ux, vx, uy, vy, gx[2], gy[2];
                                    xf_uv_step(T, l0, l1, l2, 0, &ux, &vx);
                                    xf_uv_step(T, l0, l1, l2, 1, &uy, &vy);
                                    gx[0] = ux - tu; gx[1] = vx - tv;
                                    gy[0] = uy - tu; gy[1] = vy - tv;
                                    n = aniso_footprint(gx, gy, (uint32_t)aniso, tap0, dtap);
                                }
                                for (i = 0; i < n; i++)
                                    if (!bilinear_accum(tu + tap0[0] + (float)i * dtap[0],
                                                        tv + tap0[1] + (float)i * dtap[1], acc))
                                        break;
                                if (i == n)
                                    argb = modulate(filter_result(acc, n), col);
                            } else if (sample_texture((uint32_t)(int32_t)floorf(tu),
                                                      (uint32_t)(int32_t)floorf(tv), &texel))
                                argb = modulate(texel, col);
                        }
                        if (s_gpu.alpha_test
                            && !alpha_test_pass((float)(argb >> 24) / 255.0f))
                            continue;
                    }
                }
                if (zp && s_gpu.depth_mask)
                    *zp = z;
                if (s_gpu.zpass_enable)
                    cnt->zpass++;
                if (!(s_gpu.color_mask & 0x01010101u))
                    continue;              /* colour writes off: depth only */
                cnt->pixels++;
            }
            put_pixel(T->mem, T->bpp, x, y, argb);
        }
    }
}

/* Worker threads for big triangles.
 *
 * The rasteriser is a software GPU, and a Burnout 3 frame is dominated by a
 * handful of full-screen passes -- composites, blurs, the menu backdrops --
 * each two triangles of 300,000 pixels through the register combiners. Those
 * split cleanly by row: every pixel reads only its own depth and colour, so
 * interleaved rows on N threads need no locking. Small triangles stay on the
 * executor thread, where waking workers would cost more than it saves.
 * RECOMP_RASTER_THREADS=<n> sets the count (1 = off); the default leaves a
 * few cores for the title and the host.
 * ponytail: s_gpu.pixels/pixel_max in put_pixel are unsynchronised stats and
 * may undercount; nothing depends on them. */
#define NV_RASTER_MAX_THREADS 16
#define NV_RASTER_MT_MIN_PIXELS 8192

/* Worker k owns the rows y with y % n == k, for every triangle of the run,
 * in submission order. Each pixel therefore sees its triangles in the order
 * the title drew them, whichever thread draws it. */
static void xf_rows_owned(const XfTri *tris, int ntris, int k, int n,
                          XfCount *cnt)
{
    int i;
    for (i = 0; i < ntris; i++) {
        int y0 = tris[i].miny + ((k - tris[i].miny) % n + n) % n;
        xf_rows(&tris[i], y0, n, cnt);
    }
}

/* Workers that actually drew in the most recent batch, and the configured
 * pool size. Diagnostics, and the only way a test can tell a pool that ran
 * from a pool that was merely created -- tests/nv2a_raster_posix_pool. */
static int s_raster_last_workers = 1;
int nv2a_raster_last_workers(void) { return s_raster_last_workers; }

#if defined(_WIN32)
static struct {
    int n;                                  /* threads incl. the caller */
    HANDLE start[NV_RASTER_MAX_THREADS], done;
    volatile LONG pending;
    const XfTri *tris;
    int ntris;
    XfCount cnt[NV_RASTER_MAX_THREADS];
} s_pool;

static DWORD WINAPI raster_worker(LPVOID arg)
{
    int k = (int)(intptr_t)arg;
    for (;;) {
        WaitForSingleObject(s_pool.start[k], INFINITE);
        memset(&s_pool.cnt[k], 0, sizeof s_pool.cnt[k]);
        xf_rows_owned(s_pool.tris, s_pool.ntris, k, s_pool.n, &s_pool.cnt[k]);
        if (InterlockedDecrement(&s_pool.pending) == 0)
            SetEvent(s_pool.done);
    }
    return 0;
}

static int raster_pool_size(void)
{
    static int init;
    if (!init) {
        const char *e = getenv("RECOMP_RASTER_THREADS");
        SYSTEM_INFO si;
        int n, k;
        init = 1;
        GetSystemInfo(&si);
        n = e ? atoi(e) : (int)si.dwNumberOfProcessors - 4;
        if (n < 1) n = 1;
        if (n > NV_RASTER_MAX_THREADS) n = NV_RASTER_MAX_THREADS;
        s_pool.n = n;
        if (n > 1) {
            s_pool.done = CreateEventA(NULL, FALSE, FALSE, NULL);
            for (k = 0; k < n - 1; k++) {
                s_pool.start[k] = CreateEventA(NULL, FALSE, FALSE, NULL);
                CloseHandle(CreateThread(NULL, 0, raster_worker,
                                         (LPVOID)(intptr_t)k, 0, NULL));
            }
        }
    }
    return s_pool.n;
}

static void xf_rows_parallel(const XfTri *T, int ntris, long px,
                             XfCount *total)
{
    int n = raster_pool_size(), k;

    if (n <= 1 || px < NV_RASTER_MT_MIN_PIXELS) {
        s_raster_last_workers = 1;
        for (k = 0; k < ntris; k++)
            xf_rows(&T[k], T[k].miny, 1, total);
        return;
    }
    s_pool.tris = T;
    s_pool.ntris = ntris;
    s_pool.pending = n - 1;
    for (k = 0; k < n - 1; k++)
        SetEvent(s_pool.start[k]);
    {
        XfCount mine = {0, 0, 0};
        xf_rows_owned(T, ntris, n - 1, n, &mine);
        WaitForSingleObject(s_pool.done, INFINITE);
        total->depth_fail += mine.depth_fail;
        total->pixels += mine.pixels;
        total->zpass += mine.zpass;
    }
    {
        int ran = 1;                          /* the caller always draws */
        for (k = 0; k < n - 1; k++) {
            if (s_pool.cnt[k].pixels) ran++;
            total->depth_fail += s_pool.cnt[k].depth_fail;
            total->pixels += s_pool.cnt[k].pixels;
            total->zpass += s_pool.cnt[k].zpass;
        }
        s_raster_last_workers = ran;
    }
}
#else
/* The same pool on pthreads. One mutex and two conditions rather than a
 * per-worker event: a generation counter, bumped under the lock, is what a
 * worker waits on, so a batch that starts and finishes before a worker reaches
 * its wait is still seen -- a plain signal there would be lost and the batch
 * would hang on the join. */
static struct {
    int n;                                  /* threads incl. the caller */
    pthread_mutex_t lock;
    pthread_cond_t start, done;
    unsigned long generation;
    int pending;
    const XfTri *tris;
    int ntris;
    XfCount cnt[NV_RASTER_MAX_THREADS];
} s_pool;

static void *raster_worker(void *arg)
{
    int k = (int)(intptr_t)arg;
    unsigned long seen = 0;
    for (;;) {
        pthread_mutex_lock(&s_pool.lock);
        while (s_pool.generation == seen)
            pthread_cond_wait(&s_pool.start, &s_pool.lock);
        seen = s_pool.generation;
        pthread_mutex_unlock(&s_pool.lock);

        memset(&s_pool.cnt[k], 0, sizeof s_pool.cnt[k]);
        xf_rows_owned(s_pool.tris, s_pool.ntris, k, s_pool.n, &s_pool.cnt[k]);

        pthread_mutex_lock(&s_pool.lock);
        if (--s_pool.pending == 0)
            pthread_cond_signal(&s_pool.done);
        pthread_mutex_unlock(&s_pool.lock);
    }
    return NULL;
}

static int raster_pool_size(void)
{
    static int init;
    if (!init) {
        const char *e = getenv("RECOMP_RASTER_THREADS");
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        int n, k;
        init = 1;
        /* Same policy as the Windows branch: leave a few cores for the title
         * and the host unless the variable says otherwise. */
        n = e ? atoi(e) : (int)(cpus > 0 ? cpus : 1) - 4;
        if (n < 1) n = 1;
        if (n > NV_RASTER_MAX_THREADS) n = NV_RASTER_MAX_THREADS;
        s_pool.n = n;
        if (n > 1) {
            pthread_mutex_init(&s_pool.lock, NULL);
            pthread_cond_init(&s_pool.start, NULL);
            pthread_cond_init(&s_pool.done, NULL);
            for (k = 0; k < n - 1; k++) {
                pthread_t t;
                if (pthread_create(&t, NULL, raster_worker,
                                   (void *)(intptr_t)k) != 0) {
                    /* Short pool rather than no drawing: the rows this worker
                     * would have owned must still be drawn by someone, so fall
                     * back to the size that did start. */
                    s_pool.n = k + 1;
                    break;
                }
                pthread_detach(t);
            }
        }
    }
    return s_pool.n;
}

static void xf_rows_parallel(const XfTri *T, int ntris, long px,
                             XfCount *total)
{
    int n = raster_pool_size(), k;

    if (n <= 1 || px < NV_RASTER_MT_MIN_PIXELS) {
        s_raster_last_workers = 1;
        for (k = 0; k < ntris; k++)
            xf_rows(&T[k], T[k].miny, 1, total);
        return;
    }

    pthread_mutex_lock(&s_pool.lock);
    s_pool.tris = T;
    s_pool.ntris = ntris;
    s_pool.pending = n - 1;
    s_pool.generation++;
    pthread_cond_broadcast(&s_pool.start);
    pthread_mutex_unlock(&s_pool.lock);

    {
        XfCount mine = {0, 0, 0};
        xf_rows_owned(T, ntris, n - 1, n, &mine);   /* the caller's share */
        pthread_mutex_lock(&s_pool.lock);
        while (s_pool.pending != 0)
            pthread_cond_wait(&s_pool.done, &s_pool.lock);
        pthread_mutex_unlock(&s_pool.lock);
        total->depth_fail += mine.depth_fail;
        total->pixels += mine.pixels;
        total->zpass += mine.zpass;
    }

    {
        int ran = 1;                          /* the caller always draws */
        for (k = 0; k < n - 1; k++) {
            if (s_pool.cnt[k].pixels) ran++;
            total->depth_fail += s_pool.cnt[k].depth_fail;
            total->pixels += s_pool.cnt[k].pixels;
            total->zpass += s_pool.cnt[k].zpass;
        }
        s_raster_last_workers = ran;
    }
}
#endif

int nv2a_raster_pool_size(void) { return raster_pool_size(); }

/* Triangles waiting for the end of their batch.
 *
 * A level is thousands of small triangles, each far below the size worth
 * waking the pool for, so they all drew on the executor thread while the
 * workers slept: Fallout: Brotherhood of Steel's first level ran at 5 fps
 * with the executor at 100% and every worker idle. Queuing a batch's
 * triangles and handing the whole run over at once costs one wake per batch.
 * GPU state cannot change inside a batch, so drawing later reads the same
 * state. The vertices are copied: near-plane clipping passes stack locals.
 * ponytail: a fixed-size queue flushed when full; 2048 covers a typical
 * batch, and a bigger one just splits into several runs. */
#define XF_QUEUE_MAX 2048
typedef struct { XfTri t; Nv2aVshOutput v[3]; } XfQueued;
static XfQueued *s_xfq;
static XfTri s_xfq_tris[XF_QUEUE_MAX];
static int s_xfq_n;
static long s_xfq_px;

static void xf_queue_flush(void)
{
    XfCount cnt = {0, 0, 0};
    int i;

    if (!s_xfq_n)
        return;
    for (i = 0; i < s_xfq_n; i++)
        s_xfq_tris[i] = s_xfq[i].t;
    xf_rows_parallel(s_xfq_tris, s_xfq_n, s_xfq_px, &cnt);
    s_gpu.xf_depth_fail += cnt.depth_fail;
    s_gpu.xf_pixels += cnt.pixels;
    s_gpu.zpass_count += cnt.zpass;
    s_xfq_n = 0;
    s_xfq_px = 0;
}

static void xf_queue_push(const XfTri *T)
{
    XfQueued *q;

    if (!s_xfq && !(s_xfq = (XfQueued *)malloc(XF_QUEUE_MAX * sizeof *s_xfq))) {
        XfCount cnt = {0, 0, 0};
        xf_rows_parallel(T, 1, 0, &cnt);
        return;
    }
    if (s_xfq_n == XF_QUEUE_MAX)
        xf_queue_flush();
    q = &s_xfq[s_xfq_n++];
    q->t = *T;
    q->v[0] = *T->va; q->v[1] = *T->vb; q->v[2] = *T->vc;
    q->t.va = &q->v[0]; q->t.vb = &q->v[1]; q->t.vc = &q->v[2];
    q->t.a = q->v[0].pos; q->t.b = q->v[1].pos; q->t.c = q->v[2].pos;
    s_xfq_px += (long)(T->maxx - T->minx) * (T->maxy - T->miny);
}

static void raster_xf_triangle(const Nv2aVshOutput *va, const Nv2aVshOutput *vb,
                               const Nv2aVshOutput *vc)
{
    XfTri T;
    XfCount cnt = {0, 0, 0};
    const Nv2aVshOutput *v[3];
    const float *a, *b, *c;
    float area, su = 1.0f, sv = 1.0f;
    int k;
    static int no_rc = -1;

    if (no_rc < 0)
        no_rc = getenv("RECOMP_NO_COMBINERS") != NULL;
    memset(&T, 0, sizeof T);
    T.mem = (uint8_t *)xbox_GetMemoryOffset();
    T.bpp = surface_bpp();
    T.textured = s_gpu.texs[0].valid && !s_xf_no_tex;
    T.use_rc = s_gpu.rc_seen && !no_rc;
    T.va = va; T.vb = vb; T.vc = vc;

    v[0] = va; v[1] = vb; v[2] = vc;
    a = va->pos; b = vb->pos; c = vc->pos;
    T.a = a; T.b = b; T.c = c;
    if (T.bpp != 4 && T.bpp != 2) {
        GPU_AUDIT(nv2a_gpu_audit_rejection(NV2A_AUDIT_INVALID_SURFACE_FORMAT));
        return;
    }
    if (a[3] <= 0.0f || b[3] <= 0.0f || c[3] <= 0.0f) {
        s_gpu.tris_behind++;
        return;
    }
    area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
    if (area == 0.0f || area != area) {
        s_gpu.xf_degenerate++;
        return;
    }
    if (software_cull_rejects(area)) {
        s_gpu.tris_culled++;
        return;
    }
    if (backend_draws() && s_xbackend && s_xbackend->draw) {
        Nv2aXVertex *o = xbackend_slot();
        if (o) {
            xbackend_from_xf(va, &o[0]);
            xbackend_from_xf(vb, &o[1]);
            xbackend_from_xf(vc, &o[2]);
            s_xcount += 3;
        }
        return;
    }
    if (backend_draws()) {                     /* a back end rasterises */
        Nv2aVertex *o = backend_slot();
        if (o) {
            backend_from_xf(va, &o[0]);
            backend_from_xf(vb, &o[1]);
            backend_from_xf(vc, &o[2]);
            s_bcount += 3;
        }
        return;
    }
    for (k = 0; k < 3; k++) {
        if (!s_gpu.xf_seeded)
            s_gpu.xf_min[k] = s_gpu.xf_max[k] = a[k];
        if (a[k] < s_gpu.xf_min[k]) s_gpu.xf_min[k] = a[k];
        if (a[k] > s_gpu.xf_max[k]) s_gpu.xf_max[k] = a[k];
    }
    s_gpu.xf_seeded = 1;
    if (!surface_begin_batch(T.mem)) {
        GPU_AUDIT(nv2a_gpu_audit_rejection(NV2A_AUDIT_SURFACE_REFUSED));
        return;
    }
    if (s_gpu.depth_test || s_gpu.depth_mask)
        T.zb = zbuf_current(1);
    if (tex_size_from_format(s_gpu.texs[0].color)) {
        su = (float)s_gpu.texs[0].width;
        sv = (float)s_gpu.texs[0].height;
    }
    for (k = 0; k < 3; k++) {
        T.iw[k] = 1.0f / v[k]->pos[3];
        T.uv[k][0] = v[k]->tex[0][0] * su * T.iw[k];
        T.uv[k][1] = v[k]->tex[0][1] * sv * T.iw[k];
    }
    if (T.use_rc) {
        int st, j;
        for (k = 0; k < 3; k++) {
            for (st = 0; st < 4; st++)
                for (j = 0; j < 4; j++)
                    T.stc[k][st][j] = v[k]->tex[st][j] * T.iw[k];
            T.vfog[k] = fog_factor(v[k]->fog[0]);
        }
        /* FOG_COLOR is R in bits 0-7, the reverse of a D3DCOLOR. */
        nv2a_rc_unpack(s_gpu.fog_color, T.fogc);
        { float r = T.fogc[2]; T.fogc[2] = T.fogc[0]; T.fogc[0] = r; }
    }

    T.minx = (int)floorf(fminf(a[0], fminf(b[0], c[0])));
    T.maxx = (int)ceilf (fmaxf(a[0], fmaxf(b[0], c[0])));
    T.miny = (int)floorf(fminf(a[1], fminf(b[1], c[1])));
    T.maxy = (int)ceilf (fmaxf(a[1], fmaxf(b[1], c[1])));
    if (T.minx < (int)s_gpu.clip_x) T.minx = (int)s_gpu.clip_x;
    if (T.miny < (int)s_gpu.clip_y) T.miny = (int)s_gpu.clip_y;
    if (T.maxx > (int)(s_gpu.clip_x + s_gpu.clip_w)) T.maxx = (int)(s_gpu.clip_x + s_gpu.clip_w);
    if (T.maxy > (int)(s_gpu.clip_y + s_gpu.clip_h)) T.maxy = (int)(s_gpu.clip_y + s_gpu.clip_h);
    if (T.maxx > NV_ZBUF_W) T.maxx = NV_ZBUF_W;
    if (T.maxy > NV_ZBUF_H) T.maxy = NV_ZBUF_H;
    if (T.minx >= T.maxx || T.miny >= T.maxy) {
        s_gpu.tris_skipped_offscreen++;
        s_gpu.xf_offscreen++;
        return;
    }
    s_gpu.xf_drawn++;
    T.inv_area = 1.0f / area;
    /* The edge functions are linear, so a barycentric moves by a constant per
     * pixel step. l0 = w1/area, l1 = w2/area, l2 = w0/area as in xf_rows. */
    T.dl[0][0] = -(c[1] - b[1]) * T.inv_area;  T.dl[0][1] = (c[0] - b[0]) * T.inv_area;
    T.dl[1][0] = -(a[1] - c[1]) * T.inv_area;  T.dl[1][1] = (a[0] - c[0]) * T.inv_area;
    T.dl[2][0] = -(b[1] - a[1]) * T.inv_area;  T.dl[2][1] = (b[0] - a[0]) * T.inv_area;

    xf_queue_push(&T);
    (void)cnt;
    s_gpu.tris_drawn++;
    note_drawn();
}


/* Near-plane clipping.
 *
 * A triangle with a vertex behind the eye (w <= 0) used to be dropped whole.
 * That is invisible for distant geometry and ruinous close up: in a chase
 * view the road under the camera is exactly the set of triangles that reach
 * behind it, so the bottom of the frame showed a hole -- a quarter of every
 * race frame's triangles went this way.
 *
 * Clipping has to happen in clip space, but the D3D epilogue has already
 * divided x, y and z by w and applied the viewport, leaving w alone. Each
 * vertex is taken to (x*w, y*w, z*w, w): screen = clip / w * scale + offset
 * makes that an affine image of clip space, so clipping and interpolating
 * there is exact without knowing the scale. That matters: the viewport is
 * the title's own business -- c[58]/c[59] for most, but SSX 3's programs
 * keep it elsewhere and c[58] reads 0, which turned every clipped triangle
 * into a point. Everything else the vertex carries -- colours, fog, texture
 * coordinates -- is linear in clip space and is interpolated directly.
 *
 * The polygon is clipped against w = NV_CLIP_W and then the near plane
 * z = 0 (Sutherland-Hodgman), divided back by w, and fanned. The legacy near
 * plane is screen z = c[59].z. RECOMP_PROGRAM_NEAR_ZERO=1 instead uses screen
 * z = 0 for programmable vertices. The "hud" mode does that for ordinary and
 * alpha-blended UI draws, but keeps zero-depth additive draws behind a small
 * positive plane. Fixed-function behavior is unchanged.
 * RECOMP_CLIP_NEAR_Z=0 clips at w only.
 * ponytail: near planes only; x/y/far fall to the rasteriser's bounds
 * check, which is correct, just slower for huge off-screen triangles. */
#define NV_CLIP_W 1e-3f

/* The selected near-plane offset, scaled like the vertices (declared
 * above, with the back-end helpers). */

static void xf_lerp(const Nv2aVshOutput *a, const Nv2aVshOutput *b, float t,
                    Nv2aVshOutput *out)
{
    const float *pa = (const float *)a, *pb = (const float *)b;
    float *po = (float *)out;
    size_t i, n = sizeof(Nv2aVshOutput) / sizeof(float);
    for (i = 0; i < n; i++)
        po[i] = pa[i] + (pb[i] - pa[i]) * t;
}

/* Signed distance of a vertex in (x*w, y*w, z*w, w) to clip plane `pl`:
 * 0 is w = NV_CLIP_W, 1 the near plane. */
static float xf_clip_dist(const Nv2aVshOutput *v, int pl)
{
    return pl == 0 ? v->pos[3] - NV_CLIP_W : v->pos[2] - s_xf_o[2] * v->pos[3];
}

/* Sutherland-Hodgman: clip polygon in[0..n) against plane pl into out. */
static int xf_clip_poly(const Nv2aVshOutput *in, int n, int pl,
                        Nv2aVshOutput *out)
{
    int i, m = 0;
    for (i = 0; i < n; i++) {
        const Nv2aVshOutput *p = &in[i], *q = &in[(i + 1) % n];
        float dp = xf_clip_dist(p, pl), dq = xf_clip_dist(q, pl);
        if (dp >= 0.0f)
            out[m++] = *p;
        if ((dp >= 0.0f) != (dq >= 0.0f)) {
            Nv2aVshOutput *v = &out[m++];
            xf_lerp(p, q, dp / (dp - dq), v);
            /* Exactly on the plane: at w in the 1e4s the lerp's rounding is
             * bigger than NV_CLIP_W, and a w <= 0 divides to inf/NaN. */
            if (pl == 0)
                v->pos[3] = NV_CLIP_W;
            else
                v->pos[2] = s_xf_o[2] * v->pos[3];
        }
    }
    return m;
}

/* RECOMP_CLIP_NEAR_Z=0 clips at w only. */
static int xf_near_clip_enabled(void)
{
    static int near_z = -1;

    if (near_z < 0) {
        const char *e = getenv("RECOMP_CLIP_NEAR_Z");
        near_z = !(e && e[0] == '0');
    }
    return near_z;
}

static void raster_xf_clipped(const Nv2aVshOutput *a, const Nv2aVshOutput *b,
                              const Nv2aVshOutput *c)
{
    const Nv2aVshOutput *in[3];
    Nv2aVshOutput p0[8], p1[8];
    int n = 3, i, j, pl, planes, inside = 1;

    planes = xf_near_clip_enabled() ? 2 : 1;
    in[0] = a; in[1] = b; in[2] = c;
    for (i = 0; i < 3; i++) {
        p0[i] = *in[i];
        for (j = 0; j < 3; j++)
            p0[i].pos[j] = in[i]->pos[j] * in[i]->pos[3];
        for (pl = 0; pl < planes; pl++) {
            float d = xf_clip_dist(&p0[i], pl);
            if (d != d || d - d != 0.0f) {
                GPU_AUDIT(nv2a_gpu_audit_rejection(NV2A_AUDIT_NONFINITE_CLIP));
                return;                       /* not finite: no position at all */
            }
            if (d < 0.0f)
                inside = 0;
        }
    }
    if (inside) {
        raster_xf_triangle(a, b, c);
        return;
    }
    n = xf_clip_poly(p0, n, 0, p1);
    if (planes > 1 && n)
        n = xf_clip_poly(p1, n, 1, p0);
    else
        memcpy(p0, p1, sizeof p1);
    if (n < 3) {
        s_gpu.tris_behind++;                  /* wholly clipped away */
        return;
    }
    /* Back to screen space: divide by the (now positive) w. */
    for (i = 0; i < n; i++)
        for (j = 0; j < 3; j++)
            p0[i].pos[j] /= p0[i].pos[3];
    for (i = 1; i + 1 < n; i++)
        raster_xf_triangle(&p0[0], &p0[i], &p0[i + 1]);
}

/* About 7 MB, so allocated by the first batch that transforms rather than
 * carried in every build that never turns the executor on. */
static Nv2aVshOutput *s_xf;
static int s_trace_route, s_xf_trace_valid;

/* Does this batch run the title's vertex program? RECOMP_NO_VSH turns the
 * interpreter off (the batch then falls to the screen-space heuristics). */
static int batch_uses_program(void)
{
    static int no_vsh = -1;

    if (no_vsh < 0)
        no_vsh = getenv("RECOMP_NO_VSH") != NULL;
    return (s_gpu.xf_mode & 3) == 2 && !no_vsh;
}

static int transform_vertex(uint32_t index, Nv2aVshOutput *out)
{
    float in[NV2A_VSH_INPUTS][4];
    uint32_t a;

    if (!batch_uses_program())
        return ffp_vertex(index, out);
    for (a = 0; a < NV2A_VSH_INPUTS; a++) {
        /* An attribute with no array (size 0) reads its current value, the
         * one the SET_VERTEX_DATA* methods left -- as the hardware does --
         * not a fixed 0,0,0,1. SSX 3's sprite program passes its 4x4
         * transforms in v8..v15 this way, set per batch with
         * SET_VERTEX_DATA4F; reading 0,0,0,1 there sent every vertex of
         * its front end to the viewport offset. imm_attr starts at 0,0,0,1,
         * so an attribute nobody set still reads the old default. */
        if (!s_gpu.attr[a].size && a < NV_VERTEX_ATTRS)
            memcpy(in[a], s_gpu.imm_attr[a], sizeof in[a]);
        else
            fetch_attr(&s_gpu.attr[a], index, in[a]);   /* absent: 0,0,0,1 */
    }
    if (!nv2a_vsh_run((const float (*)[4])in, out))
        return 0;
    /* oPos.w == 0 comes from a program that never divided by w: x, y and z
     * are already surface units. The hardware draws such a vertex (xemu
     * clamps w away from zero, in front of the eye), but raster_xf_clipped
     * would count it behind the eye. w = 1 draws it at the same place and
     * keeps 1/w finite. -0 stays behind the eye and is clipped, as on xemu. */
    if (out->pos[3] == 0.0f && !signbit(out->pos[3]))
        out->pos[3] = 1.0f;
    /* The program's viewport is in logical pixels; the surface may be larger
     * (anti-aliasing). */
    out->pos[0] *= s_gpu.aa_sx;
    out->pos[1] *= s_gpu.aa_sy;
    return 1;
}

static int additive_blend(void)
{
    return s_gpu.blend_enable && s_gpu.blend_dfactor == 1
        && s_gpu.blend_sfactor != 0;
}

static void xf_set_viewport(void)
{
    const float *of = nv2a_vsh_constant(59);

    s_xf_o[0] = of[0] * s_gpu.aa_sx;
    s_xf_o[1] = of[1] * s_gpu.aa_sy;
    s_xf_o[2] = of[2];
    if (batch_uses_program()) {
        if (s_gpu.program_near_mode == NV_PROGRAM_NEAR_ZERO)
            s_xf_o[2] = 0.0f;
        else if (s_gpu.program_near_mode == NV_PROGRAM_NEAR_HUD)
            s_xf_o[2] = additive_blend()
                ? (of[2] > 1e-6f ? of[2] : 1e-6f)
                : 0.0f;
    }
}

/* Vertex programs on the GPU (nv2a_backend_ext.h, draw_vsh). With a back end
 * that offers it, a program batch goes over untransformed: the program, the
 * constants, the vertex streams and a triangle list built as the switch in
 * raster_batch_program builds it. Each stream's span over the batch's index
 * range goes as the title's own bytes when fetch_attr's reading has an exact
 * twin on the GPU; otherwise each distinct vertex's inputs are fetched here,
 * exactly as transform_vertex fetches them. Programs that write their own
 * constants stay on the CPU. Adapted from Blood Wake's carried executor
 * (bloodwake-recomp e631edd, MIT).
 *
 * RECOMP_GPU_VSH=0 keeps every program on the CPU. RECOMP_GPU_VSH_RAW=0
 * always gathers floats. RECOMP_GPU_VSH_VERIFY=<n>: every n-th GPU batch,
 * read back what the shader produced per vertex and compare it with the
 * interpreter and the executor's steps after it (slow; a test aid). */
#define XVS_CACHE 65536u
static float *s_xvs_in;
static size_t s_xvs_in_cap;                 /* floats */
static uint32_t *s_xvs_map, *s_xvs_tri, *s_xvs_uidx;
/* Per index: the batch that last used it and the vertex it became. Side by
 * side, one cache miss a lookup instead of two. */
static struct { uint32_t stamp, slot; } s_xvs_ent[XVS_CACHE];
static uint32_t s_xvs_batch;
static uint64_t s_xvs_raw, s_xvs_gathered, s_xvs_cpu;

static int switch_default_on(const char *name)
{
    const char *e = getenv(name);
    return !(e && e[0] == '0');
}

static int gpu_vsh_on(void)
{
    static int on = -1;
    if (on < 0)
        on = switch_default_on("RECOMP_GPU_VSH");
    return on;
}

/* The conversion for attribute `at` and the bytes one element spans as the
 * back end reads it (a 3-component byte or short format reads 4); 0 if
 * fetch_attr's reading has no exact twin there. */
static uint8_t xvs_conv(const VertexAttr *at, uint32_t *fbytes)
{
    uint32_t s = at->size;

    if (s < 1 || s > 4)
        return 0;
    switch (at->type) {
    case 2: *fbytes = 4u * s;                return (uint8_t)(NV2A_XVS_FLOAT << 4 | s);
    case 0: *fbytes = 4;                     return (uint8_t)(NV2A_XVS_COLOR << 4 | 4);
    case 4: *fbytes = s == 3 ? 4u : s;       return (uint8_t)(NV2A_XVS_UBYTE << 4 | s);
    case 5: *fbytes = s == 3 ? 8u : 2u * s;  return (uint8_t)(NV2A_XVS_SHORT << 4 | s);
    case 1: *fbytes = s == 3 ? 8u : 2u * s;  return (uint8_t)(NV2A_XVS_SHORT_NORM << 4 | s);
    case 6: if (s != 1) return 0;
            *fbytes = 4;                     return (uint8_t)(NV2A_XVS_CMP << 4 | 1);
    default: return 0;                       /* the rest: gathered */
    }
}

/* Fill vb's streams for the n indices in s_gpu.idx and the inputs in mask.
 * Returns 1 with *first (the lowest index) and *count (the span's vertices). */
static int xvs_streams(Nv2aXVsBatch *vb, uint32_t n, uint32_t mask,
                       uint32_t *first, uint32_t *count)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t lo = 0xFFFFFFFFu, hi = 0, i, a, s, k = 0, ns = 0;
    uint32_t sbase[NV2A_XVS_MAX_STREAMS], send[NV2A_XVS_MAX_STREAMS];
    uint32_t sstride[NV2A_XVS_MAX_STREAMS], aoff[16];
    uint64_t total = 0;
    static int raw_on = -1;

    if (raw_on < 0)
        raw_on = switch_default_on("RECOMP_GPU_VSH_RAW");
    if (!raw_on || !s_xbackend->vsh_raw_ok || !s_xbackend->vsh_raw_ok() || !n)
        return 0;
    for (i = 0; i < n; i++) {
        uint32_t v = s_gpu.idx[i];
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    /* A sparse range would copy more than the gather converts. */
    if (hi - lo >= NV_MAX_INDICES || hi - lo + 1 > 2u * n + 64u)
        return 0;
    for (a = 0; a < NV2A_VSH_INPUTS; a++) {
        const VertexAttr *at = &s_gpu.attr[a];
        uint32_t fb = 0;
        uint8_t conv;

        if (!(mask & (1u << a)))
            continue;
        if (!at->size) {                     /* no array: the current value */
            if (ns == NV2A_XVS_MAX_STREAMS)
                return 0;
            vb->streams[ns].data = s_gpu.imm_attr[a];
            vb->streams[ns].bytes = 16;
            vb->streams[ns].stride = 0;
            vb->in[k].stream = (uint8_t)ns;
            vb->in[k].conv = (uint8_t)(NV2A_XVS_CONST << 4 | 4);
            vb->in[k].offset = 0;
            aoff[k] = 0;
            sbase[ns] = send[ns] = 0;
            sstride[ns] = 0;
            ns++;
            k++;
            continue;
        }
        if (!at->stride || (at->stride & 3u) || at->stride > 2048u || (at->offset & 3u))
            return 0;
        if (!s_gpu.inline_active && !at->offset)
            return 0;                        /* fetch_attr reads 0,0,0,1 there */
        if (!(conv = xvs_conv(at, &fb)))
            return 0;
        /* Interleaved attributes share a stream: one span, one copy. */
        for (s = 0; s < ns; s++) {
            uint32_t b0, e0;
            if (sstride[s] != at->stride)
                continue;
            b0 = at->offset < sbase[s] ? at->offset : sbase[s];
            e0 = at->offset + fb > send[s] ? at->offset + fb : send[s];
            if (e0 - b0 <= at->stride) {
                sbase[s] = b0;
                send[s] = e0;
                break;
            }
        }
        if (s == ns) {
            if (ns == NV2A_XVS_MAX_STREAMS)
                return 0;
            sbase[ns] = at->offset;
            send[ns] = at->offset + fb;
            sstride[ns] = at->stride;
            ns++;
        }
        vb->in[k].stream = (uint8_t)s;
        vb->in[k].conv = conv;
        aoff[k] = at->offset;
        k++;
    }
    if (!k)
        return 0;
    for (i = 0; i < k; i++)
        if (sstride[vb->in[i].stream])
            vb->in[i].offset = (uint16_t)(aoff[i] - sbase[vb->in[i].stream]);
    for (s = 0; s < ns; s++) {
        uint64_t at, bytes;
        if (!sstride[s])
            continue;
        at = (uint64_t)sbase[s] + (uint64_t)lo * sstride[s];
        bytes = (uint64_t)(hi - lo) * sstride[s] + (send[s] - sbase[s]);
        if (s_gpu.inline_active) {
            if (at + bytes > (uint64_t)s_gpu.inline_count * 4u)
                return 0;
            vb->streams[s].data = (const uint8_t *)s_gpu.inline_buf + at;
        } else {
            if (!guest_span_ok(at, (uint32_t)bytes))
                return 0;
            vb->streams[s].data = mem + at;
        }
        vb->streams[s].bytes = (uint32_t)bytes;
        vb->streams[s].stride = sstride[s];
        total += bytes;
    }
    if (total > (8u << 20))
        return 0;
    vb->nstreams = ns;
    *first = lo;
    *count = hi - lo + 1;
    return 1;
}

static uint32_t popcount32(uint32_t v)
{
    uint32_t c = 0;
    for (; v; v &= v - 1)
        c++;
    return c;
}

static int xvs_close(float a, float b, float abs_tol, float rel_tol)
{
    float d = fabsf(a - b), m = fmaxf(fabsf(a), fabsf(b));
    if (a == b || (a != a && b != b))
        return 1;
    if (isinf(a) || isinf(b))
        return 0;
    return d <= abs_tol + rel_tol * m;
}

static int transform_vertex(uint32_t index, Nv2aVshOutput *out);

static unsigned s_vsh_verify_skips, s_vsh_verify_skip_reports;

static void vsh_verify_skip(const char *reason, uint32_t nv, uint32_t mask)
{
    if (s_vsh_verify_skips != UINT32_MAX)
        ++s_vsh_verify_skips;
    if (s_vsh_verify_skip_reports < 16) {
        ++s_vsh_verify_skip_reports;
        fprintf(stderr, "[VSH-VERIFY] skipped batch: %s (vertices=%u inputs=%08X)%s\n",
                reason, nv, mask, s_vsh_verify_skip_reports == 16
                ? " (further skip reports suppressed)" : "");
    }
}

/* RECOMP_GPU_VSH_VERIFY: the shader's outputs against the interpreter. The
 * tolerances allow float rounding: positions 0.01 px plus 1e-4 relative, the
 * rest 1e-3. A vertex whose inputs are not finite or are denormal is counted
 * apart: the GPU flushes denormals and the interpreter does not. */
static void gpu_vsh_verify(uint32_t nv, uint32_t mask, uint32_t nin)
{
    static int every = -1;
    static Nv2aXVsOut *g;
    static unsigned batches, checked, bad_batches, shown;
    static unsigned long long verts, bad_verts, odd_verts;
    uint32_t l;
    int bad = 0;
    /* Debug: RECOMP_GPU_VSH_VERIFY_FILE=<path> verifies every batch while
     * that file exists (polled every 512 batches) and reports vertices whose
     * GPU position or clip distances are not finite, with their inputs. */
    static const char *vfile;
    static int vfile_on;
    static unsigned vpoll, nf_shown;

    if (every < 0) {
        const char *e = getenv("RECOMP_GPU_VSH_VERIFY");
        every = e ? atoi(e) : 0;
        vfile = getenv("RECOMP_GPU_VSH_VERIFY_FILE");
        if (vfile && every <= 0)
            every = 1;
    }
    if (vfile) {
        if ((vpoll++ & 511u) == 0) {
            FILE *t = fopen(vfile, "rb");
            int on = t != NULL;
            if (t) fclose(t);
            if (on != vfile_on)
                fprintf(stderr, "[VSH-VERIFY] %s\n", on ? "on" : "off");
            vfile_on = on;
        }
        if (!vfile_on)
            return;
    }
    if (every <= 0 || ++batches % (unsigned)every)
        return;
    if (!s_xbackend || !s_xbackend->vsh_readback) {
        vsh_verify_skip("backend has no verification readback", nv, mask);
        return;
    }
    if (!g && !(g = (Nv2aXVsOut *)malloc(NV_MAX_INDICES * sizeof *g))) {
        vsh_verify_skip("cannot allocate verification buffer", nv, mask);
        return;
    }
    if (!s_xbackend->vsh_readback(g, nv)) {
        vsh_verify_skip("backend verification readback failed", nv, mask);
        return;
    }
    for (l = 0; l < nv; l++) {
        Nv2aVshOutput c;
        const Nv2aXVsOut *o = &g[l];
        const char *what = NULL;
        uint32_t a, odd = 0;
        float cd0, cd1;
        int k, j;

        for (a = 0; a < NV2A_VSH_INPUTS; a++) {
            float in[4];
            if (!(mask & (1u << a)))
                continue;
            if (!s_gpu.attr[a].size)
                memcpy(in, s_gpu.imm_attr[a], sizeof in);
            else
                fetch_attr(&s_gpu.attr[a], s_xvs_uidx[l], in);
            for (k = 0; k < 4; k++)
                if (!isfinite(in[k]) || (in[k] != 0.0f && fabsf(in[k]) < 1.17549435e-38f))
                    odd = 1;
        }
        if (!transform_vertex(s_xvs_uidx[l], &c)) {
            vsh_verify_skip("CPU interpreter could not transform a vertex", nv, mask);
            return;
        }
        verts++;
        if (vfile && nf_shown < 200 &&
            (!isfinite(o->pos[0]) || !isfinite(o->pos[1]) || !isfinite(o->pos[2]) ||
             !isfinite(o->pos[3]) || !isfinite(o->clip[0]) || !isfinite(o->clip[1]))) {
            uint32_t pn = 0;
            const uint32_t (*pw)[4] = nv2a_vsh_program(&pn);
            nf_shown++;
            fprintf(stderr, "[VSH-NF] batch %u prog n%u last %08X%08X vertex %u (index %u) odd %u:"
                    " gpu pos %g %g %g %g clip %g %g, cpu pos %g %g %g %g\n",
                    s_gpu.batches_program, pn, pw && pn ? pw[pn - 1][1] : 0u,
                    pw && pn ? pw[pn - 1][2] : 0u, l, s_xvs_uidx[l], odd,
                    o->pos[0], o->pos[1], o->pos[2], o->pos[3], o->clip[0], o->clip[1],
                    c.pos[0], c.pos[1], c.pos[2], c.pos[3]);
            for (a = 0; a < NV2A_VSH_INPUTS; a++) {
                float in[4];
                if (!(mask & (1u << a)))
                    continue;
                if (!s_gpu.attr[a].size)
                    memcpy(in, s_gpu.imm_attr[a], sizeof in);
                else
                    fetch_attr(&s_gpu.attr[a], s_xvs_uidx[l], in);
                fprintf(stderr, "[VSH-NF]   v%u %s %g %g %g %g\n", a,
                        s_gpu.attr[a].size ? "attr" : "imm", in[0], in[1], in[2], in[3]);
            }
        }
        if (odd) {
            odd_verts++;
            continue;
        }
        cd0 = c.pos[3] - NV_CLIP_W;
        cd1 = (c.pos[2] - s_xf_o[2]) * c.pos[3];
        if (!xvs_close(o->pos[3], c.pos[3], 1e-6f, 1e-5f)) what = "w";
        else if (c.pos[3] > NV_CLIP_W && (!xvs_close(o->pos[0], c.pos[0], 0.01f, 1e-4f)
                                          || !xvs_close(o->pos[1], c.pos[1], 0.01f, 1e-4f)))
            what = "xy";
        else if (c.pos[3] > NV_CLIP_W && !xvs_close(o->pos[2], c.pos[2], 1.0f, 1e-4f))
            what = "z";
        else if (!xvs_close(o->fog, fog_factor(c.fog[0]), 1e-3f, 1e-3f)) what = "fog";
        else if (!xvs_close(o->clip[0], cd0, 1e-4f, 1e-4f)) what = "clip w";
        else if (xf_near_clip_enabled() && !xvs_close(o->clip[1], cd1, 1e-2f, 1e-3f))
            what = "clip near";
        for (k = 0; k < 4 && !what; k++) {
            if (!xvs_close(o->d0[k], c.d0[k], 1e-3f, 1e-3f)) what = "d0";
            else if (!xvs_close(o->d1[k], c.d1[k], 1e-3f, 1e-3f)) what = "d1";
            for (j = 0; j < 4 && !what; j++)
                if (!xvs_close(o->tc[k][j], c.tex[k][j], 1e-3f, 1e-3f)) what = "tex";
        }
        if (!what)
            continue;
        bad_verts++;
        bad = 1;
        if (shown++ < 16)
            fprintf(stderr, "[VSH-VERIFY] batch %u vertex %u (index %u) differs in %s:"
                    " gpu pos %g %g %g %g, cpu pos %g %g %g %g\n",
                    s_gpu.batches_program, l, s_xvs_uidx[l], what,
                    o->pos[0], o->pos[1], o->pos[2], o->pos[3],
                    c.pos[0], c.pos[1], c.pos[2], c.pos[3]);
    }
    (void)nin;
    checked++;
    bad_batches += bad;
    if (checked % 100 == 0 || checked <= 3)
        fprintf(stderr, "[VSH-VERIFY] %u batches checked, %u differ; %llu vertices, %llu differ,"
                        " %llu skipped (odd inputs)\n",
                checked, bad_batches, verts, bad_verts, odd_verts);
}

#if defined(NV2A_DIAGNOSTIC_TESTING)
void nv2a_test_verify_batch(void) { gpu_vsh_verify(0, 0, 0); }
unsigned nv2a_test_verify_skips(void) { return s_vsh_verify_skips; }
unsigned nv2a_test_verify_reports(void) { return s_vsh_verify_skip_reports; }
#endif

/* A batch xvs_streams turns down -- indices spread over a wide range
 * (copying the span would move more than the batch uses), or a stride or
 * offset the input layout cannot take -- is repacked instead of gathered:
 * each vertex the batch uses is copied once, each attribute's bytes as the
 * title wrote them, into one stream laid out on 4-byte boundaries, and the
 * back end converts them exactly as it does a raw stream. Gathering read
 * every attribute through fetch_attr and wrote four floats for it; on an
 * i5-8250U a third of Halo 2's program batches went that way and fetch_attr
 * alone took 12% of the GPU thread (profiled on a test laptop, 2026-11-22).
 * Fills s_xvs_map and s_xvs_uidx; 0 (gather instead) when an input has no
 * twin in the back end's formats or a vertex reads outside guest memory.
 * RECOMP_GPU_VSH_PACK=0 gathers as before. */
static uint8_t *s_xvc_buf;
static size_t s_xvc_cap;
static uint64_t s_xvs_packed;

#if defined(__GNUC__) || defined(__clang__)
#define XVC_PREFETCH(p) __builtin_prefetch(p)
#else
#define XVC_PREFETCH(p) ((void)(p))
#endif
#define XVC_SLACK 16u                        /* bytes a copy may run over, source and destination */

/* Copy nv vertices (s_xvs_uidx) of k attributes into s_xvc_buf a vertex at a
 * time, attributes that lie side by side in both as one piece. Limits are
 * checked once, for the lowest and the highest index. Each piece is copied in
 * 16-byte steps that may run over its end: what they spoil (padding, the next
 * piece, the next vertex) is written after them. 0: a vertex reads outside its
 * memory or too near its end; the caller copies, and checks, one by one. */
static int xvs_pack_rows(const uint32_t *src_off, const uint32_t *src_stride, const uint32_t *fbs,
                         const uint32_t *doff, const uint8_t *is_const, uint32_t k, uint32_t nv,
                         uint32_t cstride)
{
    struct { const uint8_t *src; uint32_t stride, doff, bytes, fetch; } op[16];
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t nop = 0, i, j, p, lo = 0xFFFFFFFFu, hi = 0;
    uint8_t *dst = s_xvc_buf;

    for (i = 0; i < nv; i++) {
        uint32_t v = s_xvs_uidx[i];
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    for (j = 0; j < k; j++) {
        uint64_t a0, a1;

        if (is_const[j])
            continue;
        a0 = (uint64_t)src_off[j] + (uint64_t)lo * src_stride[j];
        a1 = (uint64_t)src_off[j] + (uint64_t)hi * src_stride[j] + fbs[j] + XVC_SLACK;
        if (s_gpu.inline_active) {
            if (a1 > (uint64_t)s_gpu.inline_count * 4u)
                return 0;
        } else if (!(a1 <= (uint64_t)XBOX_CONTIG_SIZE
                     || (a0 >= XBOX_CONTIG_BASE
                         && a1 <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE))) {
            return 0;
        }
        if (nop && op[nop - 1].stride == src_stride[j]) {
            const uint8_t *s = (s_gpu.inline_active ? (const uint8_t *)s_gpu.inline_buf : mem) + src_off[j];
            if (s == op[nop - 1].src + (doff[j] - op[nop - 1].doff)) {
                op[nop - 1].bytes = doff[j] - op[nop - 1].doff + fbs[j];
                continue;
            }
        }
        op[nop].src = (s_gpu.inline_active ? (const uint8_t *)s_gpu.inline_buf : mem) + src_off[j];
        op[nop].stride = src_stride[j];
        op[nop].doff = doff[j];
        op[nop].bytes = fbs[j];
        op[nop].fetch = 1;
        for (p = 0; p < nop; p++)            /* the same vertex, already on its way */
            if (op[p].fetch && op[p].stride == src_stride[j]
                && (uintptr_t)op[p].src / 64 == (uintptr_t)op[nop].src / 64)
                op[nop].fetch = 0;
        nop++;
    }
    for (i = 0; i < nv; i++, dst += cstride) {
        uint32_t v = s_xvs_uidx[i];
        uint32_t ahead = i + 6 < nv ? s_xvs_uidx[i + 6] : v;

        for (j = 0; j < nop; j++) {
            const uint8_t *s = op[j].src + (size_t)v * op[j].stride;
            uint8_t *d = dst + op[j].doff;

            if (op[j].fetch)
                XVC_PREFETCH(op[j].src + (size_t)ahead * op[j].stride);
            memcpy(d, s, 16);
            for (p = 16; p < op[j].bytes; p += 16)
                memcpy(d + p, s + p, 16);
        }
    }
    return 1;
}

static int xvs_pack(Nv2aXVsBatch *vb, uint32_t n, uint32_t mask, uint32_t *count)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t a, k = 0, ns = 0, i, j, nv = 0, cstride = 0, nvar = 0;
    uint32_t src_off[16], src_stride[16], fbs[16], doff[16];
    uint8_t is_const[16];
    static int pack_on = -1, rows_on = -1;

    if (pack_on < 0)
        pack_on = switch_default_on("RECOMP_GPU_VSH_PACK");
    if (rows_on < 0)
        rows_on = switch_default_on("RECOMP_GPU_VSH_ROWS");
    if (!pack_on || !n || !s_xbackend->vsh_raw_ok || !s_xbackend->vsh_raw_ok())
        return 0;
    memset(vb, 0, sizeof *vb);
    for (a = 0; a < NV2A_VSH_INPUTS; a++)
        if ((mask & (1u << a)) && s_gpu.attr[a].size)
            nvar++;
    ns = nvar ? 1 : 0;                       /* stream 0: the packed vertices */
    for (a = 0; a < NV2A_VSH_INPUTS; a++) {
        const VertexAttr *at = &s_gpu.attr[a];
        uint32_t fb = 0;
        uint8_t conv;

        if (!(mask & (1u << a)))
            continue;
        if (k >= 16)
            return 0;
        if (!at->size) {                     /* no array: the current value */
            if (ns == NV2A_XVS_MAX_STREAMS)
                return 0;
            vb->streams[ns].data = s_gpu.imm_attr[a];
            vb->streams[ns].bytes = 16;
            vb->streams[ns].stride = 0;
            vb->in[k].stream = (uint8_t)ns;
            vb->in[k].conv = (uint8_t)(NV2A_XVS_CONST << 4 | 4);
            vb->in[k].offset = 0;
            is_const[k] = 1;
            ns++;
            k++;
            continue;
        }
        if (!at->stride || (!s_gpu.inline_active && !at->offset))
            return 0;
        if (!(conv = xvs_conv(at, &fb)))
            return 0;
        src_off[k] = at->offset;
        src_stride[k] = at->stride;
        fbs[k] = fb;
        doff[k] = cstride;
        is_const[k] = 0;
        vb->in[k].stream = 0;
        vb->in[k].conv = conv;
        vb->in[k].offset = (uint16_t)cstride;
        cstride += (fb + 3u) & ~3u;
        k++;
    }
    if (!k || cstride > 2048u)
        return 0;
    if (++s_xvs_batch == 0) {
        memset(s_xvs_ent, 0, sizeof s_xvs_ent);
        s_xvs_batch = 1;
    }
    for (i = 0; i < n; i++) {
        uint32_t idx = s_gpu.idx[i], l;
        if (idx < XVS_CACHE && s_xvs_ent[idx].stamp == s_xvs_batch) {
            s_xvs_map[i] = s_xvs_ent[idx].slot;
            continue;
        }
        l = nv++;
        s_xvs_uidx[l] = idx;
        if (idx < XVS_CACHE) {
            s_xvs_ent[idx].stamp = s_xvs_batch;
            s_xvs_ent[idx].slot = l;
        }
        s_xvs_map[i] = l;
    }
    if (nvar) {
        size_t want = (size_t)nv * cstride;
        if (want > (8u << 20))
            return 0;
        if (want + XVC_SLACK > s_xvc_cap) {
            uint8_t *b = (uint8_t *)realloc(s_xvc_buf, want + XVC_SLACK);
            if (!b)
                return 0;
            s_xvc_buf = b;
            s_xvc_cap = want + XVC_SLACK;
        }
        if (rows_on && xvs_pack_rows(src_off, src_stride, fbs, doff, is_const, k, nv, cstride))
            k = 0;                           /* done: nothing left for the loop below */
        for (j = 0; j < k; j++) {
            uint8_t *dst = s_xvc_buf + doff[j];
            if ((vb->in[j].conv >> 4) == NV2A_XVS_CONST)
                continue;
            for (i = 0; i < nv; i++, dst += cstride) {
                uint64_t at = (uint64_t)src_off[j] + (uint64_t)s_xvs_uidx[i] * src_stride[j];
                const uint8_t *src;
                if (s_gpu.inline_active) {
                    if (at + fbs[j] > (uint64_t)s_gpu.inline_count * 4u)
                        return 0;
                    src = (const uint8_t *)s_gpu.inline_buf + at;
                } else {
                    if (!guest_span_ok(at, fbs[j]))
                        return 0;
                    src = mem + at;
                }
                /* fixed sizes inline: a call per vertex attribute (4-8 bytes) was 300,000 a second on the X55 */
                switch (fbs[j]) {
                case 2:  memcpy(dst, src, 2); break;
                case 4:  memcpy(dst, src, 4); break;
                case 6:  memcpy(dst, src, 6); break;
                case 8:  memcpy(dst, src, 8); break;
                case 12: memcpy(dst, src, 12); break;
                case 16: memcpy(dst, src, 16); break;
                default: memcpy(dst, src, fbs[j]); break;
                }
            }
        }
        vb->streams[0].data = s_xvc_buf;
        vb->streams[0].bytes = (uint32_t)want;
        vb->streams[0].stride = cstride;
    }
    vb->nstreams = ns;
    *count = nv;
    s_xvs_packed++;
    return 1;
}

static int gpu_vsh_batch(void)
{
    uint32_t n = s_gpu.idx_count, i, a, nins = 0, mask, nin, nv = 0, ni = 0, first = 0;
    const uint32_t (*prog)[4];
    int raw;
    Nv2aSurface surf;
    Nv2aRenderState rs;
    Nv2aXVsBatch vb;

    if (!s_xbackend || !s_xbackend->draw_vsh || !backend_draws() || !batch_uses_program()
        || nv2a_vsh_cxt_write_enabled() || !gpu_vsh_on()) {
        if (nv2a_gpu_audit_enabled() && batch_uses_program())
            nv2a_gpu_audit_fallback(NV2A_AUDIT_VSH_UNAVAILABLE);
        return 0;
    }
    if (surface_bpp() != 4 && surface_bpp() != 2) {
        GPU_AUDIT(nv2a_gpu_audit_fallback(NV2A_AUDIT_VSH_PREPARATION));
        return 0;
    }
    {   /* the program's length and inputs, worked out again only once it changed */
        static const uint32_t (*prog_was)[4];
        static uint32_t rev_was, nins_was, mask_was;
        uint32_t rev = nv2a_vsh_program_revision();
        if (!prog_was || rev != rev_was) {
            prog_was = nv2a_vsh_program(&nins_was);
            rev_was = rev;
            mask_was = prog_was ? nv2a_vsh_inputs_used(prog_was, nins_was) : 0;
        }
        prog = prog_was;
        nins = nins_was;
        mask = mask_was;
    }
    if (!prog) {
        GPU_AUDIT(nv2a_gpu_audit_fallback(NV2A_AUDIT_VSH_PREPARATION));
        return 0;                            /* no program: the CPU path skips it too */
    }
    nin = popcount32(mask);
    if (!s_xvs_map) {
        s_xvs_map = (uint32_t *)malloc(NV_MAX_INDICES * sizeof *s_xvs_map);
        s_xvs_tri = (uint32_t *)malloc(NV_MAX_INDICES * 3 * sizeof *s_xvs_tri);
        s_xvs_uidx = (uint32_t *)malloc(NV_MAX_INDICES * sizeof *s_xvs_uidx);
        if (!s_xvs_map || !s_xvs_tri || !s_xvs_uidx) {
            GPU_AUDIT(nv2a_gpu_audit_fallback(NV2A_AUDIT_VSH_PREPARATION));
            return 0;
        }
    }
    memset(&vb, 0, sizeof vb);
    raw = xvs_streams(&vb, n, mask, &first, &nv);
    if (!raw && xvs_pack(&vb, n, mask, &nv)) {
        raw = 1;                             /* streams, already mapped */
    } else if (raw) {
        for (i = 0; i < n; i++)
            s_xvs_map[i] = s_gpu.idx[i] - first;
        for (i = 0; i < nv; i++)
            s_xvs_uidx[i] = first + i;
        s_xvs_raw++;
    } else {
        memset(&vb, 0, sizeof vb);
        if ((size_t)n * nin * 4 > s_xvs_in_cap) {
            size_t want = (size_t)n * nin * 4;
            float *p = (float *)realloc(s_xvs_in, want * sizeof *p);
            if (!p) {
                GPU_AUDIT(nv2a_gpu_audit_fallback(NV2A_AUDIT_VSH_PREPARATION));
                return 0;
            }
            s_xvs_in = p;
            s_xvs_in_cap = want;
        }
        if (++s_xvs_batch == 0) {
            memset(s_xvs_ent, 0, sizeof s_xvs_ent);
            s_xvs_batch = 1;
        }
        for (i = 0; i < n; i++) {
            uint32_t idx = s_gpu.idx[i], l;
            float *dst;
            if (idx < XVS_CACHE && s_xvs_ent[idx].stamp == s_xvs_batch) {
                s_xvs_map[i] = s_xvs_ent[idx].slot;
                continue;
            }
            l = nv++;
            s_xvs_uidx[l] = idx;
            dst = s_xvs_in + (size_t)l * nin * 4;
            for (a = 0; a < NV2A_VSH_INPUTS; a++) {
                if (!(mask & (1u << a)))
                    continue;
                /* As transform_vertex: no array reads the current value. */
                if (!s_gpu.attr[a].size)
                    memcpy(dst, s_gpu.imm_attr[a], 4 * sizeof *dst);
                else
                    fetch_attr(&s_gpu.attr[a], idx, dst);
                dst += 4;
            }
            if (idx < XVS_CACHE) {
                s_xvs_ent[idx].stamp = s_xvs_batch;
                s_xvs_ent[idx].slot = l;
            }
            s_xvs_map[i] = l;
        }
        s_xvs_gathered++;
    }

#define XVS_TRI(p, q, r) do { s_xvs_tri[ni++] = s_xvs_map[p]; s_xvs_tri[ni++] = s_xvs_map[q]; \
                              s_xvs_tri[ni++] = s_xvs_map[r]; } while (0)
    switch (s_gpu.prim) {
    case NV_PRIM_TRIANGLES:
        for (i = 0; i + 2 < n; i += 3)
            XVS_TRI(i, i + 1, i + 2);
        break;
    case NV_PRIM_TRIANGLE_STRIP:                 /* one winding, for culling */
        for (i = 0; i + 2 < n; i++) {
            if (i & 1)
                XVS_TRI(i + 1, i, i + 2);
            else
                XVS_TRI(i, i + 1, i + 2);
        }
        break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:
        for (i = 1; i + 1 < n; i++)
            XVS_TRI(0, i, i + 1);
        break;
    case NV_PRIM_QUADS:
        for (i = 0; i + 3 < n; i += 4) {
            XVS_TRI(i, i + 1, i + 2);
            XVS_TRI(i, i + 2, i + 3);
        }
        break;
    case NV_PRIM_QUAD_STRIP:
        for (i = 0; i + 3 < n; i += 2) {
            XVS_TRI(i, i + 1, i + 3);
            XVS_TRI(i, i + 3, i + 2);
        }
        break;
    default:
        break;
    }
#undef XVS_TRI
    if (!ni) {
        GPU_AUDIT(nv2a_gpu_audit_fallback(NV2A_AUDIT_VSH_PREPARATION));
        return 0;
    }

    xf_set_viewport();
    current_surface(&surf);
    current_render_state(&rs);
    fill_xbatch(&vb.xb, &rs);
    vb.xb.cull = (uint8_t)software_cull_active();
    vb.program = prog;
    vb.ninstr = nins;
    vb.consts = (const float (*)[4])nv2a_vsh_constant(0);   /* c[0..191], contiguous */
    vb.consts_gen = nv2a_vsh_constants_gen();
    vb.program_rev = nv2a_vsh_program_revision();
    vb.inputs = raw ? NULL : s_xvs_in;
    vb.input_mask = mask;
    vb.ninputs = nin;
    vb.nverts = nv;
    vb.indices = s_xvs_tri;
    vb.nindices = ni;
    vb.aa[0] = s_gpu.aa_sx;
    vb.aa[1] = s_gpu.aa_sy;
    vb.fog_enable = s_gpu.fog_enable;
    vb.fog_mode = s_gpu.fog_mode;
    vb.fog_param[0] = s_gpu.fog_param[0];
    vb.fog_param[1] = s_gpu.fog_param[1];
    if (!s_xbackend->draw_vsh(&surf, &vb)) {
        GPU_AUDIT(nv2a_gpu_audit_backend(NV2A_AUDIT_GPU_VERTEX_REJECTED, ni));
        GPU_AUDIT(nv2a_gpu_audit_fallback(NV2A_AUDIT_VSH_REJECTED));
        s_xvs_cpu++;
        return 0;
    }
    GPU_AUDIT(nv2a_gpu_audit_backend(NV2A_AUDIT_GPU_VERTEX_SUBMITTED, ni));
    gpu_vsh_verify(nv, mask, nin);
    s_gpu.batches_program++;
    s_gpu.verts_program += n;
    s_gpu.tris_drawn += ni / 3;
    if (s_gpu.texs[0].valid)
        note_texture_use();
    note_drawn();
    return 1;
}

static void raster_batch_program(void)
{
    uint32_t i, n = s_gpu.idx_count;

    if (gpu_vsh_batch()) {
        s_trace_route = 3;
        GPU_AUDIT(nv2a_gpu_audit_route(NV2A_AUDIT_GPU_VERTEX));
        return;
    }

    if (!s_xf && !(s_xf = (Nv2aVshOutput *)calloc(NV_MAX_INDICES, sizeof *s_xf))) {
        GPU_AUDIT(nv2a_gpu_audit_drop(NV2A_AUDIT_ALLOCATION_FAILED));
        return;
    }
    for (i = 0; i < n; i++)
        if (!transform_vertex(s_gpu.idx[i], &s_xf[i])) {
            GPU_AUDIT(nv2a_gpu_audit_drop(NV2A_AUDIT_TRANSFORM_FAILED));
            return;                                    /* no program loaded */
        }
    s_trace_route = 2;
    s_xf_trace_valid = 1;
    xf_set_viewport();
    {
        const VertexAttr *tc = texcoord_attr();
        s_xf_no_tex = !batch_uses_program() && !(tc->offset && tc->stride);
    }
    if (batch_uses_program()) {
        GPU_AUDIT(nv2a_gpu_audit_route(NV2A_AUDIT_CPU_PROGRAM));
        s_gpu.batches_program++;
        s_gpu.verts_program += n;
    } else {
        static int ftrace = -1;

        GPU_AUDIT(nv2a_gpu_audit_route(NV2A_AUDIT_FIXED_FUNCTION));
        s_gpu.batches_ffp++;
        /* RECOMP_FFP_TRACE: the matrix and the first vertices of the first few
         * fixed-function batches, raw and transformed -- the one view that
         * tells a wrong matrix layout from wrong vertex data. */
        if (ftrace < 0)
            ftrace = getenv("RECOMP_FFP_TRACE") != NULL;
        if (ftrace && s_gpu.batches_ffp <= 4) {
            const float *m = s_gpu.composite;
            float in[4];

            fprintf(stderr, "  [FFP] batch %u prim %u n %u mode 0x%X"
                            " clip %ux%u+%u+%u aa %gx%g\n"
                            "  [FFP]   M = %g %g %g %g | %g %g %g %g |"
                            " %g %g %g %g | %g %g %g %g\n",
                    s_gpu.batches_ffp, s_gpu.prim, n, s_gpu.xf_mode,
                    s_gpu.clip_w, s_gpu.clip_h, s_gpu.clip_x, s_gpu.clip_y,
                    s_gpu.aa_sx, s_gpu.aa_sy,
                    m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7],
                    m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
            for (i = 0; i < n && i < 4; i++) {
                fetch_attr(&s_gpu.attr[0], s_gpu.idx[i], in);
                fprintf(stderr, "  [FFP]   v%u (%g %g %g %g) -> (%g %g %g, w %g)\n",
                        s_gpu.idx[i], in[0], in[1], in[2], in[3],
                        s_xf[i].pos[0], s_xf[i].pos[1], s_xf[i].pos[2],
                        s_xf[i].pos[3]);
            }
        }
    }
    if (s_gpu.blend_enable) {
        uint32_t pair = s_gpu.blend_sfactor << 16 | (s_gpu.blend_dfactor & 0xFFFF);
        int j;
        for (j = 0; j < s_gpu.blend_npairs && s_gpu.blend_pairs[j] != pair; j++)
            ;
        if (j == s_gpu.blend_npairs && j < 16)
            s_gpu.blend_pairs[s_gpu.blend_npairs++] = pair;
    }
    {
        /* RECOMP_VSH_TRACE=<n>: print n program batches -- attribute setup,
         * raw inputs, key constants, and what came out. */
        static int left = -1;
        if (left < 0) {
            const char *t = getenv("RECOMP_VSH_TRACE");
            left = t ? atoi(t) : 0;
        }
        /* Spread out: one every 20000 program batches, so a run that spends
         * its first half in menus still traces the 3D scene. */
        if (left > 0 && n >= 3 && s_gpu.batches_program % 20000 == 0) {
            float in[4];
            left--;
            fprintf(stderr, "[VTRACE] prim %u n %u idx %u %u %u\n", s_gpu.prim,
                    n, s_gpu.idx[0], s_gpu.idx[1], s_gpu.idx[2]);
            for (i = 0; i < NV_VERTEX_ATTRS; i++) {
                const VertexAttr *at = &s_gpu.attr[i];
                if (!at->size)
                    continue;
                fetch_attr(at, s_gpu.idx[0], in);
                fprintf(stderr, "[VTRACE]   v%u off %08X type %u size %u"
                        " stride %u = %g %g %g %g\n", i, at->offset, at->type,
                        at->size, at->stride, in[0], in[1], in[2], in[3]);
            }
            {
                static const uint32_t cs[] = {58, 59, 96, 97, 112, 113, 114, 115};
                for (i = 0; i < 8; i++) {
                    const float *c = nv2a_vsh_constant(cs[i]);
                    fprintf(stderr, "[VTRACE]   c[%u] %g %g %g %g%c", cs[i],
                            c[0], c[1], c[2], c[3], 10);
                }
            }
            for (i = 0; i < 3; i++)
                fprintf(stderr, "[VTRACE]   out%u pos %g %g %g %g\n", i,
                        s_xf[i].pos[0], s_xf[i].pos[1], s_xf[i].pos[2],
                        s_xf[i].pos[3]);
        }
    }
    for (i = 0; i < NV2A_VSH_INPUTS; i++) {
        const VertexAttr *at = &s_gpu.attr[i];
        uint32_t f = at->type | (at->size << 4) | (i << 8), j;
        if (!at->size || !at->stride)
            continue;
        for (j = 0; j < (uint32_t)s_gpu.xf_nfmt && s_gpu.xf_fmt[j] != f; j++)
            ;
        if (j == (uint32_t)s_gpu.xf_nfmt && s_gpu.xf_nfmt < 16)
            s_gpu.xf_fmt[s_gpu.xf_nfmt++] = f;
    }
    if (s_gpu.texs[0].valid)
        note_texture_use();

    switch (s_gpu.prim) {
    case NV_PRIM_TRIANGLES:
        for (i = 0; i + 2 < n; i += 3)
            raster_xf_clipped(&s_xf[i], &s_xf[i+1], &s_xf[i+2]);
        break;
    case NV_PRIM_TRIANGLE_STRIP:
        for (i = 0; i + 2 < n; i++) {
            if ((i & 1) && (strip_alt_winding() || software_cull_active()))
                raster_xf_clipped(&s_xf[i+1], &s_xf[i], &s_xf[i+2]);
            else
                raster_xf_clipped(&s_xf[i], &s_xf[i+1], &s_xf[i+2]);
        }
        break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:
        for (i = 1; i + 1 < n; i++)
            raster_xf_clipped(&s_xf[0], &s_xf[i], &s_xf[i+1]);
        break;
    case NV_PRIM_QUADS:
        for (i = 0; i + 3 < n; i += 4) {
            raster_xf_clipped(&s_xf[i], &s_xf[i+1], &s_xf[i+2]);
            raster_xf_clipped(&s_xf[i], &s_xf[i+2], &s_xf[i+3]);
        }
        break;
    case NV_PRIM_QUAD_STRIP:
        for (i = 0; i + 3 < n; i += 2) {
            raster_xf_clipped(&s_xf[i], &s_xf[i+1], &s_xf[i+3]);
            raster_xf_clipped(&s_xf[i], &s_xf[i+3], &s_xf[i+2]);
        }
        break;
    default:
        break;
    }
    /* The batch's triangles, all at once (see xf_queue_push). */
    xf_queue_flush();
    if (backend_draws() && s_xbackend && s_xbackend->draw)
        xbackend_flush();
    else if (backend_draws())
        backend_flush(!s_xf_no_tex);
}

/* RECOMP_GPU_CENSUS (nv2a_census.h): what this draw asks of the GPU, in the
 * registers' own encodings. Read from the executor's state and the register
 * mirror, not from what the rasteriser does with them. */
#define CENSUS_RECENT_SURFACES 16
static struct {
    uint32_t base, bytes, size;         /* resolved colour surface, w << 16 | h */
} s_census_surfaces[CENSUS_RECENT_SURFACES];
static uint32_t s_census_surface_next;

static void census_note_surface(void)
{
    uint32_t base = s_gpu.color_offset ? dma_resolve(s_gpu.color_offset) : 0;
    uint32_t bytes = s_gpu.pitch * (s_gpu.clip_y + s_gpu.clip_h);
    uint32_t i;

    if (!base || !bytes)
        return;
    for (i = 0; i < CENSUS_RECENT_SURFACES; i++)
        if (s_census_surfaces[i].base == base) {
            s_census_surfaces[i].bytes = bytes;
            s_census_surfaces[i].size = s_gpu.clip_w << 16 | s_gpu.clip_h;
            return;
        }
    i = s_census_surface_next++ % CENSUS_RECENT_SURFACES;
    s_census_surfaces[i].base = base;
    s_census_surfaces[i].bytes = bytes;
    s_census_surfaces[i].size = s_gpu.clip_w << 16 | s_gpu.clip_h;
}

static void census_draw(char path)
{
    uint32_t n = s_gpu.idx_count, st, used = 0, stages = 0;
    uint32_t zeta = s_gpu.zeta_offset ? dma_resolve(s_gpu.zeta_offset) : 0;

    census_note_surface();
    nv2a_census_add("path", (uint32_t)path, n);
    nv2a_census_add("source", s_gpu.inline_active ? (s_gpu.imm_count ? 'M' : 'I') : 'A', n);
    nv2a_census_add("primitive", s_gpu.prim, n);
    nv2a_census_add("surface_size", s_gpu.clip_w << 16 | s_gpu.clip_h, n);
    nv2a_census_add("surface_format", s_gpu.format, n);
    nv2a_census_add("surface_aa", (uint32_t)s_gpu.aa_sx << 4 | (uint32_t)s_gpu.aa_sy, n);
    nv2a_census_add("combiner_stages", s_gpu.rc_seen ? (s_gpu.rc.control & 0xFF) : 0xFFFFFFFFu, n);
    nv2a_census_add("combiner_control", s_gpu.rc.control, n);
    nv2a_census_add("stage_program", s_gpu.rc.stage_program, n);
    for (st = 0; st < 4; st++) {
        uint32_t mode = s_gpu.rc_seen ? (s_gpu.rc.stage_program >> (st * 5)) & 0x1F
                                      : (st == 0 && s_gpu.texs[0].valid);
        if (mode) {
            used |= 1u << st;
            nv2a_census_add("stage_mode", st << 8 | mode, n);
        }
    }
    for (st = 0; st < 4; st++) {
        const Texture *t = &s_gpu.texs[st];
        uint32_t layout, i;
        if (!(used & (1u << st)))
            continue;
        stages++;
        layout = d3d8_format_dxt_block_bytes(t->color) ? 2
                 : d3d8_format_is_swizzled(t->color) ? 1 : 0;
        nv2a_census_add("texture_format", t->color | layout << 8 | (uint32_t)t->cube << 12
                        | (uint32_t)t->valid << 16, n);
        nv2a_census_add("texture_size", t->width << 16 | t->height, n);
        nv2a_census_add("texture_address", t->addr_u | t->addr_v << 8, n);
        nv2a_census_add("texture_filter", t->filter, n);
        nv2a_census_add("texture_levels", t->levels, n);
        for (i = 0; i < CENSUS_RECENT_SURFACES; i++)
            if (s_census_surfaces[i].bytes && t->offset >= s_census_surfaces[i].base
                && t->offset - s_census_surfaces[i].base < s_census_surfaces[i].bytes)
                nv2a_census_add("render_to_texture", s_census_surfaces[i].size, n);
        if (zeta && t->offset == zeta)
            nv2a_census_add("zeta_as_texture", t->color, n);
    }
    nv2a_census_add("texture_stages", stages, n);
    nv2a_census_add("blend", s_gpu.blend_enable ? s_gpu.blend_sfactor << 16
                    | (s_gpu.blend_dfactor & 0xFFFF) : 0, n);
    nv2a_census_add("blend_equation", s_gpu.blend_enable ? s_gpu.blend_equation : 0, n);
    nv2a_census_add("alpha_test", s_gpu.alpha_test ? s_gpu.alpha_func : 0, n);
    nv2a_census_add("depth_test", s_gpu.depth_test ? s_gpu.depth_func : 0, n);
    nv2a_census_add("depth_write", s_gpu.depth_mask, n);
    nv2a_census_add("color_mask", s_gpu.color_mask, n);
    nv2a_census_add("fog", s_gpu.fog_enable ? s_gpu.fog_mode : 0, n);
    nv2a_census_add("cull", s_reg[0x0308 / 4] ? s_reg[0x039C / 4] << 16 | s_reg[0x03A0 / 4] : 0, n);
    nv2a_census_add("stencil_test", s_reg[0x032C / 4] ? s_reg[0x0364 / 4] : 0, n);
    if (s_reg[0x032C / 4])
        nv2a_census_add("stencil_ops", s_reg[0x0370 / 4] << 20 ^ s_reg[0x0374 / 4] << 10
                        ^ s_reg[0x0378 / 4], n);
    nv2a_census_add("window_clip_type", s_reg[0x02B4 / 4], n);
    nv2a_census_add("clip_plane_mode", s_gpu.clip_plane_mode, n);
    nv2a_census_add("point_params", s_reg[0x0318 / 4] | s_reg[0x031C / 4] << 4, n);
    nv2a_census_add("polygon_offset", s_reg[0x0330 / 4] | s_reg[0x0334 / 4] << 4
                    | s_reg[0x0338 / 4] << 8, n);
    if (path == 'P')
        nv2a_census_add("program_constant_writes", s_reg[0x1E98 / 4], n);
    if (path == 'F')
        nv2a_census_add("ffp_lighting", s_reg[0x0314 / 4], n);
}

/* RECOMP_PROBE_DROP_TRANSFORMED=1: a measurement aid, never a renderer
 * setting. Batches that need a transform (a vertex program or the
 * fixed-function pipeline) are dropped before any vertex is transformed, so
 * a run shows what the pushbuffer walk and the title cost without vertex or
 * pixel work. The picture is wrong by design. */
static int probe_drop_transformed(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_PROBE_DROP_TRANSFORMED");
        on = e && strcmp(e, "1") == 0;
        if (on)
            fprintf(stderr, "[GPU] PROBE: dropping every transformed batch"
                            " (RECOMP_PROBE_DROP_TRANSFORMED)\n");
    }
    return on;
}

static void raster_batch(void)
{
    uint32_t i;
    uint32_t before = s_gpu.tris_drawn;
    int textured = 0;
    static int nodraw = -1;

    /* RECOMP_GPU_NODRAW=1 (a dedicated server: no screen): the commands still run (flips, fences, notifies and
     * state the title waits on), but a draw's vertices are never fetched, transformed or packed */
    if (nodraw < 0) {
        const char *e = getenv("RECOMP_GPU_NODRAW");
        nodraw = e && e[0] == '1';
    }
    if (nodraw) return;

    s_trace_route = 0;
    s_xf_trace_valid = 0;
    if (nv2a_census_active())
        census_draw(s_gpu.idx_count < 3 ? 'x' : batch_uses_program() ? 'P'
                    : batch_is_ffp() ? 'F' : batch_is_screen_space() ? 'S' : 'U');
    if (s_gpu.idx_count < 3) {
        GPU_AUDIT(nv2a_gpu_audit_drop(NV2A_AUDIT_SHORT_BATCH));
        return;
    }
    if ((s_gpu.prim == NV_PRIM_QUADS || s_gpu.prim == NV_PRIM_QUAD_STRIP)
        && s_gpu.idx_count < 4)
        GPU_AUDIT(nv2a_gpu_audit_drop(NV2A_AUDIT_SHORT_BATCH));
    if (batch_uses_program() || batch_is_ffp()) {
        if (probe_drop_transformed()) {
            GPU_AUDIT(nv2a_gpu_audit_drop(NV2A_AUDIT_PROBE_DROP));
            return;
        }
        raster_batch_program();
        return;
    }
    if (!batch_is_screen_space()) {
        GPU_AUDIT(nv2a_gpu_audit_drop(NV2A_AUDIT_UNTRANSFORMED));
        s_gpu.batches_untransformed++;
        return;
    }
    GPU_AUDIT(nv2a_gpu_audit_route(NV2A_AUDIT_SCREEN_SPACE));
    s_trace_route = 1;

    /* Count why, once per batch: the texture stage cannot change inside one. */
    {
        const VertexAttr *tc = texcoord_attr();

        if (!(tc->offset && tc->stride))
            s_gpu.batches_no_uv++;
        else if (!s_gpu.texs[0].valid)
            s_gpu.batches_no_tex++;
        else {
            s_gpu.batches_textured++;
            textured = 1;
            note_texture_use();
        }
    }

    switch (s_gpu.prim) {
    case NV_PRIM_TRIANGLES:
        for (i = 0; i + 2 < s_gpu.idx_count; i += 3)
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+1], s_gpu.idx[i+2],
                           vertex_color(s_gpu.idx[i]));
        break;
    case NV_PRIM_TRIANGLE_STRIP:
        for (i = 0; i + 2 < s_gpu.idx_count; i++) {
            if ((i & 1) && (strip_alt_winding() || software_cull_active()))
                raster_indexed(s_gpu.idx[i+1], s_gpu.idx[i], s_gpu.idx[i+2],
                               vertex_color(s_gpu.idx[i]));
            else
                raster_indexed(s_gpu.idx[i], s_gpu.idx[i+1], s_gpu.idx[i+2],
                               vertex_color(s_gpu.idx[i]));
        }
        break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:
        for (i = 1; i + 1 < s_gpu.idx_count; i++)
            raster_indexed(s_gpu.idx[0], s_gpu.idx[i], s_gpu.idx[i+1],
                           vertex_color(s_gpu.idx[0]));
        break;
    case NV_PRIM_QUADS:
        /* Independent quads, four vertices each. A batch of eight is two
         * quads, not one six-triangle fan around the first vertex; with
         * exactly four the two agreed, which is why sharing the fan arm
         * looked right. */
        for (i = 0; i + 3 < s_gpu.idx_count; i += 4) {
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+1], s_gpu.idx[i+2],
                           vertex_color(s_gpu.idx[i]));
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+2], s_gpu.idx[i+3],
                           vertex_color(s_gpu.idx[i]));
        }
        break;
    case NV_PRIM_QUAD_STRIP:
        /* Each vertex pair past the first closes another quad against the
         * pair before it. */
        for (i = 0; i + 3 < s_gpu.idx_count; i += 2) {
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+1], s_gpu.idx[i+3],
                           vertex_color(s_gpu.idx[i]));
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+3], s_gpu.idx[i+2],
                           vertex_color(s_gpu.idx[i]));
        }
        break;
    default:
        break;                             /* points and lines: not yet */
    }
    if (backend_draws())
        backend_flush(textured);

    if (s_gpu.tris_drawn && (s_gpu.tris_drawn % 500) == 0)
        fprintf(stderr, "  [GPU] %u triangles rasterised\n", s_gpu.tris_drawn);

    /* Capture the surface while the geometry is still on it.
     *
     * The periodic report dumps too, but a title clears every frame and draws
     * in only some of them, so a report almost always lands on a surface that
     * was wiped a moment ago -- which reads as "nothing was drawn" when the
     * triangles went down correctly just before it. A few frames that actually
     * contain geometry are worth more than any number of clears. */
    if (s_gpu.tris_drawn != before && s_drawn_dumps < FB_DUMP_AFTER_DRAW
        && !s_flip_dumping && !flip_dump_only()) {
        s_drawn_dumps++;
        dump_surface_bmp(0);
    }
}

/* What a batch actually contains. Before anything can be rasterised, the
 * question is what space attribute 0 arrives in: a title running a vertex
 * program hands over object-space positions that mean nothing without running
 * it, while pre-transformed screen-space coordinates can be drawn directly. */
/* RECOMP_FRAME_TRACE=<flag file>: once the file exists, log every batch of
 * the next whole frame (flip to flip) -- where it drew, with what texture,
 * blend and depth state, and how many pixels it actually wrote. "The frame
 * is black" has many causes and this is what tells them apart. */

static void frame_trace_flip(void)
{
    static const char *flag = (const char *)-1;
    if (flag == (const char *)-1)
        flag = getenv("RECOMP_FRAME_TRACE");
    if (!flag)
        return;
    if (s_ftrace == 3) {
        /* Deleting the flag file re-arms the trace for the next time it
         * appears, so one run can trace several moments. */
        FILE *f = fopen(flag, "rb");
        if (f)
            fclose(f);
        else
            s_ftrace = 0;
        return;
    }
    if (s_ftrace == 2) {
        s_ftrace = 3;
        fprintf(stderr, "[FTRACE] end of frame\n");
        return;
    }
    if (s_ftrace == 0) {
        FILE *f = fopen(flag, "rb");
        if (!f)
            return;
        fclose(f);
        s_ftrace = 2;
        fprintf(stderr, "[FTRACE] frame begins (flip %u)\n", s_gpu.flips);
    }
}

/* RECOMP_LOG_VERBOSE=0 (Halo 2 release builds set it, h2_release.c): no high-volume debug
 * lines in the log -- a player log was 4,000 "draw #" lines out of 6,400 (2026-11-25). */
static int log_verbose(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("RECOMP_LOG_VERBOSE");
        v = !(e && e[0] == '0');
    }
    return v;
}

static void draw_primitive(void)
{
    float v[4];
    uint32_t i;

    if (!s_gpu.prim || !s_gpu.idx_count)
        return;
    s_gpu.draws++;
    if ((s_gpu.draws % 200) == 0 && log_verbose())
        fprintf(stderr, "  [GPU] draw #%u\n", s_gpu.draws);
    s_gpu.verts += s_gpu.idx_count;

    /* How many batches carry coordinates at all, and what range they span.
     * A pipeline that decodes perfectly and draws nothing is indistinguishable
     * from one that never ran, unless the vertices themselves are measured. */
    {
        float p[4];
        if (fetch_attr(&s_gpu.attr[0], s_gpu.idx[0], p)) {
            if (p[0] != 0.0f || p[1] != 0.0f || p[2] != 0.0f) {
                s_gpu.nonzero_draws++;
                if (p[0] < s_gpu.min_x) s_gpu.min_x = p[0];
                if (p[0] > s_gpu.max_x) s_gpu.max_x = p[0];
                if (p[1] < s_gpu.min_y) s_gpu.min_y = p[1];
                if (p[1] > s_gpu.max_y) s_gpu.max_y = p[1];
            }
        }
    }

    {
        uint32_t t0 = s_gpu.tris_drawn;
        uint64_t p0 = s_gpu.pixels;
        raster_batch();
        if (s_ftrace == 2) {
            fprintf(stderr, "[FTRACE] %s prim %u n %u surf %08X %ux%u+%u+%u"
                    " pitch %u | tex %s %08X %ux%u fmt %02X | blend %u %X/%X"
                    " eq %X | z test %u func %X mask %u | tris %u px %llu | %s\n",
                    (s_gpu.xf_mode & 3) == 2 ? "PRG" : "FIX", s_gpu.prim,
                    s_gpu.idx_count, s_gpu.color_offset, s_gpu.clip_w,
                    s_gpu.clip_h, s_gpu.clip_x, s_gpu.clip_y, s_gpu.pitch,
                    s_gpu.texs[0].valid ? "on" : "off", s_gpu.texs[0].offset,
                    s_gpu.texs[0].width, s_gpu.texs[0].height, s_gpu.texs[0].color,
                    s_gpu.blend_enable, s_gpu.blend_sfactor,
                    s_gpu.blend_dfactor, s_gpu.blend_equation,
                    s_gpu.depth_test, s_gpu.depth_func, s_gpu.depth_mask,
                    s_gpu.tris_drawn - t0,
                    (unsigned long long)(s_gpu.pixels - p0),
                    s_trace_route == 3 ? "GPU pre-clip submitted; post-clip and visibility unknown" :
                    s_trace_route == 2 ? "CPU post-clip triangle count; visibility unknown" :
                    s_trace_route == 1 ? "screen-space triangle count; visibility unknown" :
                                         "no classified geometry output");
            if ((s_gpu.xf_mode & 3) == 2 && s_xf_trace_valid) {
                fprintf(stderr, "[FTRACE]     pre-clip v0 %g %g %g %g  v1 %g %g  v2 %g %g%c",
                        s_xf[0].pos[0], s_xf[0].pos[1], s_xf[0].pos[2],
                        s_xf[0].pos[3], s_xf[1].pos[0], s_xf[1].pos[1],
                        s_xf[2].pos[0], s_xf[2].pos[1], 10);
                fprintf(stderr, "[FTRACE]     near c59_z %g selected_z %g"
                                " v1_z,w %g %g v2_z,w %g %g\n",
                        nv2a_vsh_constant(59)[2], s_xf_o[2],
                        s_xf[1].pos[2], s_xf[1].pos[3],
                        s_xf[2].pos[2], s_xf[2].pos[3]);
            } else if ((s_gpu.xf_mode & 3) == 2) {
                fprintf(stderr, "[FTRACE]     transformed vertices unavailable for this batch\n");
            }
            if (s_gpu.rc_seen) {
                int st;
                fprintf(stderr, "[FTRACE]     rc stages %u ctl %08X prog %05X fin %08X %08X",
                        s_gpu.rc.control & 0xFF, s_gpu.rc.control,
                        s_gpu.rc.stage_program, s_gpu.rc.final0, s_gpu.rc.final1);
                for (st = 0; st < 4; st++)
                    if ((s_gpu.rc.stage_program >> (st * 5)) & 0x1F)
                        fprintf(stderr, " | t%d %08X %ux%u fmt %02X%s", st,
                                s_gpu.texs[st].offset, s_gpu.texs[st].width,
                                s_gpu.texs[st].height, s_gpu.texs[st].color,
                                s_gpu.texs[st].valid ? "" : " (invalid)");
                fputc(10, stderr);
                for (st = 0; st < (int)(s_gpu.rc.control & 0xFF) && st < 8; st++)
                    fprintf(stderr, "[FTRACE]       s%d icw %08X %08X ocw %08X %08X c %08X %08X%c",
                            st, s_gpu.rc.color_icw[st], s_gpu.rc.alpha_icw[st],
                            s_gpu.rc.color_ocw[st], s_gpu.rc.alpha_ocw[st],
                            s_gpu.rc.factor0[st], s_gpu.rc.factor1[st], 10);
            }
            if ((s_gpu.xf_mode & 3) == 2) {
                uint32_t r;
                for (r = 112; r < 116; r++) {
                    const float *c = nv2a_vsh_constant(r);
                    fprintf(stderr, "[FTRACE]     c[%u] %g %g %g %g%c", r,
                            c[0], c[1], c[2], c[3], 10);
                }
            }
        }
    }

    /* Cached: this runs for every draw, and getenv scans the environment. */
    static int verbose_draws = -1;
    if (verbose_draws < 0)
        verbose_draws = getenv("RECOMP_PB_EXEC_VERBOSE") != NULL;
    if (verbose_draws) {
        static int shown;
        if (shown++ < 6) {
            fprintf(stderr, "  [GPU] prim %u, %u indices, pos attr:"
                            " off 0x%08X type %u size %u stride %u\n",
                    s_gpu.prim, s_gpu.idx_count, s_gpu.attr[0].offset,
                    s_gpu.attr[0].type, s_gpu.attr[0].size, s_gpu.attr[0].stride);
            /* The texture stage, for either kind of batch. This used to print
             * only for inline batches, which meant a title drawing through
             * vertex arrays -- Half-Life 2's menu, for one -- showed no
             * texture state at all, and the reason a quad sampled flat was
             * invisible. */
            fprintf(stderr, "  [GPU]   tex: off 0x%08X %ux%u pitch %u"
                            " colour 0x%02X swizzled %d valid %d\n",
                    s_gpu.texs[0].offset, s_gpu.texs[0].width, s_gpu.texs[0].height,
                    s_gpu.texs[0].pitch, s_gpu.texs[0].color,
                    d3d8_format_is_swizzled(s_gpu.texs[0].color), s_gpu.texs[0].valid);
            {
                uint32_t k;
                for (k = 0; k < s_gpu.idx_count && k < 3; k++) {
                    float t[2];
                    if (fetch_texcoord(s_gpu.idx[k], t))
                        fprintf(stderr, "  [GPU]   uv[%u] = %.3f %.3f\n",
                                k, t[0], t[1]);
                }
            }
            /* An inline batch has no guest buffer to go and look at -- the
             * vertices are the payload -- so print the payload too. */
            if (s_gpu.inline_active) {
                uint32_t k;
                fprintf(stderr, "  [GPU]   inline %u dwords:", s_gpu.inline_count);
                for (k = 0; k < s_gpu.inline_count && k < 16; k++)
                    fprintf(stderr, " %08X", s_gpu.inline_buf[k]);
                fprintf(stderr, "\n");
                for (k = 0; k < s_gpu.idx_count && k < 4; k++) {
                    float t[2];
                    if (fetch_texcoord(s_gpu.idx[k], t))
                        fprintf(stderr, "  [GPU]   uv[%u] = %.3f %.3f\n",
                                k, t[0], t[1]);
                }
                fprintf(stderr, "  [GPU]   tex: off 0x%08X %ux%u pitch %u"
                                " colour 0x%02X valid %d\n",
                        s_gpu.texs[0].offset, s_gpu.texs[0].width, s_gpu.texs[0].height,
                        s_gpu.texs[0].pitch, s_gpu.texs[0].color, s_gpu.texs[0].valid);
            }
            {
                /* Every attribute the batch has, not just position. If the
                 * other streams carry data and position does not, the problem
                 * is one buffer rather than the whole vertex path. */
                const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
                uint32_t a, k;
                for (a = 0; a < NV_VERTEX_ATTRS; a++) {
                    const VertexAttr *at = &s_gpu.attr[a];
                    uint32_t nz = 0;
                    if (!at->offset || !at->size)
                        continue;
                    for (k = 0; k < 64; k++)
                        if (mem[at->offset + k]) nz++;
                    fprintf(stderr, "  [GPU]   attr%-2u off 0x%08X type %u"
                                    " size %u stride %-3u  %u/64 bytes set\n",
                            a, at->offset, at->type, at->size, at->stride, nz);
                }
            }
            {
                /* Raw bytes at the array, in case the values read as zero:
                 * that looks the same whether the offset is wrong or the
                 * buffer genuinely has not been filled yet. */
                const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
                uint32_t k;
                fprintf(stderr, "  [GPU]   bytes @0x%08X:", s_gpu.attr[0].offset);
                for (k = 0; k < 32; k++)
                    fprintf(stderr, " %02X", mem[s_gpu.attr[0].offset + k]);
                fprintf(stderr, "\n");
                fprintf(stderr, "  [GPU]   indices:");
                for (k = 0; k < s_gpu.idx_count && k < 8; k++)
                    fprintf(stderr, " %u", s_gpu.idx[k]);
                fprintf(stderr, "\n");
            }
            for (i = 0; i < s_gpu.idx_count && i < 3; i++) {
                if (fetch_attr(&s_gpu.attr[0], s_gpu.idx[i], v))
                    fprintf(stderr, "  [GPU]   v[%u] = %.3f %.3f %.3f %.3f\n",
                            s_gpu.idx[i], v[0], v[1], v[2], v[3]);
            }
        }
    }
}

/* Draw the vertices the title wrote straight into the pushbuffer.
 *
 * INLINE_ARRAY carries no offsets and no indices: the dwords between BEGIN and
 * END *are* the vertex buffer, packed in attribute order using the same
 * SET_VERTEX_DATA_ARRAY_FORMAT registers an ordinary array would use. So the
 * whole batch is describable as a vertex array whose base happens to be that
 * payload, which means synthesising the layout and handing it to the existing
 * path -- rather than a second copy of the topology and rasterisation code.
 *
 * The title's own attribute table is saved and put back: these offsets and
 * strides are ours, and it has not stopped using its.
 *
 * ponytail: each attribute is padded to a whole dword. That is exact for the
 * float and D3DCOLOR formats every inline batch actually uses; a packed
 * sub-dword attribute would need the unpadded layout.
 */
/* Opt-in (default off; Halo 2 TU 1.5 turns it on): lay INLINE_ARRAY
 * attributes out at their element size, aligned to the component size, as
 * xemu's pgraph bind_inline_array does, instead of padding each attribute
 * to a whole dword. Halo 2 draws its particles as inline quads whose only
 * attribute is a 4 x signed-short (S32K) vector: 8 bytes per vertex, which
 * the dword-padded layout read as 16, so every quad came out as two
 * vertices and was dropped (audit SHORT_BATCH / TRAILING_VERTICES). */
static int s_inline_packed;
void nv2a_pb_set_inline_packed_layout(int enable)
{
    s_inline_packed = enable != 0;
}

static void draw_inline_array(void)
{
    VertexAttr saved[NV_VERTEX_ATTRS];
    uint32_t off = 0, a, i, vsize, count;

    memcpy(saved, s_gpu.attr, sizeof saved);

    for (a = 0; a < NV_VERTEX_ATTRS; a++) {
        uint32_t bytes;
        if (!s_gpu.attr[a].size)
            continue;
        if (s_inline_packed) {
            uint32_t comp;
            switch (s_gpu.attr[a].type) {
            case 0: case 4: comp = 1; break;   /* D3DCOLOR, ubyte */
            case 1: case 5: comp = 2; break;   /* signed short */
            default:        comp = 4; break;   /* float, packed CMP */
            }
            bytes = attr_elem_bytes(&s_gpu.attr[a]);
            off = (off + comp - 1) / comp * comp;
            s_gpu.attr[a].offset = off;
            off += bytes;
            off = (off + comp - 1) / comp * comp;
            continue;
        }
        switch (s_gpu.attr[a].type) {
        case 0:  bytes = 4;                        break;  /* D3DCOLOR   */
        case 2:  bytes = 4 * s_gpu.attr[a].size;   break;  /* float      */
        case 4:  bytes = s_gpu.attr[a].size;       break;  /* ubyte norm */
        default: bytes = 4 * s_gpu.attr[a].size;   break;
        }
        s_gpu.attr[a].offset = off;
        off += (bytes + 3u) & ~3u;
    }
    vsize = off;
    GPU_AUDIT(nv2a_gpu_audit_inline_stride(vsize));
    if (!vsize) {
        GPU_AUDIT(nv2a_gpu_audit_drop(NV2A_AUDIT_INLINE_LAYOUT));
        goto out;
    }

    count = (s_gpu.inline_count * 4) / vsize;
    if (count < 3 || count > NV_MAX_INDICES) {
        GPU_AUDIT(nv2a_gpu_audit_drop(count < 3 ? NV2A_AUDIT_SHORT_BATCH
                                                : NV2A_AUDIT_INLINE_LAYOUT));
        goto out;
    }
    for (a = 0; a < NV_VERTEX_ATTRS; a++)
        if (s_gpu.attr[a].size)
            s_gpu.attr[a].stride = vsize;

    for (i = 0; i < count; i++)
        s_gpu.idx[i] = i;
    s_gpu.idx_count = count;

    s_gpu.inline_active = 1;
    draw_primitive();
    s_gpu.inline_active = 0;

out:
    memcpy(s_gpu.attr, saved, sizeof saved);
    s_gpu.idx_count = 0;
}

/* Draw the vertices SET_VERTEX3F/4F completed.
 *
 * Same trick as draw_inline_array: rather than a second copy of the topology
 * and rasterisation code, describe what was accumulated as an ordinary vertex
 * array and hand it to the existing path. The layout is ours and fixed, so
 * the attribute table is written out here rather than derived from the
 * title's format registers.
 *
 * The title's own table is saved and put back -- it has not stopped using it.
 *
 * ponytail: position, diffuse and texcoord0 only. That is what a 2D quad
 * carries and what this rasteriser samples; a second texcoord set or a normal
 * would need the D3D11 translator, not more slots here.
 */
static void draw_immediate(void)
{
    VertexAttr saved[NV_VERTEX_ATTRS];
    uint32_t i;

    if (s_gpu.imm_count < 3) {
        GPU_AUDIT(nv2a_gpu_audit_drop(NV2A_AUDIT_SHORT_BATCH));
        return;
    }

    memcpy(saved, s_gpu.attr, sizeof saved);
    memset(s_gpu.attr, 0, sizeof s_gpu.attr);
    /* Offsets are byte offsets into inline_buf here, not guest addresses --
     * fetch_attr reads them that way while inline_active is set, which is
     * also why 0 is a legal offset for position. Every attribute is a float4;
     * the ones the batch never set carry their standing values, as on the
     * GPU. */
    for (i = 0; i < NV_VERTEX_ATTRS; i++) {
        s_gpu.attr[i].type = 2;
        s_gpu.attr[i].size = 4;
        s_gpu.attr[i].offset = i * 16;
        s_gpu.attr[i].stride = IMM_VERTEX_DWORDS * 4;
    }

    for (i = 0; i < s_gpu.imm_count && i < NV_MAX_INDICES; i++)
        s_gpu.idx[i] = i;
    s_gpu.idx_count = i;

    /* fetch_attr bounds-checks against inline_count dwords. */
    s_gpu.inline_count = s_gpu.imm_count * IMM_VERTEX_DWORDS;
    s_gpu.inline_active = 1;
    draw_primitive();
    s_gpu.inline_active = 0;

    memcpy(s_gpu.attr, saved, sizeof saved);
    s_gpu.idx_count = 0;
    s_gpu.inline_count = 0;
}

/* A vertex is complete: append all 16 attributes in the layout
 * draw_immediate describes. */
static void imm_emit_vertex(void)
{
    uint32_t at = s_gpu.imm_count * IMM_VERTEX_DWORDS;

    if (s_gpu.prim)
        GPU_AUDIT(nv2a_gpu_audit_input(NV2A_AUDIT_IMMEDIATE, 1,
                                       at + IMM_VERTEX_DWORDS <= NV_MAX_INLINE));
    if (!s_gpu.prim || at + IMM_VERTEX_DWORDS > NV_MAX_INLINE)
        return;
    memcpy(&s_gpu.inline_buf[at], s_gpu.imm_attr, sizeof s_gpu.imm_attr);
    s_gpu.imm_count++;
}

/* The immediate-mode writes. Returns 1 if `method` was one of them.
 *
 * Split out because it is a range test against five separate bases, and that
 * reads better than five more cases in an already long switch.
 */
/* The immediate-mode attribute methods (xemu pgraph.c SET_VERTEX_DATA*).
 * Each sets an attribute's current value; completing attribute 0 -- the
 * position -- emits a vertex carrying every attribute as it stands. This used
 * to keep position, diffuse and texcoord 0 only, which dropped any quad with
 * a second texture coordinate: Burnout 3 composites its whole 3D scene into
 * the frame with exactly such a quad, and the frame never got the scene. */
static int imm_vertex_method(uint32_t method, uint32_t param)
{
    union { uint32_t u; float f; } v;
    uint32_t attr, c;
    float *a;
    v.u = param;

    if (method >= NV097_SET_VERTEX4F && method < NV097_SET_VERTEX4F + 16) {
        c = (method - NV097_SET_VERTEX4F) / 4;
        s_gpu.imm_attr[0][c] = v.f;
        s_gpu.imm_used |= 1;
        if (c == 3)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX3F && method < NV097_SET_VERTEX3F + 12) {
        c = (method - NV097_SET_VERTEX3F) / 4;
        s_gpu.imm_attr[0][c] = v.f;
        s_gpu.imm_used |= 1;
        if (c == 2) {
            s_gpu.imm_attr[0][3] = 1.0f;
            imm_emit_vertex();
        }
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA2F_M
            && method < NV097_SET_VERTEX_DATA2F_M + NV_VERTEX_ATTRS * 8) {
        attr = (method - NV097_SET_VERTEX_DATA2F_M) / 8;
        c = ((method - NV097_SET_VERTEX_DATA2F_M) % 8) / 4;
        a = s_gpu.imm_attr[attr];
        a[c] = v.f;
        if (c == 1) {
            a[2] = 0.0f; a[3] = 1.0f;
        }
        s_gpu.imm_used |= (uint16_t)(1u << attr);
        if (attr == 0 && c == 1)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA4F_M
            && method < NV097_SET_VERTEX_DATA4F_M + NV_VERTEX_ATTRS * 16) {
        attr = (method - NV097_SET_VERTEX_DATA4F_M) / 16;
        c = ((method - NV097_SET_VERTEX_DATA4F_M) % 16) / 4;
        s_gpu.imm_attr[attr][c] = v.f;
        s_gpu.imm_used |= (uint16_t)(1u << attr);
        if (attr == 0 && c == 3)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA2S
            && method < NV097_SET_VERTEX_DATA2S + NV_VERTEX_ATTRS * 4) {
        attr = (method - NV097_SET_VERTEX_DATA2S) / 4;
        a = s_gpu.imm_attr[attr];
        a[0] = (float)(int16_t)(param & 0xFFFF);
        a[1] = (float)(int16_t)(param >> 16);
        a[2] = 0.0f; a[3] = 1.0f;
        s_gpu.imm_used |= (uint16_t)(1u << attr);
        if (attr == 0)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA4UB
            && method < NV097_SET_VERTEX_DATA4UB + NV_VERTEX_ATTRS * 4) {
        /* Bytes in register order, x from the low byte (xemu). */
        attr = (method - NV097_SET_VERTEX_DATA4UB) / 4;
        a = s_gpu.imm_attr[attr];
        a[0] = (float)( param        & 0xFF) / 255.0f;
        a[1] = (float)((param >>  8) & 0xFF) / 255.0f;
        a[2] = (float)((param >> 16) & 0xFF) / 255.0f;
        a[3] = (float)( param >> 24        ) / 255.0f;
        s_gpu.imm_used |= (uint16_t)(1u << attr);
        if (attr == 0)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA4S_M
            && method < NV097_SET_VERTEX_DATA4S_M + NV_VERTEX_ATTRS * 8) {
        attr = (method - NV097_SET_VERTEX_DATA4S_M) / 8;
        c = ((method - NV097_SET_VERTEX_DATA4S_M) % 8) / 4;
        a = s_gpu.imm_attr[attr];
        a[c * 2]     = (float)(int16_t)(param & 0xFFFF);
        a[c * 2 + 1] = (float)(int16_t)(param >> 16);
        s_gpu.imm_used |= (uint16_t)(1u << attr);
        if (attr == 0 && c == 1)
            imm_emit_vertex();
        return 1;
    }
    return 0;
}
/* The texture stage registers, all four stages. Stage i's registers are
 * 0x1B00 + 0x40*i onwards; only stage 0 used to be decoded, which was
 * enough for menus drawn one texture at a time and not for a 3D frame that
 * composites its scene through a second stage. */
static void tex_stage_method(uint32_t method, uint32_t param)
{
    uint32_t stage = (method - NV_TEX_FIRST) / 0x40;
    uint32_t reg = NV_TEX_FIRST + ((method - NV_TEX_FIRST) & 0x3F);
    Texture *t = &s_gpu.texs[stage];

    switch (reg) {
    case NV097_SET_TEXTURE_OFFSET:
        /* A DMA-object offset like a surface's: physical, reached through
         * the contiguous window when it names contiguous memory. */
        t->offset = dma_resolve(param);
        break;
    case NV097_SET_TEXTURE_FORMAT:
        t->color = (param >> 8) & 0xFF;
        t->cube = (param >> 2) & 1;
        t->border_color = (param >> 3) & 1;    /* BORDER_SOURCE: colour */
        t->levels = (param >> 16) & 0xF;
        /* A swizzled texture carries its own dimensions here, as log2 in
         * BASE_SIZE_U/V. It has to: IMAGE_RECT describes a linear image, and
         * a title that only uses swizzled textures never sends one. */
        if (tex_size_from_format(t->color)) {
            t->width  = 1u << ((param >> 20) & 0xF);
            t->height = 1u << ((param >> 24) & 0xF);
        }
        break;
    case NV097_SET_TEXTURE_PALETTE:
        /* The low six bits carry the DMA context and the entry count. */
        t->palette = dma_resolve(param & ~0x3Fu);
        t->palette_entries = 256u >> ((param >> 2) & 3u);
        break;
    case NV097_SET_TEXTURE_ADDRESS:
        /* Four bits per axis: 1 wrap, 2 mirror, 3 clamp-to-edge, 4 border
         * (the border colour when FORMAT selects it, else clamped). */
        t->addr_u =  param        & 0xF;
        t->addr_v = (param >>  8) & 0xF;
        break;
    case NV097_SET_TEXTURE_CONTROL1:
        t->pitch = param >> 16;          /* linear formats only */
        break;
    case NV097_SET_TEXTURE_IMAGE_RECT:
        t->width  = param >> 16;
        t->height = param & 0xFFFF;
        break;
    case 0x1B14:                                  /* SET_TEXTURE_FILTER */
        t->filter = param;
        break;
    case 0x1B24:                                  /* SET_TEXTURE_BORDER_COLOR */
        t->border = param;
        break;
    default:
        GPU_AUDIT(nv2a_gpu_audit_mirror_only(0, method));
        break;
    }
    tex_update_valid(t);
    if (stage == 0)
        record_tex_reg(method, param);
}

/* RECOMP_FRAME_STATS=<file>: one line per flip with a hash of the presented
 * picture (nv2a_frame_stats.h). The picture is the surface the last batch
 * drew into, as the presenter and RECOMP_FB_DUMP read it. With a registered
 * back end the pixels are not in guest memory, so the hash is unknown. */
static Nv2aFrameStats s_frame_stats;
static int s_frame_stats_on = -1;
/* At the flip being handled: guest memory holds the presented frame. */
static int s_frame_in_guest;
/* Constant uploads since the last flip (TRANSFORM_CONSTANT words and the
 * load index), for the frame statistics' constants column. */
static uint64_t s_frame_constants;

#if defined(_WIN32)
static int presenter_capture_requested(void)
{
    const char *path = getenv("RECOMP_PRESENTER_CAPTURE");
    return path && *path;
}

/* A capture's statistics file must be new and have only one writer.  Its
 * identity accompanies the flip candidate, so a different run's CSV cannot
 * accidentally validate it.  The ordinary statistics path is unchanged. */
static int frame_stats_open_for_capture(Nv2aFrameStats *s, const char *path)
{
    HANDLE h;
    int fd;
    FILE *f;

    h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    fd = _open_osfhandle((intptr_t)h, _O_WRONLY | _O_TEXT);
    if (fd < 0) {
        CloseHandle(h);
        return 0;
    }
    f = _fdopen(fd, "w");
    if (!f) {
        _close(fd);
        return 0;
    }
    memset(s, 0, sizeof *s);
    s->file = f;
    if (fputs("flip,t_us,draws,program_vertices,hash,distinct,constants\n", f) == EOF ||
        fflush(f) != 0) {
        fclose(f);
        s->file = NULL;
        return 0;
    }
    return 1;
}

static int frame_stats_file_identity(uint32_t *volume, uint64_t *index)
{
    BY_HANDLE_FILE_INFORMATION info;
    intptr_t h;

    if (!s_frame_stats.file)
        return 0;
    h = _get_osfhandle(_fileno(s_frame_stats.file));
    if (h == -1 || !GetFileInformationByHandle((HANDLE)h, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return 0;
    *volume = info.dwVolumeSerialNumber;
    *index = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
    return *index != 0;
}
#endif

static void frame_constants_mix(uint32_t word)
{
    s_frame_constants = (s_frame_constants ^ word) * 0x100000001B3ull + 0x9E37u;
}

static int frame_stats_on(void)
{
    if (s_frame_stats_on < 0) {
        const char *path = getenv("RECOMP_FRAME_STATS");
        s_frame_stats_on = 0;
        if (path && *path) {
            int opened;
#if defined(_WIN32)
            opened = presenter_capture_requested()
                   ? frame_stats_open_for_capture(&s_frame_stats, path)
                   : nv2a_frame_stats_open(&s_frame_stats, path);
#else
            opened = nv2a_frame_stats_open(&s_frame_stats, path);
#endif
            if (opened) {
                s_frame_stats_on = 1;
                fprintf(stderr, "[GPU] frame statistics -> %s\n", path);
            } else {
                fprintf(stderr, "[GPU] cannot open RECOMP_FRAME_STATS file %s\n", path);
#if defined(_WIN32)
                if (presenter_capture_requested()) {
                    fprintf(stderr, "[PRESCAP] statistics path must be new and writable; refusing capture\n");
                    abort();
                }
#endif
            }
        }
    }
    return s_frame_stats_on;
}

static void frame_stats_flip(void)
{
    static uint32_t draws_at_flip, program_verts_at_flip;
    uint64_t hash = 0;

    if (!frame_stats_on())
        return;
    if (s_frame_in_guest) {
        int drawn = s_gpu.drawn_offset != 0;
        uint32_t offset = drawn ? s_gpu.drawn_offset : s_gpu.color_offset;
        uint32_t pitch = drawn ? s_gpu.drawn_pitch : s_gpu.pitch;
        uint32_t x = drawn ? s_gpu.drawn_x : s_gpu.clip_x;
        uint32_t y = drawn ? s_gpu.drawn_y : s_gpu.clip_y;
        uint32_t w = drawn ? s_gpu.drawn_w : s_gpu.clip_w;
        uint32_t h = drawn ? s_gpu.drawn_h : s_gpu.clip_h;
        uint32_t bpp = drawn ? s_gpu.drawn_bpp : surface_bpp();
        uint32_t base = offset ? dma_resolve(offset) : 0;

        if (base && w && h && (bpp == 2 || bpp == 4) && pitch >= (x + w) * bpp
            && guest_span_ok(base, pitch * (y + h)))
            hash = nv2a_frame_hash((const uint8_t *)xbox_GetMemoryOffset() + base,
                                   pitch, x, y, w, h, bpp);
    }
    nv2a_frame_stats_flip(&s_frame_stats, xbox_HostNowNs() / 1000u,
                          s_gpu.draws - draws_at_flip,
                          s_gpu.verts_program - program_verts_at_flip, hash,
                          s_frame_constants);
    s_frame_constants = 0;
    draws_at_flip = s_gpu.draws;
    program_verts_at_flip = s_gpu.verts_program;
}

/* The flip hold (nv2a_flip_hold.h). The executor arms it at FLIP_STALL; the
 * ack loop in xbox_memory_layout.c polls it each pass and, while it holds,
 * walks nothing, leaves DMA_GET behind PUT and the PFB flush unacknowledged.
 * Both run on the ack thread, so the state needs no lock. */
static XboxFlipHold s_flip_hold;
static uint32_t s_vbl_count;        /* the vblank count last seen to move */
static uint64_t s_vbl_moved_ns;
/* The vblank count when the walk that reaches a FLIP_STALL began, which is
 * close to when the title submitted the segment holding its Swap. Sampled
 * at the FLIP_STALL instead, the segment's own draw time (several ms) moved
 * a frame the title swapped just before a vblank past it; the title's next
 * frame then counted as a second flip in the same vblank and was held for
 * most of a frame. */
static uint32_t s_walk_vbl;

void nv2a_pb_exec_walk_begin(void)
{
    s_walk_vbl = xbox_VblankCount();
}

/* RECOMP_FLIP_PACING: unset or 0 off (flips complete at once and frame
 * counters are bumped on every flip, as before), edge (D3D's rule: a late
 * frame waits for the next vblank), anything else on. Opt-in: it holds the
 * title's GPU on the guest vblank clock, which only runs under RECOMP_VBLANK,
 * and a held flip is a stall a title's own pacing has never seen here.
 * The first caller can be the timer thread, a KeSetTimer caller (through
 * the vblank mode) or the ack thread. Two first callers read the same
 * variable and store the same values, the edge flag before the mode, so the
 * race costs at most a second log line. No Interlocked: tests link the
 * executor without the platform layer (tests/nv2a_ffp_backend). */
int nv2a_pb_exec_flip_pacing(void)
{
    static volatile int mode = -1;
    if (mode < 0) {
        const char *e = getenv("RECOMP_FLIP_PACING");
        int m = (!e || !*e || !strcmp(e, "0")) ? 0
                : !strcmp(e, "edge") ? 2 : 1;
        s_flip_hold.edge = m == 2;
        mode = m;
        if (e)
            fprintf(stderr, "  [GPU] flip pacing %s (RECOMP_FLIP_PACING=%s)\n",
                    m == 0 ? "off" : m == 2 ? "edge" : "on", e);
    }
    return mode;
}

/* The guest vblank count, and whether it is a running clock: vblanks are on
 * and the count moved within XBOX_FLIP_CLOCK_STALE_NS. Without it a hold
 * would only ever end on its timeout. */
static uint32_t flip_clock(uint64_t now_ns, int *ok)
{
    uint32_t c = xbox_VblankCount();
    if (c != s_vbl_count) {
        s_vbl_count = c;
        s_vbl_moved_ns = now_ns;
    }
    *ok = s_vbl_moved_ns && now_ns - s_vbl_moved_ns < XBOX_FLIP_CLOCK_STALE_NS;
    return c;
}

/* Is a flip being held for its vblank? For the title's thread: it only looks, the poll below releases it. */
int nv2a_pb_exec_flip_held(void)
{
    return *(volatile int *)&s_flip_hold.held;
}

/* Once per pass of the ack loop: 1 while a flip is held. */
int nv2a_pb_exec_flip_poll(void)
{
    uint64_t now;
    uint32_t c;
    int ok;

    if (!s_flip_hold.held)
        return 0;
    now = xbox_HostNowNs();
    c = flip_clock(now, &ok);
    return xbox_FlipHoldPoll(&s_flip_hold, c, now, ok);
}

/* The hold's line in the periodic [GPU] report, then reset. */
static void flip_hold_report(void)
{
    XboxFlipHold *h = &s_flip_hold;
    if (nv2a_pb_exec_flip_pacing() == 0)
        return;
    fprintf(stderr, "[GPU] flip hold: holds %u held_ms %.1f hold_timeouts %u"
            " clock_stops %u iv0 %u iv1 %u iv2 %u iv3 %u nonop %u"
            " counters_owned %u\n", h->holds, h->held_ns / 1e6, h->timeouts,
            h->clock_stops, h->iv[0], h->iv[1], h->iv[2], h->iv[3], h->nonop,
            xbox_Nv2aFrameCountersOwned());
    h->holds = h->timeouts = h->clock_stops = h->nonop = 0;
    h->iv[0] = h->iv[1] = h->iv[2] = h->iv[3] = 0;
    h->held_ns = 0;
}

static int s_exec_inited;
static uint64_t s_index_run_calls;
static uint64_t s_index_run_words16;
static uint64_t s_index_run_words32;
static uint64_t s_index_run_indices;

int nv2a_pb_exec_index_runs_enabled(void)
{
    static int enabled = -1;

    if (enabled < 0) {
        const char *value = getenv("RECOMP_PB_INDEX_RUNS");

        if (value && strcmp(value, "0") == 0) {
            enabled = 0;
        } else if (!value || !*value || strcmp(value, "1") == 0) {
            /* On by default: half the words of a busy Halo 2 frame are indices
             * (counted on Cairo Station, 2026-12-25). */
            enabled = 1;
        } else {
            fprintf(stderr, "[PB-INDEX-RUN] RECOMP_PB_INDEX_RUNS must be 0 or 1\n");
            abort();
        }
        if (enabled && nv2a_gpu_audit_enabled()) {
            enabled = 0;
            fprintf(stderr, "[PB-INDEX-RUN] scalar dispatch retained while GPU audit is enabled\n");
        } else if (enabled && value) {
            fprintf(stderr, "[PB-INDEX-RUN] non-incrementing index runs enabled\n");
        }
    }
    return enabled;
}

/* ARRAY_ELEMENT16/32 non-incrementing packet words after the executor has
 * initialized. The general dispatcher has no observable per-word work for
 * these methods beyond the register's final value and appending indices:
 * verbose output ignores them and frame-method tracing excludes the whole
 * bulk range. The audit requires every method word, so it disables this path.
 */
int nv2a_pb_exec_index_run(uint32_t method, const uint32_t *params,
                           uint32_t count)
{
    uint32_t i, buffered;

    if (!nv2a_pb_exec_index_runs_enabled() || !s_exec_inited || !count ||
        (method != NV097_ARRAY_ELEMENT16 &&
         method != NV097_ARRAY_ELEMENT32))
        return 0;

    s_index_run_calls++;
    s_reg[(method & 0x1FFCu) / 4] = params[count - 1];
    if (method == NV097_ARRAY_ELEMENT16)
        s_index_run_words16 += count;
    else
        s_index_run_words32 += count;

    if (!s_gpu.prim)
        return 1;
    if (method == NV097_ARRAY_ELEMENT16) {
        buffered = (NV_MAX_INDICES - s_gpu.idx_count) / 2;
        if (buffered > count)
            buffered = count;
        {
            uint32_t *d = s_gpu.idx + s_gpu.idx_count;
            for (i = 0; i < buffered; i++) {
                uint32_t word = params[i];
                d[i * 2] = word & 0xFFFFu;
                d[i * 2 + 1] = word >> 16;
            }
            s_gpu.idx_count += buffered * 2;
        }
        s_index_run_indices += (uint64_t)buffered * 2;
    } else {
        buffered = NV_MAX_INDICES - s_gpu.idx_count;
        if (buffered > count)
            buffered = count;
        memcpy(s_gpu.idx + s_gpu.idx_count, params,
               (size_t)buffered * sizeof *params);
        s_gpu.idx_count += buffered;
        s_index_run_indices += buffered;
    }
    return 1;
}

/* SET_TRANSFORM_CONSTANT(i), 0x0B80..0x0BFC on the 3D subchannel, without
 * the general dispatch. A title that skins or animates on the GPU uploads
 * these by the hundred thousand a frame -- most of its pushbuffer words --
 * and each one went through every early check in nv2a_pb_exec_method and the
 * whole range ladder of its default case before reaching the constant store.
 * The dispatcher does exactly three things with such a word: its one-time
 * setup, the register file, and nv2a_vsh_constant_word. This does the last
 * two, and leaves the word to the dispatcher (returns 0) until the setup has
 * run. RECOMP_PB_CONST_FAST=0 sends every word through the dispatcher. */
int nv2a_pb_exec_constant_word(uint32_t method, uint32_t param)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("RECOMP_PB_CONST_FAST");
        on = !(e && e[0] == '0');
    }
    if (!on || !s_exec_inited)
        return 0;
    GPU_AUDIT(nv2a_gpu_audit_method(0, method, param));
    s_reg[(method & 0x1FFCu) / 4] = param;
    nv2a_vsh_constant_word(param);
    return 1;
}

/* A run of SET_TRANSFORM_PROGRAM or SET_TRANSFORM_CONSTANT words on the 3D
 * subchannel (method .. method + 4 * n inside one of the two ranges): what the
 * dispatcher does with each, in one go. 0: not taken, send them one by one. */
int nv2a_pb_exec_transform_run(uint32_t method, const uint32_t *params, uint32_t n)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("RECOMP_PB_CONST_FAST");
        on = !(e && e[0] == '0') && !nv2a_gpu_audit_enabled();
    }
    if (!on || !s_exec_inited || !n || s_frame_stats_on > 0)
        return 0;
    memcpy(&s_reg[(method & 0x1FFCu) / 4], params, n * 4u);
    if (method >= 0x0B80u)
        nv2a_vsh_constant_words(params, n);
    else
        nv2a_vsh_program_words(params, n);
    return 1;
}

/* What most state words come to, looked up instead of found through the early
 * checks, the switch and the ladder of its default case. */
enum { FAST_NONE, FAST_STORE, FAST_ATTR_OFFSET, FAST_ATTR_FORMAT, FAST_IMM };
static uint8_t s_fast_kind[0x800];
static uint32_t *s_fast_dst[0x800];
static int s_fast_ready;                /* 1: the table may be used */

static void fast_store(uint32_t method, uint32_t *dst, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) {
        s_fast_kind[method / 4 + i] = FAST_STORE;
        s_fast_dst[method / 4 + i] = dst + i;
    }
}

static void fast_init(void)
{
    uint32_t m;

    fast_store(NV097_SET_COLOR_CLEAR_VALUE, &s_gpu.clear_color, 1);
    fast_store(NV097_SET_BLEND_ENABLE, &s_gpu.blend_enable, 1);
    fast_store(NV097_SET_BLEND_EQUATION, &s_gpu.blend_equation, 1);
    fast_store(NV097_SET_BLEND_COLOR, &s_gpu.blend_color, 1);
    fast_store(NV097_SET_BLEND_FUNC_SFACTOR, &s_gpu.blend_sfactor, 1);
    fast_store(NV097_SET_BLEND_FUNC_DFACTOR, &s_gpu.blend_dfactor, 1);
    fast_store(0x0358, &s_gpu.color_mask, 1);
    fast_store(0x0288, &s_gpu.rc.final0, 1);
    fast_store(0x028C, &s_gpu.rc.final1, 1);
    fast_store(0x1E20, &s_gpu.rc.final_c0, 1);
    fast_store(0x1E24, &s_gpu.rc.final_c1, 1);
    fast_store(0x1E70, &s_gpu.rc.stage_program, 1);
    fast_store(0x17F8, &s_gpu.clip_plane_mode, 1);
    fast_store(0x0300, &s_gpu.alpha_test, 1);
    fast_store(0x033C, &s_gpu.alpha_func, 1);
    fast_store(0x0340, &s_gpu.alpha_ref, 1);
    fast_store(0x02A4, &s_gpu.fog_enable, 1);
    fast_store(0x02A8, &s_gpu.fog_color, 1);
    fast_store(0x029C, &s_gpu.fog_mode, 1);
    fast_store(0x030C, &s_gpu.depth_test, 1);
    fast_store(0x0354, &s_gpu.depth_func, 1);
    fast_store(0x035C, &s_gpu.depth_mask, 1);
    fast_store(0x0214, &s_gpu.zeta_offset, 1);
    fast_store(0x1D8C, &s_gpu.zstencil_clear, 1);
    fast_store(0x0260, s_gpu.rc.alpha_icw, 8);
    fast_store(0x0AC0, s_gpu.rc.color_icw, 8);
    fast_store(0x1E40, s_gpu.rc.color_ocw, 8);
    fast_store(0x0AA0, s_gpu.rc.alpha_ocw, 8);
    fast_store(0x0A60, s_gpu.rc.factor0, 8);
    fast_store(0x0A80, s_gpu.rc.factor1, 8);
    for (m = 0; m < NV_VERTEX_ATTRS; m++) {
        s_fast_kind[NV097_SET_VERTEX_DATA_ARRAY_OFFSET / 4 + m] = FAST_ATTR_OFFSET;
        s_fast_kind[NV097_SET_VERTEX_DATA_ARRAY_FORMAT / 4 + m] = FAST_ATTR_FORMAT;
    }
    /* SET_VERTEX_DATA2F/2S/4UB/4S/4F: current vertex values, no case of their own */
    for (m = NV097_SET_VERTEX_DATA2F_M; m < 0x1B00u; m += 4)
        s_fast_kind[m / 4] = FAST_IMM;
    s_fast_ready = 1;
}

/* 1: done, exactly as the dispatcher would have. */
static int fast_method(uint32_t method, uint32_t param)
{
    uint32_t r = method / 4;

    switch (s_fast_kind[r]) {
    case FAST_STORE:
        s_reg[r] = param;
        *s_fast_dst[r] = param;
        return 1;
    case FAST_ATTR_OFFSET:
        s_reg[r] = param;
        s_gpu.attr[r - NV097_SET_VERTEX_DATA_ARRAY_OFFSET / 4].offset = dma_resolve(param);
        return 1;
    case FAST_ATTR_FORMAT: {
        VertexAttr *a = &s_gpu.attr[r - NV097_SET_VERTEX_DATA_ARRAY_FORMAT / 4];
        s_reg[r] = param;
        a->type   =  param        & 0x0F;
        a->size   = (param >> 4)  & 0x0F;
        if (a->size == 7)                       /* SIZE_3W */
            a->size = 3;
        a->stride = (param >> 8)  & 0xFF;
        return 1;
    }
    case FAST_IMM:
        s_reg[r] = param;
        if (!imm_vertex_method(method, param))
            note_unhandled(0, method, param);
        return 1;
    default:
        return 0;
    }
}

/* The methods fast_method does not take. A function of its own, so that the many it does take (600,000 a second) do not
 * pay for this one's large stack frame. */
static NV_NOINLINE void exec_method_full(uint32_t subch, uint32_t method, uint32_t param);

void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param)
{
    if (s_fast_ready > 0 && subch == 0 && method < 0x2000u && !(method & 3u)
        && s_ftrace != 2 && fast_method(method, param))
        return;
    exec_method_full(subch, method, param);
}

static NV_NOINLINE void exec_method_full(uint32_t subch, uint32_t method, uint32_t param)
{
    GPU_AUDIT(nv2a_gpu_audit_method(subch, method, param));
    /* BACK_END_WRITE_SEMAPHORE_RELEASE. The title's pointer already names the
     * semaphore word; SET_SEMAPHORE_OFFSET is not added (in X-Men Legends it
     * held 0xFF000000 at times, which put the write outside guest memory). */
    if (subch == 0 && method == 0x1D70) {
        if (s_semaphore_handler && s_semaphore_handler(param)) {
            GPU_AUDIT(nv2a_gpu_audit_semaphore(NV2A_AUDIT_SEMAPHORE_DIRECT));
            return;
        }
        uint32_t sem_va = semaphore_target();
        if (sem_va) {
            uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
            *(volatile uint32_t *)(mem + sem_va) = param;
            GPU_AUDIT(nv2a_gpu_audit_semaphore(NV2A_AUDIT_SEMAPHORE_DIRECT));
            return;
        }
        GPU_AUDIT(nv2a_gpu_audit_semaphore(NV2A_AUDIT_SEMAPHORE_NO_TARGET));
    }
    if (!s_exec_inited) {
        const char *window_clip = getenv("RECOMP_WINDOW_CLIP");
        const char *software_cull = getenv("RECOMP_CULL_FACE");
        const char *program_near_zero = getenv("RECOMP_PROGRAM_NEAR_ZERO");
        const char *near_z = getenv("RECOMP_CLIP_NEAR_Z");

        if (window_clip && *window_clip &&
            strcmp(window_clip, "0") != 0 && strcmp(window_clip, "1") != 0) {
            fprintf(stderr, "[GPU] RECOMP_WINDOW_CLIP must be 0 or 1\n");
            abort();
        }
        if (software_cull && *software_cull &&
            strcmp(software_cull, "0") != 0 && strcmp(software_cull, "1") != 0) {
            fprintf(stderr, "[GPU] RECOMP_CULL_FACE must be 0 or 1\n");
            abort();
        }
        if (program_near_zero && *program_near_zero &&
            strcmp(program_near_zero, "0") != 0 && strcmp(program_near_zero, "1") != 0 &&
            strcmp(program_near_zero, "hud") != 0) {
            fprintf(stderr, "[GPU] RECOMP_PROGRAM_NEAR_ZERO must be 0, 1, or hud\n");
            abort();
        }
        if (program_near_zero &&
            (strcmp(program_near_zero, "1") == 0 ||
             strcmp(program_near_zero, "hud") == 0) &&
            near_z && near_z[0] == '0') {
            fprintf(stderr, "[GPU] RECOMP_PROGRAM_NEAR_ZERO requires RECOMP_CLIP_NEAR_Z"
                            " to remain enabled\n");
            abort();
        }
        s_exec_inited = 1;
        (void)frame_stats_on();      /* before the first constant upload */
        s_gpu.window_clip_enabled = window_clip && strcmp(window_clip, "1") == 0;
        s_gpu.software_cull_enabled = software_cull && strcmp(software_cull, "1") == 0;
        s_gpu.program_near_mode =
            program_near_zero && strcmp(program_near_zero, "1") == 0 ? NV_PROGRAM_NEAR_ZERO :
            program_near_zero && strcmp(program_near_zero, "hud") == 0 ? NV_PROGRAM_NEAR_HUD :
            NV_PROGRAM_NEAR_LEGACY;
        check_software_backend(s_backend);
        if (s_gpu.window_clip_enabled)
            fprintf(stderr, "[GPU] experimental window clipping enabled"
                            " (software rasterizer or capable back end)\n");
        if (s_gpu.software_cull_enabled)
            fprintf(stderr, "[GPU] experimental face culling enabled"
                            " (software rasterizer only)\n");
        if (s_gpu.program_near_mode == NV_PROGRAM_NEAR_ZERO)
            fprintf(stderr, "[GPU] experimental programmable screen-zero near plane enabled"
                            " (software rasterizer or capable back end)\n");
        else if (s_gpu.program_near_mode == NV_PROGRAM_NEAR_HUD)
            fprintf(stderr, "[GPU] HUD-safe programmable near plane enabled;"
                            " zero-depth additive draws remain clipped\n");
        s_gpu.aa_sx = s_gpu.aa_sy = 1.0f;
        /* Stencil state as the hardware resets it: GL_ALWAYS, masks 0xFF,
         * GL_KEEP, until the title says otherwise. */
        s_reg[0x0364 / 4] = 0x207u;                            /* FUNC */
        s_reg[0x0360 / 4] = s_reg[0x036C / 4] = 0xFFu;         /* MASK, FUNC_MASK */
        s_reg[0x0370 / 4] = s_reg[0x0374 / 4] = s_reg[0x0378 / 4] = 0x1E00u;
        s_gpu.color_mask = 0x01010101u;           /* all channels, as reset */
        {
            int i;
            for (i = 0; i < NV_VERTEX_ATTRS; i++)
                s_gpu.imm_attr[i][3] = 1.0f;
        }
        s_gpu.min_x = s_gpu.min_y = 1e30f;
        s_gpu.max_x = s_gpu.max_y = -1e30f;
    }
    if (subch == 0)                        /* the 3D class's register file */
        s_reg[(method & 0x1FFCu) / 4] = param;
    /* Bring-up: the first parameters each surface method carries. A wrong
     * pitch or clip is indistinguishable from a method never arriving unless
     * the values are visible. Cached: this runs for every method, and an
     * uncached getenv here was a quarter of the executor's time. */
    static int verbose = -1;
    if (verbose < 0)
        verbose = getenv("RECOMP_PB_EXEC_VERBOSE") != NULL;
    if (!s_fast_ready) {
        const char *e = getenv("RECOMP_PB_METHOD_FAST");
        if (verbose || nv2a_gpu_audit_enabled() || (e && e[0] == '0'))
            s_fast_ready = -1;
        else
            fast_init();
    }
    if (verbose) {
        static int shown[8];
        int slot = -1;
        switch (method) {
        case NV097_SET_SURFACE_CLIP_HORIZONTAL: slot = 0; break;
        case NV097_SET_SURFACE_CLIP_VERTICAL:   slot = 1; break;
        case NV097_SET_SURFACE_FORMAT:          slot = 2; break;
        case NV097_SET_SURFACE_PITCH:           slot = 3; break;
        case NV097_SET_SURFACE_COLOR_OFFSET:    slot = 4; break;
        case NV097_SET_COLOR_CLEAR_VALUE:       slot = 5; break;
        case NV097_CLEAR_SURFACE:               slot = 6; break;
        default: break;
        }
        if (slot >= 0 && shown[slot]++ < 4)
            fprintf(stderr, "  [GPU] subch %u method 0x%04X param 0x%08X\n",
                    subch, method, param);
    }

    if (s_ftrace == 2) {
        /* RECOMP_FRAME_TRACE_METHODS: every method of the traced frame,
         * less the bulk (vertex data, program and constant uploads). */
        static int all = -1;
        if (all < 0)
            all = getenv("RECOMP_FRAME_TRACE_METHODS") != NULL;
        if (all && !(method >= 0x1800 && method < 0x1A00)
            && !(method >= 0x0B00 && method < 0x0C00))
            fprintf(stderr, "[FTRACE]   m %u:%04X = %08X%c", subch, method,
                    param, 10);
    }
    if (subch == 0 && method >= NV_TEX_FIRST && method <= NV_TEX_LAST) {
        tex_stage_method(method, param);
        return;
    }
    /* XDK D3D's KickOff (found in a title's statically linked D3D, which
     * reads it back; see d3d8ltcg-device-context.md) ends every kick with
     * method 0x0310 on subchannel 5:
     *
     *     ((pushbuffer_address * 8 | (fence & 0x1F)) << 2) | (wrap & 3)
     *
     * The GPU latches it into PGRAPH 0x400B10, and D3D waits there for the
     * kick's fence bits. Unmodelled, 0x400B10 read 0 and the wait ended only
     * when the semaphore happened to be a multiple of 32. (DMA_GET, which D3D
     * reads next, is published by the walk itself; see nv2a_pb_scan.c. The
     * marker's own address is behind the executor's read position, so it is
     * not used for that.)
     *
     * D3D compares the latch's fence bits with the semaphore, so the two have
     * to tell the same story. When a back end names the semaphore the
     * executor writes it from the title's own releases, and the marker agrees
     * with it. A project that mirrors the title's fence instead (the runtime
     * writes "everything submitted is consumed" into the word,
     * xbox_Nv2aMirrorFence) holds D3D's own submitted counter there, which
     * the marker's fence bits do not match, and D3D's wait then lasts for
     * ever: the title froze at the first screen whose walk was long enough to
     * enter it. So for a mirrored fence the latch carries the mirror's fence
     * bits and the marker's address, which is what a GPU that had consumed
     * everything would report. */
    if (method == 0x0310 && subch == 5 && nv2a_pb_dma_walk()) {
        volatile uint32_t *r = xbox_Nv2aRegPtr(0x400B10);

        if (!r)
            return;
        if (!semaphore_target()) {
            uint32_t va = xbox_Nv2aFenceWordVa();

            if (va) {
                uint32_t sem = *(volatile uint32_t *)
                               ((uint8_t *)xbox_GetMemoryOffset() + va);
                param = (param & ~0x7Cu) | ((sem & 0x1Fu) << 2);
            }
        }
        *r = param;
        return;
    }
    if (subch != 0) {                      /* 3D class lives on subchannel 0 */
        note_unhandled(subch, method, param);
        return;
    }
    switch (method) {
    case NV097_SET_SURFACE_CLIP_HORIZONTAL:
        s_gpu.clip_raw_h = param;
        surface_apply_clip();
        break;
    case NV097_SET_SURFACE_CLIP_VERTICAL:
        s_gpu.clip_raw_v = param;
        surface_apply_clip();
        break;
    case NV097_SET_SURFACE_FORMAT:
        s_gpu.format = param;
        surface_apply_clip();
        break;
    case NV097_SET_WINDOW_CLIP_TYPE:
        if (s_gpu.window_clip_enabled)
            s_gpu.window_clip.exclusive = param & 1u;
        else
            note_unhandled(subch, method, param);
        break;
    case 0x1D98:                       /* SET_CLEAR_RECT_HORIZONTAL */
        s_gpu.clear_rect_h = param;
        s_gpu.clear_rect_set |= 1;
        break;
    case 0x1D9C:                       /* SET_CLEAR_RECT_VERTICAL */
        s_gpu.clear_rect_v = param;
        s_gpu.clear_rect_set |= 2;
        break;
    case NV097_SET_SURFACE_PITCH:
        s_gpu.pitch = param & 0xFFFF;      /* colour pitch; zeta is the top half */
        break;
    case NV097_SET_SURFACE_COLOR_OFFSET:
        if (s_ftrace == 2)
            fprintf(stderr, "[FTRACE] color offset -> %08X%c", param, 10);
        s_gpu.color_offset = param;
        break;
    case NV097_SET_COLOR_CLEAR_VALUE:
        s_gpu.clear_color = param;
        break;
    case NV097_SET_BLEND_ENABLE:
        s_gpu.blend_enable = param;
        break;
    case NV097_SET_CULL_FACE_ENABLE:
        if (s_gpu.software_cull_enabled)
            s_gpu.cull.enabled = param & 1u;
        else
            note_unhandled(subch, method, param);
        break;
    case NV097_SET_CULL_FACE:
        if (s_gpu.software_cull_enabled) {
            if (param != 0x404u && param != 0x405u && param != 0x408u) {
                fprintf(stderr, "[GPU] invalid cull face 0x%08X\n", param);
                abort();
            }
            s_gpu.cull.face = param;
            s_gpu.cull.programmed |= 1;
        } else {
            note_unhandled(subch, method, param);
        }
        break;
    case NV097_SET_FRONT_FACE:
        if (s_gpu.software_cull_enabled) {
            if (param != 0x900u && param != 0x901u) {
                fprintf(stderr, "[GPU] invalid front face 0x%08X\n", param);
                abort();
            }
            s_gpu.cull.front = param;
            s_gpu.cull.programmed |= 2;
        } else {
            note_unhandled(subch, method, param);
        }
        break;
    case NV097_SET_BLEND_EQUATION:
        s_gpu.blend_equation = param;
        break;
    case 0x0358:                                  /* SET_COLOR_MASK */
        s_gpu.color_mask = param;
        break;

    /* Register combiners. */
    case 0x0288: s_gpu.rc.final0 = param; break;  /* SPECULAR_FOG_CW0 */
    case 0x028C: s_gpu.rc.final1 = param; break;  /* SPECULAR_FOG_CW1 */
    case 0x1E20: s_gpu.rc.final_c0 = param; break;/* SPECULAR_FOG_FACTOR */
    case 0x1E24: s_gpu.rc.final_c1 = param; break;
    case 0x1E60:                                  /* COMBINER_CONTROL */
        s_gpu.rc.control = param;
        s_gpu.rc_seen = 1;
        break;
    case 0x1E70: s_gpu.rc.stage_program = param; break;
    case 0x17F8: s_gpu.clip_plane_mode = param; break;

    /* Alpha test and fog. */
    case 0x0300: s_gpu.alpha_test = param; break;
    case 0x033C: s_gpu.alpha_func = param; break;
    case 0x0340: s_gpu.alpha_ref = param; break;
    case 0x02A4: s_gpu.fog_enable = param; break;
    case 0x02A8: s_gpu.fog_color = param; break;  /* R in bits 0-7 */
    case 0x029C: s_gpu.fog_mode = param; break;
    case 0x09C0: memcpy(&s_gpu.fog_param[0], &param, 4); break;
    case 0x09C4: memcpy(&s_gpu.fog_param[1], &param, 4); break;
    case 0x17C8:                                  /* CLEAR_REPORT_VALUE */
        s_gpu.zpass_count = 0;
        if (backend_draws() && s_xbackend && s_xbackend->zpass)
            s_xbackend->zpass(NV2A_ZPASS_CLEAR);
        break;
    case 0x17CC:                                  /* SET_ZPASS_PIXEL_COUNT_ENABLE */
        if (backend_draws() && s_xbackend && s_xbackend->zpass
            && (param != 0) != (s_gpu.zpass_enable != 0))
            s_xbackend->zpass(param ? NV2A_ZPASS_BEGIN : NV2A_ZPASS_END);
        s_gpu.zpass_enable = param;
        break;
    case 0x17D0: {                                /* GET_REPORT */
        /* The GPU's answer to a visibility test: 16 bytes at the report
         * DMA offset -- a timestamp, the pixel count, and 0 for "done".
         * Never written, a title polling it (D3D's GetVisibilityTestResult
         * starts the slot at 0xFFFFFFFF) sees every test incomplete. Burnout
         * 3 culls its world with these, so the race's main view drew only
         * the sky while the cube-map passes, which do not test, drew it all.
         * The report DMA object starts at physical 0 here, as D3D sets it. */
        uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
        uint32_t at = dma_resolve(param & 0x00FFFFFFu);
        uint64_t stamp = (uint64_t)s_gpu.reports++ * 1000u;
        /* A back end draws the pixels, so it counts them. One that cannot
         * leaves the count at 0, which a culling title reads as hidden. */
        if (backend_draws() && s_xbackend && s_xbackend->zpass_report
            && s_xbackend->zpass_report(at, stamp))
            break;                                /* written when known */
        if (backend_draws()) {
            if (s_xbackend && s_xbackend->zpass_count) {
                s_gpu.zpass_count = s_xbackend->zpass_count();
            } else {
                static int said;
                if (!said++)
                    fprintf(stderr, "[GPU] visibility tests read 0 pixels: the registered"
                                    " back end does not count them (zpass_count)\n");
            }
        }
        memcpy(mem + at, &stamp, 8);
        memcpy(mem + at + 8, &s_gpu.zpass_count, 4);
        memset(mem + at + 12, 0, 4);
        break;
    }
    case NV097_SET_BLEND_COLOR:
        s_gpu.blend_color = param;
        break;
    case NV097_SET_BLEND_FUNC_SFACTOR:
        s_gpu.blend_sfactor = param;
        break;
    case NV097_SET_BLEND_FUNC_DFACTOR:
        s_gpu.blend_dfactor = param;
        break;
    case NV097_CLEAR_SURFACE: {
        int backend_depth_clear = backend_draws() && s_backend->clear;
        GPU_AUDIT(nv2a_gpu_audit_clear(param, s_gpu.clip_w, s_gpu.clip_h,
                    (uint32_t)s_gpu.clear_rect_set, s_gpu.clear_rect_h, s_gpu.clear_rect_v));
        if (s_ftrace == 2)
            fprintf(stderr, "[FTRACE] clear %X surf %08X %ux%u colour %08X%c",
                    param, s_gpu.color_offset, s_gpu.clip_w, s_gpu.clip_h,
                    s_gpu.clear_color, 10);
        if (nv2a_census_active()) {
            census_note_surface();
            nv2a_census_add("clear_flags", param, 0);
            nv2a_census_add("clear_surface", s_gpu.clip_w << 16 | s_gpu.clip_h, 0);
            if (param & 0x01)
                nv2a_census_add("depth_clear_backend", (uint32_t)backend_depth_clear, 0);
        }
        clear_surface(param);
        if ((param & 0x01) && !backend_depth_clear)
            zbuf_clear();
        break;
    }

    case NV097_SET_BEGIN_END: {
        int audit = nv2a_gpu_audit_enabled();
        if (param) {
            if (audit)
                nv2a_gpu_audit_begin(param);
            s_gpu.prim = param;
            s_gpu.idx_count = 0;
            s_gpu.inline_count = 0;
            s_gpu.imm_count = 0;
        } else {
            uint32_t culled = s_gpu.tris_culled, drawn = s_gpu.tris_drawn;
            uint32_t clipped = s_gpu.tris_behind, offscreen = s_gpu.tris_skipped_offscreen;
            uint32_t degenerate = s_gpu.xf_degenerate;
            if (audit && s_gpu.prim) {
                if (s_gpu.prim < NV_PRIM_TRIANGLES || s_gpu.prim > NV_PRIM_POLYGON) {
                    uint32_t state = (s_gpu.xf_mode & 3u) |
                        (s_gpu.composite_set ? 1u << 2 : 0) |
                        (s_gpu.color_mask & 0x01010101u ? 1u << 3 : 0) |
                        (s_gpu.depth_test ? 1u << 4 : 0) |
                        (s_gpu.depth_mask ? 1u << 5 : 0) |
                        (s_reg[0x032C / 4] ? 1u << 6 : 0) |
                        (s_gpu.blend_enable ? 1u << 7 : 0) |
                        (s_gpu.alpha_test ? 1u << 8 : 0) |
                        (s_gpu.window_clip_enabled ? 1u << 9 : 0) |
                        (s_gpu.zeta_offset ? 1u << 10 : 0);
                    nv2a_gpu_audit_drop(NV2A_AUDIT_UNSUPPORTED_PRIMITIVE);
                    nv2a_gpu_audit_unsupported_state(state, s_gpu.clip_w, s_gpu.clip_h);
                }
                if (!s_gpu.imm_count && !s_gpu.inline_count && !s_gpu.idx_count)
                    nv2a_gpu_audit_drop(NV2A_AUDIT_NO_VERTICES);
                if (!backend_draws()) {
                    uint32_t st, zeta = s_gpu.zeta_offset ? dma_resolve(s_gpu.zeta_offset) : 0;
                    for (st = 0; st < 4; st++)
                        if (s_gpu.texs[st].valid &&
                            (s_gpu.texs[st].color == 0x2E || s_gpu.texs[st].color == 0x41))
                            nv2a_gpu_audit_cpu_depth_binding(
                                st, s_gpu.texs[st].color,
                                zeta && s_gpu.texs[st].offset == zeta);
                }
            }
            /* Three ways a batch can have arrived, and only one is in use at
             * a time: vertices completed by SET_VERTEX4F, a payload written
             * with INLINE_ARRAY, or indices into the title's own arrays. */
            if (s_gpu.imm_count)
                draw_immediate();
            else if (s_gpu.inline_count)
                draw_inline_array();
            else
                draw_primitive();
            if (audit)
                nv2a_gpu_audit_end(s_gpu.tris_culled - culled, s_gpu.tris_drawn - drawn,
                                   s_gpu.tris_behind - clipped,
                                   s_gpu.tris_skipped_offscreen - offscreen,
                                   s_gpu.xf_degenerate - degenerate);
            s_gpu.prim = 0;
            s_gpu.inline_count = 0;
            s_gpu.imm_count = 0;
        }
        break;
    }

    case NV097_INLINE_ARRAY:
        /* Vertex data, not a pointer to it. Buffered rather than decoded here
         * because the format is only fully known at END. */
        if (s_gpu.prim)
            GPU_AUDIT(nv2a_gpu_audit_input(NV2A_AUDIT_INLINE, 1,
                                           s_gpu.inline_count < NV_MAX_INLINE));
        if (s_gpu.prim && s_gpu.inline_count < NV_MAX_INLINE)
            s_gpu.inline_buf[s_gpu.inline_count++] = param;
        break;

    case NV097_DRAW_ARRAYS: {
        /* The method this title actually draws with, and the reason the
         * executor reported zero draws while geometry was being submitted the
         * whole time: BEGIN_END arrived, END arrived, and in between came a
         * run description rather than the index list the draw path wanted, so
         * every batch ended with idx_count == 0 and was dropped in silence.
         *
         * Expanded into indices because that is what the rasteriser consumes,
         * and an implicit run is just the indices start..start+count-1. */
        uint32_t start = param & 0x00FFFFFFu;
        uint32_t count = ((param >> 24) & 0xFFu) + 1u;
        uint32_t i;

        if (!s_gpu.prim)
            break;
        GPU_AUDIT(nv2a_gpu_audit_input(NV2A_AUDIT_ARRAY, count,
                    count < NV_MAX_INDICES - s_gpu.idx_count
                        ? count : NV_MAX_INDICES - s_gpu.idx_count));
        for (i = 0; i < count && s_gpu.idx_count < NV_MAX_INDICES; i++)
            s_gpu.idx[s_gpu.idx_count++] = start + i;
        break;
    }

    case NV097_ARRAY_ELEMENT16:
        /* Two 16-bit indices per parameter word. */
        if (s_gpu.prim)
            GPU_AUDIT(nv2a_gpu_audit_input(NV2A_AUDIT_ARRAY, 2,
                                           s_gpu.idx_count + 2 <= NV_MAX_INDICES ? 2 : 0));
        if (s_gpu.prim && s_gpu.idx_count + 2 <= NV_MAX_INDICES) {
            s_gpu.idx[s_gpu.idx_count++] = (uint16_t)(param & 0xFFFF);
            s_gpu.idx[s_gpu.idx_count++] = (uint16_t)(param >> 16);
        }
        break;

    case NV097_ARRAY_ELEMENT32:             /* one index per parameter word */
        if (s_gpu.prim)
            GPU_AUDIT(nv2a_gpu_audit_input(NV2A_AUDIT_ARRAY, 1,
                                           s_gpu.idx_count < NV_MAX_INDICES));
        if (s_gpu.prim && s_gpu.idx_count < NV_MAX_INDICES)
            s_gpu.idx[s_gpu.idx_count++] = param;
        break;
    case NV097_NO_OPERATION:
        if (subch == 0 && param && s_software_method_handler &&
            s_software_method_handler(param))
            return;
        if (subch == 0 && param)
            xbox_Nv2aGraphSoftwareTrap(subch, method, param);
        /* Non-zero, it is one of D3D's software methods, which the GPU traps
         * to D3D's interrupt handler on the console. Only the swap's interval
         * matters here (nv2a_flip_hold.h); the rest stays a no-op. */
        if (!nv2a_pb_exec_flip_pacing()) {
            if (!imm_vertex_method(method, param))
                note_unhandled(subch, method, param);   /* as before the hold */
            break;
        }
        if (param)
            xbox_FlipHoldSwap(&s_flip_hold, param);
        return;

    case NV097_SET_FLIP_READ:
        if (s_ftrace == 2)
            fprintf(stderr, "[FTRACE] P_READ %u%c", param, 10);
        s_gpu.flip_read = param;
        return;

    case NV097_SET_FLIP_WRITE:
        if (s_ftrace == 2)
            fprintf(stderr, "[FTRACE] P_WRITE %u%c", param, 10);
        s_gpu.flip_write = param;
        return;

    case NV097_SET_FLIP_MODULO:
        s_gpu.flip_modulo = param;
        return;

    case NV097_FLIP_INCREMENT_WRITE:
        s_gpu.flip_write = s_gpu.flip_modulo
                         ? (s_gpu.flip_write + 1) % s_gpu.flip_modulo
                         : s_gpu.flip_write + 1;
        s_gpu.flips++;
        frame_trace_flip();
        return;

    case NV097_FLIP_STALL: {
        /* The flip is measured from the vblank the title swapped in (the
         * walk's start, s_walk_vbl); the hold's clock starts here, before
         * the present below: a vsynced present can hold this thread for a
         * host frame, and that time counts against the hold. */
        uint64_t stall_ns = xbox_HostNowNs();
        int clock_ok;
        uint32_t stall_vbl;
        (void)flip_clock(stall_ns, &clock_ok);
        stall_vbl = s_walk_vbl;
        if (s_ftrace == 2)
            fprintf(stderr, "[FTRACE] FLIP_STALL presenting %08X (color now %08X)%c",
                    s_gpu.drawn_offset, s_gpu.color_offset, 10);
        /* The stall ends when the buffer being read is the one just finished.
         * There is no scanout here to wait for, so that is now; when the
         * title may go on is the flip hold's (below). */
        s_gpu.flip_read = s_gpu.flip_write;
        if (s_gpu.drawn_offset && s_gpu.drawn_offset == s_gpu.color_offset)
            learn_swap_buf(s_gpu.drawn_offset);
        /* And this is a completed swap, which is what a title's own swap
         * counter counts -- see xbox_Nv2aFrameCounterFlip. */
        xbox_Nv2aFrameCounterFlip();
        if (s_backend_present_sync)
            s_backend_present_sync();
        /* Hand the window a copy of the frame just finished.
         *
         * The buffer the title has finished is the one the last batch drew
         * into, which is what drawn_offset holds and why it exists: by the
         * flip, color_offset has already moved to the next buffer. Copying
         * here, rather than letting the window read guest memory on its own
         * clock, is what stops it showing a surface the rasteriser is still
         * writing. */
        /* A back end that renders on the GPU puts the finished frame back
         * into guest memory first, so the presenter, the frame dumps and
         * the frame statistics see it (nv2a_backend_ext.h, readback). */
        {   /* RECOMP_FLIP_LOG=1: which buffer is presented vs the CRTC start (debug). */
            static int fl = -1;
            if (fl < 0) { const char *e = getenv("RECOMP_FLIP_LOG"); fl = e && e[0] == '1'; }
            if (fl && (s_gpu.flips % 120u) < 3u) {
                const uint8_t *m = (const uint8_t *)xbox_GetMemoryOffset();
                fprintf(stderr, "[FLIPLOG] flip %u drawn %08X color %08X pcrtc_start %08X read %u write %u mod %u%c",
                        (unsigned)s_gpu.flips, s_gpu.drawn_offset, s_gpu.color_offset,
                        *(const volatile uint32_t *)(m + 0xFD600800u),
                        (unsigned)s_gpu.flip_read, (unsigned)s_gpu.flip_write, (unsigned)s_gpu.flip_modulo, 10);
            }
        }
        /* An anti-aliased frame is shown from the buffer it was filtered into.
         * XDK D3D renders a multisampled frame into a supersampled buffer
         * (2x the pitch: 1280x960 for 640x480), and Present filters it into
         * the 640x480 front buffer with a textured draw, then flips that.
         * Halo 2's disc downloader then starts the next frame in the big
         * buffer before the flip is seen here, so "the buffer drawn last"
         * named the supersampled one and the window showed its top half
         * stretched. Scanout is the bound target in that case. */
        if (s_gpu.drawn_offset && s_gpu.color_offset && s_gpu.drawn_offset != s_gpu.color_offset
            && s_gpu.pitch && s_gpu.drawn_pitch == 2u * s_gpu.pitch) {
            s_gpu.drawn_offset = s_gpu.color_offset;
            s_gpu.drawn_pitch = s_gpu.pitch;
        }
        s_frame_in_guest = !backend_draws();
        if (backend_draws() && s_xbackend && s_xbackend->readback) {
            uint32_t done = s_gpu.drawn_offset ? s_gpu.drawn_offset : s_gpu.color_offset;
            RPZ_BEGIN(rpz_rb);
            if (done)
                s_frame_in_guest = s_xbackend->readback(dma_resolve(done));
            RPZ_END(RPZ_READBACK, rpz_rb);
        }
        {
            extern void xbox_FramebufferWindowFrameStats(uint32_t);
            static uint32_t draws_at_flip;
            xbox_FramebufferWindowFrameStats(s_gpu.draws - draws_at_flip);
            draws_at_flip = s_gpu.draws;
        }
        RPZ_BEGIN(rpz_present);
        if (s_gpu.pitch) {
            extern void xbox_FramebufferWindowPresent(uint32_t, uint32_t);
            uint32_t done = s_gpu.drawn_offset ? s_gpu.drawn_offset
                                               : s_gpu.color_offset;
            uint32_t pitch = s_gpu.drawn_offset ? s_gpu.drawn_pitch
                                                : s_gpu.pitch;
            if (done) {
                xbox_FramebufferWindowSet(dma_resolve(done), pitch);
                xbox_FramebufferWindowSetAA(s_gpu.aa_sy > 1.5f ? 2 : 1);
#if defined(_WIN32)
                if (presenter_capture_requested()) {
                    enum RecompPresentStats stats = RECOMP_PRESENT_STATS_DISABLED;
                    enum RecompPresentPixels pixels;
                    uint32_t volume = 0;
                    uint64_t index = 0;
                    RecompPresentTag tag;

                    if (!backend_draws())
                        pixels = RECOMP_PRESENT_PIXELS_CPU;
                    else if (s_frame_in_guest)
                        pixels = RECOMP_PRESENT_PIXELS_READBACK;
                    else if (s_xbackend && s_xbackend->readback)
                        pixels = RECOMP_PRESENT_PIXELS_READBACK_FAILED;
                    else
                        pixels = RECOMP_PRESENT_PIXELS_READBACK_UNAVAILABLE;
                    if (frame_stats_on())
                        stats = frame_stats_file_identity(&volume, &index)
                              ? RECOMP_PRESENT_STATS_READY : RECOMP_PRESENT_STATS_NO_ID;
                    tag = recomp_present_tag(stats, s_frame_stats.flips,
                                             volume, index, pixels);
                    if (tag.stats == RECOMP_PRESENT_STATS_EXHAUSTED) {
                        fprintf(stderr, "[PRESCAP] statistics flip ID exhausted; refusing capture\n");
                        abort();
                    }
                    xbox_FramebufferWindowPresentTagged(dma_resolve(done), pitch, &tag);
                } else
#endif
                xbox_FramebufferWindowPresent(dma_resolve(done), pitch);
            }
        }
        RPZ_END(RPZ_PRESENT, rpz_present);
        {
            /* Test: RECOMP_FLIP_HASH=<file> (and RECOMP_FLIP_TICK_VA=<hex>, a
             * title's tick counter): while the file exists, one line per flip
             * with the flip number, the counter and a hash of the frame's
             * pixels. Nothing is written to disk but the log, so the title
             * keeps its frame rate: frames of one tick with different hashes
             * show motion between ticks. */
            static const char *flag = (const char *)-1;
            static uint32_t tick_va;
            static unsigned poll;
            static int on;
            if (flag == (const char *)-1) {
                const char *t = getenv("RECOMP_FLIP_TICK_VA");
                flag = getenv("RECOMP_FLIP_HASH");
                tick_va = t ? (uint32_t)strtoul(t, NULL, 16) : 0;
            }
            if (flag && (poll++ & 7) == 0)
                on = GetFileAttributesA(flag) != INVALID_FILE_ATTRIBUTES;
            if (flag && on) {
                const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
                int drawn = s_gpu.drawn_offset != 0;
                uint32_t off = drawn ? s_gpu.drawn_offset : s_gpu.color_offset;
                uint32_t pitch = drawn ? s_gpu.drawn_pitch : s_gpu.pitch;
                uint32_t cx = drawn ? s_gpu.drawn_x : s_gpu.clip_x;
                uint32_t cy = drawn ? s_gpu.drawn_y : s_gpu.clip_y;
                uint32_t w = drawn ? s_gpu.drawn_w : s_gpu.clip_w;
                uint32_t h = drawn ? s_gpu.drawn_h : s_gpu.clip_h;
                uint32_t bpp = drawn ? s_gpu.drawn_bpp : surface_bpp();
                uint64_t hash = 1469598103934665603ull;
                uint32_t base, y, x, tick = 0;
                static uint8_t thumb[2][48][64];
                static int tcur;
                double change = 0, change_lr = 0;
                if (off && w && h && (bpp == 2 || bpp == 4) && pitch) {
                    base = dma_resolve(off);
                    if (guest_span_ok(base, (cy + h) * pitch)) {
                        for (y = 0; y < h; y += 2) {
                            const uint32_t *row = (const uint32_t *)(mem + base + (size_t)(cy + y) * pitch
                                                                     + (size_t)cx * bpp);
                            for (x = 0; x < w * bpp / 4; x += 2)
                                hash = (hash ^ row[x]) * 1099511628211ull;
                        }
                        if (bpp == 4) {    /* a 64x48 grey thumbnail; change = mean difference from the last one */
                            int ty, tx;
                            tcur ^= 1;
                            for (ty = 0; ty < 48; ty++)
                                for (tx = 0; tx < 64; tx++) {
                                    const uint8_t *px = mem + base + (size_t)(cy + ty * h / 48) * pitch
                                                        + (size_t)(cx + tx * w / 64) * 4;
                                    thumb[tcur][ty][tx] = (uint8_t)((px[0] + 2 * px[1] + px[2]) >> 2);
                                    change += abs((int)thumb[tcur][ty][tx] - (int)thumb[tcur ^ 1][ty][tx]);
                                    if (tx >= 32 && ty >= 24)    /* the lower right quarter (a first-person gun) */
                                        change_lr += abs((int)thumb[tcur][ty][tx] - (int)thumb[tcur ^ 1][ty][tx]);
                                }
                            change /= 64.0 * 48.0;
                            change_lr /= 32.0 * 24.0;
                        }
                    }
                }
                if (tick_va)
                    tick = *(volatile const uint32_t *)(mem + tick_va);
                fprintf(stderr, "[FLIPHASH] %u %u %016llx %.2f %.2f\n", s_gpu.flips, tick,
                        (unsigned long long)hash, change, change_lr);
            }
        }
        {
            /* Test: RECOMP_CLIP=1 keeps the last seconds of frames; Delete saves
             * them as a clip (recomp_clip.c). */
            static int clip = -1;
            if (clip < 0) {
                const char *e = getenv("RECOMP_CLIP");
                clip = e && e[0] == '1';
            }
            if (clip) {
                int drawn = s_gpu.drawn_offset != 0;
                uint32_t off = drawn ? s_gpu.drawn_offset : s_gpu.color_offset;
                uint32_t pitch = drawn ? s_gpu.drawn_pitch : s_gpu.pitch;
                uint32_t cx = drawn ? s_gpu.drawn_x : s_gpu.clip_x;
                uint32_t cy = drawn ? s_gpu.drawn_y : s_gpu.clip_y;
                uint32_t w = drawn ? s_gpu.drawn_w : s_gpu.clip_w;
                uint32_t h = drawn ? s_gpu.drawn_h : s_gpu.clip_h;
                uint32_t bpp = drawn ? s_gpu.drawn_bpp : surface_bpp();
                if (off && w && h && (bpp == 2 || bpp == 4) && pitch) {
                    uint32_t base = dma_resolve(off);
                    if (guest_span_ok(base, (cy + h) * pitch))
                        rclip_on_flip((const uint8_t *)xbox_GetMemoryOffset(), base, pitch, cx, cy, w, h, bpp,
                                      s_gpu.flips, 0);
                }
            }
        }
        {
            /* RECOMP_FB_DUMP_FLIPS: dump every presented frame, not one per
             * report -- a consecutive sequence, which is what a headless
             * recording (frames -> ffmpeg) needs. "1" dumps from boot; any
             * other value names a file, and frames are dumped while it
             * exists, so a capture can start mid-game without writing
             * gigabytes of menus first. */
            static const char *spec = (const char *)-1;
            if (spec == (const char *)-1)
                spec = getenv("RECOMP_FB_DUMP_FLIPS");
            if (spec) {
                int on = strcmp(spec, "1") == 0;
                if (!on) {
                    FILE *f = fopen(spec, "rb");
                    if (f) { fclose(f); on = 1; }
                }
                s_flip_dumping = on;
                if (on) {
                    uint32_t flip_id = 0;
                    if (flip_dump_with_id()) {
                        if (!frame_stats_on() || !s_frame_in_guest ||
                            s_frame_stats.flips == UINT32_MAX) {
                            fprintf(stderr, "[GPU] cannot tag framebuffer dump: "
                                            "frame statistics or guest pixels unavailable\n");
                            abort();
                        }
                        flip_id = s_frame_stats.flips + 1;
                    }
                    dump_surface_bmp(flip_id);
                }
            }
        }
        frame_stats_flip();
        if (g_rpz_on > 0) {        /* RECOMP_PERF_CSV */
            static uint32_t rpz_draws_at_flip;
            rpz_flip(s_gpu.draws - rpz_draws_at_flip);
            rpz_draws_at_flip = s_gpu.draws;
        }
        if (nv2a_census_active())
            nv2a_census_add("flip_surface", s_gpu.drawn_w << 16 | s_gpu.drawn_h, 0);
        nv2a_census_flip();
        GPU_AUDIT(nv2a_gpu_audit_flip(s_gpu.drawn_offset ? s_gpu.drawn_w : s_gpu.clip_w,
                                      s_gpu.drawn_offset ? s_gpu.drawn_h : s_gpu.clip_h,
                                      s_gpu.format));
        s_gpu.drawn_stale = 1;
        if (s_backend && s_backend->flip)
            s_backend->flip();

        if (verbose) {
            static unsigned n;
            if (n++ < 8) {
                fprintf(stderr, "  [GPU] flip %u: read=%u write=%u\n",
                        s_gpu.flips, s_gpu.flip_read, s_gpu.flip_write);
                fflush(stderr);
            }
        }
        /* Arm the hold. Not inside a pushbuffer CALL: the subroutine's
         * return lives in this walk alone, so the hold could not resume
         * there; that flip completes at once and still sets the count the
         * next one is measured from. The swap above (frame counter,
         * present) is counted now, when the hold is armed, not at its
         * release: what the title waits on is GET and the PFB flush, and
         * a title polling its swap counter sees the flip up to a vblank
         * early. */
        if (nv2a_pb_exec_flip_pacing()) {
            extern int nv2a_pb_scan_in_call(void);
            xbox_FlipHoldStall(&s_flip_hold, stall_vbl, stall_ns,
                               clock_ok && !nv2a_pb_scan_in_call());
        }
        return;
    }

    /* Vertex programs and their constants: forwarded as they arrive. */
    case 0x1E94:                                  /* TRANSFORM_EXECUTION_MODE */
        s_gpu.xf_mode = param;
        break;
    case 0x1E98:                                  /* _PROGRAM_CXT_WRITE_EN */
        nv2a_vsh_set_cxt_write(param);
        break;
    case 0x1E9C:                                  /* _PROGRAM_LOAD */
        nv2a_vsh_set_load_slot(param);
        break;
    case 0x1EA0:                                  /* _PROGRAM_START */
        nv2a_vsh_set_start_slot(param);
        break;
    case 0x1EA4:                                  /* _CONSTANT_LOAD */
        if (s_frame_stats_on > 0)
            frame_constants_mix(param | 0x80000000u);
        nv2a_vsh_set_constant_load(param);
        break;

    /* Fixed-function transform: the composite matrix, 16 floats. The viewport
     * offset arrives in the constant file, above. */
    case 0x0680: case 0x0684: case 0x0688: case 0x068C:
    case 0x0690: case 0x0694: case 0x0698: case 0x069C:
    case 0x06A0: case 0x06A4: case 0x06A8: case 0x06AC:
    case 0x06B0: case 0x06B4: case 0x06B8: case 0x06BC:
        memcpy(&s_gpu.composite[(method - 0x0680) / 4], &param, 4);
        s_gpu.composite_set = 1;
        break;

    /* Depth. */
    case 0x030C: s_gpu.depth_test = param; break; /* DEPTH_TEST_ENABLE */
    case 0x0354: s_gpu.depth_func = param; break; /* DEPTH_FUNC */
    case 0x035C: s_gpu.depth_mask = param; break; /* DEPTH_MASK */
    case 0x0214: s_gpu.zeta_offset = param; break;/* SURFACE_ZETA_OFFSET */
    case 0x1D8C: s_gpu.zstencil_clear = param; break; /* ZSTENCIL_CLEAR_VALUE */

    default:
        if ((method >= NV097_SET_WINDOW_CLIP_HORIZONTAL &&
             method < NV097_SET_WINDOW_CLIP_HORIZONTAL + NV2A_WINDOW_CLIP_COUNT * 4) ||
            (method >= NV097_SET_WINDOW_CLIP_VERTICAL &&
             method < NV097_SET_WINDOW_CLIP_VERTICAL + NV2A_WINDOW_CLIP_COUNT * 4)) {
            if (s_gpu.window_clip_enabled) {
                int vertical = method >= NV097_SET_WINDOW_CLIP_VERTICAL;
                uint32_t first = vertical ? NV097_SET_WINDOW_CLIP_VERTICAL
                                          : NV097_SET_WINDOW_CLIP_HORIZONTAL;
                nv2a_window_clip_write(&s_gpu.window_clip, vertical,
                                       (method - first) / 4, param);
            } else {
                note_unhandled(subch, method, param);
            }
            break;
        }
        if (method >= 0x0260 && method < 0x0280) {         /* ALPHA_ICW(i) */
            s_gpu.rc.alpha_icw[(method - 0x0260) / 4] = param;
            break;
        }
        if (method >= 0x0AC0 && method < 0x0AE0) {         /* COLOR_ICW(i) */
            s_gpu.rc.color_icw[(method - 0x0AC0) / 4] = param;
            break;
        }
        if (method >= 0x1E40 && method < 0x1E60) {         /* COLOR_OCW(i) */
            s_gpu.rc.color_ocw[(method - 0x1E40) / 4] = param;
            break;
        }
        if (method >= 0x0AA0 && method < 0x0AC0) {         /* ALPHA_OCW(i) */
            s_gpu.rc.alpha_ocw[(method - 0x0AA0) / 4] = param;
            break;
        }
        if (method >= 0x0A60 && method < 0x0A80) {         /* FACTOR0(i) */
            s_gpu.rc.factor0[(method - 0x0A60) / 4] = param;
            break;
        }
        if (method >= 0x0A80 && method < 0x0AA0) {         /* FACTOR1(i) */
            s_gpu.rc.factor1[(method - 0x0A80) / 4] = param;
            break;
        }
        /* SET_VIEWPORT_OFFSET / _SCALE. The GPU keeps these in the constant
         * file, at c[59] and c[58] -- exactly where the D3D epilogue reads
         * them -- so they are constants that happen to arrive by method.
         * Dropped, every vertex program put its whole batch at the origin:
         * no 3D anywhere, and a black car on the garage screen. */
        if (method >= 0x0A20 && method < 0x0A30) {
            nv2a_vsh_constant_component(59, (method - 0x0A20) / 4, param);
            break;
        }
        if (method >= 0x0AF0 && method < 0x0B00) {
            nv2a_vsh_constant_component(58, (method - 0x0AF0) / 4, param);
            break;
        }
        /* The rest of the transform context that shares the constant file:
         * SET_FOG_PLANE is c[57] and SET_EYE_POSITION c[56]. Vertex programs
         * read them like any constant -- SSX 3's shadow-caster program takes
         * its colour from c[57] -- and dropped, they read whatever an earlier
         * constant upload left there: half its shadow maps came out opaque. */
        if (method >= 0x09D0 && method < 0x09E0) {         /* SET_FOG_PLANE */
            nv2a_vsh_constant_component(57, (method - 0x09D0) / 4, param);
            break;
        }
        if (method >= 0x0A50 && method < 0x0A60) {         /* SET_EYE_POSITION */
            nv2a_vsh_constant_component(56, (method - 0x0A50) / 4, param);
            break;
        }
        if (method >= 0x0B00 && method < 0x0B80) {    /* TRANSFORM_PROGRAM(i) */
            nv2a_vsh_program_word(param);
            break;
        }
        if (method >= 0x0B80 && method < 0x0C00) {    /* TRANSFORM_CONSTANT(i) */
            if (s_frame_stats_on > 0)
                frame_constants_mix(param);
            nv2a_vsh_constant_word(param);
            break;
        }
        if (method >= NV_TEX_FIRST && method <= NV_TEX_LAST)
            record_tex_reg(method, param);
        if (method >= NV097_SET_VERTEX_DATA_ARRAY_OFFSET
                && method < NV097_SET_VERTEX_DATA_ARRAY_OFFSET + NV_VERTEX_ATTRS * 4) {
            /* Resolved here, once, so every consumer -- the rasteriser's
             * attribute reads and the diagnostics alike -- sees the same
             * address. A vertex array offset is a DMA-object offset exactly
             * like a surface offset: physical, and addressable only through
             * the window when it names contiguous memory. */
            s_gpu.attr[(method - NV097_SET_VERTEX_DATA_ARRAY_OFFSET) / 4].offset =
                dma_resolve(param);
        } else if (method >= NV097_SET_VERTEX_DATA_ARRAY_FORMAT
                && method < NV097_SET_VERTEX_DATA_ARRAY_FORMAT + NV_VERTEX_ATTRS * 4) {
            VertexAttr *a = &s_gpu.attr[(method - NV097_SET_VERTEX_DATA_ARRAY_FORMAT) / 4];
            a->type   =  param        & 0x0F;
            a->size   = (param >> 4)  & 0x0F;
            if (a->size == 7)                   /* SIZE_3W */
                a->size = 3;
            a->stride = (param >> 8)  & 0xFF;
        } else if (!imm_vertex_method(method, param)) {
            note_unhandled(subch, method, param);
        }
        break;
    }
}

#ifdef NV2A_PB_INDEX_RUNS_TEST
uint32_t nv2a_pb_exec_index_run_test(uint32_t method, const uint32_t *params,
                                     uint32_t count, uint32_t initial_count,
                                     int active, int run, uint32_t *indices,
                                     uint32_t capacity, uint32_t *last_register)
{
    uint32_t i, copied, result;

    if (initial_count > NV_MAX_INDICES)
        return UINT32_MAX;
    s_gpu.prim = active ? 5 : 0;
    s_gpu.idx_count = initial_count;
    for (i = 0; i < initial_count; i++)
        s_gpu.idx[i] = 0xF0000000u | i;
    if (run) {
        if (!nv2a_pb_exec_index_run(method, params, count)) {
            result = UINT32_MAX;
            goto done;
        }
    } else {
        for (i = 0; i < count; i++)
            nv2a_pb_exec_method(0, method, params[i]);
    }
    copied = s_gpu.idx_count < capacity ? s_gpu.idx_count : capacity;
    if (copied)
        memcpy(indices, s_gpu.idx, (size_t)copied * sizeof *indices);
    if (last_register)
        *last_register = s_reg[(method & 0x1FFCu) / 4];
    result = s_gpu.idx_count;
done:
    s_gpu.prim = 0;
    s_gpu.idx_count = 0;
    return result;
}
#endif

/* Find where the title actually wrote its quad.
 *
 * The GPU is pointed at a buffer that stays zero, which says the data went
 * somewhere else -- and the only way to find somewhere else is to look for the
 * data. A screen-space quad for a 640x480 target contains 640.0f and 480.0f as
 * floats, which is a distinctive enough pair to search guest RAM for. Whatever
 * address that turns up is where the title's writes are landing, and the
 * difference from the programmed offset is the bug. */
static void find_quad_vertices(void)
{
    const uint32_t W = 0x44200000u;   /* 640.0f */
    const uint32_t H = 0x43F00000u;   /* 480.0f */
    const uint32_t *ram = (const uint32_t *)xbox_GetMemoryOffset();
    uint32_t i, hits = 0;

    fprintf(stderr, "[GPU] searching guest RAM for 640.0f/480.0f pairs...\n");
    for (i = 0x1000 / 4; i < (0x04000000u / 4) - 8 && hits < 12; i++) {
        if (ram[i] != W && ram[i] != H)
            continue;
        /* Both values within a few words of each other: a lone 640.0f is
         * common, the pair much less so. */
        {
            int has_w = 0, has_h = 0;
            uint32_t k;
            for (k = 0; k < 8; k++) {
                if (ram[i + k] == W) has_w = 1;
                if (ram[i + k] == H) has_h = 1;
            }
            if (!has_w || !has_h)
                continue;
        }
        hits++;
        fprintf(stderr, "  [GPU]   0x%08X:", i * 4);
        {
            uint32_t k;
            for (k = 0; k < 8; k++)
                fprintf(stderr, " %08X", ram[i + k]);
        }
        fprintf(stderr, "\n");
        i += 8;
    }
    if (!hits)
        fprintf(stderr, "  [GPU]   none found -- the quad is not in RAM in"
                        " that form\n");
    fflush(stderr);
}

/* Locate NaN-filled transform matrices in guest RAM.
 *
 * A matrix arriving as NaN says the maths went wrong somewhere upstream, and
 * the only way to find where is to find the matrix and watch who writes it.
 * Three consecutive real-indefinite values is a distinctive enough signature:
 * ordinary data does not contain runs of 0xFFC00000. */
static void find_nan_matrices(void)
{
    const uint32_t NAN_NEG = 0xFFC00000u;
    const uint32_t *ram = (const uint32_t *)xbox_GetMemoryOffset();
    uint32_t i, hits = 0;

    fprintf(stderr, "[GPU] searching guest RAM for NaN matrices...\n");
    for (i = 0x1000 / 4; i < (0x04000000u / 4) - 20 && hits < 10; i++) {
        if (ram[i] != NAN_NEG || ram[i + 1] != NAN_NEG || ram[i + 2] != NAN_NEG)
            continue;
        hits++;
        fprintf(stderr, "  [GPU]   0x%08X:", i * 4);
        {
            uint32_t k;
            for (k = 0; k < 16; k++)
                fprintf(stderr, " %08X", ram[i + k]);
        }
        fprintf(stderr, "\n");
        i += 16;
    }
    if (!hits)
        fprintf(stderr, "  [GPU]   none in RAM -- the NaNs are computed into"
                        " registers, not stored\n");
    fflush(stderr);
}

/* Print guest dwords named by RECOMP_PEEK, as hex and as float.
 *
 * Chasing a value backwards means reading it, and a value that is only wrong
 * for one frame in a thousand cannot be caught by stopping. Both
 * interpretations are printed because the question is usually "is this a
 * pointer or a number", and guessing wrong costs a run. */
static void peek_addresses(void)
{
    const char *spec = getenv("RECOMP_PEEK");
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    char buf[256];
    char *tok, *ctx = NULL;

    if (!spec)
        return;
    strncpy(buf, spec, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    for (tok = strtok_s(buf, ",", &ctx); tok; tok = strtok_s(NULL, ",", &ctx)) {
        uint32_t va = (uint32_t)strtoul(tok, NULL, 0);
        uint32_t v;
        float f;
        if (va < 0x1000u || va >= 0x04000000u)
            continue;
        v = *(const uint32_t *)(mem + va);
        memcpy(&f, &v, 4);
        fprintf(stderr, "  [PEEK] 0x%08X = %08X  (%g)\n", va, v, f);
    }
    fflush(stderr);
}

/* Walk a pointer chain and print every step.
 *
 * RECOMP_PEEK_CHAIN="0x1315A8,8,0x10,0" starts at that address, and for each
 * offset dereferences the current pointer and adds it. Following a chain by
 * hand costs one run per level; this costs one run for the whole chain, and
 * prints where it goes wrong when a level is null.
 */
static void peek_chain(void)
{
    const char *spec = getenv("RECOMP_PEEK_CHAIN");
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    char buf[256], *tok, *ctx = NULL;
    uint32_t cur = 0;
    int step = 0;

    if (!spec)
        return;
    strncpy(buf, spec, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;

    for (tok = strtok_s(buf, ",", &ctx); tok; tok = strtok_s(NULL, ",", &ctx)) {
        uint32_t off = (uint32_t)strtoul(tok, NULL, 0);
        if (step == 0) {
            cur = off;
            fprintf(stderr, "  [CHAIN] start 0x%08X\n", cur);
        } else {
            if (cur < 0x1000u || cur + 4 >= 0x04000000u) {
                fprintf(stderr, "  [CHAIN] step %d: 0x%08X is not a guest"
                                " pointer -- chain ends\n", step, cur);
                return;
            }
            cur = *(const uint32_t *)(mem + cur) + off;
            fprintf(stderr, "  [CHAIN] step %d: deref +0x%X -> 0x%08X\n",
                    step, off, cur);
        }
        step++;
    }
    if (cur >= 0x1000u && cur + 4 < 0x04000000u)
        fprintf(stderr, "  [CHAIN] final value at 0x%08X = 0x%08X\n",
                cur, *(const uint32_t *)(mem + cur));
    fflush(stderr);
}

void nv2a_pb_exec_report(void)
{
    peek_addresses();
    peek_chain();
    if (getenv("RECOMP_FIND_NAN")) {
        /* Every report, not once: the matrix is fine early on and only turns
         * to NaN later, so a single scan at startup finds nothing and says
         * nothing. */
        find_nan_matrices();
    }
    if (getenv("RECOMP_FIND_QUAD")) {
        static int done;
        if (!done) { done = 1; find_quad_vertices(); }
    }
    int i, j;

    {
        /* Frames per second of guest time, from flips between reports. */
        static uint32_t last_flips;
        static unsigned long last_ms;
        unsigned long now = (unsigned long)(clock() * 1000.0 / CLOCKS_PER_SEC);
        if (last_ms && now > last_ms)
            fprintf(stderr, "[GPU] %.2f fps (%u flips)%c",
                    (s_gpu.flips - last_flips) * 1000.0 / (now - last_ms),
                    s_gpu.flips, 10);
        last_flips = s_gpu.flips;
        last_ms = now;
        rpz_usage_report();     /* [USAGE]: CPU and GPU use */
    }
    flip_hold_report();
    nv2a_census_write();
    GPU_AUDIT(nv2a_gpu_audit_write());
    if (getenv("RECOMP_PB_INDEX_RUNS") && nv2a_pb_exec_index_runs_enabled())
        fprintf(stderr, "[PB-INDEX-RUN] calls=%llu words16=%llu words32=%llu"
                        " indices_buffered=%llu\n",
                (unsigned long long)s_index_run_calls,
                (unsigned long long)s_index_run_words16,
                (unsigned long long)s_index_run_words32,
                (unsigned long long)s_index_run_indices);
    if (s_frame_stats_on > 0) {
        uint32_t flips, distinct, unknown;
        nv2a_frame_stats_take_report(&s_frame_stats, &flips, &distinct, &unknown);
        fprintf(stderr, "[GPU] frames since last report: %u flips, %u distinct,"
                        " %u unknown\n", flips, distinct, unknown);
    }
    if (!log_verbose()) {      /* the per-pass detail below is for development logs */
        fflush(stderr);
        return;
    }
    fprintf(stderr, "[GPU] surface 0x%08X pitch %u clip %ux%u+%u+%u"
                    " clears %u | %u unhandled methods (%d distinct)\n",
            s_gpu.color_offset, s_gpu.pitch, s_gpu.clip_w, s_gpu.clip_h,
            s_gpu.clip_x, s_gpu.clip_y, s_gpu.clears,
            s_gpu.unhandled_total, s_unhandled_count);
    fprintf(stderr, "[GPU] draws %u (%u with coordinates), %u indices;"
                    " x %.1f..%.1f  y %.1f..%.1f\n",
            s_gpu.draws, s_gpu.nonzero_draws, s_gpu.verts,
            s_gpu.min_x, s_gpu.max_x, s_gpu.min_y, s_gpu.max_y);
    /* One picture per report rather than per clear: a title clears hundreds of
     * times a second and nobody wants that many files. */
    if (!s_flip_dumping && !flip_dump_only())
        dump_surface_bmp(0);

    /* Drawn and skipped separately: "nothing appeared" and "every batch needed
     * a vertex program we do not run" look identical on screen, and only one
     * of them means the rasteriser is broken. */
    fprintf(stderr, "[GPU] brightest pixel written 0x%08X\n", s_gpu.pixel_max);
    fprintf(stderr, "[GPU] %llu pixels written; draw surface 0x%08X"
                    " -> 0x%08X, clear surface 0x%08X -> 0x%08X\n",
            (unsigned long long)s_gpu.pixels, s_gpu.drawn_offset,
            dma_resolve(s_gpu.drawn_offset), s_gpu.color_offset,
            dma_resolve(s_gpu.color_offset));
    fprintf(stderr, "[GPU] rasterised %u triangles; %u batches skipped as not"
                    " screen-space, %u triangles fully off-surface\n",
            s_gpu.tris_drawn, s_gpu.batches_untransformed,
            s_gpu.tris_skipped_offscreen);
    if (s_gpu.software_cull_enabled)
        fprintf(stderr, "[GPU] face-culled %u triangles\n", s_gpu.tris_culled);
    fprintf(stderr, "[GPU] vertex programs: %u batches, %u vertices;"
                    " %u triangles dropped behind the eye\n",
            s_gpu.batches_program, s_gpu.verts_program, s_gpu.tris_behind);
    if (s_xvs_raw || s_xvs_gathered || s_xvs_cpu)
        fprintf(stderr, "[GPU] programs on the GPU: %llu raw, %llu gathered;"
                        " %llu declined (CPU)\n", (unsigned long long)s_xvs_raw,
                (unsigned long long)s_xvs_gathered, (unsigned long long)s_xvs_cpu);
    if (s_xvs_packed)
        fprintf(stderr, "[GPU] programs repacked into one stream: %llu\n", (unsigned long long)s_xvs_packed);
    if (s_gpu.batches_ffp)
        fprintf(stderr, "[GPU] fixed-function transform: %u batches\n",
                s_gpu.batches_ffp);
    fprintf(stderr, "[GPU]   of the rest: %u degenerate/NaN, %u off-surface,"
                    " %u drawn; pixels %llu written, %llu depth-failed;"
                    " x %.0f..%.0f y %.0f..%.0f z %g..%g\n",
            s_gpu.xf_degenerate, s_gpu.xf_offscreen, s_gpu.xf_drawn,
            (unsigned long long)s_gpu.xf_pixels,
            (unsigned long long)s_gpu.xf_depth_fail,
            s_gpu.xf_min[0], s_gpu.xf_max[0], s_gpu.xf_min[1], s_gpu.xf_max[1],
            s_gpu.xf_min[2], s_gpu.xf_max[2]);
    {
        fprintf(stderr, "[GPU]   blend pairs (src/dst):");
        for (j = 0; j < s_gpu.blend_npairs; j++)
            fprintf(stderr, " %X/%X", s_gpu.blend_pairs[j] >> 16,
                    s_gpu.blend_pairs[j] & 0xFFFF);
        fputc(10, stderr);
        fprintf(stderr, "[GPU]   program attribute formats (slot:type/size):");
        for (j = 0; j < s_gpu.xf_nfmt; j++)
            fprintf(stderr, " v%u:%u/%u", s_gpu.xf_fmt[j] >> 8,
                    s_gpu.xf_fmt[j] & 15, (s_gpu.xf_fmt[j] >> 4) & 15);
        fprintf(stderr, "\n");
    }

    /* And of the batches that did rasterise, how many sampled anything. A menu
     * that draws its background from one texture and its text from another
     * shows both as flat colour if either half is missing, so the split is
     * what says which half. */
    fprintf(stderr, "[GPU] batches: %u textured, %u with no texcoords,"
                    " %u with texcoords but no usable stage\n",
            s_gpu.batches_textured, s_gpu.batches_no_uv, s_gpu.batches_no_tex);
    for (i = 0; i < s_tex_use_count; i++)
        fprintf(stderr, "  [TEXUSE] 0x%08X %ux%u fmt 0x%02X%s: %u batches\n",
                s_tex_use[i].offset, s_tex_use[i].width, s_tex_use[i].height,
                s_tex_use[i].color,
                d3d8_format_dxt_block_bytes(s_tex_use[i].color) ? " dxt"
                    : d3d8_format_is_swizzled(s_tex_use[i].color) ? " swz" : " lin",
                s_tex_use[i].batches);

    if (getenv("RECOMP_TEX_STATE")) {
        uint32_t k;
        for (k = 0; k < sizeof s_tex_set / sizeof s_tex_set[0]; k++)
            if (s_tex_set[k])
                fprintf(stderr, "  [TEX] 0x%04X = 0x%08X\n",
                        (unsigned)(NV_TEX_FIRST + k * 4), s_tex_reg[k]);
    }

    /* Top ten by frequency: selection sort over a small table, once every few
     * seconds, is not worth a better algorithm.
     *
     * RECOMP_PB_UNHANDLED_ALL lists every one instead. Ten is the right
     * default -- the tail is a long list of state registers nobody needs to
     * read -- but when a title stops and the question is which method it
     * stopped on, the answer is as likely to be the one seen twice as the
     * one seen a thousand times, and ten hides it. */
    {
        int shown = getenv("RECOMP_PB_UNHANDLED_ALL") ? s_unhandled_count : 10;
    for (i = 0; i < shown && i < s_unhandled_count; i++) {
        int best = i;
        for (j = i + 1; j < s_unhandled_count; j++)
            if (s_unhandled[j].count > s_unhandled[best].count)
                best = j;
        if (best != i) {
            PbUnhandled t = s_unhandled[i];
            s_unhandled[i] = s_unhandled[best];
            s_unhandled[best] = t;
        }
        {
            /* The value as well as the count. A method nobody decoded is
             * a guess until you see what it carried: screen coordinates,
             * a 0..1 texcoord and a packed colour are told apart at a
             * glance, and that is what says which vertex encoding a title
             * is using. */
            union { uint32_t u; float f; } v;
            v.u = s_unhandled[i].last_param;
            fprintf(stderr, "  [GPU]   0x%04X x%-8u last=0x%08X (%.4f)\n",
                    s_unhandled[i].method, s_unhandled[i].count,
                    v.u, v.f);
        }
    }
    }
    for (i = 0; i < s_unhandled_count; i++)       /* the sort moved them */
        s_unhandled_slot[(s_unhandled[i].method & 0x1FFC) / 4] = (uint16_t)(i + 1);
    fflush(stderr);
}

/* frames the game has finished: the Linux server's profiler turns it into frames per second of wall time (the
 * [GPU] fps log line counts per CPU second: clock() is the whole process's CPU time) */
uint32_t nv2a_pb_flips(void) { return s_gpu.flips; }
