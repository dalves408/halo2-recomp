/**
 * Xbox Static Recompilation - Runtime Type Definitions
 *
 * Type definitions and helper macros used by mechanically translated
 * x86 -> C code. Each original x86 function is translated to a C
 * function that uses these types and macros.
 *
 * This is a reusable template for ANY Xbox game. Game-specific
 * customization should go in separate headers.
 *
 * Memory model:
 *   Xbox data sections are mapped to their original VAs via
 *   CreateFileMapping + MapViewOfFileEx (see xbox_memory.h).
 *   Recompiled code accesses globals via pointer casts, e.g.:
 *     *(uint32_t*)0x003B2360
 *
 * Register model:
 *   Volatile registers (eax, ecx, edx, esp) are global variables,
 *   matching real x86 behavior where these registers are shared
 *   across all code. This enables correct argument passing via the
 *   simulated stack and return value communication via eax.
 *
 *   Callee-saved registers (ebx, esi, edi) are also global because
 *   callers pass implicit parameters through them (e.g. 'this' via
 *   esi in thiscall). The callee-save contract is enforced by
 *   PUSH32/POP32 instructions in the generated code, not by C local
 *   variable scoping.
 *
 *   ebp is NOT global - it stays local in each function because many
 *   FPO (Frame Pointer Omission) functions use it as scratch without
 *   save/restore. For SEH functions, g_seh_ebp bridges the gap.
 *
 * Calling convention:
 *   All translated functions are void(void). Arguments are passed
 *   on the simulated Xbox stack (via push instructions before call).
 *   Return values are communicated through g_eax.
 *   The call instruction pushes the real guest return address (the VA of
 *   the instruction after the call); ret discards it with esp += 4.
 *   The value is never used to transfer control -- control flow is C
 *   call/return -- but it must be correct because guest code reads it
 *   (__SEH_prolog's scope table, _alloca probes, "mov eax, [esp]").
 */

#ifndef RECOMP_TYPES_H
#define RECOMP_TYPES_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
/* math.h is load-bearing, and its absence was invisible.
 *
 * The lifter emits sqrt() and fabs() for fsqrt/fabs -- 146 of them in one of
 * Halo's nine chunks alone -- and now sin/cos/tan/atan2/log2/exp2/fmod for the
 * x87 transcendentals. With no declaration in scope, C89 implicit declaration
 * makes every one of them return `int`: the caller reads EAX instead of XMM0 and
 * gets garbage, then converts that garbage to double. Vector normalisation is
 * 1/sqrt(x), so this corrupts every matrix the title builds.
 *
 * Nothing reported it because generated code is compiled with /w (see the game
 * CMakeLists) -- MSVC's C4013 was emitted and discarded. Same failure as the
 * missing stdlib.h in kernel_bridge.c, in a hotter path. */
#include <math.h>
#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
#include <xmmintrin.h>
#include <emmintrin.h>
#endif

/* MSVC's __forceinline -> gcc/clang equivalent on POSIX. */
#if !defined(_MSC_VER) && !defined(__forceinline)
#define __forceinline inline __attribute__((always_inline))
#endif

/* Guest debug output: INT 2D, the Xbox kernel debug trap.
 *
 * eax selects the service, ecx carries its argument. Service 1 prints the
 * ANSI_STRING ecx points at -- what OutputDebugStringA compiles to. The int3
 * that always follows is the slide byte the kernel steps over, so the lifter
 * emits nothing for it; lifting it to __debugbreak() terminated the process
 * with STATUS_BREAKPOINT the first time a title tried to print. */
void recomp_debug_service(uint32_t service, uint32_t arg_va);

/* MSVC's __debugbreak() intrinsic -> gcc/clang equivalent.
 * The auto-generated code emits __debugbreak for x86 INT 3 instructions.
 * !defined(__debugbreak) is not enough on its own: MinGW declares __debugbreak
 * as a function, not a macro, so that test passes and the macro is defined
 * anyway. Any windows.h reaching this TU afterwards then fails to declare it.
 * Excluding _WIN32 outright leaves the SDK's own int3 intrinsic in place. */
#if !defined(_MSC_VER) && !defined(_WIN32) && !defined(__debugbreak)
#define __debugbreak() __builtin_trap()
#endif

/* ================================================================
 * Memory offset
 * ================================================================ */

/**
 * Memory offset from Xbox VA to actual mapped address.
 * When Xbox memory is mapped at the original address (0x00010000),
 * this is 0 and the MEM macros are simple identity casts.
 * When mapped elsewhere, this adjusts all memory accesses.
 *
 * Set once during memory initialization, then read-only.
 */
extern ptrdiff_t g_xbox_mem_offset;

/* Bounds of the title's executable sections, filled in by
 * xbox_MemoryLayoutInit from the XBE's own section table. Zero means "not
 * loaded yet", which RECOMP_ICALL_IS_CODE treats as allow.
 *
 * These replace a hardcoded 0x00400000 cutoff that was only ever right for one
 * title -- see the comment where they are defined in xbox_memory_layout.c. */
/* --force-return: read once at startup, so the check at each forced ret is a
 * load rather than a getenv. Zero unless RECOMP_FORCE_RETURN is set, which is
 * what lets a build carrying forced functions behave normally by default. */
extern int g_force_return;

extern uint32_t g_xbox_code_lo;
extern uint32_t g_xbox_code_hi;

/* Is this indirect-call target plausibly code?
 *
 * Synthetic kernel thunks live at 0xFE0000xx and are dispatched by
 * recomp_lookup_kernel, so they are always allowed. Everything else has to lie
 * inside an executable section of the loaded title. A target that fails this is
 * a garbage pointer that reached a call site, and calling it would be worse
 * than dropping it. */
#define RECOMP_ICALL_IS_CODE(_va) \
    ((_va) >= 0xFE000000u || g_xbox_code_hi == 0u || \
     ((_va) >= g_xbox_code_lo && (_va) < g_xbox_code_hi))

/* ================================================================
 * Global registers
 * ================================================================ */

/**
 * Volatile x86 registers (caller-saved):
 *   eax - return values, general accumulator
 *   ecx - 'this' pointer for thiscall, loop counter
 *   edx - high dword of multiply/divide, general
 *   esp - stack pointer (initialized to top of Xbox stack)
 *
 * Callee-saved x86 registers (also global):
 *   ebx, esi, edi - global because callers pass implicit parameters
 *   through them. The callee-save contract is enforced by generated
 *   PUSH32/POP32 instructions.
 *
 * NOT global: ebp - stays local in each function because FPO
 * functions use it as scratch. For SEH, g_seh_ebp bridges the gap.
 */
/* Per-thread register state.
 *
 * These started as plain globals, which works exactly as long as one thread
 * runs recompiled code. Halo is the first title to create real workers (its
 * cache/file loader), and the runtime papered over that by running every worker
 * synchronously inside PsCreateSystemThreadEx -- so a worker that blocks
 * waiting for work never returns and startup deadlocks.
 *
 * On hardware each thread has its own register set, so model it that way.
 * Thread-local costs an indirection per access; a deadlock costs the title. */
#if defined(_MSC_VER)
#  define RECOMP_TLS __declspec(thread)
#elif defined(__GNUC__) || defined(__clang__)
#  define RECOMP_TLS __thread
#else
#  define RECOMP_TLS _Thread_local
#endif

#ifndef RECOMP_REGS_STRUCT
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
#endif

/* x87 stack. Per-thread for the same reason the integer registers are:
 * arguments are passed in st(0)/st(1) across call boundaries. */
#ifndef RECOMP_REGS_STRUCT
extern RECOMP_TLS double g_fp_stack[8];
extern RECOMP_TLS int g_fp_top;
#endif

/**
 * SEH frame pointer bridge.
 *
 * __SEH_prolog sets up ebp for the caller, but since ebp is a local
 * variable in each function, the caller can't see the prolog's change.
 * The prolog writes g_seh_ebp, and the caller reads it after the call.
 * Similarly, __SEH_epilog reads g_seh_ebp at entry and writes it at exit.
 */
/* Linear base of the fs segment: where the fake TIB lives. Generated code
 * adds this to every fs-relative address, so page zero stays unmapped and a
 * null dereference faults instead of hitting the TIB. Must match
 * XBOX_FS_BASE in src/kernel/xbox_memory_layout.h.
 *
 * Per-thread, because a TIB is. fs:[0] is the SEH chain head and fs:[4]
 * reaches the CRT's per-thread data, so a single shared base makes every
 * guest thread the same thread as far as the CRT is concerned. */
#ifndef RECOMP_REGS_STRUCT
extern RECOMP_TLS uint32_t g_fs_base;
#endif
#define XBOX_FS_BASE g_fs_base

#ifndef RECOMP_REGS_STRUCT
extern RECOMP_TLS uint32_t g_seh_ebp;
#endif

/* ---- non-local jumps (setjmp / longjmp) --------------------------------
 *
 * A recompiled function is a real C function, so restoring the guest esp is
 * only half of a longjmp: the abandoned frames are still on the native stack,
 * and control returns into them once the resume point finishes. Pairing each
 * guest jmp_buf with a native one -- taken at the setjmp call site, the only
 * place a native setjmp is valid -- makes the guest jump a native jump, so the
 * frames actually unwind.
 *
 * recomp_setjmp_slot() returns the native buffer for a guest jmp_buf address,
 * allocating one on first use. recomp_guest_longjmp() restores the guest
 * registers the CRT's longjmp would and jumps; it returns 0, without jumping,
 * for a buffer that has no native counterpart, leaving the caller to fall back
 * to the guest's own longjmp.
 */
/* Atomic read-modify-write, for the lock-prefixed instructions.
 *
 * "lock xadd" and "lock cmpxchg" are what InterlockedIncrement and
 * InterlockedCompareExchange compile to, so they carry a title's reference
 * counts and its lock-free lists. They used to lift to a TODO comment, which
 * meant a refcount that never moved and a compare-and-swap that never swapped
 * -- harmless while every guest thread ran synchronously, and not once the
 * runtime began spawning real ones.
 *
 * Genuinely atomic, not merely correct in isolation: the guest's own threads
 * now run on real host threads, so a read-modify-write that races is exactly
 * the bug these instructions exist to prevent.
 */
#if defined(_MSC_VER)
#include <intrin.h>
#define RECOMP_ATOMIC_ADD32(p, v)     ((uint32_t)_InterlockedExchangeAdd((volatile long *)(p), (long)(v)))
#define RECOMP_ATOMIC_CAS32(p, cmp, val)     ((uint32_t)_InterlockedCompareExchange((volatile long *)(p),                                            (long)(val), (long)(cmp)))
#else
#define RECOMP_ATOMIC_ADD32(p, v)     ((uint32_t)__sync_fetch_and_add((volatile uint32_t *)(p), (uint32_t)(v)))
#define RECOMP_ATOMIC_CAS32(p, cmp, val)     ((uint32_t)__sync_val_compare_and_swap((volatile uint32_t *)(p),                                            (uint32_t)(cmp), (uint32_t)(val)))
#endif

#include <setjmp.h>
jmp_buf *recomp_setjmp_slot(uint32_t buf_va);
int recomp_guest_longjmp(uint32_t buf_va, uint32_t value);
#ifndef RECOMP_REGS_STRUCT
extern RECOMP_TLS uint32_t g_ebp;
#endif

/* EFLAGS.DF, and the signed step the string instructions take because of it.
 *
 * `cld`/`std` used to lift to a comment and every string instruction stepped
 * forwards regardless. That is right almost everywhere -- DF is 0 by ABI and
 * the compiler restores it -- but MSVC's strrchr is `std; repne scasb` from
 * the terminator backwards, so it scanned forwards off the end of the string
 * and returned a pointer into whatever followed. The Xbox Dashboard uses it to
 * split "y:\default.xip" into a mount path; with strrchr wrong the archive
 * registered itself under its own full filename, no resource in it could ever
 * be found by name, and the dashboard rebooted rather than showing a UI.
 * memmove's overlapping case is the same instruction and the same bug.
 */
#ifndef RECOMP_REGS_STRUCT
extern RECOMP_TLS int g_df;
extern RECOMP_TLS uint32_t g_eflags; /* EFLAGS image: pushfd, popfd, calls */
#endif
#define RECOMP_DF_STEP(n) (g_df ? -(int32_t)(n) : (int32_t)(n))

/* EFLAGS as pushfd and popfd see it.
 *
 * The arithmetic flags are lazy: a jcc rebuilds them from the instruction
 * that set them, and the lifter writes them into g_eflags (publish_flags in
 * lifter.py) right before a pushfd, and before a call, a ret or a tail jump
 * whose other side reads them, so a callee that returns its answer in ZF or
 * CF reaches its caller.
 * The rest of the word lives in g_eflags too: popfd loads it, masked to the
 * bits a P3 lets ring 0 write (CF PF AF ZF SF TF IF DF OF IOPL NT AC ID),
 * with bit 1 always set. The ID bit (21) round-trips, which is how code
 * learns the CPU has cpuid; a jcc right after popfd reads its flags from
 * here.
 *
 * recomp_pushfd builds the pushed word from g_eflags, with DF from g_df,
 * which std/cld keep. cli and sti do not update IF (they have no lift that
 * touches it), so a pushfd after them reports the IF of the last popfd image:
 * set, unless the guest popped it clear. */
#define RECOMP_EFL_WRITABLE 0x00247FD5u
static inline uint32_t recomp_pushfd(void) {
    return (g_eflags & ~0x400u) | 0x2u | (g_df ? 0x400u : 0u);
}
static inline void recomp_popfd(uint32_t v) {
    g_eflags = (v & RECOMP_EFL_WRITABLE) | 0x2u;
    g_df = (int)((v >> 10) & 1u);
}

/* cpuid: out[0..3] = eax, ebx, ecx, edx for leaf `leaf` (subleaf unused).
 * The runtime answers as the Xbox's Coppermine-class Pentium III. */
void xbox_Cpuid(uint32_t leaf, uint32_t subleaf, uint32_t out[4]);

/* x87 control and status. Thread-local for the same reason the x87 stack
   above is: one guest routine can lift to several C functions, so a compare
   and the FNSTSW that reads it can land in different bodies, and the control
   word has to survive a call. (g_fp_stack/g_fp_top are declared above.) */
#ifndef RECOMP_REGS_STRUCT
extern RECOMP_TLS uint16_t g_fp_control_word;
extern RECOMP_TLS int g_fp_cmp;
extern RECOMP_TLS uint16_t g_fp_cc;
#endif
/* SSE control and status (MXCSR), reset value 0x1F80: every exception
 * masked, rounding to nearest. Like the x87 control word it is guest state
 * that STMXCSR stores and LDMXCSR loads; the host's MXCSR is never changed.
 * The rounding-control bits (13-14) steer CVTSS2SI/CVTSD2SI. The exception
 * flags (bits 0-5) are not modelled and read as clear, as the x87 status
 * word's exception byte is not. */
#ifndef RECOMP_REGS_STRUCT
extern RECOMP_TLS uint32_t g_mxcsr;
#endif
/* x87 precision control (control word bits 8-9). The stack is double-backed,
 * which matches PC=53 and is close enough for PC=64, but PC=24 -- what the
 * Xbox runs with -- rounds every arithmetic result to float. A title that
 * compares a freshly computed value against the same value stored as a float
 * relies on that: Burnout 3's sorted draw list re-inserts a node by walking
 * while `v > next` / `v < prev`, and with v left at double precision it sits
 * between its own stored copy and a neighbour and walks back and forth
 * forever, which froze every race at the start line.
 *
 * PC narrows the significand only; the exponent keeps the register's range.
 * So a plain (float) cast is right only inside float's range -- outside it,
 * it would turn a large intermediate into inf (and inf*0 into NaN) or flush a
 * tiny one to 0, where the x87 carries on. Those go the long way. */
static inline double recomp_fp_round24(double x) {
    double ax = fabs(x);
    int e;
    if ((ax <= 3.4028234663852886e38 && ax >= 1.1754943508222875e-38) || ax == 0.0
        || x != x || ax == INFINITY)
        return (double)(float)x;
    x = frexp(x, &e);                      /* |x| in [0.5, 1): float-exact range */
    return ldexp((double)(float)x, e);
}
#define RECOMP_FP_PC(x) ((g_fp_control_word & 0x300u) ? (double)(x) : recomp_fp_round24(x))
#define RECOMP_FCMP_CC(c) ((uint16_t)((c)==2 ? 0x4500u : (c)<0 ? 0x0100u : (c)>0 ? 0u : 0x4000u))
/* Values in the existing double-backed stack are all representable as normal
 * x87 extended values, including binary64 subnormals. Empty stack tags and
 * unsupported extended encodings are not represented by this stack model. */
static inline uint16_t recomp_fxam(double value) {
    return (uint16_t)((signbit(value) ? 0x0200u : 0u) |
        (isnan(value) ? 0x0100u : isinf(value) ? 0x0500u :
         value == 0.0 ? 0x4000u : 0x0400u));
}

/* Result of an x87 compare, in the shape the status word wants:
 *   -1 less, 0 equal, 1 greater, 2 unordered (either operand is NaN).
 * The unordered case is not a curiosity: `fucompp` of a value with itself
 * followed by `test ah, 0x44; jp` is how this era's CRT asks "is this a NaN",
 * and collapsing it to "equal" answers no every time. */
#define RECOMP_FCMP(a, b)     (((a) != (a) || (b) != (b)) ? 2 : (a) < (b) ? -1 : (a) > (b) ? 1 : 0)
/* x87 rounding to an integral value under the guest RC bits (control word
 * bits 10-11: 0 nearest-even, 1 down, 2 up, 3 toward zero). FRNDINT rounds
 * this way, and so does FIST before its store; neither may follow the HOST's
 * rounding mode, which the guest's fldcw never reaches. MSVC's CRT floor() and
 * ceil() are `fldcw RC=down/up` (via _ctrlfp) around _frnd, a bare frndint,
 * so a frndint lifted as rint() made both of them round to nearest.
 * NaN, the infinities and values already integral come back unchanged, and a
 * zero result keeps the operand's sign, as FRNDINT's does. */
static inline double recomp_frndint(double value, uint16_t control) {
    double rounded;
    if (!isfinite(value)) return value;
    switch((control>>10)&3) {
    case 1: rounded=floor(value); break;
    case 2: rounded=ceil(value); break;
    case 3: rounded=trunc(value); break;
    default: {
        double lo=floor(value), fraction=value-lo;
        rounded=lo;
        if(fraction>0.5 || (fraction==0.5 && fmod(lo,2.0)!=0.0)) rounded=lo+1.0;
        break;
    }
    }
    return rounded == 0.0 ? copysign(0.0, value) : rounded;
}
/* x87 integer stores use the guest RC bits, independently of host rounding.
 * Masked invalid conversions store the signed integer-indefinite value. */
static inline int64_t recomp_fist(double value, uint16_t control, unsigned bits) {
    double rounded = recomp_frndint(value, control);
    double limit=ldexp(1.0,(int)bits-1);
    if(!isfinite(rounded) || rounded < -limit || rounded >= limit)
        return bits==64?INT64_MIN:-(INT64_C(1)<<(bits-1));
    return (int64_t)rounded;
}

/* fld/fstp tbyte: 64-bit significand with an explicit integer bit, 15-bit
 * exponent biased by 16383, sign on top. The stack is double, so a load
 * rounds to 53 bits and a store is exact. */
static inline double recomp_f80_load(uint64_t mant, uint16_t se) {
    int e = se & 0x7fff;
    double v = e == 0x7fff ? ((mant << 1) ? NAN : INFINITY)
                           : ldexp((double)mant, e - 16383 - 63);
    return (se & 0x8000u) ? -v : v;
}
static inline uint16_t recomp_f80_store(double v, uint64_t *mant) {
    union { double d; uint64_t u; } bits;
    uint16_t sign = signbit(v) ? 0x8000u : 0u;
    int e;
    bits.d = v;
    if (v != v) { *mant = 0x8000000000000000ull | (bits.u << 11); return sign | 0x7fffu; }
    if (isinf(v)) { *mant = 0x8000000000000000ull; return sign | 0x7fffu; }
    if (v == 0.0) { *mant = 0; return sign; }
    v = frexp(fabs(v), &e);
    *mant = (uint64_t)(int64_t)ldexp(v, 63) << 1;
    return (uint16_t)(sign | (e + 16382));
}

/* Trig range failure leaves both value and stack depth unchanged. */
static inline int recomp_fp_trig_in_range(double value) {
    if (isfinite(value) && fabs(value) >= 0x1p63) {
        g_fp_cc |= 0x0400u;
        return 0;
    }
    g_fp_cc &= (uint16_t)~0x0400u;
    return 1;
}

/* x87 FSIN, FCOS, FSINCOS and FPTAN values, for an operand that
 * recomp_fp_trig_in_range has let through.
 *
 * The x87 reduces the operand modulo pi/4 with a 66-bit pi,
 * 0xC90FDAA22168C234C * 2^-66, not the true pi libm reduces with. The
 * reduced argument is off by k * (pi - pi66) / 4 for k eighth-turns removed,
 * so the hardware returns f(x * (1 + D)), D = (pi - pi66) / pi66, where libm
 * returns f(x). At x = 1e10 the two cosines differ in the 11th digit, and the
 * x87's fsin(pi) is 1.2246063538223773e-16, not 1.2246467991473532e-16. A
 * title that runs sin() on an accumulated, never-wrapped angle drifts from
 * libm that way on a Pentium III, so the recompiled one has to drift too.
 *
 * 1 + D rounds to 1, so the shift is applied as a correction to libm's s and
 * c by angle addition, in the versine form (v = 1 - cos e = 2 sin^2(e/2)):
 * the correction stays small next to s and the sum rounds once, which keeps a
 * result near a zero of the function accurate. Below |e| = 2^-26 (|x| under
 * about 1.16e13) sin e is e and v is below half an ulp, so that costs no
 * libm call beyond the other one of the pair. tests/x87_trig/model.py derives
 * the vectors and the error budget (a third of the conformance tolerance).
 * tan = sin/cos loses relative accuracy as cos(x * (1 + D)) nears 0, as the
 * hardware's own tan does there; the budget sweep leaves out |cos| < 1e-2.
 *
 * For |x| <= pi/4 the hardware does no reduction and libm's value is
 * returned as it is. No precision-control rounding: PC only narrows FADD,
 * FSUB, FMUL, FDIV and FSQRT, and the transcendentals always deliver 64 bits.
 * Inf and NaN give NaN (invalid is masked), as libm's do. */
