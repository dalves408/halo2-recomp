/*
 * HLSL vertex shaders from NV2A vertex programs.
 *
 * Adapted from Blood Wake's bw_vsh_hlsl.c (bloodwake-recomp at
 * e631edddfe56d22344e9f696923aeb6d78a9e7ba, MIT licence; see
 * THIRD_PARTY_NOTICES.md). Generic code only.
 *
 * Writes, for one program, the vertex shader that does what the framework's
 * interpreter (nv2a_vsh_interp.c) does per vertex, so the GPU runs it. The
 * semantics follow the interpreter rule for rule:
 *   - sources read before any write; mux 1 is a temp (12 is oPos, 13-15 read
 *     R0), 2 an input, 0 or 3 a constant (+a0.x if relative; outside
 *     c[0..191] reads c[0]);
 *   - MAC ops 1-13 and ILU ops 1-7 as run_mac / run_ilu, including rcp of 0
 *     as +inf, rcc's clamp, arl as floor(x + 0.001), dph adding b.w;
 *   - writes in the interpreter's order: MAC temp, ILU temp (R1 whenever a
 *     MAC op is present), then the output register; constant writes are left
 *     out (programs that write constants stay on the CPU);
 *   - outputs default as there: colours (0,0,0,1), texture coordinates
 *     (0,0,0,1), d0/d1 clamped to 0..1 at the end;
 *   - mul and mad multiply plainly (NaN * 0 = NaN), as the interpreter does.
 *     GPU_VSH_MULZERO in the key selects xemu's "anything times zero is zero"
 *     instead, which Blood Wake uses; it is a listed difference, not a default.
 * After the program, the executor's own steps (transform_vertex,
 * raster_xf_clipped, fog_factor in nv2a_pb_exec.c): w = +0 becomes 1, x and y
 * scale by the anti-aliasing factor, clipping at w = 1e-3 and at the near
 * plane (screen z = vsinfo.w, which is c[59].z or the screen-zero
 * experiment's 0), and the fog unit on oFog.x. A triangle with a non-finite
 * vertex is dropped by the geometry shader, as the CPU clipper drops it.
 *
 * perf12: every temporary, MAC/ILU result and the position epilogue are
 * precise (HLSL's counterpart of GLSL invariant gl_Position). Halo 2
 * redraws geometry with other vertex programs under depth EQUAL (lights,
 * projected shadows, decals); without it fxc fused or reordered the
 * position math differently per program, the EQUAL test failed in bands and
 * those passes showed hard, shifting edges as the camera moved.
 *
 * Xbox D3D's programs end in its screen-space epilogue, so oPos arrives in
 * surface pixels with w the clip-space w. The shader outputs
 * (x*w, y*w, z*w, w), an affine image of clip space, so the GPU's clipper
 * and perspective interpolation are exact.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vsh_hlsl.h"
#include "rc_hlsl.h"                            /* GPU_RC_CBUFFER */

typedef struct {
    char *p;
    size_t n, cap;
    int overflow;
} Buf;

static void put(Buf *b, const char *fmt, ...)
{
    va_list ap;
    int w;
    if (b->overflow)
        return;
    va_start(ap, fmt);
    w = vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
    va_end(ap);
    if (w < 0 || (size_t)w >= b->cap - b->n) {
        b->overflow = 1;
        return;
    }
    b->n += (size_t)w;
}

#define F nv2a_vsh_field

static const char *mask_str(uint32_t m, char out[6])
{
    int k = 0;
    out[k++] = '.';
    if (m & 8) out[k++] = 'x';
    if (m & 4) out[k++] = 'y';
    if (m & 2) out[k++] = 'z';
    if (m & 1) out[k++] = 'w';
    out[k] = 0;
    return out;
}

static const char *temp_name(uint32_t t, char out[8])
{
    if (t == 12)
        return "OP";
    snprintf(out, 8, "R%u", t);
    return out;
}

static unsigned popcount(uint32_t v)
{
    unsigned c = 0;
    for (; v; v &= v - 1)
        c++;
    return c;
}

