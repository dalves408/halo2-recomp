/*
 * vk_core: the Vulkan base the renderer (vk_backend.c) is built on.
 *
 * Model (kept simple and correct first, then fast):
 *  - One graphics queue; command buffers recorded one batch at a time. Every batch has a serial;
 *    resources remember the serial that last used/wrote them, and the CPU waits only for that.
 *  - Images live in VK_IMAGE_LAYOUT_GENERAL. Ordering between passes, transfers and compute is a
 *    memory barrier recorded when the kind of work changes.
 *  - Rendering is dynamic rendering into the targets the renderer sets; a pass begins at the first
 *    draw or clear after the targets change, and ends when something must happen outside it.
 *  - Descriptors are pushed per draw into one set whose bindings come from the shaders
 *    (vk_shader.h: per stage, b/s/t/u register ranges).
 *  - Pipelines are cached by VkrPipeKey: shaders, vertex input, topology, raster, depth-stencil,
 *    blend and target formats.
 *  - Per-draw data (vertices, indices, constants) goes into a transient ring of host-visible memory.
 */
#ifndef VK_CORE_H
#define VK_CORE_H

#include <stdint.h>
#include <stddef.h>
#include <vulkan/vulkan.h>
#include "vk_shader.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- device ---- */
typedef struct {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties mem;
    int has_window;             /* the surface/swapchain extensions are on */
    int has_bc, has_etc2, has_clip, has_aniso, has_depth_clamp, has_d24s8, has_d32s8, has_geom, has_dual_src, has_independent_blend;
    int has_custom_border;      /* VK_EXT_custom_border_color, format-free: any NV2A border colour exactly */
} VkrDevice;
extern VkrDevice vkr;

int  vkr_init(void);
void vkr_shutdown(void);
const char *vkr_device_name(void);

/* ---- batches ---- */
VkCommandBuffer vkr_cmd(void);                  /* the batch being recorded */
uint64_t vkr_serial(void);                      /* its serial */
void vkr_submit(void);                          /* send it; a new one starts */
int  vkr_done(uint64_t serial);                 /* finished (never waits) */
void vkr_wait(uint64_t serial);                 /* wait (sends the current batch first when needed) */
void vkr_wait_idle(void);
/* vkr_submit that waits for `wait` (at `stage`) before running and signals `signal` when done (either may
 * be VK_NULL_HANDLE): for presenting */
void vkr_submit_ex(VkSemaphore wait, VkPipelineStageFlags stage, VkSemaphore signal);
/* before vkr_init: enable window-system support (VK_KHR_surface + the platform surface extension
 * on the instance, VK_KHR_swapchain on the device) */
void vkr_want_window(void);
void vkr_defer(void (*fn)(void *), void *arg);  /* run once the current batch has finished */
int  vkr_recorded(void);                        /* the current batch has commands */

/* ---- images ---- */
enum { VKR_IMG_SAMPLED = 1, VKR_IMG_COLOR = 2, VKR_IMG_DEPTH = 4, VKR_IMG_STORAGE = 8, VKR_IMG_CUBE = 16 };
typedef struct VkrImage {
    VkImage img;
    VkDeviceMemory mem;
    VkFormat format;            /* the image's own format (RGBA8 for a decoded BC texture) */
    VkFormat bc_format;         /* the BC format the data is in, when decoded on upload (0: not) */
    uint32_t w, h, levels, layers, flags, samples;
    VkImageAspectFlags aspect;
    VkImageView view;           /* sampled view of everything (cube when VKR_IMG_CUBE) */
    VkImageView target;         /* level 0 layer 0 as a colour or depth target */
    VkImageView depth_view, stencil_view;   /* depth images: sampled views of each aspect */
    uint64_t busy, written;     /* last batch that used / wrote it */
    int refs;
    VkImageLayout lay;          /* depth images: the layout it is in now (vk_core.c dlay) */
} VkrImage;

VkrImage *vkr_image_create(uint32_t w, uint32_t h, uint32_t levels, uint32_t layers, VkFormat format,
                           uint32_t flags, uint32_t samples);
VkrImage *vkr_image_create_bc(uint32_t w, uint32_t h, uint32_t levels, uint32_t layers, VkFormat bc_format,
                              uint32_t flags);   /* RGBA8 behind it where the device cannot sample BC */
void vkr_image_ref(VkrImage *im);
void vkr_image_release(VkrImage *im);           /* freed once the GPU is done with it */
/* a view of part of an image (cached on the image; valid while the image lives) */
VkImageView vkr_image_subview(VkrImage *im, VkImageViewType type, VkFormat format, VkImageAspectFlags aspect,
                              uint32_t level, uint32_t nlevels, uint32_t layer, uint32_t nlayers, int alpha_one);
/* uploads (data in the image's source format; BC is decoded here when needed) */
void vkr_image_upload(VkrImage *im, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                      const void *data, uint32_t pitch);
/* a depth image's rectangle from D24S8 words (depth in the low 24 bits, stencil in the high 8; the layout
 * readbacks return): depth and stencil written separately (float depth on the D32S8 fallback) */