#define RECOMP_X87_PI66_D 1.2874146789751208e-21 /* 0x1.8518e2da2e893p-70 */
static inline int recomp_x87_reduces(double x) {
    return isfinite(x) && fabs(x) > 0.78539816339744830962;
}
static inline void recomp_x87_sincos_pi66(double x, double *s, double *c) {
    double e = x * RECOMP_X87_PI66_D, se, v, sx = sin(x), cx = cos(x);
    if (fabs(e) < 1.4901161193847656e-08) { /* 2^-26 */
        se = e; v = 0.0;
    } else {
        double h = sin(0.5 * e);
        se = sin(e); v = 2.0 * h * h;
    }
    *s = sx + (cx * se - sx * v);
    *c = cx - (sx * se + cx * v);
}
static inline double recomp_x87_sin(double x) {
    double s, c;
    if (!recomp_x87_reduces(x)) return sin(x);
    recomp_x87_sincos_pi66(x, &s, &c);
    return s;
}
static inline double recomp_x87_cos(double x) {
    double s, c;
    if (!recomp_x87_reduces(x)) return cos(x);
    recomp_x87_sincos_pi66(x, &s, &c);
    return c;
}
/* Returns the sine; *c is the cosine FSINCOS then pushes. */
static inline double recomp_x87_sincos(double x, double *c) {
    double s;
    if (!recomp_x87_reduces(x)) { *c = cos(x); return sin(x); }
    recomp_x87_sincos_pi66(x, &s, c);
    return s;
}
static inline double recomp_x87_tan(double x) {
    double s, c;
    if (!recomp_x87_reduces(x)) return tan(x);
    recomp_x87_sincos_pi66(x, &s, &c);
    return s / c;
}

static inline double recomp_fscale(double value, double scale) {
    if (isnan(value) || isnan(scale)) return value + scale;
    if (scale == INFINITY)
        return value == 0.0 ? NAN : copysign(INFINITY, value);
    if (scale == -INFINITY)
        return isinf(value) ? NAN : copysign(0.0, value);
    /* Finite exponents beyond this clamp already overflow/underflow double.
     * Avoid an undefined float-to-int cast for the much larger x87 inputs. */
    return scalbn(value, scale > 4096 ? 4096 : scale < -4096 ? -4096 : (int)scale);
}

static inline double recomp_fprem(double a, double b, int nearest) {
    int quotient = 0, ea = 0, eb = 0;
    unsigned q;
    double result;
    if (isfinite(a) && isfinite(b) && a != 0.0 && b != 0.0) {
        frexp(a, &ea); frexp(b, &eb);
        if (ea - eb >= 64) {
            /* Intel permits 32..63 bits of quotient per partial reduction.
             * Keep C2 set; the guest repeats until a complete reduction. */
            g_fp_cc |= 0x0400u;
            return fmod(a, scalbn(b, ea - eb - 32));
        }
    }
    result = remquo(a, b, &quotient);
    /* remquo's quotient is round-to-nearest; FPREM chops. Step back one in
     * magnitude, on the low bits remquo returns, before reading C0/C3/C1. */
    q = (unsigned)(quotient < 0 ? -quotient : quotient);
    if (!nearest && result != 0.0 && isfinite(result) && signbit(result) != signbit(a)) {
        result += copysign(fabs(b), a);
        q -= 1u;
    }
    /* C0/C3/C1 contain quotient bits 2/1/0; C2 says complete. */
    g_fp_cc = (uint16_t)(((q & 4u) << 6) | ((q & 2u) << 13) | ((q & 1u) << 9));
    return result;
}

/* CVTSS2SI/CVTSD2SI (and the truncating CVTT forms) to a 32-bit integer.
 * The non-truncating forms round under MXCSR.RC (bits 13-14), which uses the
 * x87 RC encoding, so recomp_frndint does the rounding. A C cast would always
 * truncate, and is undefined out of range; the hardware answers NaN, the
 * infinities and out-of-range values with the integer indefinite. */
static inline int32_t recomp_cvt_si32(double value, uint32_t mxcsr, int truncate) {
    double rounded = truncate ? (isfinite(value) ? trunc(value) : value)
                              : recomp_frndint(value, (uint16_t)(((mxcsr >> 13) & 3u) << 10));
    if (!(rounded >= -2147483648.0 && rounded <= 2147483647.0))
        return (int32_t)0x80000000u;
    return (int32_t)rounded;
}

/* ================================================================
 * ICALL trace ring buffer (for debugging indirect calls)
 * ================================================================ */

/** Size of the ring buffer (must be power of 2). */
#define ICALL_TRACE_SIZE 16

/** Ring buffer of recent indirect call target VAs. */
extern volatile uint32_t g_icall_trace[ICALL_TRACE_SIZE];

/** Current write index into the ring buffer. */
extern volatile uint32_t g_icall_trace_idx;

/** Total count of indirect calls executed. */
extern volatile uint64_t g_icall_count;

/**
 * Called when an indirect call target cannot be resolved.
 * Implement this in your game-specific code to log diagnostics.
 * The va parameter is the Xbox VA that failed to resolve.
 */
void recomp_icall_fail_log(uint32_t va);

/* Report an indirect call whose target is not code (a null or wild
 * function pointer). Rate-limited per address by the implementation,
 * because these usually arrive inside a loop -- which is exactly why
 * they must be reported: silently skipping one turns a diagnosable null
 * vtable call into an unexplained hang. */
void recomp_icall_not_code_log(uint32_t va);

/* Indirect-branch target feedback. The ring buffer above is crash forensics --
 * 16 entries, overwritten constantly. This is a durable, deduplicated record of
 * every target the title ever reached, for feeding back into the next codegen
 * run (tools/recomp/icall_feedback.py).
 *
 * The header is pulled in only when the feature is on, so a default build needs
 * neither the file nor src/kernel on its include path. Disabled,
 * RECOMP_ICALL_OBSERVE discards its arguments without expanding them, so the
 * RECOMP_ICALL_SEEN_* constants need not exist either. */
#ifdef RECOMP_ICALL_FEEDBACK
#include "recomp_icall_feedback.h"
#else
#define RECOMP_ICALL_OBSERVE(va, flags) ((void)0)
#define RECOMP_ICALL_OBSERVE_SITE(site, va) ((void)0)
#endif

/**
 * Function entry trace, emitted only for addresses passed to
 * tools.recomp --trace-functions. Bring-up is largely "which of these
 * init calls does it not come back from", and answering that by
 * overriding a function loses the body you were trying to observe.
 */
/* The guest's time source.
 *
 * Xbox's QueryPerformanceCounter is a bare rdtsc and its
 * QueryPerformanceFrequency returns the CPU clock as a constant, so the guest
 * divides this by 733,333,333 to get seconds. Returning the host TSC would
 * make that division wrong by the ratio of the two clocks; the runtime scales
 * to the console's rate instead. */
uint64_t xbox_ReadTimeStampCounter(void);

/* x86 port I/O (`in`/`out`). width is 1, 2 or 4 bytes. The runtime models
 * the ports titles are known to read (the field pin at 0x80C0) and logs the
 * first access to any other. */
uint32_t xbox_PortIn(uint32_t port, int width);
void     xbox_PortOut(uint32_t port, uint32_t value, int width);

void recomp_trace_enter(const char *name, uint32_t va);
#define RECOMP_TRACE_ENTER(name, va) recomp_trace_enter((name), (va))
void recomp_trace_exit(const char *name, uint32_t va);
#define RECOMP_TRACE_EXIT(name, va) recomp_trace_exit((name), (va))
void recomp_trace_esp(const char *name, const char *tag);
#define RECOMP_TRACE_ESP(name, tag) recomp_trace_esp((name), (tag))


/* ================================================================
 * Memory access helpers
 * ================================================================ */

/**
 * Translate an Xbox VA to an actual pointer.
 * Mask to 32-bit first: Xbox addresses are 32-bit and arithmetic
 * in the recompiled code can overflow. Without the mask, a 64-bit
 * uintptr_t cast preserves the overflow bits, landing us 4GB+ past
 * our mapping and causing access violations.
 */
#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + g_xbox_mem_offset)

/** Read/write N bytes at a flat Xbox memory address. */
#define MEM8(addr)   (*(volatile uint8_t  *)XBOX_PTR(addr))
#define MEM16(addr)  (*(volatile uint16_t *)XBOX_PTR(addr))
#define MEM32(addr)  (*(volatile uint32_t *)XBOX_PTR(addr))

/** Signed memory reads. */
#define SMEM8(addr)  (*(volatile int8_t   *)XBOX_PTR(addr))
#define SMEM16(addr) (*(volatile int16_t  *)XBOX_PTR(addr))
#define SMEM32(addr) (*(volatile int32_t  *)XBOX_PTR(addr))
#define SMEM64(addr) (*(volatile int64_t  *)XBOX_PTR(addr))

/** Float/double memory access. */
#define MEMF(addr)   (*(volatile float    *)XBOX_PTR(addr))
#define MEMD(addr)   (*(volatile double   *)XBOX_PTR(addr))

/* FSAVE's protected-mode image. Only state represented by the double-stack
 * model is restored: CW, TOP, condition codes and eight registers.
 * Tags, exception bits and the instruction/data pointers are not modeled; the
 * image holds zeros there until the x87 environment is tracked. */
static inline void recomp_fnsave(uint32_t address, int short_env) {
    unsigned stride = short_env ? 2u : 4u;
    unsigned env = 7u * stride;
    unsigned i;
    for (i = 0; i < env; ++i) MEM8(address + i) = 0;
    MEM16(address) = g_fp_control_word;
    MEM16(address + stride) = (uint16_t)((g_fp_top << 11) | g_fp_cc);
    for (i = 0; i < 8; ++i) {
        uint64_t mant;
        uint16_t se = recomp_f80_store(g_fp_stack[(g_fp_top + i) & 7u], &mant);
        uint32_t slot = address + env + 10u * i;
        MEM32(slot) = (uint32_t)mant;
        MEM32(slot + 4) = (uint32_t)(mant >> 32);
        MEM16(slot + 8) = se;
    }
    g_fp_control_word = 0x037fu;
    g_fp_top = 0;
    g_fp_cc = 0;
    g_fp_cmp = 0;
}

static inline void recomp_frstor(uint32_t address, int short_env) {
    unsigned stride = short_env ? 2u : 4u;
    unsigned env = 7u * stride;
    unsigned i;
    uint16_t status = MEM16(address + stride);
    g_fp_control_word = MEM16(address);
    g_fp_top = (status >> 11) & 7u;
    g_fp_cc = status & 0x4700u;
    g_fp_cmp = (g_fp_cc & 0x0400u) ? 2 : (g_fp_cc & 0x4000u) ? 0
        : (g_fp_cc & 0x0100u) ? -1 : 1;
    for (i = 0; i < 8; ++i) {
        uint32_t slot = address + env + 10u * i;
        uint64_t mant = ((uint64_t)MEM32(slot + 4) << 32) | MEM32(slot);
        g_fp_stack[(g_fp_top + i) & 7u] = recomp_f80_load(mant, MEM16(slot + 8));
    }
}

/* ================================================================
 * SSE / XMM register state
 *
 * XMM is 128 bits of architectural state, not a scalar float. Modelling
 * it as a `float` made movaps/movups transfer 4 of 16 bytes and silently
 * drop the upper three lanes, and left the packed arithmetic with no
 * representation at all.
 *
 * The registers are global for the same reason the volatile GPRs are:
 * one guest routine can lift to several C functions, so a value produced
 * in one body and read in the next has to outlive the body that wrote it.
 * A function-local declaration would also shadow these, and the local
 * starts zeroed -- a returned float would silently read as 0.0.
 *
 * On x86-64 the packed helpers are SSE intrinsics -- each is one
 * instruction, and Black's XMV YCbCr->RGB blit is addps/mulps/shufps
 * almost end to end -- with tests/xmm_helpers pinning the whole set,
 * lane for lane and bit for bit, against the scalar reference that
 * stays below for every other host. The guest semantics the scalar
 * forms spell out (MINPS returning src on unordered, CMPNEQPS being
 * the unordered form) are exactly the hardware's, so the intrinsic
 * forms read the same.
 * ================================================================ */

#ifndef RECOMP_XMM_DEFINED
#define RECOMP_XMM_DEFINED
typedef union RecompXmm {
    float    f[4];
    double   d[2];
    uint32_t u[4];
    int32_t  i[4];
    uint64_t q[2];
} RecompXmm;
#endif

#ifndef RECOMP_REGS_STRUCT
extern RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3;
extern RECOMP_TLS RecompXmm g_xmm4, g_xmm5, g_xmm6, g_xmm7;
#endif

/* -- construction -- */

static inline RecompXmm XMM_ZERO(void) {
    RecompXmm r; r.q[0] = 0; r.q[1] = 0; return r;
}

/** movss from memory: lane 0 set, upper lanes zeroed. */
static inline RecompXmm XMM_SCALAR(float v) {
    RecompXmm r = XMM_ZERO(); r.f[0] = v; return r;
}

/** movsd from memory: low double set, high double zeroed. */
static inline RecompXmm XMM_SCALAR_DOUBLE(double v) {
    RecompXmm r = XMM_ZERO(); r.d[0] = v; return r;
}

/** movd: 32 raw bits into lane 0, upper lanes zeroed. */
static inline RecompXmm XMM_SCALAR_BITS(uint32_t bits) {
    RecompXmm r = XMM_ZERO(); r.u[0] = bits; return r;
}

/* -- guest memory --
 * Addresses are guest VAs, so they go through MEM32 like every other
 * access. Done lane-wise, which is also unaligned-safe for movups. */

static inline RecompXmm XMM_MEM(uint32_t addr) {
    RecompXmm r;
    r.u[0] = MEM32(addr);      r.u[1] = MEM32(addr + 4);
    r.u[2] = MEM32(addr + 8);  r.u[3] = MEM32(addr + 12);
    return r;
}

static inline void XMM_STORE(uint32_t addr, RecompXmm v) {
    MEM32(addr)      = v.u[0]; MEM32(addr + 4)  = v.u[1];
    MEM32(addr + 8)  = v.u[2]; MEM32(addr + 12) = v.u[3];
}

/* movlps/movhps move 8 bytes into or out of one half, leaving the
 * other half alone. */
#define XMM_LOAD_LOW(dst, addr)   recomp_xmm_load_half(&(dst), (addr), 0)
#define XMM_LOAD_HIGH(dst, addr)  recomp_xmm_load_half(&(dst), (addr), 1)
#define XMM_STORE_LOW(addr, src)  recomp_xmm_store_half((addr), (src), 0)
#define XMM_STORE_HIGH(addr, src) recomp_xmm_store_half((addr), (src), 1)

static inline void recomp_xmm_load_half(RecompXmm *dst, uint32_t addr,
                                        int high) {
    dst->u[high * 2]     = MEM32(addr);
    dst->u[high * 2 + 1] = MEM32(addr + 4);
}

static inline void recomp_xmm_store_half(uint32_t addr, RecompXmm src,
                                         int high) {
    MEM32(addr)     = src.u[high * 2];
    MEM32(addr + 4) = src.u[high * 2 + 1];
}

/** movlhps: dst high = src low. */
static inline RecompXmm XMM_MOVE_LOW_TO_HIGH(RecompXmm a, RecompXmm b) {
    RecompXmm r; r.q[0] = a.q[0]; r.q[1] = b.q[0]; return r;
}

/** movhlps: dst low = src high. */
static inline RecompXmm XMM_MOVE_HIGH_TO_LOW(RecompXmm a, RecompXmm b) {
    RecompXmm r; r.q[0] = b.q[1]; r.q[1] = a.q[1]; return r;
}

/* -- packed arithmetic -------------------------------------------
 *
 * x86-64: each helper below is one instruction over the register's
 * 128 bits, carried in and out whole (MOVUPS, through
 * _mm_loadu_ps/_mm_storeu_ps -- RecompXmm carries no alignment
 * guarantee, so the unaligned forms are the honest ones). Nothing in
 * this set preserves upper lanes; the one exception in the family,
 * cvtpi2ps further down, builds its own register. The XMV decoder's
 * YCbCr->RGB blit is addps/mulps/shufps almost end to end, and a
 * lane-at-a-time loop behind a function call paid four times the
 * arithmetic for it.
 *
 * The semantics carried over exactly:
 *  - MINPS/MAXPS return the second operand when the lanes are
 *    unordered or equal, which is the same tie-break the scalar
 *    ternary had -- not a C fminf/fmaxf.
 *  - the compare masks are the hardware predicates: EQ/LT/LE ordered
 *    (false when either lane is NaN), NEQ/NLT/NLE unordered (true
 *    when either lane is NaN).
 *  - RCPPS/RSQRTPS and the packed conversions are the same datapath
 *    as their scalar forms; tests/xmm_helpers pins every helper
 *    against an independent scalar reference over NaN, infinity and
 *    denormal lanes, which is where the predicates' unordered
 *    behaviour actually shows up.
 * XMM_SHUFFLE stays scalar below: SHUFPS takes a compile-time
 * immediate, MSVC rejects _mm_shuffle_ps with a variable one, and the
 * lifter's literal lands here through a function parameter -- the
 * same reason PSHUFW kept its lane loop. */
/* RCPSS / RSQRTSS estimates. These deliberately approximate and treat
 * denormals as zero: exact division changes Newton refinement and zero-mask
 * idioms. They are computed in integer code as Intel CPUs (and the Xbox's
 * Pentium III) compute them, not with the host's own instruction: AMD returns
 * other low bits than Intel for about half of all inputs, so the same guest
 * code ran differently on Intel and AMD PCs (lockstep System Link desynced).
 * Intel's estimate depends only on the top 11 input mantissa bits (rsqrt: the
 * exponent's parity and the top 10) and has 12 result mantissa bits; the
 * tables hold those results for x in [1,2) (rcp) and [1,4) (rsqrt) as
 * (exponent & 15) << 12 | mantissa >> 11. They were read from an Intel CPU and
 * the functions match it for all 2^32 inputs. Kept out of the branch below:
 * the scalar .ss forms are lifter output in their own right (rcpss/rsqrtss
 * write one lane), and the packed helpers test the packed forms against
 * exactly these. */
