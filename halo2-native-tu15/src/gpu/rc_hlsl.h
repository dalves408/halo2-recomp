/* HLSL pixel shaders from NV2A register-combiner state; see rc_hlsl.c.
 * Adapted from Blood Wake's bw_rc_hlsl.h (MIT; THIRD_PARTY_NOTICES.md). */
#ifndef GPU_RC_HLSL_H
#define GPU_RC_HLSL_H

#include <stddef.h>
#include <stdint.h>

/* Everything that changes the shader's code. Constants (c0/c1, the final
 * combiner's constants, fog colour, texture sizes, alpha test) live in the
 * constant buffer instead, so a material colour change does not compile. */
typedef struct {
    uint32_t color_icw[8], alpha_icw[8], color_ocw[8], alpha_ocw[8];
    uint32_t final0, final1, control, stage_program, clip_plane_mode;
    uint32_t shadow_func;
    /* SET_DOT_RGBMAPPING (0x1E74) and SET_SHADER_OTHER_STAGE_INPUT (0x1E78);
     * zero unless a stage uses a bump-env or dot-product mode. */
    uint32_t dot_mapping, other_input;
    uint8_t tex_valid[4], tex_normalized[4], tex_cube[4], tex_depth[4];
    /* w-buffer (SET_CONTROL0 Z_PERSPECTIVE_ENABLE) on a GPU vertex-program
     * draw: the shader writes depth from the perspective-correct w. */
    uint32_t wbuffer;
    /* Bit per stage: SET_TEXTURE_CONTROL0 ALPHA_KILL_ENABLE (bit 2) -- a pixel
     * whose texel from that stage has alpha 0 is discarded (as xemu does). */
    uint32_t alpha_kill;
    /* Debug only (data\psdebug.txt): a bump-env shader outputs one input alone (rc_hlsl.c); 0 normally. */
    uint32_t debug_show;
} GpuRcKey;

/* The key's size, as saved in keys.bin and the shipped installer\shader_keys.bin. A list with another size is
 * skipped whole, so when the key changes, update this and convert shader_keys.bin (1.1.2 to 1.1.5 shipped a
 * 184-byte list the 188-byte game ignored). scripts/test_release.py checks the list against this number. */
#define GPU_RC_KEY_SIZE 188
/* Fails to compile (array of size -1) when GpuRcKey no longer matches GPU_RC_KEY_SIZE. */
typedef char gpu_rc_key_size_check[(sizeof(GpuRcKey) == GPU_RC_KEY_SIZE) ? 1 : -1];

#define GPU_WINDOW_CLIP_HLSL \
    "cbuffer WindowClip : register(b1) { uint4 clip_rect[8]; uint4 clip_info; };\n" \
    "bool window_allows(float2 pos) {\n" \
    "  if (clip_info.x == 0) return true;\n" \
    "  uint2 p = (uint2)pos; p.x >>= clip_info.z; p.y >>= clip_info.w;\n" \
    "  bool inside = false;\n" \
    "  [loop] for (uint j = 0; j < clip_info.x; ++j) {\n" \
    "    uint4 r = clip_rect[j];\n" \
    "    inside = inside || (p.x >= r.x && p.x <= r.y && p.y >= r.z && p.y <= r.w);\n" \
    "  }\n" \
    "  return clip_info.y != 0 ? !inside : inside;\n" \
    "}\n"

#define GPU_SHADOW_HLSL \
    "float shadow_compare(float depth, float ref, uint f) {\n" \
    "  bool ok = f == 7 || (f == 1 && depth < ref) || (f == 2 && depth == ref)\n" \
    "    || (f == 3 && depth <= ref) || (f == 4 && depth > ref)\n" \
    "    || (f == 5 && depth != ref) || (f == 6 && depth >= ref);\n" \
    "  return ok ? 1.0 : 0.0;\n" \
    "}\n"

/* The constant buffer both shaders read (register b0):
 *   surf     surface width, height, 1/width, 1/height (real pixels)
 *   depth    z offset, z scale to 0..1, clamp (1/0), -
 *   alpha    alpha function (1 LESS .. 7 ALWAYS), reference 0..255, enabled
 *   fogc     fog colour
 *   C0, C1   per-stage combiner constants; FC0, FC1 the final combiner's
 *   texinfo  per stage: 1/width, 1/height for texel-space coordinates
 *   bumpmat  per stage: SET_TEXTURE_SET_BUMP_ENV_MAT m00 m01 m10 m11
 *   bumplum  per stage: bump-env luminance scale, offset
 *   eyevec   SET_EYE_VECTOR (DOT_RFLCT_SPEC_CONST) */
#define GPU_RC_CBUFFER \
    "cbuffer C : register(b0) {\n" \
    "  float4 surf; float4 depth; float4 alpha; float4 fogc;\n" \
    "  float4 C0[8]; float4 C1[8]; float4 FC0; float4 FC1;\n" \
    "  float4 texinfo[4];\n" \
    "  float4 bumpmat[4]; float4 bumplum[4]; float4 eyevec;\n" \
    "};\n"

typedef struct {
    float surf[4], depth[4], alpha[4], fogc[4];
    float c0[8][4], c1[8][4], fc0[4], fc1[4];
    float texinfo[4][4];
    float bumpmat[4][4], bumplum[4][4], eyevec[4];
} GpuRcConsts;

/* Write the pixel shader (entry point ps_main) for `k` into out. Returns the
 * length, or 0 if it did not fit. */
size_t gpu_rc_hlsl(const GpuRcKey *k, char *out, size_t cap);

#endif