/* The shader-side conversion of input k (Nv2aXVsInput.conv); 0 when the
 * input arrives as floats (gathered, a float format, a constant). */
static uint8_t in_conv(const uint8_t *conv, uint32_t k)
{
    uint8_t c;
    if (!conv)
        return 0;
    c = conv[k];
    switch (c >> 4) {
    case NV2A_XVS_COLOR: case NV2A_XVS_UBYTE: case NV2A_XVS_SHORT: case NV2A_XVS_CMP:
    case NV2A_XVS_SHORT_NORM:
        return c;
    default:
        return 0;
    }
}

/* read_src: one source operand, as an HLSL float4 expression. */
static void put_src(Buf *b, const char *var, const uint32_t *ins, int which,
                    uint32_t input_mask, const uint8_t *conv)
{
    static const char sw[] = "xyzw";
    uint32_t neg, swz, mux, reg;
    char base[48];

    if (which == 0) {
        neg = F(ins, 1, 8, 1); swz = F(ins, 1, 0, 8);
        mux = F(ins, 2, 26, 2); reg = F(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = F(ins, 2, 25, 1); swz = F(ins, 2, 17, 8);
        mux = F(ins, 2, 11, 2); reg = F(ins, 2, 13, 4);
    } else {
        neg = F(ins, 2, 10, 1); swz = F(ins, 2, 2, 8);
        mux = F(ins, 3, 28, 2);
        reg = (F(ins, 2, 0, 2) << 2) | F(ins, 3, 30, 2);
    }
    if (mux == 1) {
        if (reg == 12)
            snprintf(base, sizeof base, "OP");
        else
            snprintf(base, sizeof base, "R%u", reg < 12 ? reg : 0u);
    } else if (mux == 2) {
        uint32_t in = F(ins, 1, 9, 4), k = popcount(input_mask & ((1u << in) - 1u));
        snprintf(base, sizeof base, in_conv(conv, k) ? "c%u" : "I.i%u", k);
    } else {
        uint32_t ci = F(ins, 1, 13, 8);
        if (F(ins, 3, 1, 1))
            snprintf(base, sizeof base, "K[kix(%u + a0)]", ci);
        else
            snprintf(base, sizeof base, "K[%u]", ci < 192 ? ci : 0u);
    }
    put(b, "    float4 %s = %s%s", var, neg ? "-" : "", base);
    if (swz != 0x1B)                                       /* not .xyzw */
        put(b, ".%c%c%c%c", sw[(swz >> 6) & 3], sw[(swz >> 4) & 3],
            sw[(swz >> 2) & 3], sw[swz & 3]);
    put(b, ";\n");
}

#define GPU_VSH_OUT \
    "struct VSOut { float4 p : SV_Position; noperspective float4 d0 : COLOR0;\n" \
    "  noperspective float4 d1 : COLOR1; noperspective float fog : FOG;\n" \
    "  float4 tc0 : TEXCOORD0; float4 tc1 : TEXCOORD1;\n" \
    "  float4 tc2 : TEXCOORD2; float4 tc3 : TEXCOORD3; float fogp : FOG1;\n" \
    "  nointerpolation float4 tA : TRIA; nointerpolation float4 tB : TRIB; nointerpolation float4 tC : TRIC;\n" \
    "  float4 clip : SV_ClipDistance0; float4 b0 : BCOLOR0; float4 b1 : BCOLOR1; };\n"

/* Widescreen (render_scale.c, settings.c): the game stays in its 4:3 mode
 * and draws its 2D layer -- HUD, menus, text -- across its 640x480 screen,
 * which is now wider. A 2D triangle (flat: the same w at all three
 * corners, whatever w the title's HUD matrix gives; drawn with depth testing off into the screen, wideinfo.y) is squeezed
 * across by wideinfo.x about the centre, so the HUD and menus keep their
 * shape in the middle 4:3. A triangle that spans the whole screen across
 * (a fade, a full-screen effect) is left as it is. wideinfo.z, from the
 * draw's texture (d3d11_backend.c, wide_kind_of): 1, a marker over a point
 * of the 3D view, is squeezed about its own centre instead (a quad's two
 * triangles share it), so it stays on its target; 2, a zoom overlay, is
 * squeezed about the screen centre whatever its depth test; 3, a box drawn
 * around a point of the 3D view from stretched line pieces, is left as
 * drawn (squeezed, each piece would shrink about its own centre and the box
 * would open at the corners).
 * Split screen (2026-12-07, the user: "fit the hud to each window edges and when a player gets hit, the flash is only
 * on the 4:3 section"): all of this is about the view's own middle and width (splitinfo.x, .y: a split-screen
 * player's part of the screen; 0 and 1 for the whole screen), so each player's HUD is squeezed into the 4:3 middle
 * of their own part (or out to its edges), and a triangle across a whole part (the hit flash) is left as it is. */
const char gpu_vsh_gs_hlsl[] =
    "cbuffer V : register(b1) { float4 K[192]; float4 vsinfo; float4 foginfo; float4 zinfo;\n"
    "  float4 wideinfo; float4 viewinfo; float4 splitinfo; float4 splitinfo2; float4 splitinfo3; };\n"
    GPU_VSH_OUT
    "[maxvertexcount(3)]\n"
    "void gs_main(triangle VSOut v[3], inout TriangleStream<VSOut> s) {\n"
    "  [unroll] for (int i = 0; i < 3; i++)\n"
    "    if (any(!isfinite(v[i].p)) || any(!isfinite(v[i].clip))) return;\n"
    "  float w0 = v[0].p.w;\n"
    "  if (wideinfo.x < 0.999 && wideinfo.z > 1.5 && wideinfo.z < 2.5) {\n"
    "    [unroll] for (int j = 0; j < 3; j++) v[j].p.x = splitinfo.x * v[j].p.w + (v[j].p.x - splitinfo.x * v[j].p.w) * wideinfo.x;\n"
    "  } else if (wideinfo.x < 0.999 && wideinfo.z < 2.5 && wideinfo.y > 0.5 && w0 > 0.0 &&\n"
    "      abs(v[1].p.w - w0) <= 1e-4 * w0 && abs(v[2].p.w - w0) <= 1e-4 * w0) {\n"
    "    float lo = min(v[0].p.x, min(v[1].p.x, v[2].p.x)) / w0;\n"
    "    float hi = max(v[0].p.x, max(v[1].p.x, v[2].p.x)) / w0;\n"
    "    if (hi - lo < 1.9 * splitinfo.y) {\n"
    "      float c = wideinfo.z > 0.5 ? (lo + hi) * 0.5 * w0 : splitinfo.x * w0;\n"
    /* HUD at the screen's edges (d3d11_backend.c hud_anchor): 2 out to the left edge, 3 to the right */
    "      float e = wideinfo.y > 2.5 ? 1.0 : (wideinfo.y > 1.5 ? -1.0 : 0.0);\n"
    "      float a = e * (1.0 - wideinfo.x) * splitinfo.y * w0;\n"
    /* split screen: an edge piece is squeezed about its own view's left or right edge (whole screen: the same as above) */
    /* 2026-12-07 (the user: "i want them at the edges like they are in the center", "space out the center a little if
     * need to, to match"): Halo lays an edge piece out a set distance in from its view's side (its window: the TV safe
     * area, 48 of 640, where the view meets the screen's edge, 4 at a divider; 26 in a centred quarter, h2_interp.c;
     * splitinfo3, d3d11_backend.c view_insets). After the squeeze every edge piece is moved to end 10.5 of 640 in from
     * its view's side, so the gap is the same at the screen's edges and at the dividers */
    "      if (e != 0.0 && wideinfo.z < 0.5) {\n"
    "        float ins = e < 0.0 ? splitinfo3.x : splitinfo3.y;\n"
    "        c = (splitinfo.z + e * splitinfo.y) * w0;\n"
    "        a = e * (ins * wideinfo.x - 10.5) / 320.0 * w0;\n"
    /* and up or down the same way (the user, 2026-12-07: "do the same as the horizontal"): a piece in the top half of
     * its view moves to end 13 of 480 below the view's top, one in the bottom half 13 above its bottom (Halo's window:
     * 36 of 480 at the screen's edge, 4 at a divider, 20 in a centred quarter): about the same gap as across on a
     * 16:9 screen (about 30 pixels at 1080p) */
    "        float ylo = min(v[0].p.y, min(v[1].p.y, v[2].p.y)) / w0;\n"
    "        float yhi = max(v[0].p.y, max(v[1].p.y, v[2].p.y)) / w0;\n"
    "        float up = (ylo + yhi) * 0.5 > splitinfo2.x ? 1.0 : -1.0;\n"
    "        float insy = up > 0.0 ? splitinfo3.z : splitinfo3.w;\n"
    "        float ay = up * (insy - 13.0) / 240.0 * w0;\n"
    "        [unroll] for (int j2 = 0; j2 < 3; j2++) v[j2].p.y += ay;\n"
    "      }\n"
    "      [unroll] for (int j = 0; j < 3; j++) v[j].p.x = c + (v[j].p.x - c) * wideinfo.x + a;\n"
    "    }\n"
    "  }\n"
    /* w-buffer: the triangle as the NV2A sets it up -- its corners where the
     * program put them on screen (clip x, y over w, so a corner behind the
     * camera lands mirrored, as the divide left it), in render-target pixels,
     * with their w, and the clip range -- for the pixel shader to take each
     * pixel's w from as xemu does (rc_hlsl.c). */
    "  if (zinfo.w > 0.5 && viewinfo.w > 0.5) {\n"
    "    float4 c[3];\n"
    "    [unroll] for (int j = 0; j < 3; j++) {\n"
    "      float iw = v[j].p.w != 0.0 ? 1.0 / v[j].p.w : 0.0;\n"
    "      float2 n = v[j].p.xy * iw;\n"
    "      c[j] = float4((n.x * 0.5 + 0.5) * viewinfo.x, (0.5 - n.y * 0.5) * viewinfo.y, v[j].p.w, 0.0);\n"
    "    }\n"
    /* -1: ZCLAMP_EN, the pixel shader clamps to [0, zeta max] instead of dropping */
    "    c[0].w = zinfo.z > 0.5 ? zinfo.x : -1.0;\n"
    "    c[1].w = zinfo.z > 0.5 ? zinfo.y : viewinfo.z;\n"
    "    c[2].w = 1.0;\n"
    "    [unroll] for (int k2 = 0; k2 < 3; k2++) { v[k2].tA = c[0]; v[k2].tB = c[1]; v[k2].tC = c[2]; }\n"
    "  }\n"
    /* Two-sided lighting (NV097_SET_TWO_SIDE_LIGHT_EN, viewinfo.w bit 1): a back-facing triangle takes
     * the program's back colours oB0/oB1, as the NV2A does; bit 2 says FRONT_FACE is counter-clockwise.
     * The facing is the sign of the clip-space x, y, w determinant (> 0: counter-clockwise with y up),
     * taken the NV2A's way round, which is the mirror of the D3D rasterizer's: a FRONT_FACE CW triangle
     * is front when it runs clockwise with y up. (Halo 2's culled draws say the same: they cull FRONT
     * with FRONT_FACE CW to drop what faces away.) Halo 2 draws Outskirts' paper and rubbish two-sided
     * with the lit colour in oB0 (GitHub issue #20): black with oD0 on both sides, as xemu shows it;
     * lit as on the console with this rule (checked 2026-12-03 against original-hardware footage). */
    "  uint vf = (uint)viewinfo.w;\n"
    "  if (vf & 2u) {\n"
    "    float det = determinant(float3x3(v[0].p.xyw, v[1].p.xyw, v[2].p.xyw));\n"
    "    bool front = (vf & 4u) ? det > 0.0 : det < 0.0;\n"
    "    if (!front) {\n"
    "      [unroll] for (int k3 = 0; k3 < 3; k3++) { v[k3].d0 = v[k3].b0; v[k3].d1 = v[k3].b1; }\n"
    "    }\n"
    "  }\n"
    "  s.Append(v[0]); s.Append(v[1]); s.Append(v[2]);\n"
    "}\n";

static const char s_head[] =
    GPU_RC_CBUFFER
    "cbuffer V : register(b1) { float4 K[192]; float4 vsinfo; float4 foginfo; float4 zinfo;\n"
    "  float4 wideinfo; float4 viewinfo; };\n"
    GPU_VSH_OUT
    "uint kix(int i) { return (i < 0 || i >= 192) ? 0u : (uint)i; }\n"
    /* run_mac's comparisons, per component, NaN behaving as in C */
    "float4 vmin(float4 a, float4 b) { return float4(a.x < b.x ? a.x : b.x,\n"
    "  a.y < b.y ? a.y : b.y, a.z < b.z ? a.z : b.z, a.w < b.w ? a.w : b.w); }\n"
    "float4 vmax(float4 a, float4 b) { return float4(a.x >= b.x ? a.x : b.x,\n"
    "  a.y >= b.y ? a.y : b.y, a.z >= b.z ? a.z : b.z, a.w >= b.w ? a.w : b.w); }\n"
    "float4 vslt(float4 a, float4 b) { return float4(a.x < b.x ? 1.0 : 0.0,\n"
    "  a.y < b.y ? 1.0 : 0.0, a.z < b.z ? 1.0 : 0.0, a.w < b.w ? 1.0 : 0.0); }\n"
    "float4 vsge(float4 a, float4 b) { return float4(a.x >= b.x ? 1.0 : 0.0,\n"
    "  a.y >= b.y ? 1.0 : 0.0, a.z >= b.z ? 1.0 : 0.0, a.w >= b.w ? 1.0 : 0.0); }\n"
    /* run_ilu */
    "float4 ircp(float x) { return (x == 0.0 ? asfloat(0x7f800000) : 1.0 / x).xxxx; }\n"
    "float4 ircc(float x) { float f = 1.0 / x;\n"
    "  if (abs(f) < 5.42101e-20) f = f < 0.0 ? -5.42101e-20 : 5.42101e-20;\n"
    "  if (abs(f) > 1.884467e19) f = f < 0.0 ? -1.884467e19 : 1.884467e19;\n"
    "  return f.xxxx; }\n"
    "float4 irsq(float x) { return (1.0 / sqrt(abs(x))).xxxx; }\n"
    "float4 iexp(float x) { float fl = floor(x);\n"
    "  return float4(exp2(fl), x - fl, exp2(x), 1.0); }\n"
    "float4 ilog(float x) { float ax = abs(x);\n"
    "  if (ax == 0.0) return float4(-asfloat(0x7f800000), 1.0, -asfloat(0x7f800000), 1.0);\n"
    "  float e = floor(log2(ax)); return float4(e, ax / exp2(e), log2(ax), 1.0); }\n"
    "float4 ilit(float4 c) { float nl = c.x > 0.0 ? c.x : 0.0, nh = c.y > 0.0 ? c.y : 0.0;\n"
    "  float p = c.w < -127.9961 ? -127.9961 : (c.w > 127.9961 ? 127.9961 : c.w);\n"
    "  float s = nh == 0.0 ? (p == 0.0 ? 1.0 : (p > 0.0 ? 0.0 : asfloat(0x7f800000)))\n"
    "                      : pow(nh, p);\n"
    "  return float4(1.0, nl, c.x > 0.0 ? s : 0.0, 1.0); }\n"
    /* fog_factor */
    "float fogf(float d) {\n"
    "  if (foginfo.x < 0.5) return 1.0;\n"
    "  int m = (int)foginfo.y; float px = foginfo.z, py = foginfo.w, f;\n"
    "  if (m == 0x800 || m == 0x802) f = px + exp2(d * py * 16.0) - 1.5;\n"
    "  else if (m == 0x801 || m == 0x803) f = px + exp2(-d * d * py * py * 32.0) - 1.5;\n"
    "  else f = px + d * py - 1.0;\n"
    "  if (m == 0x802 || m == 0x803 || m == 0x804) f = abs(f);\n"
    "  if (f != f) f = 1.0;\n"
    "  return f < 0.0 ? 0.0 : (f > 1.0 ? 1.0 : f); }\n";

/* The integer formats' conversion, through the table the back end fills
 * with fetch_attr's own expressions: x/1023 for x in -1024..1023 at x + 1024,
 * z/511 for z in -512..511 at z + 2560, c/255 at c + 3072. */
static const char s_conv_head[] =
    "Buffer<float> cvT : register(t0);\n"
    "float4 cvcmp(uint v) {\n"
    "  int x = asint(v << 21) >> 21, y = asint(v << 10) >> 21, z = asint(v) >> 22;\n"
    "  return float4(cvT.Load(x + 1024), cvT.Load(y + 1024), cvT.Load(z + 2560), 1.0); }\n";

size_t gpu_vsh_hlsl(const uint32_t (*prog)[4], uint32_t n, uint32_t input_mask,
                    const uint8_t *conv, uint32_t flags, char *out, size_t cap)
{
    Buf b = { out, 0, cap, 0 };
    uint32_t s, nin = popcount(input_mask), any_conv = 0;
    char m1[6], tn[8];

    for (s = 0; s < nin; s++)
        any_conv |= in_conv(conv, s);
    put(&b, "%s", s_head);
    if (flags & GPU_VSH_MULZERO)
        put(&b,
            "float4 vmul(float4 a, float4 b) { float4 r = a * b;\n"
            "  if (a.x == 0.0 || b.x == 0.0) r.x = 0.0; if (a.y == 0.0 || b.y == 0.0) r.y = 0.0;\n"
            "  if (a.z == 0.0 || b.z == 0.0) r.z = 0.0; if (a.w == 0.0 || b.w == 0.0) r.w = 0.0;\n"
            "  return r; }\n");
    else
        {   /* RECOMP_VSH_PRECISE=0 drops precise from position math (A/B test). */
        const char *pe = getenv("RECOMP_VSH_PRECISE");
        put(&b, pe && pe[0] == '0' ? "#define PRECISE\n" : "#define PRECISE precise\n");
    }
    put(&b, "#define vmul(a, b) ((a) * (b))\n");
    if (any_conv)
        put(&b, "%s", s_conv_head);
    /* The inputs the program reads, in ascending order, as vertex attributes
     * ATTR0..: the back end's input layout for this shader matches. */
    put(&b, "struct VSIn { uint vid : SV_VertexID;");
    for (s = 0; s < nin; s++) {
        uint8_t c = in_conv(conv, s);
        if (!c)
            put(&b, " float4 i%u : ATTR%u;", s, s);
        else
            put(&b, " %s r%u : ATTR%u;", (c >> 4) == NV2A_XVS_SHORT || (c >> 4) == NV2A_XVS_SHORT_NORM ? "int4"
                                         : (c >> 4) == NV2A_XVS_CMP ? "uint" : "uint4", s, s);
    }
    put(&b, " };\n");
    put(&b,
        "VSOut vs_main(VSIn I) {\n"
        "  PRECISE float4 R0 = 0, R1 = 0, R2 = 0, R3 = 0, R4 = 0, R5 = 0, R6 = 0, R7 = 0;\n"
        "  PRECISE float4 R8 = 0, R9 = 0, R10 = 0, R11 = 0, OP = 0, O5 = 0;\n"
        "  PRECISE float4 O3 = float4(0, 0, 0, 1), O4 = float4(0, 0, 0, 1);\n"
        "  PRECISE float4 O7 = float4(0, 0, 0, 1), O8 = float4(0, 0, 0, 1);\n"
        "  PRECISE float4 O9 = float4(0, 0, 0, 1), O10 = float4(0, 0, 0, 1);\n"
        "  PRECISE float4 O11 = float4(0, 0, 0, 1), O12 = float4(0, 0, 0, 1);\n"
        "  int a0 = 0;\n");
    /* Each converted input once, as fetch_attr returns it (components past
     * the size read 0, 0, 0, 1). */
    for (s = 0; s < nin; s++) {
        static const char sw[] = "xyzw";
        uint8_t c = in_conv(conv, s);
        uint32_t j, sz = c & 15u;
        if (!c)
            continue;
        if ((c >> 4) == NV2A_XVS_CMP) {
            put(&b, "  float4 c%u = cvcmp(I.r%u);\n", s, s);
            continue;
        }
        put(&b, "  float4 c%u = float4(", s);
        for (j = 0; j < 4; j++) {
            const char *sep = j < 3 ? ", " : ");\n";
            if ((c >> 4) == NV2A_XVS_COLOR)        /* bytes B, G, R, A */
                put(&b, "cvT.Load(int(I.r%u.%c) + 3072)%s", s, "zyxw"[j], sep);
            else if (j >= sz)
                put(&b, "%s%s", j == 3 ? "1.0" : "0.0", sep);
            else if ((c >> 4) == NV2A_XVS_UBYTE)
                put(&b, "cvT.Load(int(I.r%u.%c) + 3072)%s", s, sw[j], sep);
            else if ((c >> 4) == NV2A_XVS_SHORT_NORM)
                put(&b, "(float)I.r%u.%c / 32767.0%s", s, sw[j], sep);
            else
                put(&b, "(float)I.r%u.%c%s", s, sw[j], sep);
        }
    }

    for (s = 0; s < n; s++) {
        const uint32_t *ins = prog[s];
        uint32_t mac = F(ins, 1, 21, 4), ilu = F(ins, 1, 25, 3);
        uint32_t mac_mask = F(ins, 3, 24, 4), ilu_mask = F(ins, 3, 16, 4);
        uint32_t tdst = F(ins, 3, 20, 4);
        uint32_t omask = F(ins, 3, 12, 4), oaddr = F(ins, 3, 3, 8);
        int ua = mac != 0;
        int ub = mac == 2 || (mac >= 4 && mac <= 12);
        int uc = mac == 3 || mac == 4 || ilu != 0;
        const char *msrc = mac ? "m" : "float4(0, 0, 0, 0)";
        const char *isrc = ilu ? "u" : "float4(0, 0, 0, 0)";

        put(&b, "  { /* %u */\n", s);
        if (ua) put_src(&b, "a", ins, 0, input_mask, conv);
        if (ub) put_src(&b, "b", ins, 1, input_mask, conv);
        if (uc) put_src(&b, "c", ins, 2, input_mask, conv);

        switch (mac) {
        case 0:  break;
        case 2:  put(&b, "    PRECISE float4 m = vmul(a, b);\n"); break;
        case 3:  put(&b, "    PRECISE float4 m = a + c;\n"); break;
        case 4:  put(&b, "    PRECISE float4 m = vmul(a, b) + c;\n"); break;
        case 5:  put(&b, "    PRECISE float4 m = (a.x * b.x + a.y * b.y + a.z * b.z).xxxx;\n"); break;
        case 6:  put(&b, "    PRECISE float4 m = (a.x * b.x + a.y * b.y + a.z * b.z + b.w).xxxx;\n"); break;
        case 7:  put(&b, "    PRECISE float4 m = (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w).xxxx;\n"); break;
        case 8:  put(&b, "    PRECISE float4 m = float4(1.0, a.y * b.y, a.z, b.w);\n"); break;
        case 9:  put(&b, "    PRECISE float4 m = vmin(a, b);\n"); break;
        case 10: put(&b, "    PRECISE float4 m = vmax(a, b);\n"); break;
        case 11: put(&b, "    PRECISE float4 m = vslt(a, b);\n"); break;
        case 12: put(&b, "    PRECISE float4 m = vsge(a, b);\n"); break;
        case 13: put(&b, "    PRECISE float4 m = a;\n"); break;
        default: put(&b, "    PRECISE float4 m = a;\n"); break;        /* mov, 14, 15 */
        }
        switch (ilu) {
        case 0: break;
        case 1: put(&b, "    PRECISE float4 u = c;\n"); break;
        case 2: put(&b, "    PRECISE float4 u = ircp(c.x);\n"); break;
        case 3: put(&b, "    PRECISE float4 u = ircc(c.x);\n"); break;
        case 4: put(&b, "    PRECISE float4 u = irsq(c.x);\n"); break;
        case 5: put(&b, "    PRECISE float4 u = iexp(c.x);\n"); break;
        case 6: put(&b, "    PRECISE float4 u = ilog(c.x);\n"); break;
        default: put(&b, "    PRECISE float4 u = ilit(c);\n"); break;
        }
        if (mac == 13)                                  /* arl */
            put(&b, "    a0 = (int)floor(a.x + 0.001);\n");

        if (mac && mac != 13 && mac_mask && tdst <= 12) {
            mask_str(mac_mask, m1);
            put(&b, "    %s%s = m%s;\n", temp_name(tdst, tn), m1, m1);
        }
        if (ilu && ilu_mask) {
            uint32_t it = mac ? 1u : tdst;          /* paired: always R1 */
            if (it <= 12) {
                mask_str(ilu_mask, m1);
                put(&b, "    %s%s = u%s;\n", temp_name(it, tn), m1, m1);
            }
        }
        if (omask && F(ins, 3, 11, 1)) {
            const char *src = F(ins, 3, 2, 1) ? isrc : msrc;
            char ms[6];
            mask_str(omask, ms);
            if (oaddr == 0)
                put(&b, "    OP%s = (%s)%s;\n", ms, src, ms);
            else if (oaddr == 3 || oaddr == 4 || oaddr == 5 || oaddr == 7 || oaddr == 8
                     || (oaddr >= 9 && oaddr <= 12))
                put(&b, "    O%u%s = (%s)%s;\n", oaddr, ms, src, ms);
        }
        put(&b, "  }\n");
        if (F(ins, 3, 0, 1))
            break;
    }

    put(&b,
        "  VSOut o;\n"
        "  PRECISE float4 P = OP;\n"
        "  if (asuint(P.w) == 0u) P.w = 1.0;\n"         /* +0 only; -0 stays behind */
        "  P.x *= vsinfo.x; P.y *= vsinfo.y;\n"
        "  PRECISE float w = P.w;\n"
        "  PRECISE float x = P.x * surf.z * 2.0 - 1.0;\n"
        "  PRECISE float y = 1.0 - P.y * surf.w * 2.0;\n"
        "  PRECISE float zr = ((zinfo.w > 0.5 ? P.w : P.z) - depth.x) * depth.y;\n"
        "  PRECISE float z = depth.z > 0.5 ? saturate(zr) : zr;\n"
        "  PRECISE float4 pos = float4(x * w, y * w, z * w, w);\n"
        "  o.p = pos;\n"
        "  o.clip.x = w - 1e-3;\n"
        "  o.clip.y = vsinfo.z > 0.5 ? (P.z - vsinfo.w) * w : 1.0;\n"
        /* SET_CLIP_MIN/MAX with ZCLAMP_EN = CULL: drop what lies outside the
         * range, in the zeta unit the title depth-tests in -- screen w when
         * SET_CONTROL0 enables the w-buffer (linear in clip space as it is),
         * else screen z (affine in screen space, hence the w factor). */
        "  PRECISE float zc = zinfo.w > 0.5 ? P.w : P.z;\n"
        "  PRECISE float zs = zinfo.w > 0.5 ? 1.0 : w;\n"
        "  o.clip.z = zinfo.z > 0.5 ? (zc - zinfo.x) * zs : 1.0;\n"
        "  o.clip.w = zinfo.z > 0.5 ? (zinfo.y - zc) * zs : 1.0;\n"
        "  o.d0 = saturate(O3); o.d1 = saturate(O4); o.b0 = saturate(O7); o.b1 = saturate(O8);\n"
        "  o.fog = fogf(O5.x); o.fogp = o.fog;\n"
        "  o.tc0 = O9; o.tc1 = O10; o.tc2 = O11; o.tc3 = O12;\n"
    "  o.tA = float4(0, 0, 0, 0); o.tB = float4(0, 0, 0, 0); o.tC = float4(0, 0, 0, 0);\n"
        "  return o;\n"
        "}\n");
    if (b.overflow)
        return 0;
    return b.n;
}