static const uint16_t recomp_rcp_tab[2048] = {
    0xEFFE,0xEFFA,0xEFF6,0xEFF2,0xEFEE,0xEFEA,0xEFE6,0xEFE2,0xEFDE,0xEFDA,0xEFD6,0xEFD2,0xEFCE,0xEFCA,0xEFC6,0xEFC2,
    0xEFBF,0xEFBB,0xEFB7,0xEFB3,0xEFAF,0xEFAB,0xEFA7,0xEFA3,0xEF9F,0xEF9B,0xEF97,0xEF93,0xEF90,0xEF8C,0xEF88,0xEF84,
    0xEF80,0xEF7C,0xEF78,0xEF74,0xEF71,0xEF6D,0xEF69,0xEF65,0xEF61,0xEF5D,0xEF59,0xEF56,0xEF52,0xEF4E,0xEF4A,0xEF46,
    0xEF42,0xEF3F,0xEF3B,0xEF37,0xEF33,0xEF2F,0xEF2C,0xEF28,0xEF24,0xEF20,0xEF1C,0xEF19,0xEF15,0xEF11,0xEF0D,0xEF0A,
    0xEF06,0xEF02,0xEEFE,0xEEFB,0xEEF7,0xEEF3,0xEEEF,0xEEEC,0xEEE8,0xEEE4,0xEEE0,0xEEDD,0xEED9,0xEED5,0xEED2,0xEECE,
    0xEECA,0xEEC6,0xEEC3,0xEEBF,0xEEBB,0xEEB8,0xEEB4,0xEEB0,0xEEAD,0xEEA9,0xEEA5,0xEEA2,0xEE9E,0xEE9A,0xEE97,0xEE93,
    0xEE8F,0xEE8C,0xEE88,0xEE84,0xEE81,0xEE7D,0xEE7A,0xEE76,0xEE72,0xEE6F,0xEE6B,0xEE67,0xEE64,0xEE60,0xEE5D,0xEE59,
    0xEE55,0xEE52,0xEE4E,0xEE4B,0xEE47,0xEE44,0xEE40,0xEE3C,0xEE39,0xEE35,0xEE32,0xEE2E,0xEE2B,0xEE27,0xEE23,0xEE20,
    0xEE1C,0xEE19,0xEE15,0xEE12,0xEE0E,0xEE0B,0xEE07,0xEE04,0xEE00,0xEDFD,0xEDF9,0xEDF6,0xEDF2,0xEDEF,0xEDEB,0xEDE8,
    0xEDE4,0xEDE1,0xEDDD,0xEDDA,0xEDD6,0xEDD3,0xEDCF,0xEDCC,0xEDC8,0xEDC5,0xEDC1,0xEDBE,0xEDBA,0xEDB7,0xEDB4,0xEDB0,
    0xEDAD,0xEDA9,0xEDA6,0xEDA2,0xED9F,0xED9B,0xED98,0xED95,0xED91,0xED8E,0xED8A,0xED87,0xED84,0xED80,0xED7D,0xED79,
    0xED76,0xED73,0xED6F,0xED6C,0xED68,0xED65,0xED62,0xED5E,0xED5B,0xED58,0xED54,0xED51,0xED4E,0xED4A,0xED47,0xED44,
    0xED40,0xED3D,0xED39,0xED36,0xED33,0xED2F,0xED2C,0xED29,0xED26,0xED22,0xED1F,0xED1C,0xED18,0xED15,0xED12,0xED0E,
    0xED0B,0xED08,0xED04,0xED01,0xECFE,0xECFB,0xECF7,0xECF4,0xECF1,0xECEE,0xECEA,0xECE7,0xECE4,0xECE0,0xECDD,0xECDA,
    0xECD7,0xECD3,0xECD0,0xECCD,0xECCA,0xECC7,0xECC3,0xECC0,0xECBD,0xECBA,0xECB6,0xECB3,0xECB0,0xECAD,0xECAA,0xECA6,
    0xECA3,0xECA0,0xEC9D,0xEC99,0xEC96,0xEC93,0xEC90,0xEC8D,0xEC8A,0xEC86,0xEC83,0xEC80,0xEC7D,0xEC7A,0xEC77,0xEC73,
    0xEC70,0xEC6D,0xEC6A,0xEC67,0xEC64,0xEC60,0xEC5D,0xEC5A,0xEC57,0xEC54,0xEC51,0xEC4E,0xEC4A,0xEC47,0xEC44,0xEC41,
    0xEC3E,0xEC3B,0xEC38,0xEC35,0xEC32,0xEC2E,0xEC2B,0xEC28,0xEC25,0xEC22,0xEC1F,0xEC1C,0xEC19,0xEC16,0xEC13,0xEC10,
    0xEC0C,0xEC09,0xEC06,0xEC03,0xEC00,0xEBFD,0xEBFA,0xEBF7,0xEBF4,0xEBF1,0xEBEE,0xEBEB,0xEBE8,0xEBE5,0xEBE2,0xEBDF,
    0xEBDC,0xEBD9,0xEBD6,0xEBD3,0xEBD0,0xEBCD,0xEBCA,0xEBC6,0xEBC3,0xEBC0,0xEBBD,0xEBBA,0xEBB7,0xEBB4,0xEBB1,0xEBAE,
    0xEBAB,0xEBA8,0xEBA6,0xEBA3,0xEBA0,0xEB9D,0xEB9A,0xEB97,0xEB94,0xEB91,0xEB8E,0xEB8B,0xEB88,0xEB85,0xEB82,0xEB7F,
    0xEB7C,0xEB79,0xEB76,0xEB73,0xEB70,0xEB6D,0xEB6A,0xEB67,0xEB64,0xEB61,0xEB5F,0xEB5C,0xEB59,0xEB56,0xEB53,0xEB50,
    0xEB4D,0xEB4A,0xEB47,0xEB44,0xEB41,0xEB3F,0xEB3C,0xEB39,0xEB36,0xEB33,0xEB30,0xEB2D,0xEB2A,0xEB27,0xEB25,0xEB22,
    0xEB1F,0xEB1C,0xEB19,0xEB16,0xEB13,0xEB10,0xEB0E,0xEB0B,0xEB08,0xEB05,0xEB02,0xEAFF,0xEAFC,0xEAFA,0xEAF7,0xEAF4,
    0xEAF1,0xEAEE,0xEAEB,0xEAE9,0xEAE6,0xEAE3,0xEAE0,0xEADD,0xEADA,0xEAD8,0xEAD5,0xEAD2,0xEACF,0xEACC,0xEACA,0xEAC7,
    0xEAC4,0xEAC1,0xEABE,0xEABC,0xEAB9,0xEAB6,0xEAB3,0xEAB1,0xEAAE,0xEAAB,0xEAA8,0xEAA5,0xEAA3,0xEAA0,0xEA9D,0xEA9A,
    0xEA98,0xEA95,0xEA92,0xEA8F,0xEA8D,0xEA8A,0xEA87,0xEA84,0xEA82,0xEA7F,0xEA7C,0xEA79,0xEA77,0xEA74,0xEA71,0xEA6E,
    0xEA6C,0xEA69,0xEA66,0xEA63,0xEA61,0xEA5E,0xEA5B,0xEA59,0xEA56,0xEA53,0xEA50,0xEA4E,0xEA4B,0xEA48,0xEA46,0xEA43,
    0xEA40,0xEA3E,0xEA3B,0xEA38,0xEA36,0xEA33,0xEA30,0xEA2E,0xEA2B,0xEA28,0xEA25,0xEA23,0xEA20,0xEA1D,0xEA1B,0xEA18,
    0xEA15,0xEA13,0xEA10,0xEA0E,0xEA0B,0xEA08,0xEA06,0xEA03,0xEA00,0xE9FE,0xE9FB,0xE9F8,0xE9F6,0xE9F3,0xE9F0,0xE9EE,
    0xE9EB,0xE9E9,0xE9E6,0xE9E3,0xE9E1,0xE9DE,0xE9DC,0xE9D9,0xE9D6,0xE9D4,0xE9D1,0xE9CF,0xE9CC,0xE9C9,0xE9C7,0xE9C4,
    0xE9C2,0xE9BF,0xE9BC,0xE9BA,0xE9B7,0xE9B5,0xE9B2,0xE9AF,0xE9AD,0xE9AA,0xE9A8,0xE9A5,0xE9A3,0xE9A0,0xE99D,0xE99B,
    0xE998,0xE996,0xE993,0xE991,0xE98E,0xE98C,0xE989,0xE986,0xE984,0xE981,0xE97F,0xE97C,0xE97A,0xE977,0xE975,0xE972,
    0xE970,0xE96D,0xE96B,0xE968,0xE966,0xE963,0xE961,0xE95E,0xE95B,0xE959,0xE956,0xE954,0xE951,0xE94F,0xE94C,0xE94A,
    0xE947,0xE945,0xE942,0xE940,0xE93D,0xE93B,0xE939,0xE936,0xE934,0xE931,0xE92F,0xE92C,0xE92A,0xE927,0xE925,0xE922,
    0xE920,0xE91D,0xE91B,0xE918,0xE916,0xE913,0xE911,0xE90F,0xE90C,0xE90A,0xE907,0xE905,0xE902,0xE900,0xE8FD,0xE8FB,
    0xE8F9,0xE8F6,0xE8F4,0xE8F1,0xE8EF,0xE8EC,0xE8EA,0xE8E8,0xE8E5,0xE8E3,0xE8E0,0xE8DE,0xE8DB,0xE8D9,0xE8D7,0xE8D4,
    0xE8D2,0xE8CF,0xE8CD,0xE8CB,0xE8C8,0xE8C6,0xE8C3,0xE8C1,0xE8BF,0xE8BC,0xE8BA,0xE8B7,0xE8B5,0xE8B3,0xE8B0,0xE8AE,
    0xE8AC,0xE8A9,0xE8A7,0xE8A4,0xE8A2,0xE8A0,0xE89D,0xE89B,0xE899,0xE896,0xE894,0xE891,0xE88F,0xE88D,0xE88A,0xE888,
    0xE886,0xE883,0xE881,0xE87F,0xE87C,0xE87A,0xE878,0xE875,0xE873,0xE871,0xE86E,0xE86C,0xE86A,0xE867,0xE865,0xE863,
    0xE860,0xE85E,0xE85C,0xE859,0xE857,0xE855,0xE852,0xE850,0xE84E,0xE84C,0xE849,0xE847,0xE845,0xE842,0xE840,0xE83E,
    0xE83B,0xE839,0xE837,0xE835,0xE832,0xE830,0xE82E,0xE82B,0xE829,0xE827,0xE825,0xE822,0xE820,0xE81E,0xE81B,0xE819,
    0xE817,0xE815,0xE812,0xE810,0xE80E,0xE80C,0xE809,0xE807,0xE805,0xE803,0xE800,0xE7FE,0xE7FC,0xE7FA,0xE7F7,0xE7F5,
    0xE7F3,0xE7F1,0xE7EE,0xE7EC,0xE7EA,0xE7E8,0xE7E5,0xE7E3,0xE7E1,0xE7DF,0xE7DD,0xE7DA,0xE7D8,0xE7D6,0xE7D4,0xE7D1,
    0xE7CF,0xE7CD,0xE7CB,0xE7C9,0xE7C6,0xE7C4,0xE7C2,0xE7C0,0xE7BE,0xE7BB,0xE7B9,0xE7B7,0xE7B5,0xE7B3,0xE7B0,0xE7AE,
    0xE7AC,0xE7AA,0xE7A8,0xE7A5,0xE7A3,0xE7A1,0xE79F,0xE79D,0xE79B,0xE798,0xE796,0xE794,0xE792,0xE790,0xE78E,0xE78B,
    0xE789,0xE787,0xE785,0xE783,0xE781,0xE77E,0xE77C,0xE77A,0xE778,0xE776,0xE774,0xE772,0xE76F,0xE76D,0xE76B,0xE769,
    0xE767,0xE765,0xE763,0xE760,0xE75E,0xE75C,0xE75A,0xE758,0xE756,0xE754,0xE751,0xE74F,0xE74D,0xE74B,0xE749,0xE747,
    0xE745,0xE743,0xE741,0xE73E,0xE73C,0xE73A,0xE738,0xE736,0xE734,0xE732,0xE730,0xE72E,0xE72B,0xE729,0xE727,0xE725,
    0xE723,0xE721,0xE71F,0xE71D,0xE71B,0xE719,0xE717,0xE715,0xE712,0xE710,0xE70E,0xE70C,0xE70A,0xE708,0xE706,0xE704,
    0xE702,0xE700,0xE6FE,0xE6FC,0xE6FA,0xE6F8,0xE6F5,0xE6F3,0xE6F1,0xE6EF,0xE6ED,0xE6EB,0xE6E9,0xE6E7,0xE6E5,0xE6E3,
    0xE6E1,0xE6DF,0xE6DD,0xE6DB,0xE6D9,0xE6D7,0xE6D5,0xE6D3,0xE6D1,0xE6CF,0xE6CD,0xE6CB,0xE6C9,0xE6C6,0xE6C4,0xE6C2,
    0xE6C0,0xE6BE,0xE6BC,0xE6BA,0xE6B8,0xE6B6,0xE6B4,0xE6B2,0xE6B0,0xE6AE,0xE6AC,0xE6AA,0xE6A8,0xE6A6,0xE6A4,0xE6A2,
    0xE6A0,0xE69E,0xE69C,0xE69A,0xE698,0xE696,0xE694,0xE692,0xE690,0xE68E,0xE68C,0xE68A,0xE688,0xE686,0xE684,0xE682,
    0xE680,0xE67E,0xE67C,0xE67A,0xE679,0xE677,0xE675,0xE673,0xE671,0xE66F,0xE66D,0xE66B,0xE669,0xE667,0xE665,0xE663,
    0xE661,0xE65F,0xE65D,0xE65B,0xE659,0xE657,0xE655,0xE653,0xE651,0xE64F,0xE64D,0xE64C,0xE64A,0xE648,0xE646,0xE644,
    0xE642,0xE640,0xE63E,0xE63C,0xE63A,0xE638,0xE636,0xE634,0xE632,0xE630,0xE62F,0xE62D,0xE62B,0xE629,0xE627,0xE625,
    0xE623,0xE621,0xE61F,0xE61D,0xE61B,0xE619,0xE618,0xE616,0xE614,0xE612,0xE610,0xE60E,0xE60C,0xE60A,0xE608,0xE606,
    0xE605,0xE603,0xE601,0xE5FF,0xE5FD,0xE5FB,0xE5F9,0xE5F7,0xE5F5,0xE5F4,0xE5F2,0xE5F0,0xE5EE,0xE5EC,0xE5EA,0xE5E8,
    0xE5E6,0xE5E5,0xE5E3,0xE5E1,0xE5DF,0xE5DD,0xE5DB,0xE5D9,0xE5D7,0xE5D6,0xE5D4,0xE5D2,0xE5D0,0xE5CE,0xE5CC,0xE5CA,
    0xE5C9,0xE5C7,0xE5C5,0xE5C3,0xE5C1,0xE5BF,0xE5BE,0xE5BC,0xE5BA,0xE5B8,0xE5B6,0xE5B4,0xE5B2,0xE5B1,0xE5AF,0xE5AD,
    0xE5AB,0xE5A9,0xE5A7,0xE5A6,0xE5A4,0xE5A2,0xE5A0,0xE59E,0xE59C,0xE59B,0xE599,0xE597,0xE595,0xE593,0xE592,0xE590,
    0xE58E,0xE58C,0xE58A,0xE588,0xE587,0xE585,0xE583,0xE581,0xE57F,0xE57E,0xE57C,0xE57A,0xE578,0xE576,0xE575,0xE573,
    0xE571,0xE56F,0xE56D,0xE56C,0xE56A,0xE568,0xE566,0xE564,0xE563,0xE561,0xE55F,0xE55D,0xE55C,0xE55A,0xE558,0xE556,
    0xE554,0xE553,0xE551,0xE54F,0xE54D,0xE54C,0xE54A,0xE548,0xE546,0xE544,0xE543,0xE541,0xE53F,0xE53D,0xE53C,0xE53A,
    0xE538,0xE536,0xE535,0xE533,0xE531,0xE52F,0xE52E,0xE52C,0xE52A,0xE528,0xE527,0xE525,0xE523,0xE521,0xE520,0xE51E,
    0xE51C,0xE51A,0xE519,0xE517,0xE515,0xE513,0xE512,0xE510,0xE50E,0xE50D,0xE50B,0xE509,0xE507,0xE506,0xE504,0xE502,
    0xE500,0xE4FF,0xE4FD,0xE4FB,0xE4FA,0xE4F8,0xE4F6,0xE4F4,0xE4F3,0xE4F1,0xE4EF,0xE4EE,0xE4EC,0xE4EA,0xE4E8,0xE4E7,
    0xE4E5,0xE4E3,0xE4E2,0xE4E0,0xE4DE,0xE4DD,0xE4DB,0xE4D9,0xE4D7,0xE4D6,0xE4D4,0xE4D2,0xE4D1,0xE4CF,0xE4CD,0xE4CC,
    0xE4CA,0xE4C8,0xE4C7,0xE4C5,0xE4C3,0xE4C1,0xE4C0,0xE4BE,0xE4BC,0xE4BB,0xE4B9,0xE4B7,0xE4B6,0xE4B4,0xE4B2,0xE4B1,
    0xE4AF,0xE4AD,0xE4AC,0xE4AA,0xE4A8,0xE4A7,0xE4A5,0xE4A3,0xE4A2,0xE4A0,0xE49E,0xE49D,0xE49B,0xE499,0xE498,0xE496,
    0xE494,0xE493,0xE491,0xE48F,0xE48E,0xE48C,0xE48A,0xE489,0xE487,0xE486,0xE484,0xE482,0xE481,0xE47F,0xE47D,0xE47C,
    0xE47A,0xE478,0xE477,0xE475,0xE474,0xE472,0xE470,0xE46F,0xE46D,0xE46B,0xE46A,0xE468,0xE466,0xE465,0xE463,0xE462,
    0xE460,0xE45E,0xE45D,0xE45B,0xE45A,0xE458,0xE456,0xE455,0xE453,0xE451,0xE450,0xE44E,0xE44D,0xE44B,0xE449,0xE448,
    0xE446,0xE445,0xE443,0xE441,0xE440,0xE43E,0xE43D,0xE43B,0xE439,0xE438,0xE436,0xE435,0xE433,0xE431,0xE430,0xE42E,
    0xE42D,0xE42B,0xE429,0xE428,0xE426,0xE425,0xE423,0xE421,0xE420,0xE41E,0xE41D,0xE41B,0xE41A,0xE418,0xE416,0xE415,
    0xE413,0xE412,0xE410,0xE40F,0xE40D,0xE40B,0xE40A,0xE408,0xE407,0xE405,0xE404,0xE402,0xE400,0xE3FF,0xE3FD,0xE3FC,
    0xE3FA,0xE3F9,0xE3F7,0xE3F6,0xE3F4,0xE3F2,0xE3F1,0xE3EF,0xE3EE,0xE3EC,0xE3EB,0xE3E9,0xE3E8,0xE3E6,0xE3E4,0xE3E3,
    0xE3E1,0xE3E0,0xE3DE,0xE3DD,0xE3DB,0xE3DA,0xE3D8,0xE3D7,0xE3D5,0xE3D4,0xE3D2,0xE3D0,0xE3CF,0xE3CD,0xE3CC,0xE3CA,
    0xE3C9,0xE3C7,0xE3C6,0xE3C4,0xE3C3,0xE3C1,0xE3C0,0xE3BE,0xE3BD,0xE3BB,0xE3BA,0xE3B8,0xE3B7,0xE3B5,0xE3B4,0xE3B2,
    0xE3B0,0xE3AF,0xE3AD,0xE3AC,0xE3AA,0xE3A9,0xE3A7,0xE3A6,0xE3A4,0xE3A3,0xE3A1,0xE3A0,0xE39E,0xE39D,0xE39B,0xE39A,
    0xE398,0xE397,0xE395,0xE394,0xE392,0xE391,0xE38F,0xE38E,0xE38C,0xE38B,0xE389,0xE388,0xE386,0xE385,0xE383,0xE382,
    0xE380,0xE37F,0xE37E,0xE37C,0xE37B,0xE379,0xE378,0xE376,0xE375,0xE373,0xE372,0xE370,0xE36F,0xE36D,0xE36C,0xE36A,
    0xE369,0xE367,0xE366,0xE364,0xE363,0xE361,0xE360,0xE35F,0xE35D,0xE35C,0xE35A,0xE359,0xE357,0xE356,0xE354,0xE353,
    0xE351,0xE350,0xE34E,0xE34D,0xE34C,0xE34A,0xE349,0xE347,0xE346,0xE344,0xE343,0xE341,0xE340,0xE33F,0xE33D,0xE33C,
    0xE33A,0xE339,0xE337,0xE336,0xE334,0xE333,0xE332,0xE330,0xE32F,0xE32D,0xE32C,0xE32A,0xE329,0xE327,0xE326,0xE325,
    0xE323,0xE322,0xE320,0xE31F,0xE31D,0xE31C,0xE31B,0xE319,0xE318,0xE316,0xE315,0xE313,0xE312,0xE311,0xE30F,0xE30E,
    0xE30C,0xE30B,0xE30A,0xE308,0xE307,0xE305,0xE304,0xE302,0xE301,0xE300,0xE2FE,0xE2FD,0xE2FB,0xE2FA,0xE2F9,0xE2F7,
    0xE2F6,0xE2F4,0xE2F3,0xE2F2,0xE2F0,0xE2EF,0xE2ED,0xE2EC,0xE2EB,0xE2E9,0xE2E8,0xE2E6,0xE2E5,0xE2E4,0xE2E2,0xE2E1,
    0xE2DF,0xE2DE,0xE2DD,0xE2DB,0xE2DA,0xE2D9,0xE2D7,0xE2D6,0xE2D4,0xE2D3,0xE2D2,0xE2D0,0xE2CF,0xE2CD,0xE2CC,0xE2CB,
    0xE2C9,0xE2C8,0xE2C7,0xE2C5,0xE2C4,0xE2C2,0xE2C1,0xE2C0,0xE2BE,0xE2BD,0xE2BC,0xE2BA,0xE2B9,0xE2B7,0xE2B6,0xE2B5,
    0xE2B3,0xE2B2,0xE2B1,0xE2AF,0xE2AE,0xE2AD,0xE2AB,0xE2AA,0xE2A8,0xE2A7,0xE2A6,0xE2A4,0xE2A3,0xE2A2,0xE2A0,0xE29F,
    0xE29E,0xE29C,0xE29B,0xE29A,0xE298,0xE297,0xE295,0xE294,0xE293,0xE291,0xE290,0xE28F,0xE28D,0xE28C,0xE28B,0xE289,
    0xE288,0xE287,0xE285,0xE284,0xE283,0xE281,0xE280,0xE27F,0xE27D,0xE27C,0xE27B,0xE279,0xE278,0xE277,0xE275,0xE274,
    0xE273,0xE271,0xE270,0xE26F,0xE26D,0xE26C,0xE26B,0xE269,0xE268,0xE267,0xE265,0xE264,0xE263,0xE261,0xE260,0xE25F,
    0xE25D,0xE25C,0xE25B,0xE25A,0xE258,0xE257,0xE256,0xE254,0xE253,0xE252,0xE250,0xE24F,0xE24E,0xE24C,0xE24B,0xE24A,
    0xE248,0xE247,0xE246,0xE245,0xE243,0xE242,0xE241,0xE23F,0xE23E,0xE23D,0xE23B,0xE23A,0xE239,0xE238,0xE236,0xE235,
    0xE234,0xE232,0xE231,0xE230,0xE22F,0xE22D,0xE22C,0xE22B,0xE229,0xE228,0xE227,0xE225,0xE224,0xE223,0xE222,0xE220,
    0xE21F,0xE21E,0xE21D,0xE21B,0xE21A,0xE219,0xE217,0xE216,0xE215,0xE214,0xE212,0xE211,0xE210,0xE20E,0xE20D,0xE20C,
    0xE20B,0xE209,0xE208,0xE207,0xE206,0xE204,0xE203,0xE202,0xE200,0xE1FF,0xE1FE,0xE1FD,0xE1FB,0xE1FA,0xE1F9,0xE1F8,
    0xE1F6,0xE1F5,0xE1F4,0xE1F3,0xE1F1,0xE1F0,0xE1EF,0xE1EE,0xE1EC,0xE1EB,0xE1EA,0xE1E9,0xE1E7,0xE1E6,0xE1E5,0xE1E4,
    0xE1E2,0xE1E1,0xE1E0,0xE1DF,0xE1DD,0xE1DC,0xE1DB,0xE1DA,0xE1D8,0xE1D7,0xE1D6,0xE1D5,0xE1D3,0xE1D2,0xE1D1,0xE1D0,
    0xE1CE,0xE1CD,0xE1CC,0xE1CB,0xE1C9,0xE1C8,0xE1C7,0xE1C6,0xE1C5,0xE1C3,0xE1C2,0xE1C1,0xE1C0,0xE1BE,0xE1BD,0xE1BC,
    0xE1BB,0xE1B9,0xE1B8,0xE1B7,0xE1B6,0xE1B5,0xE1B3,0xE1B2,0xE1B1,0xE1B0,0xE1AE,0xE1AD,0xE1AC,0xE1AB,0xE1AA,0xE1A8,
    0xE1A7,0xE1A6,0xE1A5,0xE1A3,0xE1A2,0xE1A1,0xE1A0,0xE19F,0xE19D,0xE19C,0xE19B,0xE19A,0xE199,0xE197,0xE196,0xE195,
    0xE194,0xE193,0xE191,0xE190,0xE18F,0xE18E,0xE18C,0xE18B,0xE18A,0xE189,0xE188,0xE186,0xE185,0xE184,0xE183,0xE182,
    0xE180,0xE17F,0xE17E,0xE17D,0xE17C,0xE17B,0xE179,0xE178,0xE177,0xE176,0xE175,0xE173,0xE172,0xE171,0xE170,0xE16F,
    0xE16D,0xE16C,0xE16B,0xE16A,0xE169,0xE168,0xE166,0xE165,0xE164,0xE163,0xE162,0xE160,0xE15F,0xE15E,0xE15D,0xE15C,
    0xE15B,0xE159,0xE158,0xE157,0xE156,0xE155,0xE153,0xE152,0xE151,0xE150,0xE14F,0xE14E,0xE14C,0xE14B,0xE14A,0xE149,
    0xE148,0xE147,0xE145,0xE144,0xE143,0xE142,0xE141,0xE140,0xE13E,0xE13D,0xE13C,0xE13B,0xE13A,0xE139,0xE138,0xE136,
    0xE135,0xE134,0xE133,0xE132,0xE131,0xE12F,0xE12E,0xE12D,0xE12C,0xE12B,0xE12A,0xE129,0xE127,0xE126,0xE125,0xE124,
    0xE123,0xE122,0xE120,0xE11F,0xE11E,0xE11D,0xE11C,0xE11B,0xE11A,0xE118,0xE117,0xE116,0xE115,0xE114,0xE113,0xE112,
    0xE110,0xE10F,0xE10E,0xE10D,0xE10C,0xE10B,0xE10A,0xE109,0xE107,0xE106,0xE105,0xE104,0xE103,0xE102,0xE101,0xE100,
    0xE0FE,0xE0FD,0xE0FC,0xE0FB,0xE0FA,0xE0F9,0xE0F8,0xE0F6,0xE0F5,0xE0F4,0xE0F3,0xE0F2,0xE0F1,0xE0F0,0xE0EF,0xE0EE,
    0xE0EC,0xE0EB,0xE0EA,0xE0E9,0xE0E8,0xE0E7,0xE0E6,0xE0E5,0xE0E3,0xE0E2,0xE0E1,0xE0E0,0xE0DF,0xE0DE,0xE0DD,0xE0DC,
    0xE0DB,0xE0D9,0xE0D8,0xE0D7,0xE0D6,0xE0D5,0xE0D4,0xE0D3,0xE0D2,0xE0D1,0xE0D0,0xE0CE,0xE0CD,0xE0CC,0xE0CB,0xE0CA,
    0xE0C9,0xE0C8,0xE0C7,0xE0C6,0xE0C4,0xE0C3,0xE0C2,0xE0C1,0xE0C0,0xE0BF,0xE0BE,0xE0BD,0xE0BC,0xE0BB,0xE0BA,0xE0B8,
    0xE0B7,0xE0B6,0xE0B5,0xE0B4,0xE0B3,0xE0B2,0xE0B1,0xE0B0,0xE0AF,0xE0AE,0xE0AC,0xE0AB,0xE0AA,0xE0A9,0xE0A8,0xE0A7,
    0xE0A6,0xE0A5,0xE0A4,0xE0A3,0xE0A2,0xE0A1,0xE09F,0xE09E,0xE09D,0xE09C,0xE09B,0xE09A,0xE099,0xE098,0xE097,0xE096,
    0xE095,0xE094,0xE093,0xE091,0xE090,0xE08F,0xE08E,0xE08D,0xE08C,0xE08B,0xE08A,0xE089,0xE088,0xE087,0xE086,0xE085,
    0xE084,0xE083,0xE081,0xE080,0xE07F,0xE07E,0xE07D,0xE07C,0xE07B,0xE07A,0xE079,0xE078,0xE077,0xE076,0xE075,0xE074,
    0xE073,0xE072,0xE071,0xE06F,0xE06E,0xE06D,0xE06C,0xE06B,0xE06A,0xE069,0xE068,0xE067,0xE066,0xE065,0xE064,0xE063,
    0xE062,0xE061,0xE060,0xE05F,0xE05E,0xE05D,0xE05B,0xE05A,0xE059,0xE058,0xE057,0xE056,0xE055,0xE054,0xE053,0xE052,
    0xE051,0xE050,0xE04F,0xE04E,0xE04D,0xE04C,0xE04B,0xE04A,0xE049,0xE048,0xE047,0xE046,0xE045,0xE044,0xE043,0xE042,
    0xE040,0xE03F,0xE03E,0xE03D,0xE03C,0xE03B,0xE03A,0xE039,0xE038,0xE037,0xE036,0xE035,0xE034,0xE033,0xE032,0xE031,
    0xE030,0xE02F,0xE02E,0xE02D,0xE02C,0xE02B,0xE02A,0xE029,0xE028,0xE027,0xE026,0xE025,0xE024,0xE023,0xE022,0xE021,
    0xE020,0xE01F,0xE01E,0xE01D,0xE01C,0xE01B,0xE01A,0xE019,0xE018,0xE017,0xE016,0xE015,0xE014,0xE013,0xE012,0xE011,
    0xE010,0xE00F,0xE00E,0xE00D,0xE00C,0xE00B,0xE00A,0xE009,0xE008,0xE007,0xE006,0xE005,0xE004,0xE003,0xE002,0xE001,
};
static const uint16_t recomp_rsqrt_tab[2048] = {
    0xEFFE,0xEFFA,0xEFF6,0xEFF2,0xEFEE,0xEFEA,0xEFE6,0xEFE2,0xEFDE,0xEFDA,0xEFD6,0xEFD2,0xEFCE,0xEFCB,0xEFC7,0xEFC3,
    0xEFBF,0xEFBB,0xEFB7,0xEFB3,0xEFAF,0xEFAB,0xEFA7,0xEFA4,0xEFA0,0xEF9C,0xEF98,0xEF94,0xEF90,0xEF8C,0xEF89,0xEF85,
    0xEF81,0xEF7D,0xEF79,0xEF76,0xEF72,0xEF6E,0xEF6A,0xEF66,0xEF63,0xEF5F,0xEF5B,0xEF57,0xEF54,0xEF50,0xEF4C,0xEF48,
    0xEF45,0xEF41,0xEF3D,0xEF39,0xEF36,0xEF32,0xEF2E,0xEF2B,0xEF27,0xEF23,0xEF20,0xEF1C,0xEF18,0xEF15,0xEF11,0xEF0D,
    0xEF0A,0xEF06,0xEF02,0xEEFF,0xEEFB,0xEEF7,0xEEF4,0xEEF0,0xEEED,0xEEE9,0xEEE5,0xEEE2,0xEEDE,0xEEDB,0xEED7,0xEED3,
    0xEED0,0xEECC,0xEEC9,0xEEC5,0xEEC2,0xEEBE,0xEEBA,0xEEB7,0xEEB3,0xEEB0,0xEEAC,0xEEA9,0xEEA5,0xEEA2,0xEE9E,0xEE9B,
    0xEE97,0xEE94,0xEE90,0xEE8D,0xEE89,0xEE86,0xEE82,0xEE7F,0xEE7B,0xEE78,0xEE75,0xEE71,0xEE6E,0xEE6A,0xEE67,0xEE63,
    0xEE60,0xEE5D,0xEE59,0xEE56,0xEE52,0xEE4F,0xEE4C,0xEE48,0xEE45,0xEE41,0xEE3E,0xEE3B,0xEE37,0xEE34,0xEE31,0xEE2D,
    0xEE2A,0xEE26,0xEE23,0xEE20,0xEE1C,0xEE19,0xEE16,0xEE12,0xEE0F,0xEE0C,0xEE09,0xEE05,0xEE02,0xEDFF,0xEDFB,0xEDF8,
    0xEDF5,0xEDF1,0xEDEE,0xEDEB,0xEDE8,0xEDE4,0xEDE1,0xEDDE,0xEDDB,0xEDD7,0xEDD4,0xEDD1,0xEDCE,0xEDCA,0xEDC7,0xEDC4,
    0xEDC1,0xEDBE,0xEDBA,0xEDB7,0xEDB4,0xEDB1,0xEDAE,0xEDAA,0xEDA7,0xEDA4,0xEDA1,0xED9E,0xED9B,0xED97,0xED94,0xED91,
    0xED8E,0xED8B,0xED88,0xED84,0xED81,0xED7E,0xED7B,0xED78,0xED75,0xED72,0xED6F,0xED6B,0xED68,0xED65,0xED62,0xED5F,
    0xED5C,0xED59,0xED56,0xED53,0xED50,0xED4D,0xED49,0xED46,0xED43,0xED40,0xED3D,0xED3A,0xED37,0xED34,0xED31,0xED2E,
    0xED2B,0xED28,0xED25,0xED22,0xED1F,0xED1C,0xED19,0xED16,0xED13,0xED10,0xED0D,0xED0A,0xED07,0xED04,0xED01,0xECFE,
    0xECFB,0xECF8,0xECF5,0xECF2,0xECEF,0xECEC,0xECE9,0xECE6,0xECE3,0xECE0,0xECDD,0xECDB,0xECD8,0xECD5,0xECD2,0xECCF,
    0xECCC,0xECC9,0xECC6,0xECC3,0xECC0,0xECBD,0xECBA,0xECB8,0xECB5,0xECB2,0xECAF,0xECAC,0xECA9,0xECA6,0xECA3,0xECA1,
    0xEC9E,0xEC9B,0xEC98,0xEC95,0xEC92,0xEC8F,0xEC8D,0xEC8A,0xEC87,0xEC84,0xEC81,0xEC7E,0xEC7C,0xEC79,0xEC76,0xEC73,
    0xEC70,0xEC6E,0xEC6B,0xEC68,0xEC65,0xEC62,0xEC60,0xEC5D,0xEC5A,0xEC57,0xEC54,0xEC52,0xEC4F,0xEC4C,0xEC49,0xEC47,
    0xEC44,0xEC41,0xEC3E,0xEC3C,0xEC39,0xEC36,0xEC33,0xEC31,0xEC2E,0xEC2B,0xEC28,0xEC26,0xEC23,0xEC20,0xEC1E,0xEC1B,
    0xEC18,0xEC15,0xEC13,0xEC10,0xEC0D,0xEC0B,0xEC08,0xEC05,0xEC03,0xEC00,0xEBFD,0xEBFB,0xEBF8,0xEBF5,0xEBF3,0xEBF0,
    0xEBED,0xEBEB,0xEBE8,0xEBE5,0xEBE3,0xEBE0,0xEBDD,0xEBDB,0xEBD8,0xEBD5,0xEBD3,0xEBD0,0xEBCE,0xEBCB,0xEBC8,0xEBC6,
    0xEBC3,0xEBC0,0xEBBE,0xEBBB,0xEBB9,0xEBB6,0xEBB3,0xEBB1,0xEBAE,0xEBAC,0xEBA9,0xEBA7,0xEBA4,0xEBA1,0xEB9F,0xEB9C,
    0xEB9A,0xEB97,0xEB95,0xEB92,0xEB8F,0xEB8D,0xEB8A,0xEB88,0xEB85,0xEB83,0xEB80,0xEB7E,0xEB7B,0xEB79,0xEB76,0xEB73,
    0xEB71,0xEB6E,0xEB6C,0xEB69,0xEB67,0xEB64,0xEB62,0xEB5F,0xEB5D,0xEB5A,0xEB58,0xEB55,0xEB53,0xEB50,0xEB4E,0xEB4B,
    0xEB49,0xEB46,0xEB44,0xEB41,0xEB3F,0xEB3D,0xEB3A,0xEB38,0xEB35,0xEB33,0xEB30,0xEB2E,0xEB2B,0xEB29,0xEB26,0xEB24,
    0xEB22,0xEB1F,0xEB1D,0xEB1A,0xEB18,0xEB15,0xEB13,0xEB11,0xEB0E,0xEB0C,0xEB09,0xEB07,0xEB05,0xEB02,0xEB00,0xEAFD,
    0xEAFB,0xEAF9,0xEAF6,0xEAF4,0xEAF1,0xEAEF,0xEAED,0xEAEA,0xEAE8,0xEAE5,0xEAE3,0xEAE1,0xEADE,0xEADC,0xEADA,0xEAD7,
    0xEAD5,0xEAD3,0xEAD0,0xEACE,0xEACB,0xEAC9,0xEAC7,0xEAC4,0xEAC2,0xEAC0,0xEABD,0xEABB,0xEAB9,0xEAB6,0xEAB4,0xEAB2,
    0xEAAF,0xEAAD,0xEAAB,0xEAA8,0xEAA6,0xEAA4,0xEAA2,0xEA9F,0xEA9D,0xEA9B,0xEA98,0xEA96,0xEA94,0xEA91,0xEA8F,0xEA8D,
    0xEA8B,0xEA88,0xEA86,0xEA84,0xEA82,0xEA7F,0xEA7D,0xEA7B,0xEA78,0xEA76,0xEA74,0xEA72,0xEA6F,0xEA6D,0xEA6B,0xEA69,
    0xEA66,0xEA64,0xEA62,0xEA60,0xEA5D,0xEA5B,0xEA59,0xEA57,0xEA55,0xEA52,0xEA50,0xEA4E,0xEA4C,0xEA49,0xEA47,0xEA45,
    0xEA43,0xEA41,0xEA3E,0xEA3C,0xEA3A,0xEA38,0xEA36,0xEA33,0xEA31,0xEA2F,0xEA2D,0xEA2B,0xEA28,0xEA26,0xEA24,0xEA22,
    0xEA20,0xEA1D,0xEA1B,0xEA19,0xEA17,0xEA15,0xEA13,0xEA10,0xEA0E,0xEA0C,0xEA0A,0xEA08,0xEA06,0xEA04,0xEA01,0xE9FF,
    0xE9FD,0xE9FB,0xE9F9,0xE9F7,0xE9F5,0xE9F2,0xE9F0,0xE9EE,0xE9EC,0xE9EA,0xE9E8,0xE9E6,0xE9E4,0xE9E1,0xE9DF,0xE9DD,
    0xE9DB,0xE9D9,0xE9D7,0xE9D5,0xE9D3,0xE9D1,0xE9CE,0xE9CC,0xE9CA,0xE9C8,0xE9C6,0xE9C4,0xE9C2,0xE9C0,0xE9BE,0xE9BC,
    0xE9BA,0xE9B7,0xE9B5,0xE9B3,0xE9B1,0xE9AF,0xE9AD,0xE9AB,0xE9A9,0xE9A7,0xE9A5,0xE9A3,0xE9A1,0xE99F,0xE99D,0xE99B,
    0xE999,0xE997,0xE994,0xE992,0xE990,0xE98E,0xE98C,0xE98A,0xE988,0xE986,0xE984,0xE982,0xE980,0xE97E,0xE97C,0xE97A,
    0xE978,0xE976,0xE974,0xE972,0xE970,0xE96E,0xE96C,0xE96A,0xE968,0xE966,0xE964,0xE962,0xE960,0xE95E,0xE95C,0xE95A,
    0xE958,0xE956,0xE954,0xE952,0xE950,0xE94E,0xE94C,0xE94A,0xE948,0xE946,0xE944,0xE942,0xE940,0xE93E,0xE93C,0xE93A,
    0xE938,0xE937,0xE935,0xE933,0xE931,0xE92F,0xE92D,0xE92B,0xE929,0xE927,0xE925,0xE923,0xE921,0xE91F,0xE91D,0xE91B,
    0xE919,0xE917,0xE916,0xE914,0xE912,0xE910,0xE90E,0xE90C,0xE90A,0xE908,0xE906,0xE904,0xE902,0xE900,0xE8FF,0xE8FD,
    0xE8FB,0xE8F9,0xE8F7,0xE8F5,0xE8F3,0xE8F1,0xE8EF,0xE8ED,0xE8EC,0xE8EA,0xE8E8,0xE8E6,0xE8E4,0xE8E2,0xE8E0,0xE8DE,
    0xE8DC,0xE8DB,0xE8D9,0xE8D7,0xE8D5,0xE8D3,0xE8D1,0xE8CF,0xE8CE,0xE8CC,0xE8CA,0xE8C8,0xE8C6,0xE8C4,0xE8C2,0xE8C1,
    0xE8BF,0xE8BD,0xE8BB,0xE8B9,0xE8B7,0xE8B5,0xE8B4,0xE8B2,0xE8B0,0xE8AE,0xE8AC,0xE8AA,0xE8A9,0xE8A7,0xE8A5,0xE8A3,
    0xE8A1,0xE89F,0xE89E,0xE89C,0xE89A,0xE898,0xE896,0xE895,0xE893,0xE891,0xE88F,0xE88D,0xE88C,0xE88A,0xE888,0xE886,
    0xE884,0xE883,0xE881,0xE87F,0xE87D,0xE87B,0xE87A,0xE878,0xE876,0xE874,0xE872,0xE871,0xE86F,0xE86D,0xE86B,0xE86A,
    0xE868,0xE866,0xE864,0xE862,0xE861,0xE85F,0xE85D,0xE85B,0xE85A,0xE858,0xE856,0xE854,0xE853,0xE851,0xE84F,0xE84D,
    0xE84C,0xE84A,0xE848,0xE846,0xE845,0xE843,0xE841,0xE83F,0xE83E,0xE83C,0xE83A,0xE838,0xE837,0xE835,0xE833,0xE831,
    0xE830,0xE82E,0xE82C,0xE82B,0xE829,0xE827,0xE825,0xE824,0xE822,0xE820,0xE81F,0xE81D,0xE81B,0xE819,0xE818,0xE816,
    0xE814,0xE813,0xE811,0xE80F,0xE80D,0xE80C,0xE80A,0xE808,0xE807,0xE805,0xE803,0xE802,0xE800,0xE7FE,0xE7FD,0xE7FB,
    0xE7F9,0xE7F7,0xE7F6,0xE7F4,0xE7F2,0xE7F1,0xE7EF,0xE7ED,0xE7EC,0xE7EA,0xE7E8,0xE7E7,0xE7E5,0xE7E3,0xE7E2,0xE7E0,
    0xE7DE,0xE7DD,0xE7DB,0xE7D9,0xE7D8,0xE7D6,0xE7D4,0xE7D3,0xE7D1,0xE7D0,0xE7CE,0xE7CC,0xE7CB,0xE7C9,0xE7C7,0xE7C6,
    0xE7C4,0xE7C2,0xE7C1,0xE7BF,0xE7BE,0xE7BC,0xE7BA,0xE7B9,0xE7B7,0xE7B5,0xE7B4,0xE7B2,0xE7B0,0xE7AF,0xE7AD,0xE7AC,
    0xE7AA,0xE7A8,0xE7A7,0xE7A5,0xE7A4,0xE7A2,0xE7A0,0xE79F,0xE79D,0xE79B,0xE79A,0xE798,0xE797,0xE795,0xE793,0xE792,
    0xE790,0xE78F,0xE78D,0xE78B,0xE78A,0xE788,0xE787,0xE785,0xE784,0xE782,0xE780,0xE77F,0xE77D,0xE77C,0xE77A,0xE778,
    0xE777,0xE775,0xE774,0xE772,0xE771,0xE76F,0xE76D,0xE76C,0xE76A,0xE769,0xE767,0xE766,0xE764,0xE762,0xE761,0xE75F,
    0xE75E,0xE75C,0xE75B,0xE759,0xE758,0xE756,0xE754,0xE753,0xE751,0xE750,0xE74E,0xE74D,0xE74B,0xE74A,0xE748,0xE747,
    0xE745,0xE744,0xE742,0xE740,0xE73F,0xE73D,0xE73C,0xE73A,0xE739,0xE737,0xE736,0xE734,0xE733,0xE731,0xE730,0xE72E,
    0xE72D,0xE72B,0xE72A,0xE728,0xE727,0xE725,0xE723,0xE722,0xE720,0xE71F,0xE71D,0xE71C,0xE71A,0xE719,0xE717,0xE716,
    0xE714,0xE713,0xE711,0xE710,0xE70E,0xE70D,0xE70B,0xE70A,0xE708,0xE707,0xE705,0xE704,0xE703,0xE701,0xE700,0xE6FE,
    0xE6FD,0xE6FB,0xE6FA,0xE6F8,0xE6F7,0xE6F5,0xE6F4,0xE6F2,0xE6F1,0xE6EF,0xE6EE,0xE6EC,0xE6EB,0xE6E9,0xE6E8,0xE6E6,
    0xE6E5,0xE6E4,0xE6E2,0xE6E1,0xE6DF,0xE6DE,0xE6DC,0xE6DB,0xE6D9,0xE6D8,0xE6D6,0xE6D5,0xE6D3,0xE6D2,0xE6D1,0xE6CF,
    0xE6CE,0xE6CC,0xE6CB,0xE6C9,0xE6C8,0xE6C6,0xE6C5,0xE6C4,0xE6C2,0xE6C1,0xE6BF,0xE6BE,0xE6BC,0xE6BB,0xE6BA,0xE6B8,
    0xE6B7,0xE6B5,0xE6B4,0xE6B2,0xE6B1,0xE6B0,0xE6AE,0xE6AD,0xE6AB,0xE6AA,0xE6A8,0xE6A7,0xE6A6,0xE6A4,0xE6A3,0xE6A1,
    0xE69F,0xE69C,0xE69A,0xE697,0xE694,0xE691,0xE68E,0xE68C,0xE689,0xE686,0xE683,0xE680,0xE67E,0xE67B,0xE678,0xE675,
    0xE673,0xE670,0xE66D,0xE66A,0xE667,0xE665,0xE662,0xE65F,0xE65D,0xE65A,0xE657,0xE654,0xE652,0xE64F,0xE64C,0xE64A,
    0xE647,0xE644,0xE641,0xE63F,0xE63C,0xE639,0xE637,0xE634,0xE631,0xE62F,0xE62C,0xE629,0xE627,0xE624,0xE621,0xE61F,
    0xE61C,0xE619,0xE617,0xE614,0xE612,0xE60F,0xE60C,0xE60A,0xE607,0xE605,0xE602,0xE5FF,0xE5FD,0xE5FA,0xE5F8,0xE5F5,
    0xE5F2,0xE5F0,0xE5ED,0xE5EB,0xE5E8,0xE5E6,0xE5E3,0xE5E0,0xE5DE,0xE5DB,0xE5D9,0xE5D6,0xE5D4,0xE5D1,0xE5CF,0xE5CC,
    0xE5CA,0xE5C7,0xE5C4,0xE5C2,0xE5BF,0xE5BD,0xE5BA,0xE5B8,0xE5B5,0xE5B3,0xE5B0,0xE5AE,0xE5AB,0xE5A9,0xE5A7,0xE5A4,
    0xE5A2,0xE59F,0xE59D,0xE59A,0xE598,0xE595,0xE593,0xE590,0xE58E,0xE58B,0xE589,0xE587,0xE584,0xE582,0xE57F,0xE57D,
    0xE57A,0xE578,0xE576,0xE573,0xE571,0xE56E,0xE56C,0xE56A,0xE567,0xE565,0xE562,0xE560,0xE55E,0xE55B,0xE559,0xE557,
    0xE554,0xE552,0xE54F,0xE54D,0xE54B,0xE548,0xE546,0xE544,0xE541,0xE53F,0xE53D,0xE53A,0xE538,0xE536,0xE533,0xE531,
    0xE52F,0xE52C,0xE52A,0xE528,0xE525,0xE523,0xE521,0xE51E,0xE51C,0xE51A,0xE518,0xE515,0xE513,0xE511,0xE50E,0xE50C,
    0xE50A,0xE508,0xE505,0xE503,0xE501,0xE4FF,0xE4FC,0xE4FA,0xE4F8,0xE4F6,0xE4F3,0xE4F1,0xE4EF,0xE4ED,0xE4EA,0xE4E8,
    0xE4E6,0xE4E4,0xE4E1,0xE4DF,0xE4DD,0xE4DB,0xE4D9,0xE4D6,0xE4D4,0xE4D2,0xE4D0,0xE4CE,0xE4CB,0xE4C9,0xE4C7,0xE4C5,
    0xE4C3,0xE4C0,0xE4BE,0xE4BC,0xE4BA,0xE4B8,0xE4B6,0xE4B3,0xE4B1,0xE4AF,0xE4AD,0xE4AB,0xE4A9,0xE4A6,0xE4A4,0xE4A2,
    0xE4A0,0xE49E,0xE49C,0xE49A,0xE497,0xE495,0xE493,0xE491,0xE48F,0xE48D,0xE48B,0xE489,0xE486,0xE484,0xE482,0xE480,
    0xE47E,0xE47C,0xE47A,0xE478,0xE476,0xE474,0xE471,0xE46F,0xE46D,0xE46B,0xE469,0xE467,0xE465,0xE463,0xE461,0xE45F,
    0xE45D,0xE45B,0xE459,0xE457,0xE455,0xE452,0xE450,0xE44E,0xE44C,0xE44A,0xE448,0xE446,0xE444,0xE442,0xE440,0xE43E,
    0xE43C,0xE43A,0xE438,0xE436,0xE434,0xE432,0xE430,0xE42E,0xE42C,0xE42A,0xE428,0xE426,0xE424,0xE422,0xE420,0xE41E,
    0xE41C,0xE41A,0xE418,0xE416,0xE414,0xE412,0xE410,0xE40E,0xE40C,0xE40A,0xE408,0xE406,0xE404,0xE402,0xE400,0xE3FE,
    0xE3FD,0xE3FB,0xE3F9,0xE3F7,0xE3F5,0xE3F3,0xE3F1,0xE3EF,0xE3ED,0xE3EB,0xE3E9,0xE3E7,0xE3E5,0xE3E3,0xE3E1,0xE3E0,
    0xE3DE,0xE3DC,0xE3DA,0xE3D8,0xE3D6,0xE3D4,0xE3D2,0xE3D0,0xE3CE,0xE3CC,0xE3CB,0xE3C9,0xE3C7,0xE3C5,0xE3C3,0xE3C1,
    0xE3BF,0xE3BD,0xE3BC,0xE3BA,0xE3B8,0xE3B6,0xE3B4,0xE3B2,0xE3B0,0xE3AE,0xE3AD,0xE3AB,0xE3A9,0xE3A7,0xE3A5,0xE3A3,
    0xE3A1,0xE3A0,0xE39E,0xE39C,0xE39A,0xE398,0xE396,0xE395,0xE393,0xE391,0xE38F,0xE38D,0xE38B,0xE38A,0xE388,0xE386,
    0xE384,0xE382,0xE381,0xE37F,0xE37D,0xE37B,0xE379,0xE378,0xE376,0xE374,0xE372,0xE370,0xE36F,0xE36D,0xE36B,0xE369,
    0xE367,0xE366,0xE364,0xE362,0xE360,0xE35E,0xE35D,0xE35B,0xE359,0xE357,0xE356,0xE354,0xE352,0xE350,0xE34F,0xE34D,
    0xE34B,0xE349,0xE348,0xE346,0xE344,0xE342,0xE341,0xE33F,0xE33D,0xE33B,0xE33A,0xE338,0xE336,0xE334,0xE333,0xE331,
    0xE32F,0xE32E,0xE32C,0xE32A,0xE328,0xE327,0xE325,0xE323,0xE322,0xE320,0xE31E,0xE31C,0xE31B,0xE319,0xE317,0xE316,
    0xE314,0xE312,0xE311,0xE30F,0xE30D,0xE30B,0xE30A,0xE308,0xE306,0xE305,0xE303,0xE301,0xE300,0xE2FE,0xE2FC,0xE2FB,
    0xE2F9,0xE2F7,0xE2F6,0xE2F4,0xE2F2,0xE2F1,0xE2EF,0xE2ED,0xE2EC,0xE2EA,0xE2E8,0xE2E7,0xE2E5,0xE2E3,0xE2E2,0xE2E0,
    0xE2DF,0xE2DD,0xE2DB,0xE2DA,0xE2D8,0xE2D6,0xE2D5,0xE2D3,0xE2D1,0xE2D0,0xE2CE,0xE2CD,0xE2CB,0xE2C9,0xE2C8,0xE2C6,
    0xE2C5,0xE2C3,0xE2C1,0xE2C0,0xE2BE,0xE2BC,0xE2BB,0xE2B9,0xE2B8,0xE2B6,0xE2B4,0xE2B3,0xE2B1,0xE2B0,0xE2AE,0xE2AC,
    0xE2AB,0xE2A9,0xE2A8,0xE2A6,0xE2A5,0xE2A3,0xE2A1,0xE2A0,0xE29E,0xE29D,0xE29B,0xE29A,0xE298,0xE296,0xE295,0xE293,
    0xE292,0xE290,0xE28F,0xE28D,0xE28B,0xE28A,0xE288,0xE287,0xE285,0xE284,0xE282,0xE281,0xE27F,0xE27E,0xE27C,0xE27A,
    0xE279,0xE277,0xE276,0xE274,0xE273,0xE271,0xE270,0xE26E,0xE26D,0xE26B,0xE26A,0xE268,0xE267,0xE265,0xE263,0xE262,
    0xE260,0xE25F,0xE25D,0xE25C,0xE25A,0xE259,0xE257,0xE256,0xE254,0xE253,0xE251,0xE250,0xE24E,0xE24D,0xE24B,0xE24A,
    0xE248,0xE247,0xE245,0xE244,0xE242,0xE241,0xE23F,0xE23E,0xE23D,0xE23B,0xE23A,0xE238,0xE237,0xE235,0xE234,0xE232,
    0xE231,0xE22F,0xE22E,0xE22C,0xE22B,0xE229,0xE228,0xE226,0xE225,0xE224,0xE222,0xE221,0xE21F,0xE21E,0xE21C,0xE21B,
    0xE219,0xE218,0xE216,0xE215,0xE214,0xE212,0xE211,0xE20F,0xE20E,0xE20C,0xE20B,0xE20A,0xE208,0xE207,0xE205,0xE204,
    0xE202,0xE201,0xE200,0xE1FE,0xE1FD,0xE1FB,0xE1FA,0xE1F8,0xE1F7,0xE1F6,0xE1F4,0xE1F3,0xE1F1,0xE1F0,0xE1EF,0xE1ED,
    0xE1EC,0xE1EA,0xE1E9,0xE1E8,0xE1E6,0xE1E5,0xE1E3,0xE1E2,0xE1E1,0xE1DF,0xE1DE,0xE1DC,0xE1DB,0xE1DA,0xE1D8,0xE1D7,
    0xE1D5,0xE1D4,0xE1D3,0xE1D1,0xE1D0,0xE1CF,0xE1CD,0xE1CC,0xE1CA,0xE1C9,0xE1C8,0xE1C6,0xE1C5,0xE1C4,0xE1C2,0xE1C1,
    0xE1BF,0xE1BE,0xE1BD,0xE1BB,0xE1BA,0xE1B9,0xE1B7,0xE1B6,0xE1B5,0xE1B3,0xE1B2,0xE1B0,0xE1AF,0xE1AE,0xE1AC,0xE1AB,
    0xE1AA,0xE1A8,0xE1A7,0xE1A6,0xE1A4,0xE1A3,0xE1A2,0xE1A0,0xE19F,0xE19E,0xE19C,0xE19B,0xE19A,0xE198,0xE197,0xE196,
    0xE194,0xE193,0xE192,0xE190,0xE18F,0xE18E,0xE18C,0xE18B,0xE18A,0xE188,0xE187,0xE186,0xE185,0xE183,0xE182,0xE181,
    0xE17F,0xE17E,0xE17D,0xE17B,0xE17A,0xE179,0xE177,0xE176,0xE175,0xE174,0xE172,0xE171,0xE170,0xE16E,0xE16D,0xE16C,
    0xE16B,0xE169,0xE168,0xE167,0xE165,0xE164,0xE163,0xE162,0xE160,0xE15F,0xE15E,0xE15C,0xE15B,0xE15A,0xE159,0xE157,
    0xE156,0xE155,0xE153,0xE152,0xE151,0xE150,0xE14E,0xE14D,0xE14C,0xE14B,0xE149,0xE148,0xE147,0xE146,0xE144,0xE143,
    0xE142,0xE141,0xE13F,0xE13E,0xE13D,0xE13C,0xE13A,0xE139,0xE138,0xE137,0xE135,0xE134,0xE133,0xE132,0xE130,0xE12F,
    0xE12E,0xE12D,0xE12B,0xE12A,0xE129,0xE128,0xE126,0xE125,0xE124,0xE123,0xE122,0xE120,0xE11F,0xE11E,0xE11D,0xE11B,
    0xE11A,0xE119,0xE118,0xE117,0xE115,0xE114,0xE113,0xE112,0xE110,0xE10F,0xE10E,0xE10D,0xE10C,0xE10A,0xE109,0xE108,
    0xE107,0xE106,0xE104,0xE103,0xE102,0xE101,0xE100,0xE0FE,0xE0FD,0xE0FC,0xE0FB,0xE0FA,0xE0F8,0xE0F7,0xE0F6,0xE0F5,
    0xE0F4,0xE0F2,0xE0F1,0xE0F0,0xE0EF,0xE0EE,0xE0ED,0xE0EB,0xE0EA,0xE0E9,0xE0E8,0xE0E7,0xE0E5,0xE0E4,0xE0E3,0xE0E2,
    0xE0E1,0xE0E0,0xE0DE,0xE0DD,0xE0DC,0xE0DB,0xE0DA,0xE0D9,0xE0D7,0xE0D6,0xE0D5,0xE0D4,0xE0D3,0xE0D2,0xE0D0,0xE0CF,
    0xE0CE,0xE0CD,0xE0CC,0xE0CB,0xE0C9,0xE0C8,0xE0C7,0xE0C6,0xE0C5,0xE0C4,0xE0C3,0xE0C1,0xE0C0,0xE0BF,0xE0BE,0xE0BD,
    0xE0BC,0xE0BB,0xE0B9,0xE0B8,0xE0B7,0xE0B6,0xE0B5,0xE0B4,0xE0B3,0xE0B1,0xE0B0,0xE0AF,0xE0AE,0xE0AD,0xE0AC,0xE0AB,
    0xE0A9,0xE0A8,0xE0A7,0xE0A6,0xE0A5,0xE0A4,0xE0A3,0xE0A2,0xE0A0,0xE09F,0xE09E,0xE09D,0xE09C,0xE09B,0xE09A,0xE099,
    0xE098,0xE096,0xE095,0xE094,0xE093,0xE092,0xE091,0xE090,0xE08F,0xE08E,0xE08C,0xE08B,0xE08A,0xE089,0xE088,0xE087,
    0xE086,0xE085,0xE084,0xE082,0xE081,0xE080,0xE07F,0xE07E,0xE07D,0xE07C,0xE07B,0xE07A,0xE079,0xE078,0xE076,0xE075,
    0xE074,0xE073,0xE072,0xE071,0xE070,0xE06F,0xE06E,0xE06D,0xE06C,0xE06B,0xE069,0xE068,0xE067,0xE066,0xE065,0xE064,
    0xE063,0xE062,0xE061,0xE060,0xE05F,0xE05E,0xE05D,0xE05B,0xE05A,0xE059,0xE058,0xE057,0xE056,0xE055,0xE054,0xE053,
    0xE052,0xE051,0xE050,0xE04F,0xE04E,0xE04D,0xE04C,0xE04A,0xE049,0xE048,0xE047,0xE046,0xE045,0xE044,0xE043,0xE042,
    0xE041,0xE040,0xE03F,0xE03E,0xE03D,0xE03C,0xE03B,0xE03A,0xE039,0xE038,0xE037,0xE036,0xE034,0xE033,0xE032,0xE031,
    0xE030,0xE02F,0xE02E,0xE02D,0xE02C,0xE02B,0xE02A,0xE029,0xE028,0xE027,0xE026,0xE025,0xE024,0xE023,0xE022,0xE021,
    0xE020,0xE01F,0xE01E,0xE01D,0xE01C,0xE01B,0xE01A,0xE019,0xE018,0xE017,0xE016,0xE015,0xE014,0xE013,0xE012,0xE011,
    0xE010,0xE00F,0xE00E,0xE00D,0xE00C,0xE00B,0xE00A,0xE009,0xE008,0xE007,0xE006,0xE005,0xE004,0xE003,0xE002,0xE001,
};
static inline float recomp_rcp_from_bits(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }
static inline float recomp_rcpss(float x) {
    uint32_t b, s, e, v;
    int re;
    memcpy(&b, &x, 4);
    s = b & 0x80000000u; e = (b >> 23) & 0xFFu;
    if (e == 0) return recomp_rcp_from_bits(s | 0x7F800000u);                       /* +-0, denormal: +-inf */
    if (e == 0xFF) return recomp_rcp_from_bits((b & 0x7FFFFFu) ? b | 0x400000u : s); /* NaN quieted; +-inf: +-0 */
    v = recomp_rcp_tab[(b >> 12) & 0x7FFu];
    re = (int)(0x70u | (v >> 12)) + 127 - (int)e;
    if (re <= 0) return recomp_rcp_from_bits(s);                                    /* below normal: +-0 */
    return recomp_rcp_from_bits(s | (uint32_t)re << 23 | (v & 0xFFFu) << 11);
}
static inline float recomp_rsqrtss(float x) {
    uint32_t b, s, e, v, half;
    int k, re;
    memcpy(&b, &x, 4);
    s = b & 0x80000000u; e = (b >> 23) & 0xFFu;
    if (e == 0) return recomp_rcp_from_bits(s | 0x7F800000u);                       /* +-0, denormal: +-inf */
    if (e == 0xFF) {
        if (b & 0x7FFFFFu) return recomp_rcp_from_bits(b | 0x400000u);              /* NaN quieted */
        return recomp_rcp_from_bits(s ? 0xFFC00000u : 0u);                          /* -inf: NaN; +inf: +0 */
    }
    if (s) return recomp_rcp_from_bits(0xFFC00000u);                                /* negative: NaN */
    k = (int)e - 127; half = (uint32_t)k & 1u;
    v = recomp_rsqrt_tab[half << 10 | ((b >> 13) & 0x3FFu)];
    re = (int)(0x70u | (v >> 12)) - (k - (int)half) / 2;
    return recomp_rcp_from_bits((uint32_t)re << 23 | (v & 0xFFFu) << 11);
}

