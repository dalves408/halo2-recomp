/**
 * Manual function overrides and ICALL diagnostics
 *
 * This file provides:
 *   - recomp_lookup_manual()  : intercept specific Xbox VAs with hand-written code
 *   - recomp_icall_fail_log() : log when an indirect call target can't be resolved
 *   - ICALL trace ring buffer  : globals used by the RECOMP_ICALL macro
 *
 * The recomp pipeline generates an auto-dispatch table (recomp_lookup) that
 * resolves most function addresses. recomp_lookup_manual() is called FIRST,
 * giving you a chance to override any function with a custom implementation.
 *
 * Common reasons to add manual overrides:
 *   - Trace a function to understand call flow (wrap the generated version)
 *   - Fix a function the lifter translated incorrectly
 *   - Stub out a function that crashes (return early, set eax to a safe value)
 *   - Redirect a function to a native implementation (e.g., skip CRT init)
 *   - Intercept D3D/audio calls for custom rendering or sound
 */

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>   /* ptrdiff_t */
#include "h2_account.h"

/* ── ICALL trace ring buffer ───────────────────────────────── */

/*
 * These globals are written by the RECOMP_ICALL macro (defined in
 * recomp_types.h) every time an indirect call is dispatched. When a
 * crash occurs, the VEH handler or recomp_icall_fail_log() can dump
 * the last 16 call targets to help you trace what happened.
 *
 * The runtime owns them: xbox_kernel defines all three in
 * src/kernel/xbox_memory_layout.c, and recomp_types.h declares them extern.
 * Declare, do not define -- a definition here as well is a duplicate symbol,
 * and a project copied from this template failed to link on all three:
 *
 *   xbox_memory_layout.obj : error LNK2005: g_icall_count already defined
 *                            in recomp_manual.obj
 */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

typedef void (*recomp_func_t)(void);

/* ── Register state (defined in xbox_memory_layout.c) ──────── */

#ifndef RECOMP_REGS_STRUCT
extern uint32_t g_eax;
#endif
extern ptrdiff_t g_xbox_mem_offset;

/* ── Manual function overrides ─────────────────────────────── */

/*
 * Return a function pointer to override the given Xbox VA, or NULL
 * to fall through to the auto-generated dispatch table.
 *
 * This is called on every indirect call (RECOMP_ICALL) and every
 * direct call through the dispatch table, so keep it fast. A chain
 * of if-statements on uint32_t compiles to a simple comparison
 * sequence; for large override tables, consider a sorted array
 * with binary search.
 *
 * Examples of common override patterns:
 *
 *   // Trace wrapper: log entry/exit around the generated function
 *   extern void sub_00012345(void);
 *   static void traced_sub_00012345(void) {
 *       fprintf(stderr, "[TRACE] sub_00012345 entered, eax=0x%08X\n", g_eax);
 *       sub_00012345();
 *       fprintf(stderr, "[TRACE] sub_00012345 returned, eax=0x%08X\n", g_eax);
 *   }
 *
 *   // Stub: skip a function entirely (return 0 in eax)
 *   static void stub_00067890(void) {
 *       g_eax = 0;
 *   }
 *
 *   // Fix: replace a broken lifted function with correct C
 *   static void fixed_sub_000ABCDE(void) {
 *       // Read arguments from stack/registers per calling convention
 *       uint32_t arg1 = g_ecx;
 *       uint32_t arg2 = MEM32(g_esp + 4);
 *       // ... correct implementation ...
 *       g_eax = result;
 *   }
 */

/* ── CRT hyperbolic functions (sinh/cosh/tanh) ───────────────────────────
 *
 * The XDK CRT computes sinh, cosh and tanh through its x87 dispatcher
 * (0x0037340A / 0x003735DD): 0x00327D64 classifies st(0) with fxam and
 * [TU 1.5 build: classifier 0x00331E64, tables 0x0047338A/AA/CA, handlers
 * 0x0037D370 / 0x0037D3C2 / 0x0037D389, DSOUND caller 0x00384112; verified
 * by tu15 analysis/verify_tu_addrs.py. Addresses below are the 1.0 originals.]
 * jumps through the function's table (sinh 0x00466E2A, cosh 0x00466E4A,
 * tanh 0x00466E6A) to a per-class handler. The handlers for a finite
 * non-zero argument -- 0x003732D0, 0x00373322, 0x003732E9 -- are only
 * reachable through that indirect jmp, so the disassembler never made
 * functions of them, and each call logged "[ICALL] Failed to resolve VA
 * 0x003732D0" and returned the argument unchanged (sinh(x) = x).
 *
 * The one caller in the title is DirectSound (0x0037A06C, in its biquad
 * coefficient setup at 0x0037A032: alpha = sin(w0) * sinh(ln2/2 * BW * w0 /
 * sin(w0)), the RBJ band-pass/peaking form), so every voice filter it
 * programmed had the wrong bandwidth.
 *
 * The handlers are fragments of the dispatcher's frame, not functions; what
 * they do is replace st(0) with the result and return to the dispatcher (the
 * classifier was called from it, so a return address is on the guest stack).
 * Error classification is left at the value the classifier set (no error),
 * as for a finite result. */