void vkr_image_upload_depth(VkrImage *im, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *d24s8,
                            uint32_t pitch);
void vkr_image_copy(VkrImage *dst, uint32_t dlevel, uint32_t dlayer, int32_t dx, int32_t dy,
                    VkrImage *src, uint32_t slevel, uint32_t slayer, int32_t sx, int32_t sy, uint32_t w, uint32_t h);
void vkr_image_blit(VkrImage *dst, uint32_t dlevel, int32_t dx0, int32_t dy0, int32_t dx1, int32_t dy1,
                    VkrImage *src, uint32_t slevel, int32_t sx0, int32_t sy0, int32_t sx1, int32_t sy1, VkFilter f);
void vkr_image_resolve(VkrImage *dst, VkrImage *src);
void vkr_image_gen_mips(VkrImage *im);
void vkr_image_clear_color(VkrImage *im, const float rgba[4]);
void vkr_image_sampled(VkrImage *im);           /* a depth image about to be read by a shader as itself */
void vkr_image_clear_depth(VkrImage *im, VkImageAspectFlags aspect, float depth, uint32_t stencil);

/* ---- readbacks: a host copy of an image rectangle, read when its batch is done ---- */
typedef struct VkrReadback {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *ptr;
    VkDeviceSize size;
    uint32_t pitch, w, h;
    uint64_t serial;            /* the batch that copies into it */
    int by_hand;                /* cached memory that is not coherent: vkr_readback_map invalidates it */
} VkrReadback;
int  vkr_readback_alloc(VkrReadback *rb, VkDeviceSize size);
void vkr_readback_free(VkrReadback *rb);
/* records the copy; depth images give D24S8 words (depth << 8 | stencil is NOT used: D3D order, depth low 24) */
void vkr_readback_image(VkrReadback *rb, VkrImage *im, uint32_t level, uint32_t layer,
                        uint32_t x, uint32_t y, uint32_t w, uint32_t h);
/* the bytes, waiting for the GPU unless dont_wait (then NULL while still drawing) */
const uint8_t *vkr_readback_map(VkrReadback *rb, int dont_wait);

/* ---- buffers ---- */
typedef struct VkrBuffer {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *ptr;               /* mapped (host-visible buffers) */
    VkDeviceSize size;
    uint64_t busy, written;
} VkrBuffer;
VkrBuffer *vkr_buffer_create(VkDeviceSize size, int host_visible);
void vkr_buffer_release(VkrBuffer *b);
void vkr_buffer_update(VkrBuffer *b, VkDeviceSize off, const void *data, VkDeviceSize n);
/* transient per-batch memory for vertices, indices and constants: the pointer is written by the CPU,
 * buf+off read by the GPU in this batch */
void *vkr_ring_alloc(VkDeviceSize n, VkDeviceSize align, VkBuffer *buf, VkDeviceSize *off);

/* ---- shaders ---- */
typedef struct VkrShader {
    VkShaderModule mod;
    VkdShaderInfo info;
    uint64_t id;
    int refs;
    int has_ckey;               /* made from the shader cache's entry ckey (shader_cache.c) */
    unsigned char ckey[32];
} VkrShader;
/* stage: VKD_STAGE_*; HLSL compiled by glslang (vk_hlsl.cpp) */
VkrShader *vkr_shader_hlsl(const char *src, size_t len, const char *name, const char *entry, uint32_t stage,
                           char **log);
VkrShader *vkr_shader_spirv(const VkdShaderBlob *blob);
void vkr_shader_release(VkrShader *s);
void vkr_pipes_prewarm(const char *shipped);    /* once the shaders are built: the known pipelines (vk_core.c) */

/* Slow frames (VKR_STATS=1): what the render thread spent time on, printed for a frame over 45 ms. */
enum { VKR_T_PIPE_SYNC, VKR_T_PIPE_WAIT, VKR_T_MODULE, VKR_T_CACHE, VKR_T_COMPILE, VKR_T_IMAGE, VKR_T_VSWAIT,
       VKR_T_GPUWAIT, VKR_T_SUBMIT, VKR_T_PRESENT, VKR_T_COUNT };
double vkr_t0(void);
int vkr_has_ext(const char *name);          /* a device extension the driver offers */
unsigned vkr_pipes_behind(void);            /* draws left out for a pipeline not built yet, since the start */
double vkr_gpu_ms(void);                    /* the GPU time of a recent frame, ms (0: not measured) */
void vkr_t1(int what, double t0);

/* ---- pipeline state ---- */
typedef struct {
    uint32_t location, binding, format, offset;     /* format: VkFormat */
} VkrVertexAttr;
typedef struct {
    uint64_t shader[3];                 /* VS, GS, PS ids */
    uint32_t topology;                  /* VkPrimitiveTopology */
    uint32_t nattr, nbind;
    VkrVertexAttr attr[16];
    uint32_t stride[16], binding[16];
    /* raster */
    uint8_t cull, front_ccw, depth_clamp, bias;
    float bias_const, bias_slope, bias_clamp;
    /* depth-stencil */
    uint8_t depth_test, depth_write, depth_op, stencil_test;
    VkStencilOpState front, back;       /* reference is dynamic */
    /* blend */
    uint32_t ncolor;
    VkPipelineColorBlendAttachmentState blend[4];
    uint32_t color_format[4], depth_format, samples;
} VkrPipeKey;