/* The full SSE compare predicate set, by CMPPS/CMPSS immediate:
 * 0 EQ, 1 LT, 2 LE, 3 UNORD, 4 NEQ, 5 NLT, 6 NLE, 7 ORD. The N forms are
 * the negations, so they are true when either side is NaN. The lifter
 * emits this directly for the scalar .ss compares (one lane, one call),
 * so it lives on every host; with a literal predicate at the call site
 * the switch folds to a comiss+setcc. */
static inline int recomp_cmp_pred(float a, float b, int p) {
    switch (p & 7) {
    case 0:  return a == b;
    case 1:  return a < b;
    case 2:  return a <= b;
    case 3:  return a != a || b != b;
    case 4:  return !(a == b);
    case 5:  return !(a < b);
    case 6:  return !(a <= b);
    default: return !(a != a || b != b);
    }
}

#if defined(_M_X64) || defined(__x86_64__)

static inline RecompXmm RECOMP_XM_FROM128(__m128 x) {
    RecompXmm r; _mm_storeu_ps(r.f, x); return r;
}
static inline RecompXmm RECOMP_XM_FROMI128(__m128i x) {
    RecompXmm r; _mm_storeu_si128((__m128i *)r.u, x); return r;
}
#define RECOMP_XM_A(a) (_mm_loadu_ps((a).f))
#define RECOMP_XM_B(b) (_mm_loadu_ps((b).f))