#include <math.h>
#if defined(_MSC_VER)
#  define MANUAL_TLS __declspec(thread)
#else
#  define MANUAL_TLS __thread
#endif
#ifndef RECOMP_REGS_STRUCT
extern MANUAL_TLS double g_fp_stack[8];
extern MANUAL_TLS int g_fp_top;
extern MANUAL_TLS uint32_t g_esp;
#endif

static void crt_x87_sinh(void) { g_fp_stack[g_fp_top & 7] = sinh(g_fp_stack[g_fp_top & 7]); g_esp += 4; }
static void crt_x87_cosh(void) { g_fp_stack[g_fp_top & 7] = cosh(g_fp_stack[g_fp_top & 7]); g_esp += 4; }
static void crt_x87_tanh(void) { g_fp_stack[g_fp_top & 7] = tanh(g_fp_stack[g_fp_top & 7]); g_esp += 4; }

/* The same kind of fragment in the two-argument dispatcher (2026-12-28): fmod (0x0037DC00, table 0x0048C8CC) sends
 * the case of a zero first argument to 0x00331F68, fstp st(0); fstp st(0); fldz; ret -- both arguments popped, 0
 * returned. Not a function either, so the Windows build under Proton logged "[ICALL] Failed to resolve VA
 * 0x00331F68" about 90 times a second in a match, and each time left both arguments on the x87 stack where the
 * result should have been (the Linux build never reached it). The first few calls are logged with their arguments
 * and the guest stack above the return address, to find what calls fmod with 0 there. */
extern ptrdiff_t g_xbox_mem_offset;
static void crt_x87_pop2_zero(void)
{
    static int logged;
    if (logged < 5) {
        const uint32_t *sp = (const uint32_t *)((uintptr_t)g_esp + g_xbox_mem_offset);
        logged++;
        fprintf(stderr, "[CRT] fmod(0, y) case: st0 %.9g st1 %.9g; stack %08X %08X %08X %08X %08X %08X%s\n",
                g_fp_stack[g_fp_top & 7], g_fp_stack[(g_fp_top + 1) & 7], sp[0], sp[1], sp[2], sp[3], sp[4], sp[5],
                logged == 5 ? " (no more of these)" : "");
    }
    g_fp_top = (g_fp_top + 2) & 7;                  /* fstp st(0) twice */
    g_fp_top = (g_fp_top + 7) & 7;                  /* fldz */
    g_fp_stack[g_fp_top] = 0.0;
    g_esp += 4;                                     /* ret */
}

/* Case blocks of the switch in sub_0005B0B0 that have no function of their
 * own (src/h2_switch_cases.c). */
extern void h2_case_0005B0DD(void);
extern void h2_case_0005B115(void);
extern void h2_case_0005B182(void);

recomp_func_t recomp_lookup_manual(uint32_t xbox_va)
{
    if (xbox_va == 0x0005B0DDu) return h2_case_0005B0DD;   /* switch at 0x5B0D6, state 3 */
    if (xbox_va == 0x0005B115u) return h2_case_0005B115;   /* state 8 */
    if (xbox_va == 0x0005B182u) return h2_case_0005B182;   /* state 10 */
    if (xbox_va == 0x0037D370u) return crt_x87_sinh; /* TU 1.5 (1.0: 0x003732D0) */
    if (xbox_va == 0x0037D3C2u) return crt_x87_cosh; /* TU 1.5 (1.0: 0x00373322) */
    if (xbox_va == 0x0037D389u) return crt_x87_tanh; /* TU 1.5 (1.0: 0x003732E9) */
    if (xbox_va == 0x00331F68u) return crt_x87_pop2_zero; /* fmod's zero first argument */
    if (xbox_va >= 0xFE000000u) {   /* account recovery (H2_ACCT): thread routine, step tick */
        recomp_func_t f = h2_account_kernel_override(xbox_va);
        if (f) return f;
    }
    /*
     * TODO: Add your overrides here. Examples:
     *
     * if (xbox_va == 0x00012345) return traced_sub_00012345;
     * if (xbox_va == 0x00067890) return stub_00067890;
     * if (xbox_va == 0x000ABCDE) return fixed_sub_000ABCDE;
     */

    (void)xbox_va;
    return (recomp_func_t)0;
}