/* ---- the draw ---- */
typedef struct {
    VkrShader *vs, *gs, *ps;
    VkrPipeKey key;                     /* shader ids, formats and ncolor are filled in by vkr_draw */
    /* resources by stage and register (vk_shader.h numbering) */
    struct { VkBuffer buf; VkDeviceSize off, range; } cb[VKD_STAGES][8];
    VkImageView srv[VKD_STAGES][16];    /* t registers: images */
    VkBufferView texel[VKD_STAGES][16]; /* t registers: typed buffers */
    struct { VkBuffer buf; VkDeviceSize off, range; } sb[VKD_STAGES][16]; /* t registers: raw/structured buffers */
    VkSampler smp[VKD_STAGES][8];
    VkBuffer vb[16]; VkDeviceSize vb_off[16];
    VkBuffer ib; VkDeviceSize ib_off; VkIndexType ib_type;
    VkViewport viewport;                /* D3D-style: y down from the top */
    VkRect2D scissor;                   /* extent 0: the whole target */
    float blend_const[4];
    uint32_t stencil_ref;
} VkrDraw;

/* targets: up to 4 colour views and a depth view (NULL = none); a pass begins lazily */
void vkr_set_targets(VkrImage *const *color, const VkImageView *color_views, uint32_t ncolor,
                     VkrImage *depth, VkImageView depth_view);
void vkr_end_pass(void);
int vkr_ab_wbuf_vs(void);          /* VKR_AB_WBUF=1 (test): this window draws w-buffer depth from the vertices */
int vkr_ab_off(void);
/* Reversed depth, on unless VKR_RZ=0 (or the GPU lacks D32_SFLOAT_S8_UINT). Every depth image is 32-bit float and holds VKR_RZC / (the guest depth word): the
 * w-buffer's 1 / w, which the rasterizer interpolates by itself, so w-buffered draws need no shader depth write and
 * the GPU's early depth test works. Nearer is larger: the compares are flipped where the pipelines are made. */
int vkr_rz(void);
int vkr_ab_rz_ps(void);             /* VKR_AB_RZ=1 (test): this window writes reversed depth in the pixel shader */
#define VKR_RZC 0.0009765625f
#define VKR_RZC_S "0.0009765625"
float vkr_depth_enc(float v);      /* a guest depth (0..1 of the 24-bit range) as the depth image stores it */              /* VKR_AB=1 (test): this [VKR-STATS] window runs without the pass merging */
int  vkr_in_pass(void);
/* clears of the bound targets (inside the pass, or as the pass's load op) */
void vkr_clear_targets(uint32_t color_mask, const float rgba[4], VkImageAspectFlags ds, float depth,
                       uint32_t stencil, const VkRect2D *rect);
/* a draw with the given state: pipeline from the key, descriptors pushed, then the draw */
int  vkr_draw(VkrDraw *d, uint32_t nverts, uint32_t first);
int  vkr_draw_indexed(VkrDraw *d, uint32_t nindices, uint32_t first, int32_t base);
/* compute */
int  vkr_dispatch(VkrShader *cs, VkrDraw *res, VkImageView storage[8], VkBuffer storage_buf[8],
                  uint32_t x, uint32_t y, uint32_t z);

/* ---- samplers (cached by create info) ---- */
VkSampler vkr_sampler(const VkSamplerCreateInfo *ci);
/* The same with a border colour of its own (VK_BORDER_COLOR_FLOAT_CUSTOM_EXT); only when vkr.has_custom_border. */
VkSampler vkr_sampler_border(const VkSamplerCreateInfo *ci, const float rgba[4]);

/* ---- occlusion queries ---- */
typedef struct VkrQuery VkrQuery;
VkrQuery *vkr_query_create(void);
void vkr_query_release(VkrQuery *q);
void vkr_query_begin(VkrQuery *q);
void vkr_query_end(VkrQuery *q);
/* 1 with *samples when done; 0 while still drawing (sends the batch unless dont_flush) */
int  vkr_query_result(VkrQuery *q, uint64_t *samples, int dont_flush);
/* an event: done once everything recorded before it has finished */
uint64_t vkr_event(void);

/* ---- formats ---- */
/* 1 when the device supports `features` (VkFormatFeatureFlags) for optimal-tiling images of f */
int vkr_format_supported(VkFormat f, VkFormatFeatureFlags features);
/* bytes per texel of an uncompressed format (BC: 0) */
uint32_t vkr_format_bytes(VkFormat f);

/* ---- buffer copies ---- */
void vkr_buffer_copy(VkrBuffer *dst, VkDeviceSize doff, VkrBuffer *src, VkDeviceSize soff, VkDeviceSize n);

/* ---- counters (VKR_STATS=1) ---- */
void vkr_stats_frame(void);

#ifdef __cplusplus
}
#endif
#endif