#define RECOMP_XMM_INTRIN2(NAME, INTRIN)                                \
    static inline RecompXmm NAME(RecompXmm a, RecompXmm b) {            \
        return RECOMP_XM_FROM128(INTRIN(RECOMP_XM_A(a), RECOMP_XM_B(b))); \
    }

/* The unary forms keep the two-operand signature the lifter emits; the
 * first argument is ignored, as it was in the scalar lane loops. */
#define RECOMP_XMM_INTRIN1(NAME, INTRIN)                                \
    static inline RecompXmm NAME(RecompXmm a, RecompXmm b) {            \
        (void)a;                                                        \
        return RECOMP_XM_FROM128(INTRIN(RECOMP_XM_B(b)));               \
    }

RECOMP_XMM_INTRIN2(XMM_ADD, _mm_add_ps)
RECOMP_XMM_INTRIN2(XMM_SUB, _mm_sub_ps)
RECOMP_XMM_INTRIN2(XMM_MUL, _mm_mul_ps)
RECOMP_XMM_INTRIN2(XMM_DIV, _mm_div_ps)
/* MINPS/MAXPS return the second operand when the lanes are unordered or
 * equal -- that is the hardware's tie-break, not a C fmin/fmax. */
RECOMP_XMM_INTRIN2(XMM_MIN, _mm_min_ps)
RECOMP_XMM_INTRIN2(XMM_MAX, _mm_max_ps)

RECOMP_XMM_INTRIN2(XMM_AND,  _mm_and_ps)
RECOMP_XMM_INTRIN2(XMM_OR,   _mm_or_ps)
RECOMP_XMM_INTRIN2(XMM_XOR,  _mm_xor_ps)
/* ANDNPS is ~dst & src, not dst & ~src. */
RECOMP_XMM_INTRIN2(XMM_ANDN, _mm_andnot_ps)

/* Compares produce an all-ones or all-zero mask per lane, and the
 * compare intrinsics return exactly that mask vector. EQ/LT/LE are the
 * ordered forms (false when either lane is NaN); NEQ is the unordered
 * form, so it is true when a lane is NaN. */
RECOMP_XMM_INTRIN2(XMM_CMP_EQ,  _mm_cmpeq_ps)
RECOMP_XMM_INTRIN2(XMM_CMP_LT,  _mm_cmplt_ps)
RECOMP_XMM_INTRIN2(XMM_CMP_LE,  _mm_cmple_ps)
RECOMP_XMM_INTRIN2(XMM_CMP_NEQ, _mm_cmpneq_ps)

