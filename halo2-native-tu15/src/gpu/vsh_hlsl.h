/* HLSL vertex shaders from NV2A vertex programs; see vsh_hlsl.c.
 * Adapted from Blood Wake's bw_vsh_hlsl.h (MIT; THIRD_PARTY_NOTICES.md). */
#ifndef GPU_VSH_HLSL_H
#define GPU_VSH_HLSL_H

#include <stddef.h>
#include <stdint.h>

#include "nv2a_backend_ext.h"   /* NV2A_XVS_*, nv2a_vsh_field */

/* The second constant buffer the vertex shader reads (register b1).
 * k is the program's c[0..191]. */
typedef struct {
    float k[192][4];
    float vsinfo[4];    /* aa scale x, aa scale y, near-plane clip on, near z */
    float foginfo[4];   /* fog enabled, fog mode (0x800..), param 0, param 1 */
    float zinfo[4];     /* SET_CLIP_MIN, SET_CLIP_MAX, cull on, w-buffer (screen w) */
    float wideinfo[4];  /* widescreen: 2D squeeze across (1 = off), this draw may be 2D, kind (1 marker, 2 zoom overlay), - */
    float viewinfo[4];  /* render target pixels across, down; zeta maximum; - (the w-buffer's screen-space depth) */
    float splitinfo[4]; /* widescreen, clip space (read by the geometry shader only): the point this view's 2D layer is
                         * squeezed about, the view's half width, the view's middle, -. 0, 1, 0 for the whole screen;
                         * a split-screen player's part otherwise (d3d11_backend.c view_columns) */
    float splitinfo2[4]; /* the view's middle row (clip y, up), -, -, - */
    float splitinfo3[4]; /* where Halo lays the HUD out in the view: in from its left, right (of 640), top, bottom (of 480) */
} GpuVshConsts;

/* gpu_vsh_hlsl flags. */
#define GPU_VSH_MULZERO 1u   /* mul/mad: anything times zero is zero (xemu) */

/* The geometry shader (entry point gs_main) that drops triangles with a
 * non-finite vertex, as the CPU path's clipper does. */
extern const char gpu_vsh_gs_hlsl[];

/* Write the vertex shader (entry point vs_main) for the `n` instructions at
 * `prog` (the last one FINAL). The inputs in `input_mask` arrive in
 * ascending order as attributes ATTR0, ATTR1, ...; conv (NULL: all floats)
 * gives each one's Nv2aXVsInput.conv, and the integer formats then arrive
 * raw and are converted as fetch_attr does. Returns the length, or 0 if it
 * did not fit. */
size_t gpu_vsh_hlsl(const uint32_t (*prog)[4], uint32_t n, uint32_t input_mask,
                    const uint8_t *conv, uint32_t flags, char *out, size_t cap);

#endif
