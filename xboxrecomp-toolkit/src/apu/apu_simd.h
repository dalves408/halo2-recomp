/*
 * apu_simd.h - four floats at a time for the mixer's inner loops
 *
 * The sound thread was 70% of a core on a Unisoc T7280 (Halo 2, The Cairo Station, 2026-12-25), most of it in sums
 * the compiler may not reorder by itself. NEON, SSE2, or plain C with the same grouping, so every build gets the
 * same sums; against the one-at-a-time loops only the last bits of rounding differ.
 */
#ifndef APU_SIMD_H
#define APU_SIMD_H

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
typedef float32x4_t ApuV4;
static inline ApuV4 v4_load(const float *p) { return vld1q_f32(p); }
static inline void  v4_store(float *p, ApuV4 a) { vst1q_f32(p, a); }
static inline ApuV4 v4_set(float a) { return vdupq_n_f32(a); }
static inline ApuV4 v4_add(ApuV4 a, ApuV4 b) { return vaddq_f32(a, b); }
static inline ApuV4 v4_sub(ApuV4 a, ApuV4 b) { return vsubq_f32(a, b); }
static inline ApuV4 v4_mul(ApuV4 a, ApuV4 b) { return vmulq_f32(a, b); }
static inline ApuV4 v4_mla(ApuV4 a, ApuV4 b, ApuV4 c) { return vfmaq_f32(a, b, c); }        /* a + b * c */
static inline ApuV4 v4_lo2(ApuV4 a) { return vzip1q_f32(a, a); }                             /* 0 0 1 1 */
static inline ApuV4 v4_hi2(ApuV4 a) { return vzip2q_f32(a, a); }                             /* 2 2 3 3 */
static inline int   v4_differ(ApuV4 a, ApuV4 b) { return vminvq_u32(vceqq_f32(a, b)) == 0; }
/* values under lim in size become 0 */
static inline ApuV4 v4_flush(ApuV4 a, float lim)
{ return vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(a), vcageq_f32(a, vdupq_n_f32(lim)))); }
#elif defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
typedef __m128 ApuV4;
static inline ApuV4 v4_load(const float *p) { return _mm_loadu_ps(p); }
static inline void  v4_store(float *p, ApuV4 a) { _mm_storeu_ps(p, a); }
static inline ApuV4 v4_set(float a) { return _mm_set1_ps(a); }
static inline ApuV4 v4_add(ApuV4 a, ApuV4 b) { return _mm_add_ps(a, b); }
static inline ApuV4 v4_sub(ApuV4 a, ApuV4 b) { return _mm_sub_ps(a, b); }
static inline ApuV4 v4_mul(ApuV4 a, ApuV4 b) { return _mm_mul_ps(a, b); }
static inline ApuV4 v4_mla(ApuV4 a, ApuV4 b, ApuV4 c) { return _mm_add_ps(a, _mm_mul_ps(b, c)); }
static inline ApuV4 v4_lo2(ApuV4 a) { return _mm_unpacklo_ps(a, a); }
static inline ApuV4 v4_hi2(ApuV4 a) { return _mm_unpackhi_ps(a, a); }
static inline int   v4_differ(ApuV4 a, ApuV4 b) { return _mm_movemask_ps(_mm_cmpneq_ps(a, b)) != 0; }
static inline ApuV4 v4_flush(ApuV4 a, float lim)
{
    __m128 mag = _mm_andnot_ps(_mm_set1_ps(-0.0f), a);
    return _mm_and_ps(a, _mm_cmpge_ps(mag, _mm_set1_ps(lim)));
}
#else
#include <math.h>
typedef struct { float f[4]; } ApuV4;
static inline ApuV4 v4_load(const float *p) { ApuV4 r = { { p[0], p[1], p[2], p[3] } }; return r; }
static inline void  v4_store(float *p, ApuV4 a) { p[0] = a.f[0]; p[1] = a.f[1]; p[2] = a.f[2]; p[3] = a.f[3]; }
static inline ApuV4 v4_set(float a) { ApuV4 r = { { a, a, a, a } }; return r; }
static inline ApuV4 v4_add(ApuV4 a, ApuV4 b) { for (int i = 0; i < 4; i++) a.f[i] += b.f[i]; return a; }
static inline ApuV4 v4_sub(ApuV4 a, ApuV4 b) { for (int i = 0; i < 4; i++) a.f[i] -= b.f[i]; return a; }
static inline ApuV4 v4_mul(ApuV4 a, ApuV4 b) { for (int i = 0; i < 4; i++) a.f[i] *= b.f[i]; return a; }
static inline ApuV4 v4_mla(ApuV4 a, ApuV4 b, ApuV4 c) { for (int i = 0; i < 4; i++) a.f[i] += b.f[i] * c.f[i]; return a; }
static inline ApuV4 v4_lo2(ApuV4 a) { ApuV4 r = { { a.f[0], a.f[0], a.f[1], a.f[1] } }; return r; }
static inline ApuV4 v4_hi2(ApuV4 a) { ApuV4 r = { { a.f[2], a.f[2], a.f[3], a.f[3] } }; return r; }
static inline int   v4_differ(ApuV4 a, ApuV4 b) { int d = 0; for (int i = 0; i < 4; i++) d |= a.f[i] != b.f[i]; return d; }
static inline ApuV4 v4_flush(ApuV4 a, float lim) { for (int i = 0; i < 4; i++) if (!(fabsf(a.f[i]) >= lim)) a.f[i] = 0.0f; return a; }
#endif

static inline float v4_sum(ApuV4 a) { float t[4]; v4_store(t, a); return (t[0] + t[2]) + (t[1] + t[3]); }

#endif