/* The full SSE compare predicate set, by CMPPS/CMPSS immediate:
 * 0 EQ, 1 LT, 2 LE, 3 UNORD, 4 NEQ, 5 NLT, 6 NLE, 7 ORD. The N forms are
 * the negations, so they are true when either side is NaN. The lifter
 * writes the immediate as a literal, but through this parameter MSVC
 * will not accept it as an intrinsic immediate -- hence the switch,
 * one named (SSE, not VEX) predicate per case. */
static inline RecompXmm XMM_CMP_PRED(RecompXmm a, RecompXmm b, int p) {
    __m128 m;
    switch (p & 7) {
    case 0:  m = _mm_cmpeq_ps(RECOMP_XM_A(a), RECOMP_XM_B(b)); break;
    case 1:  m = _mm_cmplt_ps(RECOMP_XM_A(a), RECOMP_XM_B(b)); break;
    case 2:  m = _mm_cmple_ps(RECOMP_XM_A(a), RECOMP_XM_B(b)); break;
    case 3:  m = _mm_cmpunord_ps(RECOMP_XM_A(a), RECOMP_XM_B(b)); break;
    case 4:  m = _mm_cmpneq_ps(RECOMP_XM_A(a), RECOMP_XM_B(b)); break;
    case 5:  m = _mm_cmpnlt_ps(RECOMP_XM_A(a), RECOMP_XM_B(b)); break;
    case 6:  m = _mm_cmpnle_ps(RECOMP_XM_A(a), RECOMP_XM_B(b)); break;
    default: m = _mm_cmpord_ps(RECOMP_XM_A(a), RECOMP_XM_B(b)); break;
    }
    return RECOMP_XM_FROM128(m);
}
/* Packed unary ops; the first argument is unused, as for the binary forms. */
RECOMP_XMM_INTRIN1(XMM_SQRT,  _mm_sqrt_ps)
/* RSQRTPS / RCPPS: Intel's estimate per lane (see recomp_rcpss), not the
 * host's _mm_rsqrt_ps / _mm_rcp_ps, whose low bits differ by CPU vendor. */
static inline RecompXmm XMM_RSQRT(RecompXmm a, RecompXmm b) {
    RecompXmm r; int i; (void)a;
    for (i = 0; i < 4; ++i) r.f[i] = recomp_rsqrtss(b.f[i]);
    return r;
}
static inline RecompXmm XMM_RCP(RecompXmm a, RecompXmm b) {
    RecompXmm r; int i; (void)a;
    for (i = 0; i < 4; ++i) r.f[i] = recomp_rcpss(b.f[i]);
    return r;
}

/** movmskps: the four lane sign bits, packed into the low nibble. */
static inline uint32_t XMM_MOVEMASK(RecompXmm a) {
    return (uint32_t)_mm_movemask_ps(RECOMP_XM_A(a));
}

/** unpcklps / unpckhps: interleave the low or high halves. */
RECOMP_XMM_INTRIN2(XMM_UNPACK_LOW,  _mm_unpacklo_ps)
RECOMP_XMM_INTRIN2(XMM_UNPACK_HIGH, _mm_unpackhi_ps)

#else /* x86-64 XMM intrinsics */

#define RECOMP_XMM_LANEWISE(name, expr)                                   \
    static inline RecompXmm name(RecompXmm a, RecompXmm b) {              \
        RecompXmm r; int i;                                               \
        for (i = 0; i < 4; ++i) { (void)a; (void)b; r.f[i] = (expr); }    \
        return r;                                                         \
    }

RECOMP_XMM_LANEWISE(XMM_ADD, a.f[i] + b.f[i])
RECOMP_XMM_LANEWISE(XMM_SUB, a.f[i] - b.f[i])
RECOMP_XMM_LANEWISE(XMM_MUL, a.f[i] * b.f[i])
RECOMP_XMM_LANEWISE(XMM_DIV, a.f[i] / b.f[i])
/* MINPS/MAXPS return the second operand when the lanes are unordered or
 * equal -- that is the hardware's tie-break, not a C fmin/fmax. */
RECOMP_XMM_LANEWISE(XMM_MIN, (a.f[i] < b.f[i]) ? a.f[i] : b.f[i])
RECOMP_XMM_LANEWISE(XMM_MAX, (a.f[i] > b.f[i]) ? a.f[i] : b.f[i])

#define RECOMP_XMM_BITWISE(name, expr)                                    \
    static inline RecompXmm name(RecompXmm a, RecompXmm b) {              \
        RecompXmm r; int i;                                               \
        for (i = 0; i < 4; ++i) { (void)a; (void)b; r.u[i] = (expr); }    \
        return r;                                                         \
    }

RECOMP_XMM_BITWISE(XMM_AND,  a.u[i] & b.u[i])
RECOMP_XMM_BITWISE(XMM_OR,   a.u[i] | b.u[i])
RECOMP_XMM_BITWISE(XMM_XOR,  a.u[i] ^ b.u[i])
/* ANDNPS is ~dst & src, not dst & ~src. */
RECOMP_XMM_BITWISE(XMM_ANDN, (~a.u[i]) & b.u[i])

/* Compares produce an all-ones or all-zero mask per lane. EQ/LT/LE are
 * the ordered forms (false when either lane is NaN); NEQ is the
 * unordered form, so it is true when a lane is NaN. */
RECOMP_XMM_BITWISE(XMM_CMP_EQ,  (a.f[i] == b.f[i]) ? 0xFFFFFFFFu : 0u)
RECOMP_XMM_BITWISE(XMM_CMP_LT,  (a.f[i] <  b.f[i]) ? 0xFFFFFFFFu : 0u)
RECOMP_XMM_BITWISE(XMM_CMP_LE,  (a.f[i] <= b.f[i]) ? 0xFFFFFFFFu : 0u)
RECOMP_XMM_BITWISE(XMM_CMP_NEQ, (a.f[i] == b.f[i]) ? 0u : 0xFFFFFFFFu)

/* The full SSE compare predicate set, by CMPPS/CMPSS immediate:
 * 0 EQ, 1 LT, 2 LE, 3 UNORD, 4 NEQ, 5 NLT, 6 NLE, 7 ORD. The N forms are
 * the negations, so they are true when either side is NaN. recomp_cmp_pred,
 * shared above, is this table. */
static inline RecompXmm XMM_CMP_PRED(RecompXmm a, RecompXmm b, int p) {
    RecompXmm r; int i;
    for (i = 0; i < 4; ++i)
        r.u[i] = recomp_cmp_pred(a.f[i], b.f[i], p) ? 0xFFFFFFFFu : 0u;
    return r;
}
/* Packed unary ops; the first argument is unused, as for the binary forms. */
RECOMP_XMM_LANEWISE(XMM_SQRT,  sqrtf(b.f[i]))
RECOMP_XMM_LANEWISE(XMM_RSQRT, recomp_rsqrtss(b.f[i]))
RECOMP_XMM_LANEWISE(XMM_RCP, recomp_rcpss(b.f[i]))

/** movmskps: the four lane sign bits, packed into the low nibble. */
static inline uint32_t XMM_MOVEMASK(RecompXmm a) {
    return ((a.u[0] >> 31) & 1u) | (((a.u[1] >> 31) & 1u) << 1)
         | (((a.u[2] >> 31) & 1u) << 2) | (((a.u[3] >> 31) & 1u) << 3);
}

/** unpcklps / unpckhps: interleave the low or high halves. */
static inline RecompXmm XMM_UNPACK_LOW(RecompXmm a, RecompXmm b) {
    RecompXmm r;
    r.u[0] = a.u[0]; r.u[1] = b.u[0]; r.u[2] = a.u[1]; r.u[3] = b.u[1];
    return r;
}

static inline RecompXmm XMM_UNPACK_HIGH(RecompXmm a, RecompXmm b) {
    RecompXmm r;
    r.u[0] = a.u[2]; r.u[1] = b.u[2]; r.u[2] = a.u[3]; r.u[3] = b.u[3];
    return r;
}

#endif /* x86-64 XMM intrinsics */

/** shufps: lanes 0-1 selected out of `a`, lanes 2-3 out of `b`. Scalar on
 * every host: the immediate selects a lane index per output lane, MSVC
 * takes _mm_shuffle_ps only with a compile-time constant, and the lifter's
 * literal reaches this through a parameter. At real call sites the
 * compiler inlines the literal and folds the loop to the same moves the
 * instruction would make. */
static inline RecompXmm XMM_SHUFFLE(RecompXmm a, RecompXmm b, uint32_t imm) {
    RecompXmm r;
    r.u[0] = a.u[(imm >> 0) & 3u]; r.u[1] = a.u[(imm >> 2) & 3u];
    r.u[2] = b.u[(imm >> 4) & 3u]; r.u[3] = b.u[(imm >> 6) & 3u];
    return r;
}

/* ================================================================
 * Flag computation helpers
 *
 * These macros compute x86 flags for conditional branches.
 * Used by the lifter's pattern-matching output:
 *   cmp a, b; jcc target  ->  if (COND(a, b)) goto target;
 * ================================================================ */

/* Unsigned comparison conditions (from CMP a, b -> a - b) */
#define CMP_EQ(a, b)  ((uint32_t)(a) == (uint32_t)(b))
#define CMP_NE(a, b)  ((uint32_t)(a) != (uint32_t)(b))
#define CMP_B(a, b)   ((uint32_t)(a) <  (uint32_t)(b))   /* below (CF=1) */
#define CMP_AE(a, b)  ((uint32_t)(a) >= (uint32_t)(b))   /* above or equal */
#define CMP_BE(a, b)  ((uint32_t)(a) <= (uint32_t)(b))   /* below or equal */
#define CMP_A(a, b)   ((uint32_t)(a) >  (uint32_t)(b))   /* above */

/* Signed comparison conditions */
/* x86 evaluates the signed conditions at the operand width, not at 32 bits.
   The generated code passes LO8/HI8/LO16 sub-register reads straight in, and
   those zero-extend, so recover the width and sign-extend before comparing. */
#define RECOMP_FLAG_WIDTH(a, b) (sizeof(a) < sizeof(b) ? sizeof(a) : sizeof(b))
#define RECOMP_SIGNED(value, width) \
    ((width) == 1u ? (int32_t)(int8_t)(uint8_t)(uint32_t)(value) \
     : (width) == 2u ? (int32_t)(int16_t)(uint16_t)(uint32_t)(value) \
     : (int32_t)(uint32_t)(value))
#define CMP_L(a, b)   (RECOMP_SIGNED(a, RECOMP_FLAG_WIDTH(a, b)) <  \
                       RECOMP_SIGNED(b, RECOMP_FLAG_WIDTH(a, b)))  /* less */
#define CMP_GE(a, b)  (RECOMP_SIGNED(a, RECOMP_FLAG_WIDTH(a, b)) >= \
                       RECOMP_SIGNED(b, RECOMP_FLAG_WIDTH(a, b)))  /* >= */
#define CMP_LE(a, b)  (RECOMP_SIGNED(a, RECOMP_FLAG_WIDTH(a, b)) <= \
                       RECOMP_SIGNED(b, RECOMP_FLAG_WIDTH(a, b)))  /* <= */
#define CMP_G(a, b)   (RECOMP_SIGNED(a, RECOMP_FLAG_WIDTH(a, b)) >  \
                       RECOMP_SIGNED(b, RECOMP_FLAG_WIDTH(a, b)))  /* > */

/* TEST-based conditions (AND without storing result) */
#define TEST_Z(a, b)  (((uint32_t)(a) & (uint32_t)(b)) == 0)  /* ZF=1 */
#define TEST_NZ(a, b) (((uint32_t)(a) & (uint32_t)(b)) != 0)  /* ZF=0 */
#define TEST_S(a, b)  (RECOMP_SIGNED((uint32_t)(a) & (uint32_t)(b), \
                                     RECOMP_FLAG_WIDTH(a, b)) < 0)  /* SF=1 */

/* ================================================================
 * Arithmetic with carry/overflow detection
 * ================================================================ */

/** Add with carry flag. Returns result, sets *cf. */
static inline uint32_t ADD32_CF(uint32_t a, uint32_t b, int *cf) {
    uint32_t r = a + b;
    *cf = (r < a);
    return r;
}

/** Sub with carry (borrow) flag. Returns result, sets *cf. */
static inline uint32_t SUB32_CF(uint32_t a, uint32_t b, int *cf) {
    *cf = (a < b);
    return a - b;
}

/* ================================================================
 * Rotation / shift helpers
 * ================================================================ */

/* x86 masks the rotate count to 5 bits, and THEN the rotate is modulo the
 * operand's own width -- so `rol al, 16` is a rotate by zero and `rol ax, 31`
 * is a rotate by 15. A narrow rotate performed at 32 bits is not a rotate at
 * all: the bits that should wrap around at bit 7 or 15 land above the operand
 * and are discarded by the store, which turns `ror al, 2` on 0x01 into 0x00
 * where x86 gives 0x40.
 *
 * The zero case is separated out because `val >> (32 - 0)` is a shift of a
 * uint32_t by 32, which is undefined behaviour -- it happened to survive
 * because x86 masks shift counts to 5 bits and gives back `val`, but the
 * compiler is under no obligation to agree, least of all at -O2. */
static inline uint32_t ROL32(uint32_t val, int n) {
    n &= 31;
    return n ? ((val << n) | (val >> (32 - n))) : val;
}

static inline uint32_t ROR32(uint32_t val, int n) {
    n &= 31;
    return n ? ((val >> n) | (val << (32 - n))) : val;
}

/* rcl/rcr: rotate through the carry flag.
 *
 * The carry is a bit sitting one place above the operand's top bit, so the
 * rotation is over width+1 bits. That is also why a count is reduced modulo
 * width+1 for the 8- and 16-bit forms rather than modulo the width: a byte
 * rotates through nine positions, not eight. The 32-bit form takes the count
 * masked to five bits and no further, which is already inside 33.
 *
 * `cf` carries in and out.
 */
static inline uint32_t RC_ROT(uint32_t val, unsigned n, int *cf,
                              unsigned width, int left) {
    unsigned mod = width + 1u;
    uint64_t mask = (width >= 32u) ? 0xFFFFFFFFull
                                   : ((((uint64_t)1 << width) - 1u));
    uint64_t x = (((uint64_t)(*cf & 1)) << width) | ((uint64_t)val & mask);

    n &= 31u;
    if (width < 32u)
        n %= mod;
    if (n) {
        uint64_t full = (((uint64_t)1 << mod) - 1u);
        x = left ? ((x << n) | (x >> (mod - n)))
                 : ((x >> n) | (x << (mod - n)));
        x &= full;
    }
    *cf = (int)((x >> width) & 1);
    return (uint32_t)(x & mask);
}

static inline uint8_t ROL8(uint8_t val, int n) {
    n = (n & 31) % 8;
    return n ? (uint8_t)((val << n) | (val >> (8 - n))) : val;
}

static inline uint8_t ROR8(uint8_t val, int n) {
    n = (n & 31) % 8;
    return n ? (uint8_t)((val >> n) | (val << (8 - n))) : val;
}

static inline uint16_t ROL16(uint16_t val, int n) {
    n = (n & 31) % 16;
    return n ? (uint16_t)((val << n) | (val >> (16 - n))) : val;
}

static inline uint16_t ROR16(uint16_t val, int n) {
    n = (n & 31) % 16;
    return n ? (uint16_t)((val >> n) | (val << (16 - n))) : val;
}

/* ================================================================
 * Sign/zero extension
 * ================================================================ */

#define ZX8(v)   ((uint32_t)(uint8_t)(v))
#define ZX16(v)  ((uint32_t)(uint16_t)(v))
#define SX8(v)   ((uint32_t)(int32_t)(int8_t)(v))
#define SX16(v)  ((uint32_t)(int32_t)(int16_t)(v))

/* ================================================================
 * Byte/word register access
 *
 * These macros extract or set partial registers, matching x86
 * behavior where writing AL doesn't affect bits 8-31 of EAX.
 * ================================================================ */

/** Extract low byte (al, bl, cl, dl). */
#define LO8(r)  ((uint8_t)((r) & 0xFF))
/** Extract high byte of low word (ah, bh, ch, dh). */
#define HI8(r)  ((uint8_t)(((r) >> 8) & 0xFF))
/** Extract low word (ax, bx, cx, dx). */
#define LO16(r) ((uint16_t)((r) & 0xFFFF))

/** Set low byte, preserving upper 24 bits. */
#define SET_LO8(r, v)  ((r) = ((r) & 0xFFFFFF00u) | ((uint32_t)(uint8_t)(v)))
/** Set high byte of low word, preserving other bits. */
#define SET_HI8(r, v)  ((r) = ((r) & 0xFFFF00FFu) | (((uint32_t)(uint8_t)(v)) << 8))
/** Set low word, preserving upper 16 bits. */
#define SET_LO16(r, v) ((r) = ((r) & 0xFFFF0000u) | ((uint32_t)(uint16_t)(v)))

/* ================================================================
 * Stack simulation
 *
 * For push/pop heavy prologues in the generated code.
 * ================================================================ */

/**
 * Push a 32-bit value onto the simulated stack.
 * Evaluates val BEFORE decrementing sp, matching x86 semantics
 * where push [esp+N] reads the operand before adjusting ESP.
 */
#define PUSH32(sp, val) do { \
    uint32_t _pv = (uint32_t)(val); \
    (sp) -= 4; \
    MEM32(sp) = _pv; \
} while(0)

/**
 * x86 parity flag: 1 when the low byte of the result has an EVEN number of set
 * bits (that is what PF means). Used by the x87 float-compare idiom
 * `fnstsw ax; test ah, mask; jp/jnp`, which is how all pre-SSE code branches on
 * a float comparison. Without a real parity here the branch was hardcoded and
 * every such comparison went one fixed direction.
 */
static inline int recomp_parity8(uint32_t x) {
    x &= 0xFFu; x ^= x >> 4; x ^= x >> 2; x ^= x >> 1;
    return (int)(~x & 1u);   /* 1 = even parity (PF set) */
}
#define RECOMP_PARITY8(x) recomp_parity8((uint32_t)(x))

/**
 * Pop a 32-bit value from the simulated stack.
 * Writes dst AFTER incrementing sp: for `pop esp` (dst == sp) x86 leaves ESP
 * equal to the popped value, not popped value + 4 (Intel SDM, POP). The old
 * read-then-increment order left every lifted `pop esp` 4 bytes high, so the
 * round-to-int idiom `push esp; push eax; ...; pop eax; pop esp` drifted the
 * stack and later pops read the wrong slots.
 */
#define POP32(sp, dst) do { \
    uint32_t _pv = MEM32(sp); \
    (sp) += 4; \
    (dst) = _pv; \
} while(0)

/* ================================================================
 * Byte swap (for endian conversion if needed)
 *
 * Xbox is little-endian like x86, so these are rarely needed,
 * but some games use bswap for network byte order or data parsing.
 * ================================================================ */

static inline uint32_t BSWAP32(uint32_t v) {
    return ((v >> 24) & 0xFF) | ((v >> 8) & 0xFF00) |
           ((v << 8) & 0xFF0000) | ((v << 24) & 0xFF000000u);
}

static inline uint16_t BSWAP16(uint16_t v) {
    return (uint16_t)((v >> 8) | (v << 8));
}

/* ================================================================
 * Indirect call dispatch
 *
 * The dispatch system resolves Xbox virtual addresses to native
 * function pointers at runtime. Three lookup sources are checked:
 *   1. Manual overrides (hand-written reimplementations)
 *   2. Generated dispatch table (auto-recompiled functions)
 *   3. Kernel thunk bridge (Xbox kernel function replacements)
 * ================================================================ */

/**
 * Generic function pointer type for all recompiled functions.
 * All translated functions are void(void) - arguments and return
 * values are passed through global registers and the simulated stack.
 */
#ifndef RECOMP_DISPATCH_H  /* avoid conflict with recomp_dispatch.h */
typedef void (*recomp_func_t)(void);

/**
 * Look up a recompiled function by its Xbox VA.
 * Returns NULL if the VA is not in the generated dispatch table.
 */
recomp_func_t recomp_lookup(uint32_t xbox_va);

/**
 * Build the flat, directly-indexed dispatch table.
 *
 * Turns recomp_lookup from a binary search over every translated function into
 * a bounds check and one indexed load -- the C form of Microsoft's
 * `jmp [table + guest_eip*8]`. Call it once at startup, before any recompiled
 * code runs.
 *
 * Entirely optional: if it is never called, or returns 0 because the allocation
 * failed, recomp_lookup keeps using the binary search and everything still
 * works. Costs 8 bytes per byte of guest code span (see
 * recomp_dispatch_flat_bytes), allocated with calloc so the untouched middle
 * stays uncommitted.
 *
 * Returns 1 if the flat table is in use, 0 if the search is.
 */
int recomp_dispatch_init(void);

/** Bytes held by the flat table, or 0 if it was never built. */
size_t recomp_dispatch_flat_bytes(void);

/**
 * Look up a kernel thunk function by its synthetic VA.
 * Kernel thunks live at 0xFE000000+ (synthetic addresses assigned
 * during kernel bridge initialization).
 * Returns NULL if the VA is not a kernel thunk.
 */
recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);

/**
 * Look up a manually overridden function by its Xbox VA.
 * Manual overrides take priority over generated code.
 * Returns NULL if no manual override exists for this VA.
 */
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
#endif

