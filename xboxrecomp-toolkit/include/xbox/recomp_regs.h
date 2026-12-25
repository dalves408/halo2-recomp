/*
 * Every guest register of a thread in one thread-local structure.
 *
 * Android loads the game as a shared library, where each thread-local variable costs a call into the system's
 * loader to find it. With one variable a register, a recompiled function made that call for every register it
 * touched (about 17% of the game thread on a Helio G99). One structure needs one call a function.
 *
 * A build turns this on by including this header before everything else (-include, see android/CMakeLists.txt);
 * the other builds keep the separate variables. It includes no system header: some files set feature macros first.
 */
#ifndef RECOMP_REGS_H
#define RECOMP_REGS_H
#define RECOMP_REGS_STRUCT 1

#ifndef RECOMP_XMM_DEFINED
#define RECOMP_XMM_DEFINED
typedef union RecompXmm {
    float    f[4];
    double   d[2];
    __UINT32_TYPE__ u[4];
    __INT32_TYPE__  i[4];
    __UINT64_TYPE__ q[2];
} RecompXmm;
#endif
#ifndef RECOMP_MMX_DEFINED
#define RECOMP_MMX_DEFINED
typedef union RecompMmx {
    __INT8_TYPE__   b[8];
    __UINT8_TYPE__  ub[8];
    __INT16_TYPE__  w[4];
    __UINT16_TYPE__ uw[4];
    __INT32_TYPE__  d[2];
    __UINT32_TYPE__ ud[2];
    __UINT64_TYPE__ q;
} RecompMmx;
#endif

typedef struct RecompRegs {
    __UINT32_TYPE__ r_eax, r_ecx, r_edx, r_ebx, r_esi, r_edi, r_ebp, r_esp;
    __UINT32_TYPE__ r_seh_ebp, r_fs_base, r_eflags, r_mxcsr;
    int r_df, r_fp_top, r_fp_cmp;
    __UINT16_TYPE__ r_fp_control_word, r_fp_cc;
    double r_fp_stack[8];
    RecompXmm r_xmm0, r_xmm1, r_xmm2, r_xmm3, r_xmm4, r_xmm5, r_xmm6, r_xmm7;
    RecompMmx r_mm0, r_mm1, r_mm2, r_mm3, r_mm4, r_mm5, r_mm6, r_mm7;
} RecompRegs;
#ifdef __cplusplus
extern "C"
#else
extern
#endif
__thread RecompRegs g_regs;

#define g_eax g_regs.r_eax
#define g_ecx g_regs.r_ecx
#define g_edx g_regs.r_edx
#define g_ebx g_regs.r_ebx
#define g_esi g_regs.r_esi
#define g_edi g_regs.r_edi
#define g_ebp g_regs.r_ebp
#define g_esp g_regs.r_esp
#define g_seh_ebp g_regs.r_seh_ebp
#define g_fs_base g_regs.r_fs_base
#define g_eflags g_regs.r_eflags
#define g_mxcsr g_regs.r_mxcsr
#define g_df g_regs.r_df
#define g_fp_top g_regs.r_fp_top
#define g_fp_cmp g_regs.r_fp_cmp
#define g_fp_control_word g_regs.r_fp_control_word
#define g_fp_cc g_regs.r_fp_cc
#define g_fp_stack g_regs.r_fp_stack
#define g_xmm0 g_regs.r_xmm0
#define g_xmm1 g_regs.r_xmm1
#define g_xmm2 g_regs.r_xmm2
#define g_xmm3 g_regs.r_xmm3
#define g_xmm4 g_regs.r_xmm4
#define g_xmm5 g_regs.r_xmm5
#define g_xmm6 g_regs.r_xmm6
#define g_xmm7 g_regs.r_xmm7
#define g_mm0 g_regs.r_mm0
#define g_mm1 g_regs.r_mm1
#define g_mm2 g_regs.r_mm2
#define g_mm3 g_regs.r_mm3
#define g_mm4 g_regs.r_mm4
#define g_mm5 g_regs.r_mm5
#define g_mm6 g_regs.r_mm6
#define g_mm7 g_regs.r_mm7

#endif /* RECOMP_REGS_H */