/* ── ICALL failure logging ─────────────────────────────────── */

/*
 * Called when RECOMP_ICALL cannot resolve a target address.
 * This usually means one of:
 *   - A vtable dispatch to an address not in the dispatch table
 *   - A function pointer loaded from uninitialized or corrupt memory
 *   - A kernel thunk address that the bridge doesn't handle
 *
 * During early bring-up you will see many of these. Most are harmless
 * (the ICALL macro pops the dummy return address and continues).
 * Focus on the ones that cause crashes or incorrect behavior.
 */
void recomp_icall_fail_log(uint32_t va)
{
    fprintf(stderr, "[ICALL] Failed to resolve VA 0x%08X (total calls: %llu)\n",
            va, (unsigned long long)g_icall_count);

    /* Dump last 16 call targets from the ring buffer */
    fprintf(stderr, "  Recent ICALL targets:\n");
    for (int i = 0; i < 16; i++) {
        int idx = (g_icall_trace_idx - 16 + i) & 15;
        if (g_icall_trace[idx])
            fprintf(stderr, "    [%2d] 0x%08X\n", i, g_icall_trace[idx]);
    }
    fflush(stderr);
}

/* An indirect call whose target is not code: a null or wild function pointer.
 *
 * Skipping these is right -- calling a data address is worse -- but skipping
 * them *silently* is not. They almost always arrive inside a loop, so the
 * symptom is a hang with no output rather than a diagnosable null vtable call.
 *
 * Rate-limited per address: a spin can produce millions of these, and the
 * useful information is which addresses occur, not how often.
 */
void recomp_icall_not_code_log(uint32_t va)
{
    enum { SLOTS = 16 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    int i;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
    }
    hits[i]++;
    /* Report at 1, 10, 100, 1000 ... rather than once. A single line says a
     * wild pointer was skipped; the progression says it is being skipped in a
     * loop, which is the difference between a curiosity and the reason the
     * title is hung. */
    {
        uint64_t n = hits[i];
        while (n >= 10 && n % 10 == 0)
            n /= 10;
        if (n != 1)
            return;
    }
    fprintf(stderr, "[ICALL] target 0x%08X is not code -- skipped %llu time(s) "
                    "(null or wild function pointer, at call #%llu, return 0x%08X)\n",
            va, (unsigned long long)hits[i],
            (unsigned long long)g_icall_count,
            *(volatile uint32_t *)((uintptr_t)g_esp + g_xbox_mem_offset));
    if (hits[i] == 1) {
        uint32_t k, idx = g_icall_trace_idx;
        fprintf(stderr, "[ICALL]   recent targets:");
        for (k = 16; k > 0; k--) fprintf(stderr, " %08X", g_icall_trace[(idx - k) & 15]);
        fprintf(stderr, "\n[ICALL]   stack:");
        for (k = 0; k < 48; k++) {
            uint32_t v = *(volatile uint32_t *)((uintptr_t)(g_esp + 4 * k) + g_xbox_mem_offset);
            if (v >= 0x00012000u && v < 0x00580000u) fprintf(stderr, " +%X:%08X", 4 * k, v);
        }
        fprintf(stderr, "\n");
    }
    fflush(stderr);
}

/* ── Untranslated instructions ───────────────────────────────────────────
 *
 * The lifter emits RECOMP_UNIMPL(text, va) at every instruction it has no
 * translation for, in place of the bare comment it used to leave. The
 * instruction is still a no-op; this only stops the omission being silent.
 * RECOMP_UNIMPL_TRAP=1 aborts at the first hit, at the guest address of the
 * cause rather than wherever the damage surfaces. */
#include <stdlib.h>

void recomp_unimpl(const char *text, uint32_t va)
{
    static int printed;
    const char *trap = getenv("RECOMP_UNIMPL_TRAP");
    int stop = trap && *trap && *trap != '0';

    if (printed < 50 || stop) {
        printed++;
        fprintf(stderr,
                "[UNIMPL] untranslated instruction REACHED: `%s` at 0x%08X"
                " (a no-op; set RECOMP_UNIMPL_TRAP=1 to stop here)\n",
                text, va);
        fflush(stderr);
    }
    if (stop) abort();
}