/**
 * RECOMP_ABI_CALL - call a resolved target, optionally checking the ABI.
 *
 * ebx, esi and edi are callee-saved on x86, and the recompiler keeps them in
 * globals rather than on the host's stack. So a lifted function that never
 * reaches its own epilogue -- the usual cause is a decode that lost sync on
 * embedded data -- does not merely lose its own state, it silently corrupts
 * every caller's.
 *
 * That failure is invisible at the crash site: the caller carries on with a
 * wrong loop cursor and simply does less work. Half-Life 2's C++ static
 * initialiser walks 5,305 constructors with esi as the cursor and edi as the
 * limit; a single callee returning with those changed ended the walk early and
 * left Source with no registered interfaces, with no error anywhere.
 *
 * Build with -DRECOMP_ABI_CHECK to have every indirect call verify them and
 * name the first offenders. esp is deliberately not checked: the convention
 * decides whether the callee pops arguments, so there is no single correct
 * value -- but there is one invariant that holds under every convention:
 * the callee at least pops its own return address, so esp must come back
 * at least 4 higher than it went in. Coming back lower means the epilogue
 * never ran, which is the failure this exists to catch.
 *
 * Covers direct calls as well as indirect: tools/recomp emits every direct
 * call through this macro, which expands to a plain call when the flag is
 * off. That matters because CRT and static-initialiser paths -- where these
 * clobbers actually bite -- are almost entirely direct calls.
 * Generated code emits a direct call as a plain C call to the symbol, with no
 * macro to hook, so a direct callee that clobbers these registers is invisible
 * here. That matters more than it sounds -- CRT and static-initialiser paths
 * are almost entirely direct calls, so this found nothing at all on Half-Life
 * 2's static init, where the clobber demonstrably exists. It is the right tool
 * for vtable-dispatch-heavy code and the wrong one for early boot.
 */
#ifdef RECOMP_ABI_CHECK
void recomp_abi_violation_log(uint32_t va, uint32_t ebx0, uint32_t esi0,
                              uint32_t edi0, uint32_t esp0);
#define RECOMP_ABI_CALL(va, fn) do { \
    uint32_t _ab = g_ebx, _as = g_esi, _ad = g_edi, _ap = g_esp; \
    (fn)(); \
    if (g_ebx != _ab || g_esi != _as || g_edi != _ad || g_esp < _ap + 4) \
        recomp_abi_violation_log((va), _ab, _as, _ad, _ap); \
} while(0)
#elif defined(RECOMP_CALL_PROFILE)
/* Opt-in profiling: every direct call reports its target to the project, which
 * keeps the counts (a project defines recomp_call_profile_hit). Diffing the counts
 * of two situations shows which functions one of them runs and the other does not. */
void recomp_call_profile_hit(uint32_t va);
#define RECOMP_ABI_CALL(va, fn) do { recomp_call_profile_hit(va); (fn)(); } while(0)
#else
#define RECOMP_ABI_CALL(va, fn) (fn)()
#endif

/* A guarded arm of an indirect call. When a recorded run saw a call site
 * reach only a few translated functions, the lifter compares the target
 * against each and calls the match directly (RECOMP_ABI_CALL), falling back
 * to RECOMP_ICALL_SAFE_AT for anything else -- so an unseen target is slow,
 * never wrong. Under RECOMP_ICALL_FEEDBACK the arms are counted, so a run
 * can say how often the guards held; otherwise they cost nothing. */
#ifdef RECOMP_ICALL_FEEDBACK
extern volatile uint64_t g_icall_guard_hits;
extern volatile uint64_t g_icall_guard_misses;
#define RECOMP_ICALL_GUARD_HIT()  ((void)g_icall_guard_hits++)
#define RECOMP_ICALL_GUARD_MISS() ((void)g_icall_guard_misses++)
#else
#define RECOMP_ICALL_GUARD_HIT()  ((void)0)
#define RECOMP_ICALL_GUARD_MISS() ((void)0)
#endif

/* Every loop back edge in code lifted with --back-edge-yield (tools.recomp;
 * off by default, so a title lifted without it has none): the guest CPU's
 * quantum check. A guest thread that has waited its quantum for the CPU
 * (RECOMP_GUEST_LOCK) sets the flag, and the holder hands over at its next
 * back edge, as the console's timer tick preempted it wherever it was; a
 * kernel call checks the quantum too, but a frame of lifted code can go
 * without one. With the lock off the flag is never set: one relaxed atomic
 * load and a branch not taken per back edge. */
#if defined(_MSC_VER)
#include <intrin.h>
#define RECOMP_LOAD_RELAXED32(p) \
    ((int32_t)__iso_volatile_load32((const volatile __int32 *)(p)))
#else
#define RECOMP_LOAD_RELAXED32(p) __atomic_load_n((p), __ATOMIC_RELAXED)
#endif
extern int32_t g_xbox_guest_cpu_preempt;
void xbox_GuestCpuPreempt(uint32_t va);
#define RECOMP_BACK_EDGE(va) \
    do { if (RECOMP_LOAD_RELAXED32(&g_xbox_guest_cpu_preempt)) \
             xbox_GuestCpuPreempt(va); } while (0)

/**
 * RECOMP_ICALL - Indirect call through the dispatch table.
 *
 * Looks up the Xbox VA and calls the translated function.
 * Falls back to kernel bridge for kernel thunk synthetic VAs.
 * The caller must PUSH32 the guest return address before this macro.
 * If not found, pops it back off to keep the stack balanced.
 *
 * RECOMP_ICALL_IS_CODE skips garbage VAs that come from uninitialized vtable
 * pointers. Kernel thunks at 0xFE000000+ are never blocked.
 *
 * Nothing to customize: the range comes from g_xbox_code_lo/g_xbox_code_hi,
 * which the memory layout fills in from the sections it actually mapped. This
 * used to say "change the VA range check to match your game's code range",
 * left over from a hardcoded 0x00400000 cutoff that was only ever right for
 * one title. Editing this header per project is no longer a thing.
 */
#define RECOMP_ICALL(xbox_va) do { \
    uint32_t _va = (uint32_t)(xbox_va); \
    g_icall_trace[g_icall_trace_idx & (ICALL_TRACE_SIZE-1)] = _va; \
    g_icall_trace_idx++; \
    g_icall_count++; \
    /* Skip garbage VAs outside code section + kernel thunk range */ \
    if (!RECOMP_ICALL_IS_CODE(_va)) { \
        recomp_icall_not_code_log(_va); \
        g_esp += 4; eax = 0; break; \
    } \
    recomp_func_t _fn = recomp_lookup_manual(_va); \
    if (!_fn) _fn = recomp_lookup(_va); \
    if (!_fn) _fn = recomp_lookup_kernel(_va); \
    if (_fn) { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_RESOLVED); \
               RECOMP_ABI_CALL(_va, _fn); } \
    else { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_UNRESOLVED); \
           recomp_icall_fail_log(_va); g_esp += 4; eax = 0; } \
} while(0)

/**
 * RECOMP_ICALL_SAFE - Stack-safe indirect call.
 *
 * Restores g_esp to saved_esp (pre-argument value) on lookup failure,
 * preventing stdcall argument leaks on failed vtable calls.
 * Use this when the caller pushes arguments that the callee would
 * normally clean up (stdcall convention).
 */
#define RECOMP_ICALL_SAFE(xbox_va, saved_esp) do { \
    uint32_t _va = (uint32_t)(xbox_va); \
    g_icall_trace[g_icall_trace_idx & (ICALL_TRACE_SIZE-1)] = _va; \
    g_icall_trace_idx++; \
    g_icall_count++; \
    if (!RECOMP_ICALL_IS_CODE(_va)) { \
        recomp_icall_not_code_log(_va); \
        g_esp = (saved_esp); eax = 0; break; \
    } \
    recomp_func_t _fn = recomp_lookup_manual(_va); \
    if (!_fn) _fn = recomp_lookup(_va); \
    if (!_fn) _fn = recomp_lookup_kernel(_va); \
    if (_fn) { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_RESOLVED); \
               RECOMP_ABI_CALL(_va, _fn); } \
    else { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_UNRESOLVED); \
           recomp_icall_fail_log(_va); g_esp = (saved_esp); eax = 0; } \
} while(0)

/* Caller cleanup: a failed call pops only its return address. */
#define RECOMP_ICALL_SAFE_CC(xbox_va, saved_esp) do { \
    (void)(saved_esp); \
    uint32_t _va = (uint32_t)(xbox_va); \
    g_icall_trace[g_icall_trace_idx & (ICALL_TRACE_SIZE-1)] = _va; \
    g_icall_trace_idx++; \
    g_icall_count++; \
    if (!RECOMP_ICALL_IS_CODE(_va)) { \
        recomp_icall_not_code_log(_va); \
        g_esp += 4; eax = 0; break; \
    } \
    recomp_func_t _fn = recomp_lookup_manual(_va); \
    if (!_fn) _fn = recomp_lookup(_va); \
    if (!_fn) _fn = recomp_lookup_kernel(_va); \
    if (_fn) { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_RESOLVED); \
               RECOMP_ABI_CALL(_va, _fn); } \
    else { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_UNRESOLVED); \
           recomp_icall_fail_log(_va); g_esp += 4; eax = 0; } \
} while(0)

/**
 * RECOMP_ICALL_SAFE_AT - RECOMP_ICALL_SAFE that also names the call SITE.
 *
 * `site` is the guest address of the `call` instruction. Under
 * RECOMP_ICALL_FEEDBACK the runtime records which targets each site reaches
 * (icall_sites.dump), which is what lets the lifter guard a site with direct
 * calls on the next generation. Everything else is RECOMP_ICALL_SAFE.
 */
#define RECOMP_ICALL_SAFE_AT(xbox_va, saved_esp, site) do { \
    uint32_t _va = (uint32_t)(xbox_va); \
    g_icall_trace[g_icall_trace_idx & (ICALL_TRACE_SIZE-1)] = _va; \
    g_icall_trace_idx++; \
    g_icall_count++; \
    if (!RECOMP_ICALL_IS_CODE(_va)) { \
        recomp_icall_not_code_log(_va); \
        g_esp = (saved_esp); eax = 0; break; \
    } \
    RECOMP_ICALL_OBSERVE_SITE((site), _va); \
    recomp_func_t _fn = recomp_lookup_manual(_va); \
    if (!_fn) _fn = recomp_lookup(_va); \
    if (!_fn) _fn = recomp_lookup_kernel(_va); \
    if (_fn) { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_RESOLVED); \
               RECOMP_ABI_CALL(_va, _fn); } \
    else { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_UNRESOLVED); \
           recomp_icall_fail_log(_va); g_esp = (saved_esp); eax = 0; } \
} while(0)

/* Caller cleanup: a failed call pops only its return address. */
#define RECOMP_ICALL_SAFE_AT_CC(xbox_va, saved_esp, site) do { \
    (void)(saved_esp); \
    uint32_t _va = (uint32_t)(xbox_va); \
    g_icall_trace[g_icall_trace_idx & (ICALL_TRACE_SIZE-1)] = _va; \
    g_icall_trace_idx++; \
    g_icall_count++; \
    if (!RECOMP_ICALL_IS_CODE(_va)) { \
        recomp_icall_not_code_log(_va); \
        g_esp += 4; eax = 0; break; \
    } \
    RECOMP_ICALL_OBSERVE_SITE((site), _va); \
    recomp_func_t _fn = recomp_lookup_manual(_va); \
    if (!_fn) _fn = recomp_lookup(_va); \
    if (!_fn) _fn = recomp_lookup_kernel(_va); \
    if (_fn) { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_RESOLVED); \
               RECOMP_ABI_CALL(_va, _fn); } \
    else { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_UNRESOLVED); \
           recomp_icall_fail_log(_va); g_esp += 4; eax = 0; } \
} while(0)

/**
 * RECOMP_ITAIL - Indirect tail call (jmp through function pointer).
 *
 * No return address is pushed - reuses the current frame's return addr.
 * Used for tail-call optimization where the original code uses
 * jmp [reg] instead of call [reg].
 */
#define RECOMP_ITAIL(xbox_va) do { \
    uint32_t _va = (uint32_t)(xbox_va); \
    recomp_func_t _fn = recomp_lookup_manual(_va); \
    if (!_fn) _fn = recomp_lookup(_va); \
    if (!_fn) _fn = recomp_lookup_kernel(_va); \
    if (_fn) { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_RESOLVED); \
               RECOMP_ABI_CALL(_va, _fn); } \
    else { RECOMP_ICALL_OBSERVE(_va, RECOMP_ICALL_SEEN_UNRESOLVED); \
           recomp_icall_fail_log(_va); g_esp += 4; g_eax = 0; } \
} while(0)

/* ================================================================
 * Register name aliases for generated code
 *
 * Map x86 volatile register names to global variables.
 * These #defines allow the generated code to use natural register
 * names (eax, ecx, edx, esp) which the preprocessor maps to the
 * corresponding globals (g_eax, g_ecx, g_edx, g_esp).
 *
 * Only active when RECOMP_GENERATED_CODE is defined (in generated
 * .c files) to avoid polluting hand-written code.
 * ================================================================ */

#ifdef RECOMP_GENERATED_CODE
#define eax g_eax
#define ecx g_ecx
#define edx g_edx
#define esp g_esp
#define ebx g_ebx
#define esi g_esi
#define edi g_edi

/* ================================================================
 * MMX register file
 *
 * The Xbox is a Pentium III and every XDK codec leans on MMX: the WMV
 * decoder's IDCT and motion compensation are almost nothing else. Modelled the
 * same way as RecompXmm -- a union of lane views over one 64-bit register --
 * because that is what the instructions are: the same bits read as bytes,
 * words or dwords.
 *
 * mm0..mm7 alias the x87 stack on real hardware. Nothing here does, and
 * nothing needs to: a title that interleaves the two calls emms between, and
 * emms is a no-op for us. Modelling the aliasing would mean giving up the
 * separate x87 model that the FPU work depends on, to reproduce a hazard the
 * hardware exists to let software avoid.
 * ================================================================ */

#ifndef RECOMP_MMX_DEFINED
#define RECOMP_MMX_DEFINED
typedef union RecompMmx {
    int8_t   b[8];
    uint8_t  ub[8];
    int16_t  w[4];
    uint16_t uw[4];
    int32_t  d[2];
    uint32_t ud[2];
    uint64_t q;
} RecompMmx;
#endif

#ifndef RECOMP_REGS_STRUCT
extern RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3;
extern RECOMP_TLS RecompMmx g_mm4, g_mm5, g_mm6, g_mm7;
#endif

static inline RecompMmx MMX_ZERO(void) { RecompMmx r; r.q = 0; return r; }

/* CVTPS2PI follows MXCSR; CVTTPS2PI truncates regardless of its rounding mode.
 * Use SSE scalar conversions to avoid touching the host x87/MMX register file.
 * Non-x86 hosts use their floating-point environment for rounding instead. */
static inline int32_t MMX_CVT_F2I(float v, int truncate)
{
#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
    return truncate ? _mm_cvttss_si32(_mm_set_ss(v))
                    : _mm_cvtss_si32(_mm_set_ss(v));
#else
    double rounded = truncate ? trunc((double)v) : nearbyint((double)v);
    if (!(rounded >= -2147483648.0 && rounded <= 2147483647.0))
        return (int32_t)0x80000000u;       /* integer indefinite */
    return (int32_t)rounded;
#endif
}

static inline RecompMmx MMX_FROM_PS(float lo, float hi, int truncate)
{
    RecompMmx r;
    r.d[0] = MMX_CVT_F2I(lo, truncate);
    r.d[1] = MMX_CVT_F2I(hi, truncate);
    return r;
}

static inline int32_t recomp_sse_d2i(double v, int truncate) {
#if defined(_M_IX86) || defined(_M_X64) || defined(__i386__) || defined(__x86_64__)
    return truncate ? _mm_cvttsd_si32(_mm_set_sd(v))
                    : _mm_cvtsd_si32(_mm_set_sd(v));
#else
    double rounded = truncate ? trunc(v) : nearbyint(v);
    return rounded >= -2147483648.0 && rounded < 2147483648.0
        ? (int32_t)rounded : INT32_MIN;
#endif
}
#if defined(_M_X64) || defined(__x86_64__)
/* cvtps2dq / cvttps2dq: the packed forms give exactly the per-lane
 * results of the scalar cvtss2si / cvttss2si under the same MXCSR,
 * including integer indefinite (0x80000000) for NaN, infinity and
 * out-of-range lanes. tests/xmm_helpers pins the rounding corners
 * (exact halves, the +-2^31 boundary) against the scalar path. */
static inline RecompXmm XMM_CVT_PS2DQ(RecompXmm v, int truncate) {
    __m128 f = RECOMP_XM_A(v);
    __m128i d;
    if (truncate) d = _mm_cvttps_epi32(f);
    else          d = _mm_cvtps_epi32(f);
    return RECOMP_XM_FROMI128(d);
}
#else
static inline RecompXmm XMM_CVT_PS2DQ(RecompXmm v, int truncate) {
    RecompXmm r; int i;
    for (i = 0; i < 4; ++i) r.i[i] = MMX_CVT_F2I(v.f[i], truncate);
    return r;
}
#endif

/** cvtpi2ps: two signed dwords in, two singles out, into the LOW half of the
 * destination -- lanes 2 and 3 keep whatever they held. That detail is the
 * whole instruction: code that builds a float4 from two of these relies on
 * the first one surviving the second. */
#if defined(_M_X64) || defined(__x86_64__)
/* MOVQ carries the two dwords into the low half, cvtdq2ps converts them,
 * and the shuffle lays the pair over the destination's low half with
 * 0xE4 -- lanes 2 and 3 of the destination pass through untouched, the
 * "first one survives the second" contract the comment above spells out.
 * Conversion rounding is the current MXCSR mode, as the scalar cast was. */
static inline RecompXmm XMM_FROM_PI(RecompXmm dst, RecompMmx src)
{
    __m128 lo = _mm_cvtepi32_ps(_mm_cvtsi64_si128(src.q));
    return RECOMP_XM_FROM128(_mm_shuffle_ps(lo, RECOMP_XM_A(dst), 0xE4));
}
#else
static inline RecompXmm XMM_FROM_PI(RecompXmm dst, RecompMmx src)
{
    dst.f[0] = (float)src.d[0];
    dst.f[1] = (float)src.d[1];
    return dst;
}
#endif

static inline RecompMmx MMX_MEM(uint32_t addr) {
    RecompMmx r;
    memcpy(&r, (const void *)XBOX_PTR(addr), 8);
    return r;
}

static inline void MMX_STORE(uint32_t addr, RecompMmx v) {
    memcpy((void *)XBOX_PTR(addr), &v, 8);
}

static inline RecompMmx MMX_FROM32(uint32_t v) {
    RecompMmx r; r.q = 0; r.ud[0] = v; return r;
}

/* -- saturation helpers ---------------------------------------- */
static inline int16_t recomp_sat_i16(int32_t v) {
    return (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
}
static inline int8_t recomp_sat_i8(int32_t v) {
    return (int8_t)(v > 127 ? 127 : (v < -128 ? -128 : v));
}
static inline uint8_t recomp_sat_u8(int32_t v) {
    return (uint8_t)(v > 255 ? 255 : (v < 0 ? 0 : v));
}

static inline uint16_t recomp_sat_u16(int32_t v) {
    return (uint16_t)(v > 65535 ? 65535 : (v < 0 ? 0 : v));
}

/* -- integer arithmetic, lane-wise, wrapping --------------------
 *
 * x86-64: SSE2 is part of the ABI, so every helper below is one
 * intrinsic over the value's 64 bits, carried in and out through
 * MOVQ (_mm_cvtsi64_si128 / _mm_cvtsi128_si64). The same titles run
 * their video decoders (XMV's IDCT and motion compensation are MMX
 * throughout) through these, and a lane-at-a-time loop behind a
 * function call is ten to fifty times the cost of the instruction.
 * The 64-bit semantics are exact: the count of a variable shift is
 * the whole register and saturates at the lane width, which is what
 * PSRLW and friends already do. PSHUFW, PINSRW and PEXTRW stay
 * scalar: MSVC demands compile-time immediates for their intrinsics,
 * and the lifter does not guarantee one. */
#if defined(_M_X64) || defined(__x86_64__)

static inline RecompMmx RECOMP_MM_FROM128(__m128i x) {
    RecompMmx r; r.q = _mm_cvtsi128_si64(x); return r;
}
#define RECOMP_MM_A(a) (_mm_cvtsi64_si128((a).q))
#define RECOMP_MM_B(b) (_mm_cvtsi64_si128((b).q))

#define RECOMP_MMX_INTRIN2(NAME, INTRIN)                                \
    static inline RecompMmx NAME(RecompMmx a, RecompMmx b) {            \
        return RECOMP_MM_FROM128(INTRIN(RECOMP_MM_A(a), RECOMP_MM_B(b))); \
    }

RECOMP_MMX_INTRIN2(MMX_PADDB, _mm_add_epi8)
RECOMP_MMX_INTRIN2(MMX_PADDW, _mm_add_epi16)
RECOMP_MMX_INTRIN2(MMX_PADDD, _mm_add_epi32)
RECOMP_MMX_INTRIN2(MMX_PSUBB, _mm_sub_epi8)
RECOMP_MMX_INTRIN2(MMX_PSUBW, _mm_sub_epi16)
RECOMP_MMX_INTRIN2(MMX_PSUBD, _mm_sub_epi32)
RECOMP_MMX_INTRIN2(MMX_PADDSB, _mm_adds_epi8)
RECOMP_MMX_INTRIN2(MMX_PADDSW, _mm_adds_epi16)
RECOMP_MMX_INTRIN2(MMX_PSUBSB, _mm_subs_epi8)
RECOMP_MMX_INTRIN2(MMX_PSUBSW, _mm_subs_epi16)
RECOMP_MMX_INTRIN2(MMX_PADDUSB, _mm_adds_epu8)
RECOMP_MMX_INTRIN2(MMX_PADDUSW, _mm_adds_epu16)
RECOMP_MMX_INTRIN2(MMX_PSUBUSB, _mm_subs_epu8)
RECOMP_MMX_INTRIN2(MMX_PSUBUSW, _mm_subs_epu16)
RECOMP_MMX_INTRIN2(MMX_PMULLW, _mm_mullo_epi16)
RECOMP_MMX_INTRIN2(MMX_PMULHW, _mm_mulhi_epi16)
RECOMP_MMX_INTRIN2(MMX_PAVGB, _mm_avg_epu8)
RECOMP_MMX_INTRIN2(MMX_PAVGW, _mm_avg_epu16)
RECOMP_MMX_INTRIN2(MMX_PMINSW, _mm_min_epi16)
RECOMP_MMX_INTRIN2(MMX_PMAXSW, _mm_max_epi16)
RECOMP_MMX_INTRIN2(MMX_PCMPEQB, _mm_cmpeq_epi8)
RECOMP_MMX_INTRIN2(MMX_PCMPEQW, _mm_cmpeq_epi16)
RECOMP_MMX_INTRIN2(MMX_PCMPEQD, _mm_cmpeq_epi32)
RECOMP_MMX_INTRIN2(MMX_PCMPGTB, _mm_cmpgt_epi8)
RECOMP_MMX_INTRIN2(MMX_PCMPGTW, _mm_cmpgt_epi16)
RECOMP_MMX_INTRIN2(MMX_PCMPGTD, _mm_cmpgt_epi32)
RECOMP_MMX_INTRIN2(MMX_PMADDWD, _mm_madd_epi16)
RECOMP_MMX_INTRIN2(MMX_PAND, _mm_and_si128)
RECOMP_MMX_INTRIN2(MMX_PANDN, _mm_andnot_si128)   /* dst = ~a & b, as the instruction reads */
RECOMP_MMX_INTRIN2(MMX_POR, _mm_or_si128)
RECOMP_MMX_INTRIN2(MMX_PXOR, _mm_xor_si128)

/* The variable-count shifts take the whole 64-bit count; the hardware
 * itself saturates it at the lane width (count >= 16 reads as 16), which
 * is the same "zero lanes / sign fill" the scalar version clamps to. */
static inline RecompMmx MMX_PSLLW(RecompMmx a, uint64_t cnt) {
    return RECOMP_MM_FROM128(_mm_sll_epi16(RECOMP_MM_A(a),
                                           _mm_cvtsi64_si128(cnt)));
}
static inline RecompMmx MMX_PSRLW(RecompMmx a, uint64_t cnt) {
    return RECOMP_MM_FROM128(_mm_srl_epi16(RECOMP_MM_A(a),
                                           _mm_cvtsi64_si128(cnt)));
}
static inline RecompMmx MMX_PSLLD(RecompMmx a, uint64_t cnt) {
    return RECOMP_MM_FROM128(_mm_sll_epi32(RECOMP_MM_A(a),
                                           _mm_cvtsi64_si128(cnt)));
}
static inline RecompMmx MMX_PSRLD(RecompMmx a, uint64_t cnt) {
    return RECOMP_MM_FROM128(_mm_srl_epi32(RECOMP_MM_A(a),
                                           _mm_cvtsi64_si128(cnt)));
}
static inline RecompMmx MMX_PSLLQ(RecompMmx a, uint64_t cnt) {
    return RECOMP_MM_FROM128(_mm_sll_epi64(RECOMP_MM_A(a),
                                           _mm_cvtsi64_si128(cnt)));
}
static inline RecompMmx MMX_PSRLQ(RecompMmx a, uint64_t cnt) {
    return RECOMP_MM_FROM128(_mm_srl_epi64(RECOMP_MM_A(a),
                                           _mm_cvtsi64_si128(cnt)));
}
static inline RecompMmx MMX_PSRAW(RecompMmx a, uint64_t cnt) {
    return RECOMP_MM_FROM128(_mm_sra_epi16(RECOMP_MM_A(a),
                                           _mm_cvtsi64_si128(cnt)));
}
static inline RecompMmx MMX_PSRAD(RecompMmx a, uint64_t cnt) {
    return RECOMP_MM_FROM128(_mm_sra_epi32(RECOMP_MM_A(a),
                                           _mm_cvtsi64_si128(cnt)));
}

/* The high unpacks take the upper half of each 64-bit operand, which is
 * the lower unpack of each operand shifted down four bytes. The pack
 * instructions fill a whole 128 bits from two operands; the MMX form's
 * result is their low half. */
static inline RecompMmx MMX_PUNPCKLBW(RecompMmx a, RecompMmx b) {
    return RECOMP_MM_FROM128(_mm_unpacklo_epi8(RECOMP_MM_A(a), RECOMP_MM_B(b)));
}
static inline RecompMmx MMX_PUNPCKHBW(RecompMmx a, RecompMmx b) {
    return RECOMP_MM_FROM128(_mm_unpacklo_epi8(
        _mm_srli_si128(RECOMP_MM_A(a), 4), _mm_srli_si128(RECOMP_MM_B(b), 4)));
}
static inline RecompMmx MMX_PUNPCKLWD(RecompMmx a, RecompMmx b) {
    return RECOMP_MM_FROM128(_mm_unpacklo_epi16(RECOMP_MM_A(a), RECOMP_MM_B(b)));
}
static inline RecompMmx MMX_PUNPCKHWD(RecompMmx a, RecompMmx b) {
    return RECOMP_MM_FROM128(_mm_unpacklo_epi16(
        _mm_srli_si128(RECOMP_MM_A(a), 4), _mm_srli_si128(RECOMP_MM_B(b), 4)));
}
static inline RecompMmx MMX_PUNPCKLDQ(RecompMmx a, RecompMmx b) {
    return RECOMP_MM_FROM128(_mm_unpacklo_epi32(RECOMP_MM_A(a), RECOMP_MM_B(b)));
}
static inline RecompMmx MMX_PUNPCKHDQ(RecompMmx a, RecompMmx b) {
    return RECOMP_MM_FROM128(_mm_unpacklo_epi32(
        _mm_srli_si128(RECOMP_MM_A(a), 4), _mm_srli_si128(RECOMP_MM_B(b), 4)));
}
/* The pack instructions are the one place the 64-bit and 128-bit forms
 * differ in shape: the MMX form's result is [sat(a) low dword, sat(b) high
 * dword], while the XMM form lays a's sat over the low half and b's over
 * the high half of 128 bits. Packing each operand against itself and
 * taking a's low dword next to b's brings the XMM result back to the MMX
 * layout. */
static inline RecompMmx MMX_PACKSSWB(RecompMmx a, RecompMmx b) {
    __m128i pa = _mm_packs_epi16(RECOMP_MM_A(a), RECOMP_MM_A(a));
    __m128i pb = _mm_packs_epi16(RECOMP_MM_B(b), RECOMP_MM_B(b));
    return RECOMP_MM_FROM128(_mm_unpacklo_epi32(pa, pb));
}
static inline RecompMmx MMX_PACKUSWB(RecompMmx a, RecompMmx b) {
    __m128i pa = _mm_packus_epi16(RECOMP_MM_A(a), RECOMP_MM_A(a));
    __m128i pb = _mm_packus_epi16(RECOMP_MM_B(b), RECOMP_MM_B(b));
    return RECOMP_MM_FROM128(_mm_unpacklo_epi32(pa, pb));
}
static inline RecompMmx MMX_PACKSSDW(RecompMmx a, RecompMmx b) {
    __m128i pa = _mm_packs_epi32(RECOMP_MM_A(a), RECOMP_MM_A(a));
    __m128i pb = _mm_packs_epi32(RECOMP_MM_B(b), RECOMP_MM_B(b));
    return RECOMP_MM_FROM128(_mm_unpacklo_epi32(pa, pb));
}

/* MOVEMASK over the zero-extended value leaves bits 8-15 clear, and SAD
 * over it leaves the high half's partial sum zero: both read as the MMX
 * form's 64-bit result without extra work. */
static inline uint32_t MMX_PMOVMSKB(RecompMmx a) {
    return (uint32_t)_mm_movemask_epi8(RECOMP_MM_A(a));
}
static inline RecompMmx MMX_PSADBW(RecompMmx a, RecompMmx b) {
    return RECOMP_MM_FROM128(_mm_sad_epu8(RECOMP_MM_A(a), RECOMP_MM_B(b)));
}

/* Lane selectors MSVC refuses to take from a variable: scalar, and rare
 * enough in a video decoder that it does not matter. */
static inline RecompMmx MMX_PSHUFW(RecompMmx a, uint32_t imm) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) r.uw[i] = a.uw[(imm >> (i * 2)) & 3];
    return r;
}
static inline RecompMmx MMX_PINSRW(RecompMmx a, uint32_t v, uint32_t imm) {
    RecompMmx r = a; r.uw[imm & 3] = (uint16_t)v; return r;
}
static inline uint32_t MMX_PEXTRW(RecompMmx a, uint32_t imm) {
    return (uint32_t)a.uw[imm & 3];
}

#else /* x86-64 MMX intrinsics */

/* -- integer arithmetic, lane-wise, wrapping -------------------- */
#define RECOMP_MMX_BINOP(NAME, LANES, FIELD, EXPR)                      \
    static inline RecompMmx NAME(RecompMmx a, RecompMmx b) {            \
        RecompMmx r; int i;                                             \
        for (i = 0; i < (LANES); i++) { (void)b; r.FIELD[i] = (EXPR); } \
        return r;                                                       \
    }

RECOMP_MMX_BINOP(MMX_PADDB, 8, b, (int8_t)((uint8_t)a.b[i] + (uint8_t)b.b[i]))
RECOMP_MMX_BINOP(MMX_PADDW, 4, w, (int16_t)((uint16_t)a.w[i] + (uint16_t)b.w[i]))
RECOMP_MMX_BINOP(MMX_PADDD, 2, d, (int32_t)((uint32_t)a.d[i] + (uint32_t)b.d[i]))
RECOMP_MMX_BINOP(MMX_PSUBB, 8, b, (int8_t)((uint8_t)a.b[i] - (uint8_t)b.b[i]))
RECOMP_MMX_BINOP(MMX_PSUBW, 4, w, (int16_t)((uint16_t)a.w[i] - (uint16_t)b.w[i]))
RECOMP_MMX_BINOP(MMX_PSUBD, 2, d, (int32_t)((uint32_t)a.d[i] - (uint32_t)b.d[i]))
RECOMP_MMX_BINOP(MMX_PADDSB, 8, b, recomp_sat_i8((int32_t)a.b[i] + b.b[i]))
RECOMP_MMX_BINOP(MMX_PADDSW, 4, w, recomp_sat_i16((int32_t)a.w[i] + b.w[i]))
RECOMP_MMX_BINOP(MMX_PSUBSB, 8, b, recomp_sat_i8((int32_t)a.b[i] - b.b[i]))
RECOMP_MMX_BINOP(MMX_PSUBSW, 4, w, recomp_sat_i16((int32_t)a.w[i] - b.w[i]))
RECOMP_MMX_BINOP(MMX_PADDUSB, 8, ub,
                 recomp_sat_u8((int32_t)a.ub[i] + b.ub[i]))
RECOMP_MMX_BINOP(MMX_PSUBUSB, 8, ub,
                 recomp_sat_u8((int32_t)a.ub[i] - b.ub[i]))
RECOMP_MMX_BINOP(MMX_PADDUSW, 4, uw,
                 recomp_sat_u16((int32_t)a.uw[i] + b.uw[i]))
RECOMP_MMX_BINOP(MMX_PSUBUSW, 4, uw,
                 recomp_sat_u16((int32_t)a.uw[i] - b.uw[i]))
RECOMP_MMX_BINOP(MMX_PMULLW, 4, w, (int16_t)((int32_t)a.w[i] * b.w[i]))
RECOMP_MMX_BINOP(MMX_PMULHW, 4, w, (int16_t)(((int32_t)a.w[i] * b.w[i]) >> 16))
RECOMP_MMX_BINOP(MMX_PAVGB, 8, ub, (uint8_t)(((int32_t)a.ub[i] + b.ub[i] + 1) >> 1))
RECOMP_MMX_BINOP(MMX_PAVGW, 4, uw, (uint16_t)(((int32_t)a.uw[i] + b.uw[i] + 1) >> 1))
RECOMP_MMX_BINOP(MMX_PMINSW, 4, w, (a.w[i] < b.w[i] ? a.w[i] : b.w[i]))
RECOMP_MMX_BINOP(MMX_PMAXSW, 4, w, (a.w[i] > b.w[i] ? a.w[i] : b.w[i]))
RECOMP_MMX_BINOP(MMX_PCMPEQB, 8, b, (int8_t)(a.b[i] == b.b[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPEQW, 4, w, (int16_t)(a.w[i] == b.w[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPEQD, 2, d, (int32_t)(a.d[i] == b.d[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPGTB, 8, b, (int8_t)(a.b[i] > b.b[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPGTW, 4, w, (int16_t)(a.w[i] > b.w[i] ? -1 : 0))
RECOMP_MMX_BINOP(MMX_PCMPGTD, 2, d, (int32_t)(a.d[i] > b.d[i] ? -1 : 0))

/* pmaddwd: multiply signed words, add adjacent pairs into dwords. */
static inline RecompMmx MMX_PMADDWD(RecompMmx a, RecompMmx b) {
    RecompMmx r;
    r.ud[0] = (uint32_t)((int64_t)a.w[0] * b.w[0] + (int64_t)a.w[1] * b.w[1]);
    r.ud[1] = (uint32_t)((int64_t)a.w[2] * b.w[2] + (int64_t)a.w[3] * b.w[3]);
    return r;
}

/* -- bitwise ---------------------------------------------------- */
static inline RecompMmx MMX_PAND(RecompMmx a, RecompMmx b)  { RecompMmx r; r.q = a.q & b.q; return r; }
static inline RecompMmx MMX_PANDN(RecompMmx a, RecompMmx b) { RecompMmx r; r.q = ~a.q & b.q; return r; }
static inline RecompMmx MMX_POR(RecompMmx a, RecompMmx b)   { RecompMmx r; r.q = a.q | b.q; return r; }
static inline RecompMmx MMX_PXOR(RecompMmx a, RecompMmx b)  { RecompMmx r; r.q = a.q ^ b.q; return r; }

/* -- shifts -----------------------------------------------------
 * A count at or past the lane width gives zero for the logical shifts and a
 * full sign fill for the arithmetic ones. The count is the whole 64-bit
 * register, not one lane, and it is unsigned -- a negative-looking count is a
 * huge one, which saturates the same way.
 */
#define RECOMP_MMX_SHIFT(NAME, LANES, FIELD, WIDTH, OP)                 \
    static inline RecompMmx NAME(RecompMmx a, uint64_t cnt) {           \
        RecompMmx r; int i;                                             \
        for (i = 0; i < (LANES); i++)                                   \
            r.FIELD[i] = (cnt >= (WIDTH)) ? 0 : (OP);                   \
        return r;                                                       \
    }
RECOMP_MMX_SHIFT(MMX_PSLLW, 4, uw, 16, (uint16_t)(a.uw[i] << cnt))
RECOMP_MMX_SHIFT(MMX_PSRLW, 4, uw, 16, (uint16_t)(a.uw[i] >> cnt))
RECOMP_MMX_SHIFT(MMX_PSLLD, 2, ud, 32, (uint32_t)(a.ud[i] << cnt))
RECOMP_MMX_SHIFT(MMX_PSRLD, 2, ud, 32, (uint32_t)(a.ud[i] >> cnt))

static inline RecompMmx MMX_PSLLQ(RecompMmx a, uint64_t cnt) {
    RecompMmx r; r.q = (cnt >= 64) ? 0 : (a.q << cnt); return r;
}
static inline RecompMmx MMX_PSRLQ(RecompMmx a, uint64_t cnt) {
    RecompMmx r; r.q = (cnt >= 64) ? 0 : (a.q >> cnt); return r;
}
static inline RecompMmx MMX_PSRAW(RecompMmx a, uint64_t cnt) {
    RecompMmx r; int i; uint64_t c = (cnt >= 16) ? 15 : cnt;
    for (i = 0; i < 4; i++) r.w[i] = (int16_t)(a.w[i] >> c);
    return r;
}
static inline RecompMmx MMX_PSRAD(RecompMmx a, uint64_t cnt) {
    RecompMmx r; int i; uint64_t c = (cnt >= 32) ? 31 : cnt;
    for (i = 0; i < 2; i++) r.d[i] = (int32_t)(a.d[i] >> c);
    return r;
}

/* -- unpack / pack ---------------------------------------------- */
static inline RecompMmx MMX_PUNPCKLBW(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) { r.ub[i*2] = a.ub[i]; r.ub[i*2+1] = b.ub[i]; }
    return r;
}
static inline RecompMmx MMX_PUNPCKHBW(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) { r.ub[i*2] = a.ub[i+4]; r.ub[i*2+1] = b.ub[i+4]; }
    return r;
}
static inline RecompMmx MMX_PUNPCKLWD(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 2; i++) { r.uw[i*2] = a.uw[i]; r.uw[i*2+1] = b.uw[i]; }
    return r;
}
static inline RecompMmx MMX_PUNPCKHWD(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 2; i++) { r.uw[i*2] = a.uw[i+2]; r.uw[i*2+1] = b.uw[i+2]; }
    return r;
}
static inline RecompMmx MMX_PUNPCKLDQ(RecompMmx a, RecompMmx b) {
    RecompMmx r; r.ud[0] = a.ud[0]; r.ud[1] = b.ud[0]; return r;
}
static inline RecompMmx MMX_PUNPCKHDQ(RecompMmx a, RecompMmx b) {
    RecompMmx r; r.ud[0] = a.ud[1]; r.ud[1] = b.ud[1]; return r;
}
static inline RecompMmx MMX_PACKSSWB(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) r.b[i]     = recomp_sat_i8(a.w[i]);
    for (i = 0; i < 4; i++) r.b[i + 4] = recomp_sat_i8(b.w[i]);
    return r;
}
static inline RecompMmx MMX_PACKUSWB(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) r.ub[i]     = recomp_sat_u8(a.w[i]);
    for (i = 0; i < 4; i++) r.ub[i + 4] = recomp_sat_u8(b.w[i]);
    return r;
}
static inline RecompMmx MMX_PACKSSDW(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i;
    for (i = 0; i < 2; i++) r.w[i]     = recomp_sat_i16(a.d[i]);
    for (i = 0; i < 2; i++) r.w[i + 2] = recomp_sat_i16(b.d[i]);
    return r;
}

/* -- word insert / extract / shuffle ----------------------------- */
static inline RecompMmx MMX_PSHUFW(RecompMmx a, uint32_t imm) {
    RecompMmx r; int i;
    for (i = 0; i < 4; i++) r.uw[i] = a.uw[(imm >> (i * 2)) & 3];
    return r;
}
static inline RecompMmx MMX_PINSRW(RecompMmx a, uint32_t v, uint32_t imm) {
    RecompMmx r = a; r.uw[imm & 3] = (uint16_t)v; return r;
}
static inline uint32_t MMX_PEXTRW(RecompMmx a, uint32_t imm) {
    return (uint32_t)a.uw[imm & 3];
}
static inline uint32_t MMX_PMOVMSKB(RecompMmx a) {
    uint32_t m = 0; int i;
    for (i = 0; i < 8; i++) if (a.ub[i] & 0x80) m |= (1u << i);
    return m;
}
static inline RecompMmx MMX_PSADBW(RecompMmx a, RecompMmx b) {
    RecompMmx r; int i; uint32_t s = 0;
    for (i = 0; i < 8; i++)
        s += (uint32_t)(a.ub[i] > b.ub[i] ? a.ub[i] - b.ub[i] : b.ub[i] - a.ub[i]);
    r.q = 0; r.uw[0] = (uint16_t)s;
    return r;
}

#endif /* x86-64 MMX intrinsics */

#define xmm0 g_xmm0
#define xmm1 g_xmm1
#define xmm2 g_xmm2
#define xmm3 g_xmm3
#define xmm4 g_xmm4
#define xmm5 g_xmm5
#define xmm6 g_xmm6
#define xmm7 g_xmm7
#define mm0 g_mm0
#define mm1 g_mm1
#define mm2 g_mm2
#define mm3 g_mm3
#define mm4 g_mm4
#define mm5 g_mm5
#define mm6 g_mm6
#define mm7 g_mm7
/* ebp is NOT global - it's local in each function.
 * For __SEH_prolog/epilog, use g_seh_ebp to bridge. */
#endif

/* ================================================================
 * Forward declarations for translated functions
 *
 * These are generated by the recompiler and included per-file.
 * The recomp_funcs.h header (generated) declares all translated
 * function prototypes.
 * ================================================================ */

/* An instruction the lifter has no translation for.
 *
 * The lifter used to emit a bare "TODO: mnemonic" C comment at such a site,
 * and a comment is a no-op: the instruction vanished, the guest carried
 * on, and nothing at runtime could say the site had been reached. Wreckless
 * died inside RtlAllocateHeap because `bsf` was a comment; Half-Life 2 painted
 * its intro red because `cvtpi2ps` was. Each was found by working backwards
 * from a subsystem failure that had nothing to do with the cause.
 *
 * Now the site calls this, with the instruction text and its guest address.
 * The instruction is STILL a no-op -- this changes no behaviour -- but the run
 * says which untranslated sites it reached, how often, and with what register
 * state, and with RECOMP_UNIMPL_TRAP=1 it stops at the first one. The lifter
 * keeps the comment beside the call so `grep TODO:` over a gen tree still
 * enumerates every site whether or not it is ever reached. */
void recomp_unimpl(const char *text, uint32_t va);
#define RECOMP_UNIMPL(_text, _va) recomp_unimpl((_text), (_va))

#endif /* RECOMP_TYPES_H */
