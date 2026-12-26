/* vk_core: the Vulkan base of the renderer (see vk_core.h). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include "vk_core.h"
#include "vk_bc.h"
#include "../render_scale.h"
#include "../shader_cache.h"
#include <math.h>

/* Mali (the Android tablet, 2026-12-10): drawing into a small render target that has been drawn into before stalls
 * the GPU about half the time (2.3 s, the driver's watchdog; the radar's 77x64 target in a match). Not the shaders,
 * blending, pixel count, size, compression, tiling or format, and not how recently the image was used; a brand-new
 * image never stalled (0 in 72 against 74 in 155). So a small colour-only pass (32..256 each way, no depth) draws
 * into a new image -- the real target copied in first when its contents are kept -- and its pixels are copied back
 * when the pass ends; the new image is freed once the GPU is done with it.
 * OFF by default: in normal play (work queued back to back, not waited on draw by draw) it only cut the stalls from
 * 87 to 68 in a 3-minute match, so it is not the fix. VKR_RT_FRESH=1: on (test). VKR_RT_FRESH=2: 20 passes each way in turn; with VKR_DRAW_TRACE, slow draws counted each way. */
static int s_fresh_mode = -1;
static int s_fresh = -1;                    /* this pass: -1 not small, 0 drawn in place, 1 into a new image */
static unsigned s_fresh_passes, s_fresh_n[2], s_fresh_slow[2];
static struct VkrImage *s_fresh_img, *s_fresh_dst;
static int fresh_mode(void)
{
    if (s_fresh_mode < 0) {
        const char *e = getenv("VKR_RT_FRESH");
        s_fresh_mode = e && *e ? atoi(e) : 0;
    }
    return s_fresh_mode;
}

/* Drivers without dynamic rendering (Vulkan 1.1, e.g. Adreno 6xx): classic render passes and framebuffers instead
 * (begin_pass/vkr_end_pass, pipelines built for a matching pass). VKR_RENDERPASS=1 forces it (test). */
static int s_rp;
/* vkResetQueryPool is Vulkan 1.2; on 1.1 it is VK_EXT_host_query_reset's vkResetQueryPoolEXT */
static PFN_vkResetQueryPool s_reset_qpool;
static void reset_qpool(VkDevice d, VkQueryPool p, uint32_t first, uint32_t n) { if (s_reset_qpool) s_reset_qpool(d, p, first, n); }
#define vkResetQueryPool reset_qpool
/* from here on a vkCmd* call may be made by a second thread (vk_cmdq.h) */
#define VKQ_IMPL
#include "vk_cmdq.h"

static unsigned s_pipes_made;   /* graphics pipelines created this run */
static int s_pcache_had;        /* the last run left a pipeline cache */
/* <install>/data/shader-cache/vk_pipelines.bin (H2_DIR: the install folder; the shader cache's folder) */
static int pcache_path(char *out, size_t n)
{
    const char *d = getenv("H2_DIR");
    int w;
    if (!d || !*d || getenv("VKR_NO_PCACHE")) return 0;
    w = snprintf(out, n, "%s/data/shader-cache/vk_pipelines.bin", d);
    return w > 0 && (size_t)w < n;
}

#define VKR_LOG(...) fprintf(stderr, "[VKR] " __VA_ARGS__)
#define RING 4

VkrDevice vkr;

typedef struct Garbage { struct Garbage *next; uint64_t serial; void (*fn)(void *); void *arg; } Garbage;

static struct {
    VkCommandPool pool;
    VkCommandBuffer cmd[RING];
    VkFence fence[RING];
    uint64_t slot_serial[RING];
    int slot;
    uint64_t serial, completed;
    int recorded;
    Garbage *garbage;
    pthread_mutex_t lock;
    PFN_vkCmdPushDescriptorSetKHR push_desc;   /* NULL: no VK_KHR_push_descriptor, sets from dpool[] instead */
    PFN_vkCmdBeginRenderingKHR begin_rendering;
    PFN_vkCmdEndRenderingKHR end_rendering;
    VkPipelineCache pcache;
    /* placeholders for unbound slots */
    VkrBuffer *dummy_buf;
    VkrImage *dummy_img;
    VkImageView dummy_cube;
    VkBufferView dummy_texel;
    VkSampler dummy_sampler;
    uint64_t next_id;
} g;

/* Without push descriptors (Mali-G57 MC2 driver 08001000, the onn G99 tablet, 2026-12-11): each draw takes a
 * set from its batch slot's pools, written and bound like a push; a slot's pools are reset when the slot is
 * begun again (its batch is done then). VKR_NO_PUSH_DESC=1 forces it, =0 forces push descriptors. Also the default
 * on Qualcomm's newer drivers: see push_desc_unsafe. */
#define DPOOL_MAX 64
static VkDescriptorPool s_dpool[RING][DPOOL_MAX];
static int s_dpool_n[RING], s_dpool_cur[RING];
static int s_no_push = -1;

/* 1 on Qualcomm's own drivers of Vulkan 1.3 and later. Theirs of an Adreno 740 (512.676.53, 2023-12) writes into
 * memory it has freed in vkCmdPushDescriptorSetKHR, at the first full-screen draw of every start (issue #59, caught
 * by GWP-ASan; with pools it plays). Which other versions have the fault is not known, so all of that generation are
 * off; the Vulkan 1.1 ones (Adreno 619 and 710 phones) push without trouble. Mesa's Turnip has the same vendor id,
 * but numbers its versions its own way: 512 is Qualcomm's. */
static int push_desc_unsafe(void)
{
    return vkr.props.vendorID == 0x5143 && VK_VERSION_MAJOR(vkr.props.driverVersion) == 512 &&
           vkr.props.apiVersion >= VK_API_VERSION_1_3;
}

static VkDescriptorPool dpool_new(void)
{
    VkDescriptorPoolSize ps[] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1024 * 8 }, { VK_DESCRIPTOR_TYPE_SAMPLER, 1024 * 16 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024 * 16 }, { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1024 * 8 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1024 * 8 }, { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1024 * 4 },
        { VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1024 * 2 },
    };
    VkDescriptorPoolCreateInfo ci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    VkDescriptorPool p = VK_NULL_HANDLE;
    ci.maxSets = 1024;
    ci.poolSizeCount = sizeof ps / sizeof ps[0];
    ci.pPoolSizes = ps;
    if (vkCreateDescriptorPool(vkr.dev, &ci, NULL, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
    return p;
}

/* a set of layout dsl for this batch, or VK_NULL_HANDLE */
static VkDescriptorSet dpool_alloc(VkDescriptorSetLayout dsl)
{
    int sl = g.slot;
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    VkDescriptorSet set = VK_NULL_HANDLE;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &dsl;
    for (;;) {
        if (s_dpool_cur[sl] >= s_dpool_n[sl]) {
            static int said;
            if (s_dpool_n[sl] >= DPOOL_MAX || !(s_dpool[sl][s_dpool_n[sl]] = dpool_new())) {
                if (!said++) VKR_LOG("descriptor pools exhausted: draws skipped\n");
                return VK_NULL_HANDLE;
            }
            s_dpool_n[sl]++;
        }
        ai.descriptorPool = s_dpool[sl][s_dpool_cur[sl]];
        if (vkAllocateDescriptorSets(vkr.dev, &ai, &set) == VK_SUCCESS) return set;
        s_dpool_cur[sl]++;      /* full (or fragmented): the next pool */
    }
}

static void dpool_reset_slot(int sl)
{
    int i;
    for (i = 0; i < s_dpool_n[sl] && i <= s_dpool_cur[sl]; i++) vkResetDescriptorPool(vkr.dev, s_dpool[sl][i], 0);
    s_dpool_cur[sl] = 0;
}

static struct {
    uint64_t passes, draws, submits, waits, pipes, barriers, uploads, upload_bytes, readbacks, feedback, skipped;
    double wait_ms, gpu_ms;
} st;

/* VKR_STATS=1: each batch's GPU time from two timestamps (read back when its slot is reused). Also timed
 * while the automatic resolution step runs (s_auto_gpu, auto_scale_frame). */
static int s_stats = -1;
static double s_auto_gpu;
static double s_gpu_recent;      /* the last batch timed (vkr_gpu_ms) */
static int auto_scale_on(void);
static VkQueryPool s_tpool;
static int s_tpending[RING];

static void gpu_time_begin(void)
{
    VkCommandBuffer c = g.cmd[g.slot];
    if (s_stats < 0) s_stats = (getenv("VKR_STATS") && !strcmp(getenv("VKR_STATS"), "1")) || auto_scale_on();
    if (!s_stats || !vkr.dev) return;
    if (!s_tpool) {
        VkQueryPoolCreateInfo ci = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
        ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        ci.queryCount = 2 * RING;
        if (vkCreateQueryPool(vkr.dev, &ci, NULL, &s_tpool) != VK_SUCCESS) { s_stats = 0; return; }
        vkResetQueryPool(vkr.dev, s_tpool, 0, 2 * RING);
    }
    if (s_tpending[g.slot]) {   /* this slot's last batch is done (begin_cmd runs after its fence) */
        uint64_t t[2];
        if (vkGetQueryPoolResults(vkr.dev, s_tpool, 2 * g.slot, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS
            && t[1] > t[0]) {
            double ms = (double)(t[1] - t[0]) * vkr.props.limits.timestampPeriod / 1e6;
            st.gpu_ms += ms;
            s_gpu_recent = ms;
            s_auto_gpu += ms;
        }
        s_tpending[g.slot] = 0;
    }
    vkCmdResetQueryPool(c, s_tpool, 2 * g.slot, 2);
    vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s_tpool, 2 * g.slot);
}

static void gpu_time_end(void)
{
    if (!s_stats || !s_tpool) return;
    vkCmdWriteTimestamp(g.cmd[g.slot], VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_tpool, 2 * g.slot + 1);
    s_tpending[g.slot] = 1;
}

/* VKR_PASS_TIME=1 (debug): GPU time of each render pass from timestamps around it, summed by the pass's shape
 * (size, formats, attachments) and printed every 10 s as [PASSTIME]: which passes hold the GPU's frame time.
 * The time between passes (copies, blits, clears outside a pass) is the "between" line. */
#define PT_MAX 256      /* passes timed per batch */
typedef struct { uint32_t w, h, cfmt, dfmt, nc, draws; } PtRec;
typedef struct { PtRec k; double ms; uint64_t n, draws; uint32_t bucket; } PtSum;
static int s_pt_split = -1;   /* VKR_PASS_TIME_SPLIT=1: also by draws per pass (1, <=10, <=100, more) */
static int s_pt = -1;
static VkQueryPool s_ppool;
static PtRec s_prec[RING][PT_MAX];
static uint32_t s_pn[RING];
static int s_pcur = -1;
static uint64_t s_pdraw0;
static PtSum s_psum[48];
static int s_npsum;
static double s_pbetween, s_ptotal, s_pt_t0;
static uint64_t s_pbatches;
static double now_ms(void);
static void pass_time_report(void)
{
    int i, j;
    double t = now_ms();
    if (!s_pt_t0) { s_pt_t0 = t; return; }
    if (t - s_pt_t0 < 10000) return;
    for (i = 1; i < s_npsum; i++)
        for (j = i; j > 0 && s_psum[j].ms > s_psum[j - 1].ms; j--) { PtSum x = s_psum[j]; s_psum[j] = s_psum[j - 1]; s_psum[j - 1] = x; }
    fprintf(stderr, "[PASSTIME] %.1f s: GPU %.0f ms in %llu batches, passes %.0f ms, between passes %.0f ms\n",
            (t - s_pt_t0) / 1000, s_ptotal, (unsigned long long)s_pbatches, s_ptotal - s_pbetween, s_pbetween);
    for (i = 0; i < s_npsum && i < 20; i++)
        fprintf(stderr, "[PASSTIME]   %5.1f%% %7.0f ms  %6llu passes %7llu draws  %ux%u colour %u fmt %u depth %u  <=%u draws\n",
                s_ptotal > 0 ? 100 * s_psum[i].ms / s_ptotal : 0, s_psum[i].ms, (unsigned long long)s_psum[i].n,
                (unsigned long long)s_psum[i].draws, s_psum[i].k.w, s_psum[i].k.h, s_psum[i].k.nc, s_psum[i].k.cfmt,
                s_psum[i].k.dfmt, s_psum[i].bucket);
    s_npsum = 0; s_pbetween = s_ptotal = 0; s_pbatches = 0; s_pt_t0 = t;
}
static void pass_time_collect(void)
{
    VkCommandBuffer c = g.cmd[g.slot];
    uint32_t n = s_pn[g.slot], i;
    if (s_pt < 0) s_pt = getenv("VKR_PASS_TIME") && (getenv("VKR_PASS_TIME")[0] == '1' || getenv("VKR_PASS_TIME")[0] == '2');
    if (!s_pt || !vkr.dev) return;
    if (s_pt_split < 0) s_pt_split = getenv("VKR_PASS_TIME_SPLIT") && getenv("VKR_PASS_TIME_SPLIT")[0] == '1';
    if (!s_ppool) {
        VkQueryPoolCreateInfo ci = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
        ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        ci.queryCount = 2 * PT_MAX * RING + 2 * RING;
        if (vkCreateQueryPool(vkr.dev, &ci, NULL, &s_ppool) != VK_SUCCESS) { s_pt = 0; return; }
        vkResetQueryPool(vkr.dev, s_ppool, 0, ci.queryCount);
    }
    if (n) {    /* this slot's last batch is done: its passes' times */
        static uint64_t t[2 * PT_MAX + 2];
        uint32_t base = g.slot * (2 * PT_MAX + 2);
        double per = vkr.props.limits.timestampPeriod / 1e6, inpass = 0, whole = 0;
        if (vkGetQueryPoolResults(vkr.dev, s_ppool, base, 2 * n + 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            for (i = 0; i < n; i++) {
                double ms = t[2 + 2 * i + 1] > t[2 + 2 * i] ? (t[2 + 2 * i + 1] - t[2 + 2 * i]) * per : 0;
                PtRec *r = &s_prec[g.slot][i];
                int k;
                inpass += ms;
                uint32_t b = r->draws <= 1 ? 1 : r->draws <= 10 ? 10 : r->draws <= 100 ? 100 : 9999;
                for (k = 0; k < s_npsum; k++)
                    if (s_psum[k].k.w == r->w && s_psum[k].k.h == r->h && s_psum[k].k.cfmt == r->cfmt &&
                        s_psum[k].k.dfmt == r->dfmt && s_psum[k].k.nc == r->nc &&
                        (s_pt_split ? s_psum[k].bucket == b : 1)) break;
                if (k == s_npsum) {
                    if (s_npsum == 48) continue;
                    memset(&s_psum[k], 0, sizeof s_psum[k]);
                    s_psum[k].k = *r;
                    s_psum[k].bucket = s_pt_split ? b : 0;
                    s_npsum++;
                }
                s_psum[k].ms += ms; s_psum[k].n++; s_psum[k].draws += r->draws;
            }
            if (t[1] > t[0]) whole = (t[1] - t[0]) * per;
            s_ptotal += whole;
            s_pbetween += whole > inpass ? whole - inpass : 0;
            s_pbatches++;
        }
    }
    s_pn[g.slot] = 0;
    s_pcur = -1;
    vkCmdResetQueryPool(c, s_ppool, g.slot * (2 * PT_MAX + 2), 2 * PT_MAX + 2);
    vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s_ppool, g.slot * (2 * PT_MAX + 2));
    s_pn[g.slot] = 0;
    pass_time_report();
}
static void pass_time_mark(int end, uint32_t w, uint32_t h, uint32_t nc, uint32_t cfmt, uint32_t dfmt)
{
    uint32_t base = g.slot * (2 * PT_MAX + 2);
    if (s_pt <= 0 || !s_ppool) return;
    if (!end) {
        uint32_t n = s_pn[g.slot];
        PtRec *r;
        if (n >= PT_MAX) { s_pcur = -1; return; }
        r = &s_prec[g.slot][n];
        r->w = w; r->h = h; r->nc = nc; r->cfmt = cfmt; r->dfmt = dfmt;
        r->draws = 0;
        s_pdraw0 = st.draws;
        vkCmdWriteTimestamp(g.cmd[g.slot], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s_ppool, base + 2 + 2 * n);
        s_pcur = (int)n;
    } else if (s_pcur >= 0) {
        s_prec[g.slot][s_pcur].draws = (uint32_t)(st.draws - s_pdraw0);
        vkCmdWriteTimestamp(g.cmd[g.slot], VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_ppool, base + 2 + 2 * s_pcur + 1);
        s_pn[g.slot] = s_pcur + 1;
        s_pcur = -1;
    }
}
/* VKR_PASS_TIME=2 (profiling): the work between passes is timed too, as rows of width 0 -- "0x1" the barrier before
 * each pass, "0x<line>" what the outside() call at that line of vk_core.c did (its barrier and the commands after
 * it, up to the next pass) */
static int s_pseg;
static void pt_seg_end(void)
{
    if (s_pseg) { s_pseg = 0; pass_time_mark(1, 0, 0, 0, 0, 0); }
}
static void pt_seg_begin(uint32_t cat)
{
    static int on = -1;
    if (on < 0) on = getenv("VKR_PASS_TIME") && getenv("VKR_PASS_TIME")[0] == '2';
    if (!on) return;
    pt_seg_end();
    pass_time_mark(0, 0, cat, 0, 0, 0);
    s_pseg = s_pcur >= 0;
}
static void pass_time_batch_end(void)
{
    pt_seg_end();
    if (s_pt <= 0 || !s_ppool) return;
    if (!s_pn[g.slot]) {    /* no pass: nothing to read back (the start stamp stays unread) */
        return;
    }
    vkCmdWriteTimestamp(g.cmd[g.slot], VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_ppool, g.slot * (2 * PT_MAX + 2) + 1);
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags fallback)
{
    uint32_t i;
    for (i = 0; i < vkr.mem.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (vkr.mem.memoryTypes[i].propertyFlags & want) == want) return i;
    for (i = 0; i < vkr.mem.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (vkr.mem.memoryTypes[i].propertyFlags & fallback) == fallback) return i;
    return UINT32_MAX;
}

/* ======================================================================== */
/* batches                                                                  */
/* ======================================================================== */
static void collect(void)
{
    Garbage **p = &g.garbage;
    while (*p) {
        Garbage *gb = *p;
        if (gb->serial <= g.completed) { *p = gb->next; gb->fn(gb->arg); free(gb); }
        else p = &gb->next;
    }
}

void vkr_defer(void (*fn)(void *), void *arg)
{
    Garbage *gb = (Garbage *)malloc(sizeof *gb);
    if (!gb) { vkr_wait_idle(); fn(arg); return; }
    gb->serial = g.serial;
    gb->fn = fn;
    gb->arg = arg;
    gb->next = g.garbage;
    g.garbage = gb;
}

/* the second thread for the driver's work (vk_cmdq.h): on where cores are slow and there are four or more */
static int cmdq_wanted(void)
{
    const char *e = getenv("VKR_CMDQ");
    if (e && *e) return e[0] != '0';
#if defined(__ANDROID__)
    return sysconf(_SC_NPROCESSORS_CONF) >= 4;
#else
    return 0;
#endif
}

static void begin_cmd(void)
{
    if (s_no_push > 0) dpool_reset_slot(g.slot);
    vkq_begin(g.cmd[g.slot]);
    g.recorded = 0;
    gpu_time_begin();
    pass_time_collect();
}

static void update_completed(void)
{
    int i;
    for (i = 0; i < RING; i++)
        if (g.slot_serial[i] > g.completed && vkq_is_submitted(g.slot_serial[i]) && vkGetFenceStatus(vkr.dev, g.fence[i]) == VK_SUCCESS) {
            /* one queue: batches finish in order, so everything up to it is done */
            g.completed = g.slot_serial[i];
        }
    collect();
}

/* VKR_WAIT_TRACE=1 (profiling): each CPU wait for the GPU is counted by its call stack (4 frames, as offsets
 * in libmain.so); every 2000 waits the top stacks are logged. Resolve with llvm-addr2line -f -e libmain.so. */
#include <unwind.h>
#include <dlfcn.h>
typedef struct { uintptr_t pc[8]; int n; } WtStack;
static int s_wt_skip = -1;  /* VKR_WAIT_TRACE_SKIP=n: n more frames skipped (deeper callers); default 0 */
static _Unwind_Reason_Code wt_cb(struct _Unwind_Context *c, void *arg)
{
    WtStack *s = (WtStack *)arg;
    if (s->n >= 8) return _URC_END_OF_STACK;
    s->pc[s->n++] = (uintptr_t)_Unwind_GetIP(c);
    return _URC_NO_REASON;
}
typedef struct { uintptr_t pc[4]; unsigned n; double ms; } WtEntry;
static void stack_trace(const char *what, WtEntry *tab, unsigned *total, unsigned every, double ms);
/* VKR_SPLIT_TRACE=1 (profiling): the same, for work that ended a render pass (outside(): copies, uploads,
 * readbacks, barriers); each split stores the targets and loads them again on a tiled GPU. */
static void split_trace(void)
{
    static int on = -1;
    static WtEntry tab[64];
    static unsigned total;
    if (on < 0) on = getenv("VKR_SPLIT_TRACE") && getenv("VKR_SPLIT_TRACE")[0] == '1';
    if (on) stack_trace("pass split", tab, &total, 20000, 0.0);
}
/* VKR_PASS_LOG=1 (profiling): every 15 s, the next 80 pass openings in order -- size, formats, load ops, the
 * draws of the pass before and what ended it (code addresses past the end call) */
static int s_pl = -1, s_pl_left;
static double s_pl_t;
static uintptr_t s_pl_end[6], s_pl_base;
static uint64_t s_pl_draws0;
static void pass_log_end(void)
{
    WtStack s;
    int j;
    if (s_pl < 0) s_pl = getenv("VKR_PASS_LOG") && getenv("VKR_PASS_LOG")[0] == '1';
    if (!s_pl || !s_pl_left) return;
    if (!s_pl_base) { Dl_info di; if (dladdr((void *)pass_log_end, &di)) s_pl_base = (uintptr_t)di.dli_fbase; }
    s.n = 0;
    _Unwind_Backtrace(wt_cb, &s);
    for (j = 0; j < 6; j++) s_pl_end[j] = j + 2 < s.n ? s.pc[j + 2] - s_pl_base : 0;
}
static double now_ms(void);
static void pass_log_begin(uint32_t w, uint32_t h, uint32_t nc, uint32_t cfmt, uint32_t dfmt, int cl, int dl, uint64_t draws,
                           const uint64_t ids[4])
{
    if (s_pl < 0) s_pl = getenv("VKR_PASS_LOG") && getenv("VKR_PASS_LOG")[0] == '1';
    if (!s_pl) return;
    if (!s_pl_left) {
        double t = now_ms();
        if (t - s_pl_t < 15000) { s_pl_draws0 = draws; return; }
        s_pl_t = t; s_pl_left = 80;
        memset(s_pl_end, 0, sizeof s_pl_end);
        fprintf(stderr, "[PASSLOG] ---- next 80 passes\n");
    }
    fprintf(stderr, "[PASSLOG] %ux%u c%u f%u d%u load %c%c img %x/%x dep %x/%x | before: %llu draws, ended by %lx %lx %lx %lx %lx %lx\n",
            w, h, nc, cfmt, dfmt, cl ? 'C' : 'L', dl ? 'C' : 'L',
            (unsigned)(ids[0] & 0xffffff), (unsigned)(ids[1] & 0xffffff),
            (unsigned)(ids[2] & 0xffffff), (unsigned)(ids[3] & 0xffffff),
            (unsigned long long)(draws - s_pl_draws0),
            (unsigned long)s_pl_end[0], (unsigned long)s_pl_end[1], (unsigned long)s_pl_end[2],
            (unsigned long)s_pl_end[3], (unsigned long)s_pl_end[4], (unsigned long)s_pl_end[5]);
    s_pl_draws0 = draws;
    s_pl_left--;
}
static void wait_trace(double ms)
{
    static int on = -1;
    static WtEntry tab[64];
    static unsigned total;
    if (on < 0) on = getenv("VKR_WAIT_TRACE") && getenv("VKR_WAIT_TRACE")[0] == '1';
    if (on) stack_trace("wait trace", tab, &total, 2000, ms);
}
static void stack_trace(const char *what, WtEntry *tab, unsigned *total, unsigned every, double ms)
{
    static uintptr_t base;
    WtStack s;
    int i, j;
    if (!base) {
        Dl_info di;
        if (dladdr((void *)stack_trace, &di)) base = (uintptr_t)di.dli_fbase;
    }
    s.n = 0;
    _Unwind_Backtrace(wt_cb, &s);
    if (s_wt_skip < 0) { const char *e = getenv("VKR_WAIT_TRACE_SKIP"); s_wt_skip = e ? atoi(e) : 0; if (s_wt_skip < 0 || s_wt_skip > 4) s_wt_skip = 0; }
    if (s_wt_skip && s.n > s_wt_skip) { memmove(s.pc, s.pc + s_wt_skip, (size_t)(s.n - s_wt_skip) * sizeof s.pc[0]); s.n -= s_wt_skip; }
    for (i = 0; i < 64; i++) {
        int same = tab[i].n != 0;
        for (j = 0; j < 4 && same; j++) same = tab[i].pc[j] == (j + 2 < s.n ? s.pc[j + 2] : 0);
        if (same || !tab[i].n) break;
    }
    if (i < 64) {
        if (!tab[i].n) for (j = 0; j < 4; j++) tab[i].pc[j] = j + 2 < s.n ? s.pc[j + 2] : 0;
        tab[i].n++;
        tab[i].ms += ms;
    }
    if (++*total % every == 0) {
        VKR_LOG("%s: %u\n", what, *total);
        for (i = 0; i < 64; i++) if (tab[i].n)
            VKR_LOG("  %5u x %8.0f ms  %lx %lx %lx %lx\n", tab[i].n, tab[i].ms,
                    (unsigned long)(tab[i].pc[0] - base), (unsigned long)(tab[i].pc[1] - base),
                    (unsigned long)(tab[i].pc[2] - base), (unsigned long)(tab[i].pc[3] - base));
        memset(tab, 0, sizeof(WtEntry) * 64);
    }
}

VkCommandBuffer vkr_cmd(void) { g.recorded = 1; return g.cmd[g.slot]; }
uint64_t vkr_serial(void) { return g.serial; }
int vkr_recorded(void) { return g.recorded; }
int vkr_has_bc(void) { return vkr.has_bc; }
int vkr_has_etc2(void) { return vkr.has_etc2; }

static void ring_retire(void);
static void trace_arm(double wait_ms);
static void query_batch_end(void);

void vkr_submit(void) { vkr_submit_ex(VK_NULL_HANDLE, 0, VK_NULL_HANDLE); }

void vkr_submit_ex(VkSemaphore wait, VkPipelineStageFlags stage, VkSemaphore signal)
{
    vkr_end_pass();
    query_batch_end();
    gpu_time_end();
    pass_time_batch_end();
    {
        double t = now_ms();
        vkq_submit(g.cmd[g.slot], vkr.queue, vkr.dev, g.fence[g.slot], wait, stage, signal, g.serial);
        vkr_t1(VKR_T_SUBMIT, t);
    }
    g.slot_serial[g.slot] = g.serial;
    g.serial++;
    st.submits++;
    g.slot = (g.slot + 1) % RING;
    if (g.slot_serial[g.slot] > g.completed) {      /* the ring is full: the oldest batch must finish */
        double t0 = now_ms();
        vkq_wait_submitted(g.slot_serial[g.slot]);
        vkWaitForFences(vkr.dev, 1, &g.fence[g.slot], VK_TRUE, UINT64_MAX);
        if (g.slot_serial[g.slot] > g.completed) g.completed = g.slot_serial[g.slot];
        st.waits++;
        st.wait_ms += now_ms() - t0;
        trace_arm(now_ms() - t0);
        wait_trace(now_ms() - t0);
    }
    {   /* VKR_QUEUE_DEPTH=n (test, Mali stalls): at most n batches on the GPU; 1 = each batch done before the next */
        static int depth = -1;
        if (depth < 0) depth = getenv("VKR_QUEUE_DEPTH") ? atoi(getenv("VKR_QUEUE_DEPTH")) : 0;
        if (depth > 0 && g.serial > (uint64_t)depth) {
            uint64_t want = g.serial - (uint64_t)depth;
            int i;
            update_completed();
            if (want > g.completed)
                for (i = 0; i < RING; i++)
                    if (g.slot_serial[i] == want) {
                        double t0 = now_ms();
                        vkq_wait_submitted(want);
                        vkWaitForFences(vkr.dev, 1, &g.fence[i], VK_TRUE, UINT64_MAX);
                        st.waits++;
                        st.wait_ms += now_ms() - t0;
                        trace_arm(now_ms() - t0);
                        break;
                    }
        }
    }
    update_completed();
    ring_retire();
    begin_cmd();
}

int vkr_done(uint64_t serial)
{
    if (serial <= g.completed) return 1;
    if (serial >= g.serial) return 0;
    update_completed();
    return serial <= g.completed;
}

void vkr_wait(uint64_t serial)
{
    int i;
    double t0;
    if (serial <= g.completed) return;
    if (serial >= g.serial) vkr_submit();
    t0 = now_ms();
    for (i = 0; i < RING; i++)
        if (g.slot_serial[i] == serial) {
            vkq_wait_submitted(serial);
            vkWaitForFences(vkr.dev, 1, &g.fence[i], VK_TRUE, UINT64_MAX);
            break;
        }
    if (i == RING) vkQueueWaitIdle(vkr.queue);
    if (serial > g.completed) g.completed = serial;
    update_completed();
    st.waits++;
    st.wait_ms += now_ms() - t0;
    vkr_t1(VKR_T_GPUWAIT, t0);
    trace_arm(now_ms() - t0);
    wait_trace(now_ms() - t0);
}

void vkr_wait_idle(void)
{
    if (g.recorded) vkr_submit();
    vkQueueWaitIdle(vkr.queue);
    g.completed = g.serial - 1;
    collect();
}

/* ======================================================================== */
/* barriers and passes                                                      */
/* ======================================================================== */
static struct {
    int active;
    VkrImage *color[4];
    VkImageView color_view[4];
    uint32_t ncolor;
    VkrImage *depth;
    VkImageView depth_view;
    uint32_t w, h;
    /* clears waiting for the pass to begin (its load ops) */
    uint32_t pending_color;
    float pending_rgba[4][4];
    VkImageAspectFlags pending_ds;
    float pending_depth;
    uint32_t pending_stencil;
    /* the depth stays attached while the draws have none (keep_depth): their pipelines test and write nothing */
    int depth_off;
} pass;

/* VKR_KEEP_DEPTH (default on; =0 off): a draw into the same colour target without depth keeps the pass and its
 * depth attachment, with depth and stencil off in its pipeline, instead of ending the pass and beginning a
 * colour-only one; and a colour-only pass on a target last drawn with a depth gets that depth attached (off), so
 * the draws with depth that follow continue it. Each pass on a tiler loads and stores the whole target: Halo 2
 * blends its bloom onto the 3D picture without depth and then goes on with depth (the onn at 2x: one 1536x960
 * colour+depth reload a frame). */
static int s_ab_off;     /* VKR_AB=1 (test): the pass-merging changes off in every other [VKR-STATS] window */
/* VKR_AB_WBUF=1 with VKR_AB=1 (test): the vertex w-buffer depth (wbuf_vs) is what alternates instead; the pass
 * merging stays on */
static int ab_wbuf(void) { static int on = -1; if (on < 0) on = getenv("VKR_AB_WBUF") && getenv("VKR_AB_WBUF")[0] == '1'; return on; }
static int ab_rz(void) { static int on = -1; if (on < 0) on = getenv("VKR_AB_RZ") && getenv("VKR_AB_RZ")[0] == '1'; return on; }
/* VKR_AB_HIRES=1 with VKR_AB=1 (test): hi-res textures alternate, on for three windows and off for three (part6.c
 * d3d_flip switches them; the first window after a switch reloads the textures) */
static int ab_hires(void)
{
    static int on = -1;
    if (on < 0) on = (getenv("VKR_AB_HIRES") && getenv("VKR_AB_HIRES")[0] == '1') ||
                     (getenv("VKR_AB_ETC") && getenv("VKR_AB_ETC")[0] == '1');
    return on;
}
int vkr_ab_hires(void) { return ab_hires() ? !s_ab_off : -1; }
/* VKR_AB_SCALE=<x100> with VKR_AB=1 (test): the render scale alternates, three windows at that scale ("ab on") and
 * three at the one the game started with (part6.c d3d_flip switches; the first window after a switch remakes the
 * targets). Use with VKR_AUTO_SCALE=0. */
static int ab_scale(void) { static int v = -1; if (v < 0) v = getenv("VKR_AB_SCALE") ? atoi(getenv("VKR_AB_SCALE")) : 0; return v; }
int vkr_ab_scale_x100(void) { return ab_scale() > 0 ? (s_ab_off ? 0 : ab_scale()) : -1; }
static int ab_dhome(void) { static int on = -1; if (on < 0) on = getenv("VKR_AB_DHOME") && getenv("VKR_AB_DHOME")[0] == '1'; return on; }
int vkr_ab_off(void) { return ab_wbuf() || ab_rz() || ab_hires() || ab_scale() > 0 || ab_dhome() ? 0 : s_ab_off; }
int vkr_ab_rz_ps(void) { return ab_rz() && s_ab_off; }
int vkr_ab_wbuf_vs(void) { return ab_wbuf() && !s_ab_off; }
static int push_desc_unsafe(void);
int vkr_rz(void)
{
    static int on = -1;
    if (on < 0 && !vkr.phys) return 0;     /* not before the device is chosen */
    if (on < 0) {
        const char *e = getenv("VKR_RZ");
        /* default on: about 13 ms less GPU a frame at 2x on the onn (Mali-G57) than the shader's depth write */
        on = (e && (e[0] == '0' || e[0] == '1') ? e[0] == '1' : !push_desc_unsafe()) && vkr.has_d32s8;
        /* off on Qualcomm's newer drivers: with it an Adreno 740 (512.676.53) counts only part of the pixels of an
         * occlusion query in about one frame of eight, so lamps and lens flares flashed (Retroid Pocket 6,
         * 2026-12-24; without it 700 counts of 700 were right). VKR_RZ=1 turns it on there. */
        VKR_LOG("%s\n", on ? "reversed float depth (VKR_RZ=0 turns it off)" : "depth from the pixel shader (VKR_RZ off)");
    }
    return on;
}
float vkr_depth_enc(float v)
{
    float u = v * 16777215.0f;
    if (!vkr_rz()) return v;
    return u > VKR_RZC ? VKR_RZC / u : 1.0f;
}
static VkCompareOp rz_op(VkCompareOp o)
{
    if (!vkr_rz()) return o;
    switch (o) {
    case VK_COMPARE_OP_LESS: return VK_COMPARE_OP_GREATER;
    case VK_COMPARE_OP_LESS_OR_EQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case VK_COMPARE_OP_GREATER: return VK_COMPARE_OP_LESS;
    case VK_COMPARE_OP_GREATER_OR_EQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
    default: return o;
    }
}
static int keep_depth(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("VKR_KEEP_DEPTH"); on = !(e && e[0] == '0'); }
    return on && !vkr_ab_off();
}
static VkrImage *s_pair_c, *s_pair_d;       /* the last colour target drawn with a depth, and that depth */
static VkImageView s_pair_cv, s_pair_dv;

static void barrier(void)
{
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(vkr_cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb,
                         0, NULL, 0, NULL);
    st.barriers++;
}

/* before a pass: what earlier work wrote (attachments, copies, compute) is ready for this pass's pixel work --
 * texture reads, depth tests, attachment loads. The vertex stages are left out: nothing the GPU writes is read
 * there (vertex data and constants come from the CPU; vkr_buffer_update's copies go through outside(), a full
 * barrier), so on a tiler the next pass's vertex work can run under the last pass's pixel work.
 * VKR_FULL_BARRIERS=1: the full barrier everywhere (test). */
static void pass_barrier(void)
{
    static int full = -1;
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    if (full < 0) full = getenv("VKR_FULL_BARRIERS") && getenv("VKR_FULL_BARRIERS")[0] == '1' ? 1
                       : getenv("VKR_NO_PASS_BARRIER") && getenv("VKR_NO_PASS_BARRIER")[0] == '1' ? 2 : 0;
    if (full == 1) { barrier(); return; }
    if (full == 2) return;      /* VKR_NO_PASS_BARRIER=1: none (a measurement only; the picture may break) */
    mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    vkCmdPipelineBarrier(vkr_cmd(),
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                         VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                         VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, 1, &mb, 0, NULL, 0, NULL);
    st.barriers++;
}

static void query_suspend(void);
static void query_resume(void);
static void flush_pending_clears(void);

void vkr_end_pass(void)
{
    if (!pass.active) { flush_pending_clears(); return; }
    split_trace();
    pass_log_end();
    query_suspend();
    if (s_rp) vkCmdEndRenderPass(g.cmd[g.slot]);
    else g.end_rendering(g.cmd[g.slot]);
    pass_time_mark(1, 0, 0, 0, 0, 0);
    pass.active = 0;
    if (s_fresh == 1 && s_fresh_img && s_fresh_dst) {     /* the pass's pixels into the real target */
        VkrImage *tmp = s_fresh_img, *dst = s_fresh_dst;
        s_fresh_img = s_fresh_dst = NULL;
        s_fresh = -1;
        vkr_image_copy(dst, 0, 0, 0, 0, tmp, 0, 0, 0, 0, dst->w, dst->h);
        vkr_image_release(tmp);
    }
    s_fresh = -1;
}

int vkr_in_pass(void) { return pass.active; }

/* work that cannot be inside a pass: ends it and orders it after everything before */
static VkCommandBuffer outside_at(int line)
{
    vkr_end_pass();
    pt_seg_begin((uint32_t)line);
    barrier();
    return vkr_cmd();
}
#define outside() outside_at(__LINE__)

/* Depth images kept in DEPTH_STENCIL_ATTACHMENT_OPTIMAL between passes ("depth home"), and put in GENERAL only for a
 * copy, a readback, an upload or a shader read; cleared outside a pass in TRANSFER_DST_OPTIMAL. AMD GCN 1-2 (radv,
 * gfx6/7: the Radeon HD 8600M) has no TC-compatible HTILE, so a depth image in GENERAL has no compression and no
 * Hi-Z: every hidden pixel costs full. On newer AMD GENERAL is compressed anyway; NVIDIA ignores layouts.
 * Default on in the Linux game (dynamic rendering only); VKR_DEPTH_HOME=0 off / =1 on; VKR_AB=1 VKR_AB_DHOME=1
 * alternates (test). Switching off is safe: every use then asks for GENERAL and the image moves back. */
static int dhome_on(void)
{
    static int on = -1;
    if (s_rp) return 0;
    if (ab_dhome()) return !s_ab_off;
    if (on < 0) {
        const char *e = getenv("VKR_DEPTH_HOME");
#ifdef H2_LINUX_GAME
        on = !(e && e[0] == '0');
#else
        on = e && e[0] == '1';
#endif
    }
    return on;
}
static void dlay(VkrImage *im, VkImageLayout want)
{
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    if (!im || !(im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || im->lay == want) return;
    b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = im->lay;
    b.newLayout = want;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im->img;
    b.subresourceRange.aspectMask = im->aspect;
    b.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    b.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
    vkCmdPipelineBarrier(vkr_cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                         0, NULL, 0, NULL, 1, &b);
    im->lay = want;
    st.barriers++;
}
/* outside a pass, with these images (if depth) in GENERAL */
static VkCommandBuffer outside_g_at(int line, VkrImage *a, VkrImage *b)
{
    VkCommandBuffer c = outside_at(line);
    dlay(a, VK_IMAGE_LAYOUT_GENERAL);
    dlay(b, VK_IMAGE_LAYOUT_GENERAL);
    return c;
}
#define outside_g(a, b) outside_g_at(__LINE__, a, b)
static VkImageLayout dclear_layout(void)
{
    return dhome_on() ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
}
void vkr_image_sampled(VkrImage *im)
{
    if (im && (im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && im->lay != VK_IMAGE_LAYOUT_GENERAL) outside_g(im, NULL);
}

void vkr_set_targets(VkrImage *const *color, const VkImageView *color_views, uint32_t ncolor, VkrImage *depth,
                     VkImageView depth_view)
{
    uint32_t i;
    int colours = ncolor == pass.ncolor, same;
    VkImageView dv = depth ? (depth_view ? depth_view : depth->target) : VK_NULL_HANDLE;
    for (i = 0; colours && i < ncolor; i++)
        if (color[i] != pass.color[i] ||
            (color[i] && (color_views && color_views[i] ? color_views[i] : color[i]->target) != pass.color_view[i]))
            colours = 0;
    same = colours && depth == (pass.depth_off ? NULL : pass.depth) && (!depth || dv == pass.depth_view);
    if (same) return;
    if (colours && ncolor && keep_depth() && pass.depth) {
        if (!depth) { pass.depth_off = 1; return; }                     /* the depth stays, unused */
        if (pass.depth_off && depth == pass.depth && dv == pass.depth_view) { pass.depth_off = 0; return; }
    }
    vkr_end_pass();
    pass.depth_off = 0;
    for (i = 0; i < 4; i++) {
        pass.color[i] = i < ncolor ? color[i] : NULL;
        pass.color_view[i] = i < ncolor && color[i] ? (color_views && color_views[i] ? color_views[i] : color[i]->target)
                                                   : VK_NULL_HANDLE;
    }
    pass.ncolor = ncolor;
    while (pass.ncolor && !pass.color[pass.ncolor - 1]) pass.ncolor--;
    pass.depth = depth;
    pass.depth_view = dv;
    if (!depth && keep_depth() && pass.ncolor == 1 && pass.color[0] && pass.color[0] == s_pair_c &&
        pass.color_view[0] == s_pair_cv && s_pair_d && s_pair_d->w >= pass.color[0]->w &&
        s_pair_d->h >= pass.color[0]->h && s_pair_d->samples == pass.color[0]->samples) {
        pass.depth = s_pair_d;          /* attached, off: the draws with this depth that usually follow continue */
        pass.depth_view = s_pair_dv;
        pass.depth_off = 1;
    }
}

/* ---- the render-pass fallback ---- */
typedef struct RPKey { uint32_t ncolor, cfmt[4], dfmt, samples, cload, dload, sload; } RPKey;
typedef struct RP { struct RP *next; RPKey k; VkRenderPass rp; } RP;
typedef struct FB { struct FB *next; VkRenderPass rp; VkImageView v[5]; uint32_t n, w, h; VkFramebuffer fb; } FB;
static RP *s_rps;
static FB *s_fbs;
static int has_stencil(VkFormat f);

static VkRenderPass find_rp(const RPKey *k)
{
    RP *r;
    VkAttachmentDescription ad[5];
    VkAttachmentReference cr[4], dr;
    VkSubpassDescription sp;
    VkRenderPassCreateInfo ci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    uint32_t i, n = 0;
    for (r = s_rps; r; r = r->next) if (!memcmp(&r->k, k, sizeof *k)) return r->rp;
    memset(ad, 0, sizeof ad);
    memset(&sp, 0, sizeof sp);
    for (i = 0; i < k->ncolor; i++) {
        if (!k->cfmt[i]) { cr[i].attachment = VK_ATTACHMENT_UNUSED; cr[i].layout = VK_IMAGE_LAYOUT_GENERAL; continue; }
        ad[n].format = (VkFormat)k->cfmt[i];
        ad[n].samples = (VkSampleCountFlagBits)(k->samples ? k->samples : 1);
        ad[n].loadOp = (k->cload >> i & 1) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        ad[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ad[n].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        ad[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        ad[n].initialLayout = ad[n].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
        cr[i].attachment = n++;
        cr[i].layout = VK_IMAGE_LAYOUT_GENERAL;
    }
    if (k->dfmt) {
        int st = has_stencil((VkFormat)k->dfmt);
        ad[n].format = (VkFormat)k->dfmt;
        ad[n].samples = (VkSampleCountFlagBits)(k->samples ? k->samples : 1);
        ad[n].loadOp = k->dload ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        ad[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ad[n].stencilLoadOp = !st ? VK_ATTACHMENT_LOAD_OP_DONT_CARE
                            : k->sload ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        ad[n].stencilStoreOp = st ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        ad[n].initialLayout = ad[n].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
        dr.attachment = n++;
        dr.layout = VK_IMAGE_LAYOUT_GENERAL;
        sp.pDepthStencilAttachment = &dr;
    }
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = k->ncolor;
    sp.pColorAttachments = k->ncolor ? cr : NULL;
    ci.attachmentCount = n;
    ci.pAttachments = ad;
    ci.subpassCount = 1;
    ci.pSubpasses = &sp;
    r = (RP *)calloc(1, sizeof *r);
    if (!r) return VK_NULL_HANDLE;
    r->k = *k;
    if (vkCreateRenderPass(vkr.dev, &ci, NULL, &r->rp) != VK_SUCCESS) {
        VKR_LOG("render pass creation failed (%u colour, depth format %u)\n", k->ncolor, k->dfmt);
        free(r);
        return VK_NULL_HANDLE;
    }
    r->next = s_rps;
    s_rps = r;
    return r->rp;
}
/* the render thread and the pipeline workers (warm_one) both ask */
static VkRenderPass get_rp(const RPKey *k)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    VkRenderPass rp;
    pthread_mutex_lock(&lock);
    rp = find_rp(k);
    pthread_mutex_unlock(&lock);
    return rp;
}

static VkFramebuffer get_fb(VkRenderPass rp, const VkImageView *v, uint32_t n, uint32_t w, uint32_t h)
{
    FB *f;
    VkFramebufferCreateInfo ci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    for (f = s_fbs; f; f = f->next)
        if (f->rp == rp && f->n == n && f->w == w && f->h == h && !memcmp(f->v, v, n * sizeof *v)) return f->fb;
    f = (FB *)calloc(1, sizeof *f);
    if (!f) return VK_NULL_HANDLE;
    f->rp = rp; f->n = n; f->w = w; f->h = h;
    memcpy(f->v, v, n * sizeof *v);
    ci.renderPass = rp;
    ci.attachmentCount = n;
    ci.pAttachments = v;
    ci.width = w;
    ci.height = h;
    ci.layers = 1;
    if (vkCreateFramebuffer(vkr.dev, &ci, NULL, &f->fb) != VK_SUCCESS) {
        VKR_LOG("framebuffer creation failed (%u attachments, %ux%u)\n", n, w, h);
        free(f);
        return VK_NULL_HANDLE;
    }
    f->next = s_fbs;
    s_fbs = f;
    return f->fb;
}

/* a view is going away (its image is freed once the GPU is done with it): so are its framebuffers */
static void fb_forget_view(VkImageView v)
{
    FB **pp = &s_fbs;
    while (*pp) {
        FB *f = *pp;
        uint32_t i, hit = 0;
        for (i = 0; i < f->n; i++) if (f->v[i] == v) hit = 1;
        if (hit) { *pp = f->next; vkDestroyFramebuffer(vkr.dev, f->fb, NULL); free(f); }
        else pp = &f->next;
    }
}

/* the size of a view's mip level (subviews of a level are smaller than the image) */
static void view_size(VkrImage *im, VkImageView v, uint32_t *w, uint32_t *h);

static int begin_pass(void)
{
    VkRenderingInfoKHR ri = { VK_STRUCTURE_TYPE_RENDERING_INFO_KHR };
    VkRenderingAttachmentInfoKHR ca[4], da, sa;
    uint32_t i, w = 0, h = 0;
    if (pass.active) return 1;
    {   /* VKR_ISOLATE_SMALL=1 (test, Mali stalls): a small colour-only pass (32..256, no depth) runs alone on an
         * idle GPU -- everything before it finished first, and it finished before the next pass starts */
        static int iso = -1, after;
        int small = pass.ncolor == 1 && pass.color[0] && !pass.depth && pass.color[0]->w >= 32 &&
                    pass.color[0]->w <= 256 && pass.color[0]->h >= 32 && pass.color[0]->h <= 256;
        if (iso < 0) iso = getenv("VKR_ISOLATE_SMALL") && getenv("VKR_ISOLATE_SMALL")[0] == '1';
        if (iso && (small || after)) {
            double t0;
            uint32_t pend = pass.pending_color;
            VkImageAspectFlags pds = pass.pending_ds;
            pass.pending_color = 0; pass.pending_ds = 0;     /* the submit must not use up this pass's clears */
            vkr_submit();
            t0 = now_ms();
            vkQueueWaitIdle(vkr.queue);
            trace_arm(now_ms() - t0);
            g.completed = g.serial - 1;
            pass.pending_color = pend; pass.pending_ds = pds;
        }
        if (iso) after = small;
    }
    s_fresh = -1;
    if (fresh_mode() && pass.ncolor == 1 && pass.color[0] && !pass.depth && pass.color[0]->w >= 32 &&
        pass.color[0]->w <= 256 && pass.color[0]->h >= 32 && pass.color[0]->h <= 256) {
        VkrImage *dst = pass.color[0];
        s_fresh = fresh_mode() == 2 ? (int)((s_fresh_passes++ / 20) % 2) : 1;
        if (s_fresh == 1) {
            uint32_t pend = pass.pending_color;
            s_fresh_img = vkr_image_create(dst->w, dst->h, 1, 1, dst->format, dst->flags, 1);
            if (!s_fresh_img) s_fresh = 0;
            else if (!(pend & 1u)) {    /* the contents are kept: copy them in (the copy keeps this pass's clears) */
                pass.pending_color = 0;
                vkr_image_copy(s_fresh_img, 0, 0, 0, 0, dst, 0, 0, 0, 0, dst->w, dst->h);
                pass.pending_color = pend;
            }
            s_fresh_dst = dst;
        }
        if (s_fresh >= 0 && s_fresh_n[s_fresh]++ % 2000 == 0)
            VKR_LOG("fresh targets: passes/slow draws in place %u/%u, new image %u/%u (%ux%u)\n", s_fresh_n[0],
                    s_fresh_slow[0], s_fresh_n[1], s_fresh_slow[1], dst->w, dst->h);
    }
    for (i = 0; i < pass.ncolor; i++) {
        memset(&ca[i], 0, sizeof ca[i]);
        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
        if (!pass.color[i]) continue;
        ca[i].imageView = s_fresh == 1 && i == 0 ? s_fresh_img->target : pass.color_view[i];
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = (pass.pending_color & (1u << i)) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        memcpy(ca[i].clearValue.color.float32, pass.pending_rgba[i], 16);
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (!w || pass.color[i]->w < w) w = pass.color[i]->w;
        if (!h || pass.color[i]->h < h) h = pass.color[i]->h;
        pass.color[i]->busy = pass.color[i]->written = g.serial;
    }
    memset(&da, 0, sizeof da);
    da.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
    sa = da;
    if (pass.depth) {
        da.imageView = pass.depth_view;
        dlay(pass.depth, dhome_on() ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL);
        da.imageLayout = s_rp ? VK_IMAGE_LAYOUT_GENERAL : pass.depth->lay;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        sa = da;
        da.loadOp = (pass.pending_ds & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        sa.loadOp = (pass.pending_ds & VK_IMAGE_ASPECT_STENCIL_BIT) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        da.clearValue.depthStencil.depth = sa.clearValue.depthStencil.depth = pass.pending_depth;
        da.clearValue.depthStencil.stencil = sa.clearValue.depthStencil.stencil = pass.pending_stencil;
        if (!w || pass.depth->w < w) w = pass.depth->w;
        if (!h || pass.depth->h < h) h = pass.depth->h;
        pass.depth->busy = pass.depth->written = g.serial;
    }
    pass_log_begin(w, h, pass.ncolor, pass.ncolor && pass.color[0] ? (uint32_t)pass.color[0]->format : 0,
                   pass.depth ? (uint32_t)pass.depth->format : 0, (pass.pending_color & 1u) != 0,
                   (pass.pending_ds & VK_IMAGE_ASPECT_DEPTH_BIT) != 0, st.draws,
                   (const uint64_t[4]){ (uint64_t)(uintptr_t)pass.color[0], (uint64_t)pass.color_view[0],
                                        (uint64_t)(uintptr_t)pass.depth, (uint64_t)pass.depth_view });
    pass.pending_color = 0;
    pass.pending_ds = 0;
    if (!w || !h) return 0;
    pt_seg_begin(1);
    pass_barrier();
    pt_seg_end();
    ri.renderArea.extent.width = w;
    ri.renderArea.extent.height = h;
    ri.layerCount = 1;
    ri.colorAttachmentCount = pass.ncolor;
    ri.pColorAttachments = ca;
    ri.pDepthAttachment = pass.depth ? &da : NULL;
    ri.pStencilAttachment = pass.depth && (pass.depth->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? &sa : NULL;
    if (s_rp) {
        RPKey rk;
        VkImageView v[5];
        VkClearValue cv[5];
        VkRenderPassBeginInfo bi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        uint32_t nv = 0, vw, vh;
        memset(&rk, 0, sizeof rk);
        rk.ncolor = pass.ncolor;
        rk.samples = pass.ncolor && pass.color[0] ? pass.color[0]->samples : pass.depth ? pass.depth->samples : 1;
        for (i = 0; i < pass.ncolor; i++) {
            if (!pass.color[i]) continue;
            rk.cfmt[i] = pass.color[i]->format;
            if (ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) rk.cload |= 1u << i;
            view_size(pass.color[i], pass.color_view[i], &vw, &vh);
            if (vw < w) w = vw;
            if (vh < h) h = vh;
            cv[nv].color = ca[i].clearValue.color;
            v[nv++] = ca[i].imageView;
        }
        if (pass.depth) {
            rk.dfmt = pass.depth->format;
            rk.dload = da.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
            rk.sload = sa.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
            view_size(pass.depth, pass.depth_view, &vw, &vh);
            if (vw < w) w = vw;
            if (vh < h) h = vh;
            cv[nv].depthStencil = da.clearValue.depthStencil;
            v[nv++] = da.imageView;
        }
        bi.renderPass = get_rp(&rk);
        bi.framebuffer = bi.renderPass ? get_fb(bi.renderPass, v, nv, w, h) : VK_NULL_HANDLE;
        if (!bi.framebuffer) return 0;
        bi.renderArea.extent.width = w;
        bi.renderArea.extent.height = h;
        bi.clearValueCount = nv;
        bi.pClearValues = cv;
        pass_time_mark(0, w, h, pass.ncolor, pass.ncolor && pass.color[0] ? (uint32_t)pass.color[0]->format : 0,
                       pass.depth ? (uint32_t)pass.depth->format : 0);
        vkCmdBeginRenderPass(vkr_cmd(), &bi, VK_SUBPASS_CONTENTS_INLINE);
    } else {
        pass_time_mark(0, w, h, pass.ncolor, pass.ncolor && pass.color[0] ? (uint32_t)pass.color[0]->format : 0,
                       pass.depth ? (uint32_t)pass.depth->format : 0);
        g.begin_rendering(vkr_cmd(), &ri);
    }
    pass.active = 1;
    pass.w = w;
    pass.h = h;
    if (pass.ncolor == 1 && pass.color[0] && pass.depth && !pass.depth_off) {
        s_pair_c = pass.color[0]; s_pair_cv = pass.color_view[0];
        s_pair_d = pass.depth; s_pair_dv = pass.depth_view;
    }
    st.passes++;
    query_resume();
    return 1;
}

/* clears that never got a pass (targets changed or a transfer came first) */
static void flush_pending_clears(void)
{
    uint32_t i;
    uint32_t colors = pass.pending_color;
    VkImageAspectFlags ds = pass.pending_ds;
    if (!colors && !ds) return;
    pass.pending_color = 0;
    pass.pending_ds = 0;
    barrier();
    for (i = 0; i < pass.ncolor; i++)
        if ((colors & (1u << i)) && pass.color[i]) {
            VkClearColorValue cv;
            VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            memcpy(cv.float32, pass.pending_rgba[i], 16);
            vkCmdClearColorImage(vkr_cmd(), pass.color[i]->img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &r);
            pass.color[i]->busy = pass.color[i]->written = g.serial;
        }
    if (ds && pass.depth) {
        VkClearDepthStencilValue dv = { pass.pending_depth, pass.pending_stencil };
        VkImageSubresourceRange r = { ds & pass.depth->aspect, 0, 1, 0, 1 };
        dlay(pass.depth, dclear_layout());
        vkCmdClearDepthStencilImage(vkr_cmd(), pass.depth->img, pass.depth->lay, &dv, 1, &r);
        pass.depth->busy = pass.depth->written = g.serial;
    }
}

void vkr_clear_targets(uint32_t color_mask, const float rgba[4], VkImageAspectFlags ds, float depth, uint32_t stencil,
                       const VkRect2D *rect)
{
    uint32_t i, w = 0, h = 0;
    for (i = 0; i < pass.ncolor; i++)
        if (pass.color[i]) { if (!w || pass.color[i]->w < w) w = pass.color[i]->w; if (!h || pass.color[i]->h < h) h = pass.color[i]->h; }
    if (pass.depth) { if (!w || pass.depth->w < w) w = pass.depth->w; if (!h || pass.depth->h < h) h = pass.depth->h; }
    if (!pass.depth || pass.depth_off) ds = 0;
    else ds &= pass.depth->aspect;
    color_mask &= (1u << pass.ncolor) - 1;
    if (!color_mask && !ds) return;
    /* a whole-target clear before the pass begins: the pass's load op */
    if (!pass.active && (!rect || (rect->offset.x <= 0 && rect->offset.y <= 0 &&
                                   rect->offset.x + (int32_t)rect->extent.width >= (int32_t)w &&
                                   rect->offset.y + (int32_t)rect->extent.height >= (int32_t)h))) {
        for (i = 0; i < 4; i++)
            if (color_mask & (1u << i)) { pass.pending_color |= 1u << i; memcpy(pass.pending_rgba[i], rgba, 16); }
        if (ds) {
            pass.pending_ds |= ds;
            if (ds & VK_IMAGE_ASPECT_DEPTH_BIT) pass.pending_depth = depth;
            if (ds & VK_IMAGE_ASPECT_STENCIL_BIT) pass.pending_stencil = stencil;
        }
        return;
    }
    if (!begin_pass()) return;
    {
        VkClearAttachment ca[5];
        VkClearRect cr;
        uint32_t n = 0;
        for (i = 0; i < pass.ncolor; i++)
            if ((color_mask & (1u << i)) && pass.color[i]) {
                ca[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                ca[n].colorAttachment = i;
                memcpy(ca[n].clearValue.color.float32, rgba, 16);
                n++;
            }
        if (ds) {
            ca[n].aspectMask = ds;
            ca[n].colorAttachment = 0;
            ca[n].clearValue.depthStencil.depth = depth;
            ca[n].clearValue.depthStencil.stencil = stencil;
            n++;
        }
        if (rect) {
            int32_t x0 = rect->offset.x > 0 ? rect->offset.x : 0, y0 = rect->offset.y > 0 ? rect->offset.y : 0;
            int32_t x1 = rect->offset.x + (int32_t)rect->extent.width, y1 = rect->offset.y + (int32_t)rect->extent.height;
            if (x1 > (int32_t)pass.w) x1 = (int32_t)pass.w;
            if (y1 > (int32_t)pass.h) y1 = (int32_t)pass.h;
            if (x1 <= x0 || y1 <= y0) return;
            cr.rect.offset.x = x0; cr.rect.offset.y = y0;
            cr.rect.extent.width = (uint32_t)(x1 - x0); cr.rect.extent.height = (uint32_t)(y1 - y0);
        } else {
            cr.rect.offset.x = cr.rect.offset.y = 0;
            cr.rect.extent.width = pass.w;
            cr.rect.extent.height = pass.h;
        }
        cr.baseArrayLayer = 0;
        cr.layerCount = 1;
        if (n) vkCmdClearAttachments(vkr_cmd(), n, ca, 1, &cr);
    }
}

/* ======================================================================== */
/* buffers and the transient ring                                           */
/* ======================================================================== */
static int make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, int host, VkBuffer *buf, VkDeviceMemory *mem,
                       uint8_t **ptr)
{
    VkBufferCreateInfo ci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryRequirements req;
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ci.size = size ? size : 4;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(vkr.dev, &ci, NULL, buf) != VK_SUCCESS) return 0;
    vkGetBufferMemoryRequirements(vkr.dev, *buf, &req);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = host == 3
        ? mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
        : host == 2
        ? mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                   VK_MEMORY_PROPERTY_HOST_CACHED_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
        : host ? mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
               : mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(vkr.dev, &ai, NULL, mem) != VK_SUCCESS) {
        vkDestroyBuffer(vkr.dev, *buf, NULL);
        return 0;
    }
    vkBindBufferMemory(vkr.dev, *buf, *mem, 0);
    if (ptr) {
        *ptr = NULL;
        if (host) vkMapMemory(vkr.dev, *mem, 0, VK_WHOLE_SIZE, 0, (void **)ptr);
    }
    return 1;
}

#define ALL_BUFFER_USAGE (VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | \
    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | \
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT)

VkrBuffer *vkr_buffer_create(VkDeviceSize size, int host_visible)
{
    VkrBuffer *b = (VkrBuffer *)calloc(1, sizeof *b);
    if (!b) return NULL;
    b->size = size;
    if (!make_buffer(size, ALL_BUFFER_USAGE, host_visible, &b->buf, &b->mem, &b->ptr)) { free(b); return NULL; }
    return b;
}

static void buffer_free_fn(void *p)
{
    VkrBuffer *b = (VkrBuffer *)p;
    vkDestroyBuffer(vkr.dev, b->buf, NULL);
    vkFreeMemory(vkr.dev, b->mem, NULL);
    free(b);
}
void vkr_buffer_release(VkrBuffer *b) { if (b) vkr_defer(buffer_free_fn, b); }

/* The ring: chunks of host memory handed out per batch, reused once their batch is done. */
#define RING_CHUNK (4u << 20)
typedef struct Chunk { struct Chunk *next; VkBuffer buf; VkDeviceMemory mem; uint8_t *ptr; VkDeviceSize size, used;
                       uint64_t serial; } Chunk;
static Chunk *s_chunks_busy, *s_chunks_free, *s_chunk_cur;
/* the ring chunk a buffer is (the draw trace reads indices back) */
static Chunk *ring_chunk(VkBuffer b)
{
    Chunk *lists[3], *c;
    int i;
    lists[0] = s_chunk_cur; lists[1] = s_chunks_busy; lists[2] = s_chunks_free;
    if (s_chunk_cur && s_chunk_cur->buf == b) return s_chunk_cur;
    for (i = 1; i < 3; i++) for (c = lists[i]; c; c = c->next) if (c->buf == b) return c;
    return NULL;
}

static void ring_retire(void)
{
    Chunk **p = &s_chunks_busy;
    /* the current chunk belongs to the batch just sent */
    if (s_chunk_cur) { s_chunk_cur->serial = g.serial - 1; s_chunk_cur->next = s_chunks_busy; s_chunks_busy = s_chunk_cur; s_chunk_cur = NULL; }
    while (*p) {
        Chunk *c = *p;
        if (c->serial <= g.completed) { *p = c->next; c->used = 0; c->next = s_chunks_free; s_chunks_free = c; }
        else p = &c->next;
    }
}

void *vkr_ring_alloc(VkDeviceSize n, VkDeviceSize align, VkBuffer *buf, VkDeviceSize *off)
{
    VkDeviceSize at;
    if (align < 16) align = 16;
    if (align < vkr.props.limits.minUniformBufferOffsetAlignment) align = vkr.props.limits.minUniformBufferOffsetAlignment;
    if (s_chunk_cur) {
        at = (s_chunk_cur->used + align - 1) & ~(align - 1);
        if (at + n <= s_chunk_cur->size) goto take;
        s_chunk_cur->serial = g.serial;
        s_chunk_cur->next = s_chunks_busy;
        s_chunks_busy = s_chunk_cur;
        s_chunk_cur = NULL;
    }
    {
        Chunk **p = &s_chunks_free;
        while (*p && (*p)->size < n) p = &(*p)->next;
        if (*p) { s_chunk_cur = *p; *p = s_chunk_cur->next; }
        else {
            Chunk *c = (Chunk *)calloc(1, sizeof *c);
            if (!c) return NULL;
            c->size = n > RING_CHUNK ? n : RING_CHUNK;
            if (!make_buffer(c->size, ALL_BUFFER_USAGE, 1, &c->buf, &c->mem, &c->ptr)) { free(c); return NULL; }
            s_chunk_cur = c;
        }
        s_chunk_cur->used = 0;
        at = 0;
    }
take:
    s_chunk_cur->used = at + n;
    *buf = s_chunk_cur->buf;
    *off = at;
    return s_chunk_cur->ptr + at;
}

void vkr_buffer_update(VkrBuffer *b, VkDeviceSize off, const void *data, VkDeviceSize n)
{
    if (!b || !n) return;
    if (b->ptr && b->busy <= g.completed) { memcpy(b->ptr + off, data, n); return; }
    {
        VkBuffer src;
        VkDeviceSize soff;
        void *p = vkr_ring_alloc(n, 16, &src, &soff);
        VkBufferCopy bc;
        if (!p) return;
        memcpy(p, data, n);
        bc.srcOffset = soff; bc.dstOffset = off; bc.size = n;
        vkCmdCopyBuffer(outside(), src, b->buf, 1, &bc);
        b->busy = b->written = g.serial;
    }
}

/* ======================================================================== */
/* images                                                                   */
/* ======================================================================== */
#define MAX_SUBVIEWS 24
typedef struct {
    VkImageView view;
    VkImageViewType type;
    VkFormat format;
    VkImageAspectFlags aspect;
    uint32_t level, nlevels, layer, nlayers;
    int alpha_one;
} SubView;
typedef struct {
    VkrImage im;
    SubView sub[MAX_SUBVIEWS];
    int nsub;
    int live_ix;                /* index in s_live (the draw trace finds a view's image there) */
} ImageX;
static ImageX **s_live;
static int s_nlive, s_live_cap;
static void live_add(ImageX *x)
{
    if (s_nlive == s_live_cap) {
        int cap = s_live_cap ? s_live_cap * 2 : 1024;
        ImageX **n = (ImageX **)realloc(s_live, sizeof *n * cap);
        if (!n) { x->live_ix = -1; return; }
        s_live = n; s_live_cap = cap;
    }
    x->live_ix = s_nlive;
    s_live[s_nlive++] = x;
}
static void live_remove(ImageX *x)
{
    if (x->live_ix < 0 || x->live_ix >= s_nlive || s_live[x->live_ix] != x) return;
    s_live[x->live_ix] = s_live[--s_nlive];
    s_live[x->live_ix]->live_ix = x->live_ix;
}

static VkImageView make_view(VkImage img, VkImageViewType type, VkFormat f, VkImageAspectFlags aspect, uint32_t level,
                             uint32_t nlevels, uint32_t layer, uint32_t nlayers, int alpha_one)
{
    VkImageViewCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkImageView v = VK_NULL_HANDLE;
    ci.image = img;
    ci.viewType = type;
    ci.format = f;
    ci.components.r = ci.components.g = ci.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
    ci.components.a = alpha_one ? VK_COMPONENT_SWIZZLE_ONE : VK_COMPONENT_SWIZZLE_IDENTITY;
    ci.subresourceRange.aspectMask = aspect;
    ci.subresourceRange.baseMipLevel = level;
    ci.subresourceRange.levelCount = nlevels;
    ci.subresourceRange.baseArrayLayer = layer;
    ci.subresourceRange.layerCount = nlayers;
    if (vkCreateImageView(vkr.dev, &ci, NULL, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    return v;
}

static int is_depth_format(VkFormat f)
{
    return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D32_SFLOAT ||
           f == VK_FORMAT_D16_UNORM;
}
static int has_stencil(VkFormat f) { return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT; }

static VkrImage *image_create(uint32_t w, uint32_t h, uint32_t levels, uint32_t layers, VkFormat format, uint32_t flags,
                           uint32_t samples)
{
    ImageX *x = (ImageX *)calloc(1, sizeof *x);
    VkrImage *im = &x->im;
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkMemoryRequirements req;
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkImageMemoryBarrier ib = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    int depth = is_depth_format(format);
    if (!x) return NULL;
    if (format == VK_FORMAT_D24_UNORM_S8_UINT && (!vkr.has_d24s8 || vkr_rz())) format = VK_FORMAT_D32_SFLOAT_S8_UINT;
    im->format = format;
    im->w = w ? w : 1;
    im->h = h ? h : 1;
    im->levels = levels ? levels : 1;
    im->layers = layers ? layers : 1;
    im->flags = flags;
    im->samples = samples ? samples : 1;
    im->refs = 1;
    im->aspect = depth ? (VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(format) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0))
                       : VK_IMAGE_ASPECT_COLOR_BIT;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent.width = im->w;
    ci.extent.height = im->h;
    ci.extent.depth = 1;
    ci.mipLevels = im->levels;
    ci.arrayLayers = im->layers;
    ci.samples = (VkSampleCountFlagBits)im->samples;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (flags & VKR_IMG_SAMPLED) ci.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (flags & VKR_IMG_COLOR) ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (depth) ci.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (flags & VKR_IMG_STORAGE) ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    {   /* VKR_NO_AFBC=1 (test): storage usage on every colour image whose format allows it, which keeps Mali from
         * compressing it */
        static int no_afbc = -1;
        if (no_afbc < 0) no_afbc = getenv("VKR_NO_AFBC") && getenv("VKR_NO_AFBC")[0] == '1';
        if (no_afbc && !depth) {
            VkFormatProperties fp;
            vkGetPhysicalDeviceFormatProperties(vkr.phys, format, &fp);
            if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        }
    }
    if (flags & VKR_IMG_CUBE) ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    {   /* Colour images mutable-format or not. Adreno drops UBWC framebuffer compression on mutable images
         * (Moto G 5G, Adreno 619 at 2x: about 10% less GPU time a frame without the flag); this renderer never
         * views an image in another format. Off on Qualcomm only, so other GPUs (the onn's Mali) are unchanged.
         * VKR_MUTABLE=0 / =1 forces it either way (test). */
        static int mut = -1;
        if (mut < 0) {
            const char *e = getenv("VKR_MUTABLE");
            mut = e && e[0] ? e[0] != '0' : vkr.props.vendorID != 0x5143;
            VKR_LOG("colour images %smutable\n", mut ? "" : "not ");
        }
        if (!depth && mut) ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    pthread_mutex_lock(&g.lock);
    if (vkCreateImage(vkr.dev, &ci, NULL, &im->img) != VK_SUCCESS) {
        pthread_mutex_unlock(&g.lock);
        VKR_LOG("image %ux%u format %d failed\n", w, h, (int)format);
        free(x);
        return NULL;
    }
    vkGetImageMemoryRequirements(vkr.dev, im->img, &req);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (vkAllocateMemory(vkr.dev, &ai, NULL, &im->mem) != VK_SUCCESS) {
        vkDestroyImage(vkr.dev, im->img, NULL);
        pthread_mutex_unlock(&g.lock);
        VKR_LOG("out of memory for a %ux%u image\n", w, h);
        free(x);
        return NULL;
    }
    vkBindImageMemory(vkr.dev, im->img, im->mem, 0);
    if (flags & (VKR_IMG_SAMPLED | VKR_IMG_STORAGE)) {
        VkImageAspectFlags a = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        im->view = make_view(im->img, (flags & VKR_IMG_CUBE) ? VK_IMAGE_VIEW_TYPE_CUBE
                                    : im->layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
                             format, a, 0, im->levels, 0, (flags & VKR_IMG_CUBE) ? 6 : im->layers, 0);
        if (depth) {
            im->depth_view = im->view;
            if (has_stencil(format))
                im->stencil_view = make_view(im->img, VK_IMAGE_VIEW_TYPE_2D, format, VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1, 0);
        }
    }
    if (flags & VKR_IMG_COLOR)
        im->target = make_view(im->img, VK_IMAGE_VIEW_TYPE_2D, format, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1, 0);
    else if (depth)
        im->target = make_view(im->img, VK_IMAGE_VIEW_TYPE_2D, format, im->aspect, 0, 1, 0, 1, 0);
    pthread_mutex_unlock(&g.lock);
    /* into GENERAL once */
    vkr_end_pass();
    ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    im->lay = VK_IMAGE_LAYOUT_GENERAL;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = im->img;
    ib.subresourceRange.aspectMask = im->aspect;
    ib.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    ib.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
    vkCmdPipelineBarrier(vkr_cmd(), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL,
                         0, NULL, 1, &ib);
    live_add(x);
    return im;
}
VkrImage *vkr_image_create(uint32_t w, uint32_t h, uint32_t levels, uint32_t layers, VkFormat format, uint32_t flags,
                           uint32_t samples)
{
    double t = now_ms();
    VkrImage *im = image_create(w, h, levels, layers, format, flags, samples);
    vkr_t1(VKR_T_IMAGE, t);
    return im;
}

VkrImage *vkr_image_create_bc(uint32_t w, uint32_t h, uint32_t levels, uint32_t layers, VkFormat bc_format,
                              uint32_t flags)
{
    VkrImage *im;
    int srgb = bc_format == VK_FORMAT_BC1_RGBA_SRGB_BLOCK || bc_format == VK_FORMAT_BC2_SRGB_BLOCK ||
               bc_format == VK_FORMAT_BC3_SRGB_BLOCK || bc_format == VK_FORMAT_BC7_SRGB_BLOCK;
    if (vkr.has_bc) return vkr_image_create(w, h, levels, layers, bc_format, flags, 1);
    im = vkr_image_create(w, h, levels, layers, srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM, flags, 1);
    if (im) im->bc_format = bc_format;
    return im;
}

void vkr_image_ref(VkrImage *im) { if (im) im->refs++; }

static void image_free_fn(void *p)
{
    ImageX *x = (ImageX *)p;
    int i;
    live_remove(x);
    if (s_rp) {
        for (i = 0; i < x->nsub; i++) fb_forget_view(x->sub[i].view);
        if (x->im.target) fb_forget_view(x->im.target);
        if (x->im.view) fb_forget_view(x->im.view);
    }
    for (i = 0; i < x->nsub; i++) vkDestroyImageView(vkr.dev, x->sub[i].view, NULL);
    if (x->im.view) vkDestroyImageView(vkr.dev, x->im.view, NULL);
    if (x->im.target) vkDestroyImageView(vkr.dev, x->im.target, NULL);
    if (x->im.stencil_view) vkDestroyImageView(vkr.dev, x->im.stencil_view, NULL);
    vkDestroyImage(vkr.dev, x->im.img, NULL);
    vkFreeMemory(vkr.dev, x->im.mem, NULL);
    free(x);
}

void vkr_image_release(VkrImage *im)
{
    if (!im || --im->refs > 0) return;
    {
        uint32_t i;
        for (i = 0; i < 4; i++) if (pass.color[i] == im) { vkr_end_pass(); pass.color[i] = NULL; }
        if (pass.depth == im) { vkr_end_pass(); pass.depth = NULL; pass.depth_off = 0; }
        if (s_pair_c == im || s_pair_d == im) s_pair_c = s_pair_d = NULL;
    }
    vkr_defer(image_free_fn, (ImageX *)im);
}

VkImageView vkr_image_subview(VkrImage *im, VkImageViewType type, VkFormat format, VkImageAspectFlags aspect,
                              uint32_t level, uint32_t nlevels, uint32_t layer, uint32_t nlayers, int alpha_one)
{
    ImageX *x = (ImageX *)im;
    int i;
    VkImageView v;
    if (!format) format = im->format;
    if (im->bc_format) format = im->format;     /* decoded storage */
    for (i = 0; i < x->nsub; i++) {
        SubView *s = &x->sub[i];
        if (s->type == type && s->format == format && s->aspect == aspect && s->level == level && s->nlevels == nlevels &&
            s->layer == layer && s->nlayers == nlayers && s->alpha_one == alpha_one)
            return s->view;
    }
    v = make_view(im->img, type, format, aspect, level, nlevels, layer, nlayers, alpha_one);
    if (!v) return VK_NULL_HANDLE;
    if (x->nsub == MAX_SUBVIEWS) {      /* full: drop the oldest once the GPU is done with it */
        VkImageView *old = (VkImageView *)malloc(sizeof *old);
        extern void vkr_view_free_fn(void *);
        if (old) { *old = x->sub[0].view; vkr_defer(vkr_view_free_fn, old); }
        memmove(&x->sub[0], &x->sub[1], sizeof x->sub[0] * (MAX_SUBVIEWS - 1));
        x->nsub--;
    }
    x->sub[x->nsub].view = v;
    x->sub[x->nsub].type = type;
    x->sub[x->nsub].format = format;
    x->sub[x->nsub].aspect = aspect;
    x->sub[x->nsub].level = level;
    x->sub[x->nsub].nlevels = nlevels;
    x->sub[x->nsub].layer = layer;
    x->sub[x->nsub].nlayers = nlayers;
    x->sub[x->nsub].alpha_one = alpha_one;
    x->nsub++;
    return v;
}
void vkr_view_free_fn(void *p)
{
    if (s_rp) fb_forget_view(*(VkImageView *)p);
    vkDestroyImageView(vkr.dev, *(VkImageView *)p, NULL);
    free(p);
}

static void view_size(VkrImage *im, VkImageView v, uint32_t *w, uint32_t *h)
{
    ImageX *x = (ImageX *)im;
    uint32_t level = 0;
    int i;
    for (i = 0; i < x->nsub; i++) if (x->sub[i].view == v) level = x->sub[i].level;
    *w = im->w >> level ? im->w >> level : 1;
    *h = im->h >> level ? im->h >> level : 1;
}

/* is this view one of the image's own (its default views or a subview)? */
static int image_has_view(VkrImage *im, VkImageView v)
{
    ImageX *x = (ImageX *)im;
    int i;
    if (!im || !v) return 0;
    if (v == im->view || v == im->target || v == im->depth_view || v == im->stencil_view) return 1;
    for (i = 0; i < x->nsub; i++) if (x->sub[i].view == v) return 1;
    return 0;
}

/* D3D11's rule: a texture bound as the render target is unbound as a shader input, so a shader reading it reads
 * zeros. The PC renderer relies on it; in Vulkan the read would be a feedback loop, which stalls a Mali GPU until
 * its watchdog cancels the job (render-to-texture draws in a match). So such a slot reads the placeholder.
 * VKR_ALLOW_FEEDBACK=1: keep the read (test). */
static VkImageView no_feedback(VkImageView v)
{
    static int allow = -1;
    static unsigned logged;
    uint32_t i;
    if (!v || !pass.active) return v;
    if (allow < 0) allow = getenv("VKR_ALLOW_FEEDBACK") && getenv("VKR_ALLOW_FEEDBACK")[0] == '1';
    if (allow) return v;
    for (i = 0; i < pass.ncolor; i++)
        if (pass.color[i] && image_has_view(pass.color[i], v)) goto hazard;
    if (pass.depth && image_has_view(pass.depth, v)) goto hazard;
    return v;
hazard:
    st.feedback++;
    if (logged < 5) { logged++; VKR_LOG("a draw samples its own render target (%ux%u): it reads zeros, as in D3D11\n", pass.w, pass.h); }
    return VK_NULL_HANDLE;
}

static uint32_t bc_number(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: case VK_FORMAT_BC1_RGB_UNORM_BLOCK: return 1;
    /* ETC2 (vk_tex_pack.c's hi-res textures): uploaded as whole blocks like native BC, 8 and 16 bytes a block */
    case VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK: return 1;
    case VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK: return 3;
    case VK_FORMAT_BC2_UNORM_BLOCK: case VK_FORMAT_BC2_SRGB_BLOCK: return 2;
    case VK_FORMAT_BC3_UNORM_BLOCK: case VK_FORMAT_BC3_SRGB_BLOCK: return 3;
    case VK_FORMAT_BC4_UNORM_BLOCK: return 4;
    case VK_FORMAT_BC5_UNORM_BLOCK: return 5;
    case VK_FORMAT_BC7_UNORM_BLOCK: case VK_FORMAT_BC7_SRGB_BLOCK: return 7;
    default: return 0;
    }
}

static uint32_t format_bytes(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_UINT: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_R16_SINT:
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16: case VK_FORMAT_B4G4R4A4_UNORM_PACK16: case VK_FORMAT_A4R4G4B4_UNORM_PACK16:
    case VK_FORMAT_B5G6R5_UNORM_PACK16: case VK_FORMAT_R16_UNORM: case VK_FORMAT_D16_UNORM: return 2;
    case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return 8;
    case VK_FORMAT_R32G32B32_SFLOAT: return 12;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    default: return 4;
    }
}

void vkr_image_upload(VkrImage *im, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                      const void *data, uint32_t pitch)
{
    VkBufferImageCopy bc;
    VkBuffer src;
    VkDeviceSize off;
    uint8_t *dst;
    uint32_t r, lw = im->w >> level, lh = im->h >> level;
    uint32_t bc_n = im->bc_format ? bc_number(im->bc_format) : bc_number(im->format);
    if (!lw) lw = 1;
    if (!lh) lh = 1;
    if (!w || !h) return;
    if (x >= lw || y >= lh || level >= im->levels || layer >= im->layers) return;
    memset(&bc, 0, sizeof bc);
    if (im->bc_format) {                    /* decoded here */
        uint32_t bw = (w + 3) & ~3u, bh = (h + 3) & ~3u;
        dst = (uint8_t *)vkr_ring_alloc((VkDeviceSize)bw * bh * 4, 16, &src, &off);
        if (!dst) return;
        vkd_bc_decode((int)bc_n, (const uint8_t *)data, pitch, w, h, dst, bw * 4);
        bc.bufferRowLength = bw;
        st.upload_bytes += (uint64_t)bw * bh * 4;
        /* the copy stays inside the level, as the native BC path's does: a copy past the edge is out of bounds,
         * and on Mali it can wreck the image's compression headers so that sampling it hangs the GPU */
        if (x + w > lw || y + h > lh) {
            static unsigned logged;
            if (logged < 10) { logged++; VKR_LOG("decoded upload %ux%u at %u,%u past level %u (%ux%u): clamped\n", w, h, x, y, level, lw, lh); }
            if (x + w > lw) w = lw - x;
            if (y + h > lh) h = lh - y;
        }
    } else if (bc_n) {                      /* native BC: whole blocks */
        uint32_t bsize = (bc_n == 1 || bc_n == 4) ? 8 : 16, row = ((w + 3) / 4) * bsize, rows = (h + 3) / 4;
        dst = (uint8_t *)vkr_ring_alloc((VkDeviceSize)row * rows, 16, &src, &off);
        if (!dst) return;
        for (r = 0; r < rows; r++) memcpy(dst + (size_t)r * row, (const uint8_t *)data + (size_t)r * pitch, row);
        bc.bufferRowLength = ((w + 3) / 4) * 4;
        if (x + ((w + 3) & ~3u) > lw) w = lw - x; else w = (w + 3) & ~3u;
        if (y + ((h + 3) & ~3u) > lh) h = lh - y; else h = (h + 3) & ~3u;
        st.upload_bytes += (uint64_t)row * rows;
    } else {
        uint32_t row = w * format_bytes(im->format);
        dst = (uint8_t *)vkr_ring_alloc((VkDeviceSize)row * h, 16, &src, &off);
        if (!dst) return;
        if (pitch == row) memcpy(dst, data, (size_t)row * h);
        else for (r = 0; r < h; r++) memcpy(dst + (size_t)r * row, (const uint8_t *)data + (size_t)r * pitch, row);
        bc.bufferRowLength = w;
        st.upload_bytes += (uint64_t)row * h;
    }
    bc.bufferOffset = off;
    bc.imageSubresource.aspectMask = (im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    bc.imageSubresource.mipLevel = level;
    bc.imageSubresource.baseArrayLayer = layer;
    bc.imageSubresource.layerCount = 1;
    bc.imageOffset.x = (int32_t)x;
    bc.imageOffset.y = (int32_t)y;
    bc.imageExtent.width = w;
    bc.imageExtent.height = h;
    bc.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(outside_g(im, NULL), src, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &bc);
    im->busy = im->written = g.serial;
    st.uploads++;
}

void vkr_image_upload_depth(VkrImage *im, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *d24s8,
                            uint32_t pitch)
{
    VkBufferImageCopy bc[2];
    VkBuffer src;
    VkDeviceSize off;
    uint32_t r, c, n = 1;
    int f32 = im->format == VK_FORMAT_D32_SFLOAT_S8_UINT || im->format == VK_FORMAT_D32_SFLOAT;
    VkDeviceSize dbytes = ((VkDeviceSize)w * h * 4 + 15) & ~15ull;
    uint8_t *p;
    if (!w || !h || !(im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return;
    p = (uint8_t *)vkr_ring_alloc(dbytes + (VkDeviceSize)w * h, 16, &src, &off);
    if (!p) return;
    for (r = 0; r < h; r++) {
        const uint32_t *in = (const uint32_t *)((const uint8_t *)d24s8 + (size_t)r * pitch);
        uint32_t *d = (uint32_t *)p + (size_t)r * w;
        uint8_t *s = p + dbytes + (size_t)r * w;
        for (c = 0; c < w; c++) {
            uint32_t v = in[c] & 0x00FFFFFFu;
            if (f32) { float f = vkr_depth_enc((float)v / 16777215.0f); memcpy(&d[c], &f, 4); }
            else d[c] = v;
            s[c] = (uint8_t)(in[c] >> 24);
        }
    }
    memset(bc, 0, sizeof bc);
    bc[0].bufferOffset = off;
    bc[0].bufferRowLength = w;
    bc[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    bc[0].imageSubresource.layerCount = 1;
    bc[0].imageOffset.x = (int32_t)x;
    bc[0].imageOffset.y = (int32_t)y;
    bc[0].imageExtent.width = w;
    bc[0].imageExtent.height = h;
    bc[0].imageExtent.depth = 1;
    if (im->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) {
        bc[1] = bc[0];
        bc[1].bufferOffset = off + dbytes;
        bc[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        n = 2;
    }
    vkCmdCopyBufferToImage(outside_g(im, NULL), src, im->img, VK_IMAGE_LAYOUT_GENERAL, n, bc);
    im->busy = im->written = g.serial;
    st.uploads++;
}

void vkr_image_copy(VkrImage *dst, uint32_t dlevel, uint32_t dlayer, int32_t dx, int32_t dy, VkrImage *src,
                    uint32_t slevel, uint32_t slayer, int32_t sx, int32_t sy, uint32_t w, uint32_t h)
{
    VkImageCopy ic;
    if (!dst || !src || !w || !h) return;
    if (s_pt > 0 && getenv("VKR_PASS_TIME")[0] == '2') {   /* VKR_PASS_TIME=2: who copies what */
        static void *who[16]; static unsigned n[16], px[16]; static unsigned calls;
        void *ra = __builtin_return_address(0);
        int i;
        for (i = 0; i < 16 && who[i] && who[i] != ra; i++) {}
        if (i < 16) { who[i] = ra; n[i]++; px[i] = w * h; }
        if (++calls % 1200 == 0)
            for (i = 0; i < 16 && who[i]; i++) fprintf(stderr, "[PASSTIME] copy caller %p: %u copies, %u px\n", who[i], n[i], px[i]);
    }
    memset(&ic, 0, sizeof ic);
    ic.srcSubresource.aspectMask = src->aspect;
    ic.srcSubresource.mipLevel = slevel;
    ic.srcSubresource.baseArrayLayer = slayer;
    ic.srcSubresource.layerCount = 1;
    ic.dstSubresource = ic.srcSubresource;
    ic.dstSubresource.aspectMask = dst->aspect;
    ic.dstSubresource.mipLevel = dlevel;
    ic.dstSubresource.baseArrayLayer = dlayer;
    ic.srcOffset.x = sx; ic.srcOffset.y = sy;
    ic.dstOffset.x = dx; ic.dstOffset.y = dy;
    ic.extent.width = w; ic.extent.height = h; ic.extent.depth = 1;
    vkCmdCopyImage(outside_g(src, dst), src->img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    dst->busy = dst->written = src->busy = g.serial;
}

void vkr_image_blit(VkrImage *dst, uint32_t dlevel, int32_t dx0, int32_t dy0, int32_t dx1, int32_t dy1, VkrImage *src,
                    uint32_t slevel, int32_t sx0, int32_t sy0, int32_t sx1, int32_t sy1, VkFilter f)
{
    VkImageBlit b;
    memset(&b, 0, sizeof b);
    b.srcSubresource.aspectMask = src->aspect;
    b.srcSubresource.mipLevel = slevel;
    b.srcSubresource.layerCount = 1;
    b.dstSubresource = b.srcSubresource;
    b.dstSubresource.aspectMask = dst->aspect;
    b.dstSubresource.mipLevel = dlevel;
    b.srcOffsets[0].x = sx0; b.srcOffsets[0].y = sy0; b.srcOffsets[1].x = sx1; b.srcOffsets[1].y = sy1; b.srcOffsets[1].z = 1;
    b.dstOffsets[0].x = dx0; b.dstOffsets[0].y = dy0; b.dstOffsets[1].x = dx1; b.dstOffsets[1].y = dy1; b.dstOffsets[1].z = 1;
    vkCmdBlitImage(outside_g(src, dst), src->img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, f);
    dst->busy = dst->written = src->busy = g.serial;
}

void vkr_image_resolve(VkrImage *dst, VkrImage *src)
{
    if (src->samples <= 1) { vkr_image_copy(dst, 0, 0, 0, 0, src, 0, 0, 0, 0, src->w, src->h); return; }
    {
        VkImageResolve r;
        memset(&r, 0, sizeof r);
        r.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        r.srcSubresource.layerCount = 1;
        r.dstSubresource = r.srcSubresource;
        r.extent.width = src->w; r.extent.height = src->h; r.extent.depth = 1;
        vkCmdResolveImage(outside_g(src, dst), src->img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        dst->busy = dst->written = src->busy = g.serial;
    }
}

void vkr_image_gen_mips(VkrImage *im)
{
    uint32_t l, m;
    for (l = 0; l < im->layers; l++)
        for (m = 1; m < im->levels; m++) {
            int32_t sw = (int32_t)(im->w >> (m - 1)), sh = (int32_t)(im->h >> (m - 1));
            VkImageBlit b;
            memset(&b, 0, sizeof b);
            b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            b.srcSubresource.mipLevel = m - 1;
            b.dstSubresource.mipLevel = m;
            b.srcSubresource.baseArrayLayer = b.dstSubresource.baseArrayLayer = l;
            b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
            b.srcOffsets[1].x = sw > 0 ? sw : 1; b.srcOffsets[1].y = sh > 0 ? sh : 1; b.srcOffsets[1].z = 1;
            b.dstOffsets[1].x = sw / 2 > 0 ? sw / 2 : 1; b.dstOffsets[1].y = sh / 2 > 0 ? sh / 2 : 1; b.dstOffsets[1].z = 1;
            vkCmdBlitImage(outside(), im->img, VK_IMAGE_LAYOUT_GENERAL, im->img, VK_IMAGE_LAYOUT_GENERAL, 1, &b,
                           VK_FILTER_LINEAR);
        }
    im->busy = im->written = g.serial;
}

void vkr_image_clear_color(VkrImage *im, const float rgba[4])
{
    VkClearColorValue cv;
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
    memcpy(cv.float32, rgba, 16);
    vkCmdClearColorImage(outside(), im->img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &r);
    im->busy = im->written = g.serial;
}

void vkr_image_clear_depth(VkrImage *im, VkImageAspectFlags aspect, float depth, uint32_t stencil)
{
    VkClearDepthStencilValue dv = { depth, stencil };
    VkImageSubresourceRange r = { aspect & im->aspect, 0, 1, 0, 1 };
    if (!r.aspectMask) return;
    {
        VkCommandBuffer c = outside();
        dlay(im, dclear_layout());
        vkCmdClearDepthStencilImage(c, im->img, im->lay, &dv, 1, &r);
    }
    im->busy = im->written = g.serial;
}

/* ======================================================================== */
/* readbacks                                                                */
/* ======================================================================== */
typedef struct { uint32_t stencil_off, depth_kind, merged; } RbExtra;   /* kept after the bytes */

/* Where no memory is both cached and coherent (Mali-G52 of the Fire HD 8), reading the coherent kind goes around the
 * processor's cache, a few bytes at a time. There the cached kind is taken, and vkr_readback_map does the upkeep.
 * VKR_RB_CACHED=0: the coherent kind (test). */
static int rb_by_hand(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("VKR_RB_CACHED");
        const VkMemoryPropertyFlags v = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        uint32_t i;
        int cached = 0, both = 0;
        for (i = 0; i < vkr.mem.memoryTypeCount; i++) {
            VkMemoryPropertyFlags f = vkr.mem.memoryTypes[i].propertyFlags;
            if ((f & v) == v) { cached = 1; if (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) both = 1; }
        }
        on = cached && !both && !(e && e[0] == '0');
        VKR_LOG("read-back memory: %s\n", both ? "cached and coherent" : on ? "cached, kept by hand" : "coherent only");
    }
    return on;
}

int vkr_readback_alloc(VkrReadback *rb, VkDeviceSize size)
{
    memset(rb, 0, sizeof *rb);
    rb->size = size;
    if (rb_by_hand() && make_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 3,
                                    &rb->buf, &rb->mem, &rb->ptr)) {
        rb->by_hand = 1;
        return 1;
    }
    return make_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 2, &rb->buf, &rb->mem,
                       &rb->ptr);
}

typedef struct { VkBuffer buf; VkDeviceMemory mem; } RbFree;
static void rb_free_fn(void *p) { RbFree *f = (RbFree *)p; vkDestroyBuffer(vkr.dev, f->buf, NULL); vkFreeMemory(vkr.dev, f->mem, NULL); free(f); }
void vkr_readback_free(VkrReadback *rb)
{
    RbFree *f;
    if (!rb->buf) return;
    f = (RbFree *)malloc(sizeof *f);
    if (f) { f->buf = rb->buf; f->mem = rb->mem; vkr_defer(rb_free_fn, f); }
    memset(rb, 0, sizeof *rb);
}

/* Depth readbacks come back as the D3D/NV2A layout: 32-bit words, depth in the low 24 bits, stencil above.
 * The stencil plane is copied after the depth words and merged on map. */
static struct { VkrReadback *rb; uint32_t stencil_off, kind, n; } s_rb_pending[64];
static int s_nrb_pending;

void vkr_readback_image(VkrReadback *rb, VkrImage *im, uint32_t level, uint32_t layer, uint32_t x, uint32_t y,
                        uint32_t w, uint32_t h)
{
    VkBufferImageCopy bc[2];
    uint32_t n = 1, bpp = im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? 4 : format_bytes(im->format);
    VkCommandBuffer c = outside_g(im, NULL);
    memset(bc, 0, sizeof bc);
    bc[0].bufferRowLength = w;
    bc[0].imageSubresource.aspectMask = (im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                                                : VK_IMAGE_ASPECT_COLOR_BIT;
    bc[0].imageSubresource.mipLevel = level;
    bc[0].imageSubresource.baseArrayLayer = layer;
    bc[0].imageSubresource.layerCount = 1;
    bc[0].imageOffset.x = (int32_t)x;
    bc[0].imageOffset.y = (int32_t)y;
    bc[0].imageExtent.width = w;
    bc[0].imageExtent.height = h;
    bc[0].imageExtent.depth = 1;
    rb->pitch = w * bpp;
    rb->w = w;
    rb->h = h;
    if (im->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) {
        int i;
        uint32_t soff = (uint32_t)(((VkDeviceSize)w * h * 4 + 15) & ~15ull);
        if (soff + (VkDeviceSize)w * h > rb->size) { VKR_LOG("depth readback buffer too small\n"); return; }
        bc[1] = bc[0];
        bc[1].bufferOffset = soff;
        bc[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        n = 2;
        for (i = 0; i < s_nrb_pending; i++) if (s_rb_pending[i].rb == rb) break;
        if (i == s_nrb_pending && s_nrb_pending < 64) s_nrb_pending++;
        if (i < 64) {
            s_rb_pending[i].rb = rb;
            s_rb_pending[i].stencil_off = soff;
            s_rb_pending[i].kind = im->format == VK_FORMAT_D32_SFLOAT_S8_UINT ? 2 : 1;
            s_rb_pending[i].n = w * h;
        }
    }
    vkCmdCopyImageToBuffer(c, im->img, VK_IMAGE_LAYOUT_GENERAL, rb->buf, n, bc);
    if (rb->by_hand) {
        VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    rb->serial = g.serial;
    im->busy = g.serial;
    st.readbacks++;
}

const uint8_t *vkr_readback_map(VkrReadback *rb, int dont_wait)
{
    VkMappedMemoryRange all = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
    int i;
    if (!vkr_done(rb->serial)) {
        if (dont_wait) {
            if (rb->serial >= g.serial) vkr_submit();
            return NULL;
        }
        vkr_wait(rb->serial);
    }
    if (rb->by_hand) {
        all.memory = rb->mem;
        all.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(vkr.dev, 1, &all);
    }
    for (i = 0; i < s_nrb_pending; i++)
        if (s_rb_pending[i].rb == rb) {
            uint32_t k, n = s_rb_pending[i].n;
            uint32_t *wd = (uint32_t *)rb->ptr;
            const uint8_t *sp = rb->ptr + s_rb_pending[i].stencil_off;
            for (k = 0; k < n; k++) {
                uint32_t d;
                if (s_rb_pending[i].kind == 2) {
                    float f;
                    memcpy(&f, &wd[k], 4);
                    if (vkr_rz()) {             /* VKR_RZC / the word */
                        float u = f > VKR_RZC / 16777215.0f ? VKR_RZC / f : 16777215.0f;
                        d = (uint32_t)(u + 0.5f);
                        if (d > 0xFFFFFFu) d = 0xFFFFFFu;
                    } else {
                        if (f < 0) f = 0;
                        if (f > 1) f = 1;
                        d = (uint32_t)(f * 16777215.0f + 0.5f);
                    }
                } else d = wd[k] & 0x00FFFFFFu;
                wd[k] = d | ((uint32_t)sp[k] << 24);
            }
            /* or the merged words, still in the cache, could land on top of the next copy */
            if (rb->by_hand) vkFlushMappedMemoryRanges(vkr.dev, 1, &all);
            s_rb_pending[i] = s_rb_pending[--s_nrb_pending];
            break;
        }
    return rb->ptr;
}

/* ======================================================================== */
/* shaders                                                                  */
/* ======================================================================== */
VkrShader *vkr_shader_spirv(const VkdShaderBlob *b)
{
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkrShader *s = (VkrShader *)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->info = b->info;
    s->refs = 1;
    ci.codeSize = (size_t)b->nwords * 4;
    ci.pCode = b->words;
    {
        double t = now_ms();
        VkResult r;
        pthread_mutex_lock(&g.lock);
        s->id = ++g.next_id;
        r = vkCreateShaderModule(vkr.dev, &ci, NULL, &s->mod);
        pthread_mutex_unlock(&g.lock);
        vkr_t1(VKR_T_MODULE, t);
        if (r != VK_SUCCESS) { free(s); return NULL; }
    }
    if (getenv("VKR_SHADER_DUMP")) {    /* debug: which source (vk_hlsl.cpp names it by this hash) has this id */
        uint64_t h = 1469598103934665603ull;
        uint32_t i;
        for (i = 0; i < b->nwords; i++) h = (h ^ b->words[i]) * 1099511628211ull;
        VKR_LOG("shader %016llx = spirv %016llx (stage %u)\n", (unsigned long long)s->id, (unsigned long long)h,
                (unsigned)b->info.stage);
    }
    return s;
}

VkrShader *vkr_shader_hlsl(const char *src, size_t len, const char *name, const char *entry, uint32_t stage, char **log)
{
    static const char *const target[VKD_STAGES] = { "vs_5_0", "gs_5_0", "ps_5_0", "cs_5_0" };
    char *own = NULL;
    VkdShaderBlob *b = vkd_hlsl_compile(src, len, name, entry, target[stage], log ? log : &own);
    VkrShader *s;
    if (own) { fprintf(stderr, "[VKR] %s: %s\n", name, own); free(own); }
    if (!b) return NULL;
    s = vkr_shader_spirv(b);
    free(b);
    return s;
}

static void shader_free_fn(void *p) { VkrShader *s = (VkrShader *)p; vkDestroyShaderModule(vkr.dev, s->mod, NULL); free(s); }
void vkr_shader_release(VkrShader *s) { if (s && --s->refs <= 0) vkr_defer(shader_free_fn, s); }

/* ======================================================================== */
/* pipelines                                                                */
/* ======================================================================== */
static VkDescriptorType desc_type(uint32_t kind)
{
    switch (kind) {
    case VKD_DESC_UBO: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    case VKD_DESC_SAMPLER: return VK_DESCRIPTOR_TYPE_SAMPLER;
    case VKD_DESC_IMAGE: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    case VKD_DESC_TEXEL: return VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
    case VKD_DESC_SSBO: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    case VKD_DESC_STORAGE_IMAGE: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    default: return VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
    }
}

/* the descriptor layout of a shader combination */
typedef struct Layout {
    struct Layout *next;
    uint64_t ids[3];
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkdShaderBinding bind[VKD_MAX_BINDINGS * 3];
    uint32_t nbind;
} Layout;
static Layout *s_layouts[256];

static Layout *make_layout(VkrShader *const sh[3], VkShaderStageFlags stages)
{
    uint64_t ids[3] = { sh[0] ? sh[0]->id : 0, sh[1] ? sh[1]->id : 0, sh[2] ? sh[2]->id : 0 };
    uint32_t i, k, s;
    Layout *l;
    VkDescriptorSetLayoutBinding b[VKD_MAX_BINDINGS * 3];
    VkDescriptorSetLayoutCreateInfo dci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPipelineLayoutCreateInfo pci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    l = (Layout *)calloc(1, sizeof *l);
    if (!l) return NULL;
    memcpy(l->ids, ids, sizeof ids);
    for (s = 0; s < 3; s++) {
        if (!sh[s]) continue;
        for (i = 0; i < sh[s]->info.nbindings; i++) {
            for (k = 0; k < l->nbind; k++) if (l->bind[k].binding == sh[s]->info.bindings[i].binding) break;
            if (k == l->nbind && l->nbind < VKD_MAX_BINDINGS * 3) l->bind[l->nbind++] = sh[s]->info.bindings[i];
        }
    }
    for (i = 0; i < l->nbind; i++) {
        memset(&b[i], 0, sizeof b[i]);
        b[i].binding = l->bind[i].binding;
        b[i].descriptorType = desc_type(l->bind[i].kind);
        b[i].descriptorCount = l->bind[i].count;
        b[i].stageFlags = stages;
    }
    dci.flags = s_no_push > 0 ? 0 : VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    dci.bindingCount = l->nbind;
    dci.pBindings = b;
    if (vkCreateDescriptorSetLayout(vkr.dev, &dci, NULL, &l->dsl) != VK_SUCCESS) { free(l); return NULL; }
    pci.setLayoutCount = 1;
    pci.pSetLayouts = &l->dsl;
    if (vkCreatePipelineLayout(vkr.dev, &pci, NULL, &l->layout) != VK_SUCCESS) { free(l); return NULL; }
    return l;
}
static Layout *get_layout(VkrShader *const sh[3], VkShaderStageFlags stages)
{
    uint64_t ids[3] = { sh[0] ? sh[0]->id : 0, sh[1] ? sh[1]->id : 0, sh[2] ? sh[2]->id : 0 };
    uint32_t h = (uint32_t)((ids[0] * 31 + ids[1] * 7 + ids[2]) & 255);
    Layout *l;
    for (l = s_layouts[h]; l; l = l->next)
        if (!memcmp(l->ids, ids, sizeof ids)) return l;
    if (!(l = make_layout(sh, stages))) return NULL;
    l->next = s_layouts[h];
    s_layouts[h] = l;
    return l;
}

#define PIPE_HASH 8192
typedef struct Pipe { struct Pipe *next; VkrPipeKey key; VkPipeline pipe; struct PipeJob *job; } Pipe;
static Pipe *s_pipes[PIPE_HASH];

/* Bucket hash of a key (in memory only). Eight bytes a step: byte-at-a-time FNV over the pipeline key, once a
 * draw, was the GPU thread's hottest line on the Powkiddy X55 (Cortex-A55, 2026-12-14). */
static uint32_t key_hash(const void *k, size_t n)
{
    const uint8_t *b = (const uint8_t *)k;
    uint64_t h = 0x9E3779B97F4A7C15ull ^ (uint64_t)n, w;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        memcpy(&w, b + i, 8);
        h = (h ^ w) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 32;
    }
    for (; i < n; i++)
        h = (h ^ b[i]) * 0x100000001B3ull;
    h ^= h >> 29;
    return (uint32_t)h;
}

/* Building a pipeline takes the driver 10-40 ms, and a new place in a map asks for a dozen at once: on a Galaxy S23+
 * walking through Ivory Tower for the first time froze the picture 17 times a minute, 0.1-0.5 s each (2026-12-22; a
 * player's report of 1.2.4: "the FPS swings a lot"). So worker threads build them, side by side. A draw whose
 * pipeline is not ready waits a little (pipe_wait_ms a frame, more just after a map loads, when the picture still
 * fades in) and is then left out of this frame: the thing appears a few frames late, once per device, since the
 * driver's cache is kept (pcache_save). Only draws into the scene (a depth buffer, a target as large as the screen's)
 * are left out; anything drawn once into a texture is always waited for.
 * VKR_ASYNC_PIPES=0: every draw waits, as before. VKR_PIPE_WAIT_MS sets the wait. */
typedef struct PipeJob {
    struct PipeJob *next;
    int save;                           /* not a pipeline: write the pipeline cache to its file */
    VkPipelineShaderStageCreateInfo stg[3];
    VkVertexInputBindingDescription vb[16];
    VkVertexInputAttributeDescription va[16];
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vps;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineColorBlendAttachmentState blend[4];
    VkPipelineColorBlendStateCreateInfo cb;
    VkDynamicState dyn[4];
    VkPipelineDynamicStateCreateInfo dy;
    VkPipelineRenderingCreateInfoKHR rci;
    VkFormat cf[4];
    VkGraphicsPipelineCreateInfo pci;
    VkrShader *sh[3];                   /* held until the pipeline is made */
    VkPipeline pipe;
    VkResult result;
    int done;                           /* under s_pj_lock */
} PipeJob;
static pthread_mutex_t s_pj_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_pj_work = PTHREAD_COND_INITIALIZER, s_pj_ready;
static PipeJob *s_pj_head, *s_pj_tail;
static int s_pj_threads = -1;           /* workers running; 0: build on the render thread */
static double s_pj_left = 0.0;          /* what is left of this frame's wait */
static int s_pj_settle;                 /* frames left of the longer waits after a map load */
static void pcache_write(void);

/* The list of pipelines a player has met, kept across starts and shipped with the game (vk_pipes.bin beside the
 * shader lists): a new device builds them behind the menus, so the driver's cache has them before play. A pipeline is
 * named by its state and its shaders' entries in the shader cache, so the list fits any device whose renderer makes
 * the same shaders; a recipe with an unknown shader is passed over. */
#define RECIPE_MAGIC "H2VKPIP1"
typedef struct { unsigned char ckey[3][32]; uint8_t has[3], pad[5]; VkrPipeKey key; } Recipe;
typedef struct { char magic[8]; uint32_t size, count; } RecipeHeader;
static pthread_mutex_t s_rcp_lock = PTHREAD_MUTEX_INITIALIZER;
static Recipe *s_rcp;
static uint32_t s_rcp_n, s_rcp_cap, s_rcp_saved;
static uint32_t *s_rcp_ix, s_rcp_ixn;   /* hash index: entry + 1 */
static uint32_t s_warm_next, s_warm_n, s_warm_done, s_warm_made; /* under s_pj_lock */
static unsigned s_skipped_life;         /* vkr_pipes_behind */
static double s_warm_t0;
static int s_warm_ready;
static char s_warm_list[1024];

static uint32_t recipe_add(const Recipe *c)     /* under s_rcp_lock; 1 when new */
{
    uint32_t h, i;
    if (s_rcp_n >= 60000) return 0;
    if ((s_rcp_n + 1) * 2 > s_rcp_ixn) {
        uint32_t n = s_rcp_ixn ? s_rcp_ixn * 2 : 4096, *ix = (uint32_t *)calloc(n, sizeof *ix);
        if (!ix) return 0;
        for (i = 0; i < s_rcp_n; i++) {
            for (h = key_hash(&s_rcp[i], sizeof *s_rcp) & (n - 1); ix[h]; h = (h + 1) & (n - 1)) {}
            ix[h] = i + 1;
        }
        free(s_rcp_ix);
        s_rcp_ix = ix;
        s_rcp_ixn = n;
    }
    for (h = key_hash(c, sizeof *c) & (s_rcp_ixn - 1); s_rcp_ix[h]; h = (h + 1) & (s_rcp_ixn - 1))
        if (!memcmp(&s_rcp[s_rcp_ix[h] - 1], c, sizeof *c)) return 0;
    if (s_rcp_n == s_rcp_cap) {
        uint32_t cap = s_rcp_cap ? s_rcp_cap * 2 : 1024;
        Recipe *p = (Recipe *)realloc(s_rcp, cap * sizeof *p);
        if (!p) return 0;
        s_rcp = p;
        s_rcp_cap = cap;
    }
    s_rcp[s_rcp_n] = *c;
    s_rcp_ix[h] = ++s_rcp_n;
    return 1;
}

static uint32_t recipe_read(const char *path)
{
    RecipeHeader h;
    Recipe c;
    uint32_t i, n = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    if (fread(&h, sizeof h, 1, f) == 1 && !memcmp(h.magic, RECIPE_MAGIC, 8) && h.size == sizeof c)
        for (i = 0; i < h.count && fread(&c, sizeof c, 1, f) == 1; i++)
            if (c.key.nattr <= 16 && c.key.nbind <= 16 && c.key.ncolor <= 4) n += recipe_add(&c);
    fclose(f);
    return n;
}

static int recipe_path(char *out, size_t n)
{
    const char *d = getenv("H2_DIR");
    int w = d && *d ? snprintf(out, n, "%s/data/shader-cache/vk_pipes.bin", d) : -1;
    return w > 0 && (size_t)w < n;
}

static void recipe_save(void)
{
    char p[1024], tmp[1100];
    RecipeHeader h;
    FILE *f;
    int ok;
    if (!recipe_path(p, sizeof p)) return;
    pthread_mutex_lock(&s_rcp_lock);
    if (s_rcp_n != s_rcp_saved) {
        memset(&h, 0, sizeof h);
        memcpy(h.magic, RECIPE_MAGIC, 8);
        h.size = sizeof(Recipe);
        h.count = s_rcp_n;
        snprintf(tmp, sizeof tmp, "%s.tmp", p);
        if ((f = fopen(tmp, "wb")) != NULL) {
            ok = fwrite(&h, sizeof h, 1, f) == 1 && fwrite(s_rcp, sizeof *s_rcp, s_rcp_n, f) == s_rcp_n;
            ok = !fclose(f) && ok;
            if (ok && !rename(tmp, p)) s_rcp_saved = s_rcp_n;
            else remove(tmp);
        }
    }
    pthread_mutex_unlock(&s_rcp_lock);
}

static void recipe_note(const VkrPipeKey *k, VkrShader *const sh[3])
{
    Recipe c;
    int i;
    memset(&c, 0, sizeof c);
    for (i = 0; i < 3; i++) {
        if (!sh[i]) continue;
        if (!sh[i]->has_ckey) return;           /* the renderer's own shaders: few, built at the start */
        c.has[i] = 1;
        memcpy(c.ckey[i], sh[i]->ckey, 32);
    }
    c.key = *k;
    memset(c.key.shader, 0, sizeof c.key.shader);
    pthread_mutex_lock(&s_rcp_lock);
    recipe_add(&c);
    pthread_mutex_unlock(&s_rcp_lock);
}

static Layout *make_layout(VkrShader *const sh[3], VkShaderStageFlags stages);
static void pipe_fill(PipeJob *j, const VkrPipeKey *k, VkrShader *const sh[3], VkPipelineLayout layout, VkRenderPass rp);

/* builds one listed pipeline into the driver's cache and lets it go; 1 when made */
static int warm_one(uint32_t ix)
{
    Recipe c;
    VkrShader *sh[3] = { NULL, NULL, NULL };
    Layout *l = NULL;
    PipeJob *j = NULL;
    int i, ok = 1;
    pthread_mutex_lock(&s_rcp_lock);
    c = s_rcp[ix];
    pthread_mutex_unlock(&s_rcp_lock);
    for (i = 0; i < 3 && ok; i++) {
        void *bytes = NULL;
        size_t size = 0;
        const VkdShaderBlob *b;
        if (!c.has[i]) continue;
        ok = gpu_pscache_load_key(c.ckey[i], &bytes, &size);
        b = (const VkdShaderBlob *)bytes;
        ok = ok && size >= sizeof *b && b->magic == VKD_SHADER_MAGIC && sizeof *b + (size_t)b->nwords * 4 <= size &&
             (sh[i] = vkr_shader_spirv(b)) != NULL;
        free(bytes);
    }
    if (ok && sh[0] && (l = make_layout(sh, VK_SHADER_STAGE_ALL_GRAPHICS)) && (j = (PipeJob *)calloc(1, sizeof *j))) {
        pipe_fill(j, &c.key, sh, l->layout, VK_NULL_HANDLE);
        ok = vkCreateGraphicsPipelines(vkr.dev, g.pcache, 1, &j->pci, NULL, &j->pipe) == VK_SUCCESS;
        if (j->pipe) vkDestroyPipeline(vkr.dev, j->pipe, NULL);
    } else ok = 0;
    free(j);
    if (l) { vkDestroyPipelineLayout(vkr.dev, l->layout, NULL); vkDestroyDescriptorSetLayout(vkr.dev, l->dsl, NULL); free(l); }
    for (i = 0; i < 3; i++) if (sh[i]) { vkDestroyShaderModule(vkr.dev, sh[i]->mod, NULL); free(sh[i]); }
    return ok;
}

/* which list, on which driver, the cache was warmed for: once is enough */
static int warm_stamp(char *path, size_t pn, char *text, size_t tn, uint32_t n)
{
    const char *d = getenv("H2_DIR");
    int i, w;
    if (!d || !*d) return 0;
    snprintf(path, pn, "%s/data/shader-cache/vk_warm.txt", d);
    w = snprintf(text, tn, "%u ", n);
    for (i = 0; i < VK_UUID_SIZE && w > 0 && w + 3 < (int)tn; i++)
        w += snprintf(text + w, tn - (size_t)w, "%02x", vkr.props.pipelineCacheUUID[i]);
    return 1;
}

static void *pipe_worker(void *arg)
{
    int first = arg == NULL;            /* one worker never warms the cache: it is there for the game */
    for (;;) {
        PipeJob *j;
        pthread_mutex_lock(&s_pj_lock);
        while (!s_pj_head && (first || s_warm_next >= s_warm_n)) pthread_cond_wait(&s_pj_work, &s_pj_lock);
        if (!s_pj_head) {
            uint32_t ix = s_warm_next++;
            int made, last;
            pthread_mutex_unlock(&s_pj_lock);
            made = warm_one(ix);
            pthread_mutex_lock(&s_pj_lock);
            s_warm_made += (uint32_t)made;
            last = ++s_warm_done == s_warm_n;
            pthread_mutex_unlock(&s_pj_lock);
            if (last) {
                char p[1024], t[80];
                FILE *f;
                VKR_LOG("pipelines: %u of the %u known ones built ahead in %.1f s\n", s_warm_made, s_warm_n,
                        (now_ms() - s_warm_t0) / 1000.0);
                pcache_write();
                /* done for good only when most were made: with their shaders missing it costs nothing to try again */
                if (s_warm_made * 2 > s_warm_n && warm_stamp(p, sizeof p, t, sizeof t, s_warm_n) &&
                    (f = fopen(p, "wb")) != NULL) { fputs(t, f); fclose(f); }
            }
            continue;
        }
        j = s_pj_head;
        s_pj_head = j->next;
        if (!s_pj_head) s_pj_tail = NULL;
        pthread_mutex_unlock(&s_pj_lock);
        if (j->save) { pcache_write(); recipe_save(); free(j); continue; }
        j->result = vkCreateGraphicsPipelines(vkr.dev, g.pcache, 1, &j->pci, NULL, &j->pipe);
        pthread_mutex_lock(&s_pj_lock);
        j->done = 1;
        pthread_cond_broadcast(&s_pj_ready);
        pthread_mutex_unlock(&s_pj_lock);
    }
    return NULL;
}

static int pipe_workers(void)
{
    if (s_pj_threads < 0) {
        const char *e = getenv("VKR_ASYNC_PIPES");
        long cores = sysconf(_SC_NPROCESSORS_ONLN);
        int want = cores >= 8 ? 4 : cores >= 4 ? 3 : 1, i;
        pthread_condattr_t ca;
        pthread_attr_t at;
        pthread_t t;
        s_pj_threads = 0;
        if (e && e[0] == '0') return 0;
        pthread_condattr_init(&ca);
        pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
        pthread_cond_init(&s_pj_ready, &ca);
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&at, 8u << 20);       /* a driver's shader compiler runs on it */
        for (i = 0; i < want; i++)
            if (!pthread_create(&t, &at, pipe_worker, i ? (void *)&s_pj_work : NULL)) s_pj_threads++;
        pthread_attr_destroy(&at);
        VKR_LOG("pipelines: built by %d threads\n", s_pj_threads);
    }
    return s_pj_threads;
}

/* first: before everything that waits (the render thread stands still for it) */
static void pipe_queue(PipeJob *j, int first)
{
    pthread_mutex_lock(&s_pj_lock);
    if (first) {
        j->next = s_pj_head;
        s_pj_head = j;
        if (!s_pj_tail) s_pj_tail = j;
    } else {
        j->next = NULL;
        if (s_pj_tail) s_pj_tail->next = j; else s_pj_head = j;
        s_pj_tail = j;
    }
    pthread_cond_signal(&s_pj_work);
    pthread_mutex_unlock(&s_pj_lock);
}

/* 1 when the job is done; waits up to ms for it (ms < 0: until it is) */
static int pipe_wait(PipeJob *j, double ms)
{
    int done;
    pthread_mutex_lock(&s_pj_lock);
    if (!j->done && ms != 0.0) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        if (ms > 0) {
            ts.tv_sec += (time_t)(ms / 1000.0);
            ts.tv_nsec += (long)((ms - 1000.0 * (double)(time_t)(ms / 1000.0)) * 1e6);
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        }
        while (!j->done)
            if (ms < 0) pthread_cond_wait(&s_pj_ready, &s_pj_lock);
            else if (pthread_cond_timedwait(&s_pj_ready, &s_pj_lock, &ts)) break;
    }
    done = j->done;
    pthread_mutex_unlock(&s_pj_lock);
    return done;
}

static void pipe_finish(Pipe *p)
{
    PipeJob *j = p->job;
    int i;
    p->job = NULL;
    p->pipe = j->pipe;
    if (j->result != VK_SUCCESS) {
        static int reported;
        if (reported++ < 8)
            VKR_LOG("pipeline creation failed (VkResult %d; %u stages, %u inputs, %u colour)\n", (int)j->result,
                    j->pci.stageCount, p->key.nattr, p->key.ncolor);
        p->pipe = VK_NULL_HANDLE;
    }
    else recipe_note(&p->key, j->sh);
    for (i = 0; i < 3; i++) vkr_shader_release(j->sh[i]);
    free(j);
    st.pipes++;
    s_pipes_made++;
}

double vkr_t0(void) { return now_ms(); }
int vkr_has_ext(const char *name)
{
    static VkExtensionProperties *e;
    static uint32_t n;
    uint32_t i;
    if (!e) {
        vkEnumerateDeviceExtensionProperties(vkr.phys, NULL, &n, NULL);
        if (!n || !(e = (VkExtensionProperties *)calloc(n, sizeof *e))) return 0;
        vkEnumerateDeviceExtensionProperties(vkr.phys, NULL, &n, e);
    }
    for (i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}
double vkr_gpu_ms(void) { return s_gpu_recent; }
/* draws left out so far because their pipeline was still being built; with the known ones being built ahead it goes up
 * on every call. A frame rate measured while it rises says nothing about the device (android/app_menu.c auto_rate). */
unsigned vkr_pipes_behind(void)
{
    static unsigned busy;
    if (s_warm_n && s_warm_done < s_warm_n) busy += 100;
    return s_skipped_life + busy;
}
static double s_t_ms[VKR_T_COUNT];
static unsigned s_t_n[VKR_T_COUNT];
static pthread_t s_t_thread;
void vkr_t1(int what, double t0)
{
    if (!pthread_equal(pthread_self(), s_t_thread)) return;     /* the render thread's own time only */
    s_t_ms[what] += now_ms() - t0;
    s_t_n[what]++;
}
static void slow_frame(void)
{
    static const char *const name[VKR_T_COUNT] = { "pipelines waited for", "pipelines skipped after", "shader modules",
        "shader cache reads", "shader compiles", "images", "vertex shader waits", "GPU waits", "submits", "presents" };
    static double last;
    static int on = -1;
    double t = now_ms(), rest;
    int i;
    if (on < 0) on = getenv("VKR_STATS") && !strcmp(getenv("VKR_STATS"), "1");
    s_t_thread = pthread_self();
    if (on && last && t - last > 45.0) {
        char b[600];
        int w = snprintf(b, sizeof b, "[VKR-SLOW] at %.1f s frame %.0f ms:", t / 1000.0, t - last);
        rest = t - last;
        for (i = 0; i < VKR_T_COUNT; i++) {
            rest -= s_t_ms[i];
            if (s_t_ms[i] >= 1.0 && w > 0 && w < (int)sizeof b)
                w += snprintf(b + w, sizeof b - (size_t)w, " %s %.0f (%u),", name[i], s_t_ms[i], s_t_n[i]);
        }
        fprintf(stderr, "%s other %.0f | uploads so far %llu\n", b, rest, (unsigned long long)st.uploads);
    }
    memset(s_t_ms, 0, sizeof s_t_ms);
    memset(s_t_n, 0, sizeof s_t_n);
    last = t;
}

/* once a frame: the wait allowed in it */
static void pipe_frame(void)
{
    extern int h2_game_in_map(void) __attribute__((weak));
    static double ms = -1;
    static int was = -1;
    int now = h2_game_in_map ? h2_game_in_map() != 0 : 0;
    if (ms < 0) { const char *e = getenv("VKR_PIPE_WAIT_MS"); ms = e ? atof(e) : 4.0; }
    if (now != was) { was = now; s_pj_settle = 90; }
    if (s_pj_settle > 0) s_pj_settle--;
    s_pj_left = s_pj_settle > 0 && ms > 0 ? 40.0 : ms;
}

/* the create info for a key; rp: its render pass where those are used, when already known */
static void pipe_fill(PipeJob *j, const VkrPipeKey *k, VkrShader *const sh[3], VkPipelineLayout layout, VkRenderPass rp)
{
    static const VkShaderStageFlagBits bits[3] = { VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_GEOMETRY_BIT,
                                                    VK_SHADER_STAGE_FRAGMENT_BIT };
    uint32_t i, nst = 0;
    for (i = 0; i < 3; i++) {
        if (!sh[i]) continue;
        j->stg[nst].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        j->stg[nst].stage = bits[i];
        j->stg[nst].module = sh[i]->mod;
        j->stg[nst].pName = "main";
        nst++;
    }
    for (i = 0; i < k->nattr; i++) {
        j->va[i].location = k->attr[i].location;
        j->va[i].binding = k->attr[i].binding;
        j->va[i].format = (VkFormat)k->attr[i].format;
        j->va[i].offset = k->attr[i].offset;
    }
    for (i = 0; i < k->nbind; i++) {
        j->vb[i].binding = k->binding[i];
        j->vb[i].stride = k->stride[i];
        j->vb[i].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    }
    j->vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    j->vi.vertexBindingDescriptionCount = k->nbind;
    j->vi.pVertexBindingDescriptions = j->vb;
    j->vi.vertexAttributeDescriptionCount = k->nattr;
    j->vi.pVertexAttributeDescriptions = j->va;
    j->ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    j->ia.topology = (VkPrimitiveTopology)k->topology;
    j->vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    j->vps.viewportCount = j->vps.scissorCount = 1;
    j->rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    j->rs.polygonMode = VK_POLYGON_MODE_FILL;
    j->rs.cullMode = k->cull;
    j->rs.frontFace = k->front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    j->rs.depthClampEnable = k->depth_clamp && vkr.has_depth_clamp;
    j->rs.depthBiasEnable = k->bias && !vkr_rz();       /* reversed depth: the shaders bias (vsh_hlsl.c) */
    j->rs.depthBiasConstantFactor = k->bias_const;
    j->rs.depthBiasSlopeFactor = k->bias_slope;
    j->rs.depthBiasClamp = k->bias_clamp;
    j->rs.lineWidth = 1.0f;
    j->ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    j->ms.rasterizationSamples = (VkSampleCountFlagBits)(k->samples ? k->samples : 1);
    j->ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    j->ds.depthTestEnable = k->depth_format && k->depth_test;
    j->ds.depthWriteEnable = k->depth_format && k->depth_write;
    j->ds.depthCompareOp = rz_op((VkCompareOp)k->depth_op);
    j->ds.stencilTestEnable = k->depth_format && k->stencil_test;
    j->ds.front = k->front;
    j->ds.back = k->back;
    for (i = 0; i < k->ncolor && i < 4; i++) { j->cf[i] = (VkFormat)k->color_format[i]; j->blend[i] = k->blend[i]; }
    j->cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    j->cb.attachmentCount = k->ncolor;
    j->cb.pAttachments = j->blend;
    j->dyn[0] = VK_DYNAMIC_STATE_VIEWPORT;
    j->dyn[1] = VK_DYNAMIC_STATE_SCISSOR;
    j->dyn[2] = VK_DYNAMIC_STATE_BLEND_CONSTANTS;
    j->dyn[3] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
    j->dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    j->dy.dynamicStateCount = 4;
    j->dy.pDynamicStates = j->dyn;
    j->rci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
    j->rci.colorAttachmentCount = k->ncolor;
    j->rci.pColorAttachmentFormats = j->cf;
    j->rci.depthAttachmentFormat = (VkFormat)k->depth_format;
    j->rci.stencilAttachmentFormat = has_stencil((VkFormat)k->depth_format) ? (VkFormat)k->depth_format : VK_FORMAT_UNDEFINED;
    j->pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    j->pci.pNext = &j->rci;
    if (s_rp) {     /* built for a render pass of the same formats (load and store choices do not matter) */
        RPKey rk;
        memset(&rk, 0, sizeof rk);
        rk.ncolor = k->ncolor;
        for (i = 0; i < k->ncolor && i < 4; i++) rk.cfmt[i] = k->color_format[i];
        rk.dfmt = k->depth_format;
        rk.samples = k->samples ? k->samples : 1;
        j->pci.pNext = NULL;
        j->pci.renderPass = rp ? rp : get_rp(&rk);
        j->pci.subpass = 0;
    }
    j->pci.stageCount = nst;
    j->pci.pStages = j->stg;
    j->pci.pVertexInputState = &j->vi;
    j->pci.pInputAssemblyState = &j->ia;
    j->pci.pViewportState = &j->vps;
    j->pci.pRasterizationState = &j->rs;
    j->pci.pMultisampleState = &j->ms;
    j->pci.pDepthStencilState = &j->ds;
    j->pci.pColorBlendState = &j->cb;
    j->pci.pDynamicState = &j->dy;
    j->pci.layout = layout;
}

/* may_skip: the draw can be left out while its pipeline is built. NULL: not ready (or it cannot be made). */
static VkPipeline get_pipeline(const VkrPipeKey *k, VkrShader *const sh[3], Layout *l, int may_skip)
{
    uint32_t h = key_hash(k, sizeof *k) & (PIPE_HASH - 1), i;
    Pipe *p;
    PipeJob *j;
    for (p = s_pipes[h]; p; p = p->next)
        if (!memcmp(&p->key, k, sizeof *k)) {
            if (p->job) goto pending;
            return p->pipe;
        }
    p = (Pipe *)calloc(1, sizeof *p);
    j = (PipeJob *)calloc(1, sizeof *j);
    if (!p || !j) { free(p); free(j); return VK_NULL_HANDLE; }
    p->key = *k;
    p->job = j;
    for (i = 0; i < 3; i++)
        if (sh[i]) { j->sh[i] = sh[i]; sh[i]->refs++; }
    pipe_fill(j, k, sh, l->layout, VK_NULL_HANDLE);
    p->next = s_pipes[h];
    s_pipes[h] = p;
    if (!pipe_workers()) {
        j->result = vkCreateGraphicsPipelines(vkr.dev, g.pcache, 1, &j->pci, NULL, &j->pipe);
        pipe_finish(p);
        return p->pipe;
    }
    pipe_queue(j, !may_skip);
pending:
    if (!may_skip) {
        double t = now_ms();
        if (p->job && getenv("VKR_STATS")) VKR_LOG("waited-for pipeline: %ux%u colours %u format %u depth %u, attrs %u\n", pass.color[0] ? pass.color[0]->w : pass.depth ? pass.depth->w : 0,
            pass.color[0] ? pass.color[0]->h : pass.depth ? pass.depth->h : 0, pass.ncolor, k->color_format[0], k->depth_format, k->nattr);
        pipe_wait(p->job, -1.0);
        vkr_t1(VKR_T_PIPE_SYNC, t);
    } else {
        double t0 = now_ms(), left = s_pj_left > 0.0 ? s_pj_left : 0.0;
        int done = pipe_wait(p->job, left);
        s_pj_left -= now_ms() - t0;
        vkr_t1(VKR_T_PIPE_WAIT, t0);
        if (!done) { st.skipped++; s_skipped_life++; return VK_NULL_HANDLE; }
    }
    pipe_finish(p);
    return p->pipe;
}

static void push_descriptors(VkPipelineBindPoint point, Layout *l, const VkrDraw *d, VkImageView *storage,
                             VkBuffer *storage_buf)
{
    VkWriteDescriptorSet w[VKD_MAX_BINDINGS * 3];
    VkDescriptorBufferInfo bi[VKD_MAX_BINDINGS * 3];
    VkDescriptorImageInfo ii[VKD_MAX_BINDINGS * 3];
    VkBufferView tv[VKD_MAX_BINDINGS * 3];
    uint32_t i, n = 0;
    for (i = 0; i < l->nbind; i++) {
        uint32_t b = l->bind[i].binding, stage, reg;
        if (point == VK_PIPELINE_BIND_POINT_COMPUTE) { stage = VKD_STAGE_CS; reg = b; }
        else { stage = b / VKD_BIND_STAGE; reg = b % VKD_BIND_STAGE; }
        memset(&w[n], 0, sizeof w[n]);
        w[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[n].dstBinding = b;
        w[n].descriptorCount = 1;
        w[n].descriptorType = desc_type(l->bind[i].kind);
        switch (l->bind[i].kind) {
        case VKD_DESC_UBO: {
            uint32_t s = reg - VKD_BIND_B;
            if (s < 8 && d->cb[stage][s].buf) {
                bi[n].buffer = d->cb[stage][s].buf;
                bi[n].offset = d->cb[stage][s].off;
                bi[n].range = d->cb[stage][s].range;
            } else { bi[n].buffer = g.dummy_buf->buf; bi[n].offset = 0; bi[n].range = 65536; }
            if (bi[n].range > vkr.props.limits.maxUniformBufferRange) bi[n].range = vkr.props.limits.maxUniformBufferRange;
            w[n].pBufferInfo = &bi[n];
            break;
        }
        case VKD_DESC_SAMPLER: {
            uint32_t s = reg - VKD_BIND_S;
            ii[n].sampler = s < 8 && d->smp[stage][s] ? d->smp[stage][s] : g.dummy_sampler;
            ii[n].imageView = VK_NULL_HANDLE;
            w[n].pImageInfo = &ii[n];
            break;
        }
        case VKD_DESC_IMAGE: {
            uint32_t s = reg - VKD_BIND_T;
            ii[n].sampler = VK_NULL_HANDLE;
            ii[n].imageView = s < 16 ? no_feedback(d->srv[stage][s]) : VK_NULL_HANDLE;
            if (!ii[n].imageView) ii[n].imageView = g.dummy_img->view;
            ii[n].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            w[n].pImageInfo = &ii[n];
            break;
        }
        case VKD_DESC_TEXEL: {
            uint32_t s = reg - VKD_BIND_T;
            tv[n] = s < 16 && d->texel[stage][s] ? d->texel[stage][s] : g.dummy_texel;
            w[n].pTexelBufferView = &tv[n];
            break;
        }
        case VKD_DESC_SSBO: {
            VkBuffer sb = VK_NULL_HANDLE;
            VkDeviceSize so = 0, sr = VK_WHOLE_SIZE;
            if (reg >= VKD_BIND_U) { if (storage_buf) sb = storage_buf[(reg - VKD_BIND_U) & 7]; }
            else if (reg >= VKD_BIND_T && reg - VKD_BIND_T < 16 && d->sb[stage][reg - VKD_BIND_T].buf) {
                sb = d->sb[stage][reg - VKD_BIND_T].buf;
                so = d->sb[stage][reg - VKD_BIND_T].off;
                sr = d->sb[stage][reg - VKD_BIND_T].range ? d->sb[stage][reg - VKD_BIND_T].range : VK_WHOLE_SIZE;
            }
            bi[n].buffer = sb ? sb : g.dummy_buf->buf;
            bi[n].offset = sb ? so : 0;
            bi[n].range = sb ? sr : VK_WHOLE_SIZE;
            w[n].pBufferInfo = &bi[n];
            break;
        }
        case VKD_DESC_STORAGE_IMAGE: {
            VkImageView v = storage && reg >= VKD_BIND_U ? storage[(reg - VKD_BIND_U) & 7] : VK_NULL_HANDLE;
            ii[n].sampler = VK_NULL_HANDLE;
            ii[n].imageView = v ? v : g.dummy_img->view;
            ii[n].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            w[n].pImageInfo = &ii[n];
            break;
        }
        default:
            tv[n] = g.dummy_texel;
            w[n].pTexelBufferView = &tv[n];
            break;
        }
        n++;
    }
    if (!n) return;
    if (s_no_push > 0) {
        VkDescriptorSet set = dpool_alloc(l->dsl);
        if (!set) return;
        for (i = 0; i < n; i++) w[i].dstSet = set;
        vkUpdateDescriptorSets(vkr.dev, n, w, 0, NULL);
        vkCmdBindDescriptorSets(vkr_cmd(), point, l->layout, 0, 1, &set, 0, NULL);
        return;
    }
    g.push_desc(vkr_cmd(), point, l->layout, 0, n, w);
}

/* VKR_HANG_TEST=1 (bisecting the Mali hang): 6-index draws into a target 32..128 px square take turns,
 * 30 each: 0 unchanged, 1 a solid-colour pixel shader, 2 that and no geometry shader, 3 trivial vertex and pixel
 * shaders and no geometry shader.
 * trace_draw counts the slow ones. */
typedef struct Samp { struct Samp *next; VkSamplerCreateInfo ci; float border[4]; VkSampler s; } Samp;
static Samp *s_samps[256];
static void log_sampler(uint32_t slot, VkSampler v)
{
    int h;
    Samp *sp;
    for (h = 0; h < 256; h++)
        for (sp = s_samps[h]; sp; sp = sp->next)
            if (sp->s == v) {
                const VkSamplerCreateInfo *c = &sp->ci;
                VKR_LOG("  ps s%u: mag %d min %d mip %d addr %d/%d/%d bias %.2f aniso %d/%.0f compare %d/%d lod %.2f..%.2f "
                        "border %d unnorm %d flags %x\n", slot, c->magFilter, c->minFilter, c->mipmapMode, c->addressModeU,
                        c->addressModeV, c->addressModeW, c->mipLodBias, c->anisotropyEnable, c->maxAnisotropy,
                        c->compareEnable, c->compareOp, c->minLod, c->maxLod, c->borderColor, c->unnormalizedCoordinates,
                        c->flags);
                return;
            }
    VKR_LOG("  ps s%u: %s\n", slot, v == g.dummy_sampler ? "placeholder" : v ? "not in the cache" : "none");
}

static int s_hang_mode = -1;
static unsigned s_hang_n[4], s_hang_slow[4];
static uint32_t s_hang_count;  /* index count of the draw being prepared; the tracker quad is 6 */
/* the hang draw is matched by shape: shader ids change with compile order */
static int hang_target(const VkrDraw *d, uint32_t n)
{
    return d->vs && n == 6 && pass.w <= 128 && pass.h <= 128 && pass.w >= 32 && pass.h >= 32;
}
static int hang_test(VkrDraw *d)
{
    static int on = -1;
    static unsigned count;
    if (on < 0) on = getenv("VKR_HANG_TEST") && getenv("VKR_HANG_TEST")[0] == '1';
    s_hang_mode = -1;
    if (!on || !hang_target(d, s_hang_count)) return 1;
    if (count == 0) VKR_LOG("hang test: first target vs %llu ps %llu pass %ux%u\n", (unsigned long long)d->vs->id,
                            (unsigned long long)(d->ps ? d->ps->id : 0), pass.w, pass.h);
    s_hang_mode = fresh_mode() == 2 ? 0 : (int)((count++ / 30) % 4);
    if (fresh_mode() == 2) count++;
    s_hang_n[s_hang_mode]++;
    if (count % 120 == 0)
        VKR_LOG("hang test: mode draws/slow 0 unchanged %u/%u, 1 flat ps %u/%u, 2 flat ps no gs %u/%u, 3 all trivial %u/%u\n",
                s_hang_n[0], s_hang_slow[0], s_hang_n[1], s_hang_slow[1], s_hang_n[2], s_hang_slow[2], s_hang_n[3],
                s_hang_slow[3]);
    {
        static VkrShader *flat_ps, *flat_vs;
        static int made;
        if (!made) {
            static const char ps[] = "float4 main(float4 p : SV_Position) : SV_Target { return float4(1, 0, 1, 1); }\n";
            static const char vs[] = "float4 main(float4 a : ATTR0) : SV_Position {\n"
                                     "  return float4(a.x / 32.0 - 1.0, a.y / 32.0 - 1.0, 0.5, 1.0); }\n";
            char *log = NULL;
            made = 1;
            flat_ps = vkr_shader_hlsl(ps, sizeof ps - 1, "hang_ps", "main", 2, &log);
            if (log) { VKR_LOG("hang test ps: %s\n", log); free(log); log = NULL; }
            flat_vs = vkr_shader_hlsl(vs, sizeof vs - 1, "hang_vs", "main", 0, &log);
            if (log) { VKR_LOG("hang test vs: %s\n", log); free(log); }
            VKR_LOG("hang test shaders: ps %p vs %p\n", (void *)flat_ps, (void *)flat_vs);
        }
        if (s_hang_mode >= 1 && flat_ps) d->ps = flat_ps;
        if (s_hang_mode >= 2) d->gs = NULL;
        if (s_hang_mode == 3 && flat_vs) d->vs = flat_vs;
    }
    return 1;
}

/* 1 when this pass's target is drawn anew each frame: the scene, and in play its glow and blur steps (wide pictures;
 * a square one may be a texture made once) */
static int redrawn(void)
{
    extern int h2_game_in_map(void) __attribute__((weak));
    const VkrImage *c = pass.ncolor ? pass.color[0] : NULL;
    if (!c) return 0;
    if (pass.depth && c->w >= 600 && c->h >= 400) return 1;
    return c->w != c->h && c->w >= 100 && h2_game_in_map && h2_game_in_map();
}

static int prepare(VkrDraw *d)
{
    VkrShader *sh[3] = { d->vs, d->gs, d->ps };
    Layout *l;
    VkPipeline p;
    VkCommandBuffer c;
    VkViewport vp;
    VkRect2D sc;
    uint32_t i;
    if (!d->vs || (!pass.ncolor && !pass.depth)) return 0;
    if (!hang_test(d)) return 0;
    d->key.shader[0] = d->vs->id;
    d->key.shader[1] = d->gs ? d->gs->id : 0;
    d->key.shader[2] = d->ps ? d->ps->id : 0;
    d->key.ncolor = pass.ncolor;
    for (i = 0; i < 4; i++) d->key.color_format[i] = i < pass.ncolor && pass.color[i] ? pass.color[i]->format : 0;
    d->key.depth_format = pass.depth ? pass.depth->format : 0;
    d->key.samples = pass.ncolor && pass.color[0] ? pass.color[0]->samples : pass.depth ? pass.depth->samples : 1;
    l = get_layout(sh, VK_SHADER_STAGE_ALL_GRAPHICS);
    if (!l) return 0;
    if (pass.depth_off) {               /* a draw reading the depth it does not draw with: the depth comes off */
        uint32_t st_, s_;
        for (st_ = 0; st_ < VKD_STAGES && pass.depth; st_++)
            for (s_ = 0; s_ < 16; s_++)
                if (d->srv[st_][s_] && image_has_view(pass.depth, d->srv[st_][s_])) {
                    vkr_end_pass();
                    pass.depth = NULL; pass.depth_view = VK_NULL_HANDLE; pass.depth_off = 0;
                    d->key.depth_format = 0;
                    d->key.samples = pass.color[0] ? pass.color[0]->samples : 1;
                    break;
                }
    }
    if (pass.depth_off) {               /* the depth is attached for the pass's sake only */
        VkrPipeKey k = d->key;
        k.depth_test = k.depth_write = k.stencil_test = 0;
        p = get_pipeline(&k, sh, l, 0);
    } else      /* only what is drawn again next frame may be left out of this one */
        p = get_pipeline(&d->key, sh, l, redrawn());
    if (!p || !begin_pass()) return 0;
    c = vkr_cmd();
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    push_descriptors(VK_PIPELINE_BIND_POINT_GRAPHICS, l, d, NULL, NULL);
    /* D3D/NV2A y points down from the viewport's top: a negative height gives Vulkan the same */
    vp = d->viewport;
    if (vp.width <= 0 || vp.height <= 0) { vp.x = 0; vp.y = 0; vp.width = (float)pass.w; vp.height = (float)pass.h; vp.minDepth = 0; vp.maxDepth = 1; }
    vp.y += vp.height;
    vp.height = -vp.height;
    vkCmdSetViewport(c, 0, 1, &vp);
    sc = d->scissor;
    if (!sc.extent.width || !sc.extent.height) {
        if (d->scissor.extent.width == 0 && d->scissor.extent.height == 0 && (d->scissor.offset.x || d->scissor.offset.y)) {
            sc.extent.width = sc.extent.height = 0;     /* an empty scissor: nothing drawn */
        } else { sc.offset.x = sc.offset.y = 0; sc.extent.width = pass.w; sc.extent.height = pass.h; }
    }
    if (sc.offset.x < 0) { sc.extent.width = (int32_t)sc.extent.width + sc.offset.x > 0 ? sc.extent.width + sc.offset.x : 0; sc.offset.x = 0; }
    if (sc.offset.y < 0) { sc.extent.height = (int32_t)sc.extent.height + sc.offset.y > 0 ? sc.extent.height + sc.offset.y : 0; sc.offset.y = 0; }
    if (sc.offset.x + sc.extent.width > pass.w) sc.extent.width = sc.offset.x < (int32_t)pass.w ? pass.w - sc.offset.x : 0;
    if (sc.offset.y + sc.extent.height > pass.h) sc.extent.height = sc.offset.y < (int32_t)pass.h ? pass.h - sc.offset.y : 0;
    vkCmdSetScissor(c, 0, 1, &sc);
    vkCmdSetBlendConstants(c, d->blend_const);
    vkCmdSetStencilReference(c, VK_STENCIL_FACE_FRONT_AND_BACK, d->stencil_ref);
    for (i = 0; i < 16; i++)
        if (d->vb[i]) vkCmdBindVertexBuffers(c, i, 1, &d->vb[i], &d->vb_off[i]);
    st.draws++;
    return 1;
}

/* VKR_DRAW_TRACE=1 (debug): every draw is its own batch, waited on; a draw the GPU spends over 300 ms on is
 * logged with its shaders and counts (finds a draw that hangs the GPU, e.g. one the Mali watchdog cancels).
 * VKR_DRAW_TRACE=auto: off until a GPU wait passes a second, then on for the next 3000 draws.
 * VKR_TRACE_MS=n: a draw over n ms is logged (default 300), and auto starts at a wait over 3n (default 1000). */
static int s_trace = -1;
static int s_trace_auto, s_trace_left;
static double trace_ms(void)
{
    static double ms = -1.0;
    if (ms < 0.0) ms = getenv("VKR_TRACE_MS") ? atof(getenv("VKR_TRACE_MS")) : 0.0;
    return ms > 0.0 ? ms : 300.0;
}
static void trace_arm(double wait_ms)
{
    static unsigned stalls;     /* the Mali watchdog's 2.3 s, counted in every run */
    if (wait_ms > 2000.0) VKR_LOG("GPU stall %u: a wait took %.0f ms\n", ++stalls, wait_ms);
    if (s_trace_auto && wait_ms > (getenv("VKR_TRACE_MS") ? 3.0 * trace_ms() : 1000.0) && !s_trace_left) {
        s_trace_left = 3000;
        VKR_LOG("a GPU wait took %.0f ms: timing the next %d draws one by one\n", wait_ms, s_trace_left);
    }
}
static void trace_draw(const VkrDraw *d, const char *kind, uint32_t n, uint32_t first, int32_t base)
{
    static unsigned logged;
    double t0, ms;
    if (s_trace < 0) {
        const char *e = getenv("VKR_DRAW_TRACE");
        s_trace = e && e[0] == '1';
        s_trace_auto = e && !strcmp(e, "auto");
    }
    if (!s_trace && !s_trace_left && s_hang_mode < 0) return;
    if (s_trace_left) s_trace_left--;
    vkr_submit();
    t0 = now_ms();
    vkQueueWaitIdle(vkr.queue);
    ms = now_ms() - t0;
    update_completed();
    if (ms > 300.0 && s_hang_mode >= 0) s_hang_slow[s_hang_mode]++;
    if (ms > trace_ms() && s_fresh >= 0) s_fresh_slow[s_fresh]++;
    if (ms > trace_ms() && logged < 200) {
        logged++;
        VKR_LOG("SLOW DRAW %.0f ms: %s n=%u first=%u base=%d vs=%016llx gs=%016llx ps=%016llx topo=%u ib_off=%llu "
                "vb0=%p+%llu pass %ux%u test mode %d\n", ms, kind, n, first, base,
                (unsigned long long)(d->vs ? d->vs->id : 0), (unsigned long long)(d->gs ? d->gs->id : 0),
                (unsigned long long)(d->ps ? d->ps->id : 0), (unsigned)d->key.topology,
                (unsigned long long)d->ib_off, (void *)d->vb[0], (unsigned long long)d->vb_off[0], pass.w, pass.h, s_hang_mode);
        {   /* the vertex input: each attribute's binding, and whether that binding has a buffer */
            uint32_t i, bound = 0;
            char line[512];
            int n = 0;
            for (i = 0; i < 16; i++) if (d->vb[i]) bound |= 1u << i;
            for (i = 0; i < d->key.nattr && i < 16 && n < 480; i++)
                n += snprintf(line + n, sizeof line - n, " a%u:b%u fmt%u off%u", d->key.attr[i].location,
                              d->key.attr[i].binding, d->key.attr[i].format, d->key.attr[i].offset);
            for (i = 0; i < d->key.nbind && i < 16 && n < 480; i++)
                n += snprintf(line + n, sizeof line - n, " | bind%u stride%u", d->key.binding[i], d->key.stride[i]);
            VKR_LOG("  vertex input:%s | bound mask %04x\n", line, bound);
            if (!strcmp(kind, "indexed") && d->ib_type == VK_INDEX_TYPE_UINT32) {
                Chunk *ic = ring_chunk(d->ib), *vc = ring_chunk(d->vb[0]);
                if (ic && d->ib_off + (VkDeviceSize)(first + n) * 4 <= ic->size) {
                    const uint32_t *ix = (const uint32_t *)(ic->ptr + d->ib_off) + first;
                    uint32_t j, mx = 0;
                    char il[256];
                    int m = 0;
                    for (j = 0; j < 6; j++) {
                        if (ix[j] > mx) mx = ix[j];
                        if (m < 240) m += snprintf(il + m, sizeof il - m, " %u", ix[j]);
                    }
                    VKR_LOG("  indices:%s | max %u -> vertex bytes to %llu, vb chunk %llu bytes (%s)\n", il, mx,
                            (unsigned long long)(d->vb_off[0] + (VkDeviceSize)(mx + base) * d->key.stride[0] + 112),
                            (unsigned long long)(vc ? vc->size : 0), vc ? "ring" : "not the ring");
                    if (vc && mx < 64 && d->vb_off[0] + (VkDeviceSize)(mx + 1) * d->key.stride[0] <= vc->size) {
                        for (j = 0; j <= mx; j++) {
                            const float *f = (const float *)(vc->ptr + d->vb_off[0] + (VkDeviceSize)j * d->key.stride[0]);
                            VKR_LOG("  vertex %u: pos %g %g %g %g | a1 %g %g %g %g\n", j, f[0], f[1], f[2], f[3], f[4], f[5],
                                    f[6], f[7]);
                        }
                    }
                } else VKR_LOG("  indices: not in the ring\n");
            }
            VKR_LOG("  raster cull %u ccw %u clamp %u bias %u (%.3f %.3f %.3f) depth test %u write %u op %u stencil %u "
                    "fmt %u/%u samples %u\n", d->key.cull, d->key.front_ccw, d->key.depth_clamp, d->key.bias,
                    d->key.bias_const, d->key.bias_slope, d->key.bias_clamp, d->key.depth_test, d->key.depth_write,
                    d->key.depth_op, d->key.stencil_test, d->key.color_format[0], d->key.depth_format, d->key.samples);
            VKR_LOG("  blend on %u src %u/%u dst %u/%u op %u/%u mask %x\n", d->key.blend[0].blendEnable,
                    d->key.blend[0].srcColorBlendFactor, d->key.blend[0].srcAlphaBlendFactor, d->key.blend[0].dstColorBlendFactor,
                    d->key.blend[0].dstAlphaBlendFactor, d->key.blend[0].colorBlendOp, d->key.blend[0].alphaBlendOp,
                    d->key.blend[0].colorWriteMask);
            for (i = 0; i < pass.ncolor; i++)
                if (pass.color[i])
                    VKR_LOG("  colour %u: %ux%u fmt%u samples %u levels %u layers %u view %s\n", i, pass.color[i]->w,
                            pass.color[i]->h, pass.color[i]->format, pass.color[i]->samples, pass.color[i]->levels,
                            pass.color[i]->layers, pass.color_view[i] == pass.color[i]->target ? "target" : "subview");
            if (pass.depth)
                VKR_LOG("  depth: %ux%u fmt%u samples %u view %s\n", pass.depth->w, pass.depth->h, pass.depth->format,
                        pass.depth->samples, pass.depth_view == pass.depth->target ? "target" : "subview");
            VKR_LOG("  viewport %.1f,%.1f %.1fx%.1f depth %.3f..%.3f scissor %d,%d %ux%u\n", d->viewport.x, d->viewport.y,
                    d->viewport.width, d->viewport.height, d->viewport.minDepth, d->viewport.maxDepth, d->scissor.offset.x,
                    d->scissor.offset.y, d->scissor.extent.width, d->scissor.extent.height);
            for (i = 0; i < 16; i++) {
                if (i < 8 && d->srv[2][i]) log_sampler(i, d->smp[2][i]);
                if (d->srv[2][i]) {
                    int k, found = -1, sub = -1;
                    for (k = 0; k < s_nlive && found < 0; k++)
                        if (image_has_view(&s_live[k]->im, d->srv[2][i])) {
                            int j;
                            found = k;
                            for (j = 0; j < s_live[k]->nsub; j++) if (s_live[k]->sub[j].view == d->srv[2][i]) sub = j;
                        }
                    if (found < 0) VKR_LOG("  ps t%u: a view of no live image (freed?)\n", i);
                    else {
                        ImageX *x = s_live[found];
                        VKR_LOG("  ps t%u: %ux%u fmt%u bc%u levels %u layers %u flags %x samples %u refs %d written %llu busy %llu "
                                "now %llu done %llu view %s", i, x->im.w, x->im.h, x->im.format, x->im.bc_format, x->im.levels,
                                x->im.layers, x->im.flags, x->im.samples, x->im.refs, (unsigned long long)x->im.written,
                                (unsigned long long)x->im.busy, (unsigned long long)g.serial, (unsigned long long)g.completed,
                                sub < 0 ? (d->srv[2][i] == x->im.view ? "main" : "other") : "subview");
                        if (sub >= 0)
                            VKR_LOG(" (type %u fmt %u levels %u+%u layers %u+%u alpha1 %d)", x->sub[sub].type, x->sub[sub].format,
                                    x->sub[sub].level, x->sub[sub].nlevels, x->sub[sub].layer, x->sub[sub].nlayers,
                                    x->sub[sub].alpha_one);
                        VKR_LOG("\n");
                    }
                }
            }
        }
    }
}

/* with the trace on, the work recorded since the last draw (uploads, copies, clears, readbacks) runs and is timed
 * on its own first, so a slow draw is the draw itself */
static void trace_before(void)
{
    static uint64_t up, rb, ps, bar;
    static unsigned logged;
    double t0, ms;
    if (s_trace < 0 || (!s_trace && !s_trace_left)) { up = st.uploads; rb = st.readbacks; ps = st.passes; bar = st.barriers; return; }
    vkr_submit();
    t0 = now_ms();
    vkQueueWaitIdle(vkr.queue);
    ms = now_ms() - t0;
    update_completed();
    if (ms > trace_ms() && logged < 100) {
        logged++;
        VKR_LOG("SLOW BEFORE A DRAW %.0f ms: since the last draw uploads %llu readbacks %llu passes %llu barriers %llu\n", ms,
                (unsigned long long)(st.uploads - up), (unsigned long long)(st.readbacks - rb),
                (unsigned long long)(st.passes - ps), (unsigned long long)(st.barriers - bar));
    }
    up = st.uploads; rb = st.readbacks; ps = st.passes; bar = st.barriers;
}

/* <H2_DIR>/extrasplit.txt = N (test, read every 2 s; 0 or no file = off): the pass ends after every Nth draw into a
 * colour target 1000+ wide with a depth -- the restarts a tiler pays for, measured alone (GPU ms with and without).
 * Moto G 5G (Adreno 619) at 1.5x, 2026-12-14: 14 more restarts a frame (32 -> 46 passes) cost nothing measurable
 * (GPU 27.1-28.0 ms either way), so merging passes gains nothing there; its 1-draw water passes cost their shading. */
static void extra_split(void)
{
    static int every;
    static unsigned n, calls;
    static double t;
    double now;
    if (++calls & 511) goto check;      /* the clock and the file only every 512 draws */
    now = now_ms();
    if (now - t > 2000) {
        const char *dir = getenv("H2_DIR");
        char p[600];
        FILE *f;
        int v = 0;
        t = now;
        if (dir && snprintf(p, sizeof p, "%s/extrasplit.txt", dir) < (int)sizeof p && (f = fopen(p, "r"))) {
            if (fscanf(f, "%d", &v) != 1) v = 0;
            fclose(f);
        }
        if (v != every) { every = v; VKR_LOG("extra pass splits: every %d draws\n", v); }
    }
check:
    if (every > 0 && pass.active && pass.depth && pass.w >= 1000 && ++n % (unsigned)every == 0)
        vkr_end_pass();
}

int vkr_draw(VkrDraw *d, uint32_t n, uint32_t first)
{
    s_hang_count = 0;   /* the hang test only changes indexed draws */
    trace_before();
    if (!n || !prepare(d)) return 0;
    vkCmdDraw(vkr_cmd(), n, 1, first, 0);
    trace_draw(d, "draw", n, first, 0);
    extra_split();
    return 1;
}

int vkr_draw_indexed(VkrDraw *d, uint32_t n, uint32_t first, int32_t base)
{
    static VkrDraw tmp;     /* the hang test changes a copy, never the caller's state */
    static int hang_test = -1;     /* read once: getenv on every draw was ~1% of the X55's GPU thread */
    if (hang_test < 0) hang_test = getenv("VKR_HANG_TEST") != NULL;
    if (hang_test && hang_target(d, n)) { tmp = *d; d = &tmp; }
    s_hang_count = n;
    trace_before();
    if (!n || !d->ib || !prepare(d)) return 0;
    vkCmdBindIndexBuffer(vkr_cmd(), d->ib, d->ib_off, d->ib_type);
    vkCmdDrawIndexed(vkr_cmd(), n, 1, first, base, 0);
    trace_draw(d, "indexed", n, first, base);
    extra_split();
    return 1;
}

typedef struct CPipe { struct CPipe *next; uint64_t id; VkPipeline pipe; Layout *l; } CPipe;
static CPipe *s_cpipes;

int vkr_dispatch(VkrShader *cs, VkrDraw *res, VkImageView storage[8], VkBuffer storage_buf[8], uint32_t x, uint32_t y,
                 uint32_t z)
{
    CPipe *cp;
    VkCommandBuffer c;
    if (!cs) return 0;
    for (cp = s_cpipes; cp; cp = cp->next) if (cp->id == cs->id) break;
    if (!cp) {
        VkrShader *sh[3] = { cs, NULL, NULL };
        VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
        cp = (CPipe *)calloc(1, sizeof *cp);
        if (!cp) return 0;
        cp->id = cs->id;
        cp->l = get_layout(sh, VK_SHADER_STAGE_COMPUTE_BIT);
        if (!cp->l) { free(cp); return 0; }
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = cs->mod;
        ci.stage.pName = "main";
        ci.layout = cp->l->layout;
        if (vkCreateComputePipelines(vkr.dev, g.pcache, 1, &ci, NULL, &cp->pipe) != VK_SUCCESS) cp->pipe = VK_NULL_HANDLE;
        cp->next = s_cpipes;
        s_cpipes = cp;
    }
    if (!cp->pipe) return 0;
    c = outside();
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipe);
    push_descriptors(VK_PIPELINE_BIND_POINT_COMPUTE, cp->l, res, storage, storage_buf);
    vkCmdDispatch(c, x, y, z);
    return 1;
}

/* ======================================================================== */
/* samplers                                                                 */
/* ======================================================================== */
static VkSampler sampler_get(const VkSamplerCreateInfo *in, const float *border)
{
    VkSamplerCreateInfo ci = *in;
    VkSamplerCustomBorderColorCreateInfoEXT cb;
    float bc[4] = { 0, 0, 0, 0 };
    uint32_t h;
    Samp *s;
    ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    ci.pNext = NULL;
    if (border) {
        memcpy(bc, border, sizeof bc);
        ci.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
    }
    if (!vkr.has_aniso) ci.anisotropyEnable = VK_FALSE;
    if (ci.maxAnisotropy > vkr.props.limits.maxSamplerAnisotropy) ci.maxAnisotropy = vkr.props.limits.maxSamplerAnisotropy;
    h = (key_hash(&ci, sizeof ci) ^ key_hash(bc, sizeof bc)) & 255;
    for (s = s_samps[h]; s; s = s->next)
        if (!memcmp(&s->ci, &ci, sizeof ci) && !memcmp(s->border, bc, sizeof bc)) return s->s;
    s = (Samp *)calloc(1, sizeof *s);
    if (!s) return g.dummy_sampler;
    s->ci = ci;
    memcpy(s->border, bc, sizeof bc);
    if (border) {
        memset(&cb, 0, sizeof cb);
        cb.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT;
        memcpy(cb.customBorderColor.float32, bc, sizeof bc);
        cb.format = VK_FORMAT_UNDEFINED;        /* customBorderColorWithoutFormat */
        ci.pNext = &cb;
    }
    pthread_mutex_lock(&g.lock);
    if (vkCreateSampler(vkr.dev, &ci, NULL, &s->s) != VK_SUCCESS) { pthread_mutex_unlock(&g.lock); free(s); return g.dummy_sampler; }
    pthread_mutex_unlock(&g.lock);
    s->next = s_samps[h];
    s_samps[h] = s;
    return s->s;
}

VkSampler vkr_sampler(const VkSamplerCreateInfo *in) { return sampler_get(in, NULL); }

VkSampler vkr_sampler_border(const VkSamplerCreateInfo *in, const float rgba[4])
{
    return sampler_get(in, vkr.has_custom_border ? rgba : NULL);
}

/* ======================================================================== */
/* occlusion queries                                                        */
/* ======================================================================== */
#define QSLOTS 8192
struct VkrQuery {
    int active, open, nseg;
    uint32_t seg[64];       /* pool slots it ran in: one per pass it spanned */
    uint64_t end_serial;
};
static VkQueryPool s_qpool;
static uint32_t s_qfree[QSLOTS], s_nqfree;
static VkrQuery *s_active[64];
static int s_nactive;
static uint32_t s_reset[QSLOTS], s_nreset;     /* slots to reset in the next batch, before use */
/* The game wants the number of pixels (a lens flare's strength is that number over its full size). Without the precise
 * flag a driver may answer 1 for "some": Mali does, and no lens flare was ever drawn there. A device without precise
 * queries gets a number so large that the game takes it as fully visible. */
static int s_qprecise;

static void seg_begin(VkrQuery *q)
{
    if (q->open || !s_nqfree || q->nseg >= 64) return;
    q->seg[q->nseg] = s_qfree[--s_nqfree];
    vkCmdBeginQuery(vkr_cmd(), s_qpool, q->seg[q->nseg], s_qprecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    q->nseg++;
    q->open = 1;
}
static void seg_end(VkrQuery *q)
{
    if (!q->open) return;
    vkCmdEndQuery(vkr_cmd(), s_qpool, q->seg[q->nseg - 1]);
    q->open = 0;
}
static void query_suspend(void) { int i; for (i = 0; i < s_nactive; i++) seg_end(s_active[i]); }
static void query_resume(void) { int i; for (i = 0; i < s_nactive; i++) seg_begin(s_active[i]); }
static void query_batch_end(void) {}
static void release_segments(VkrQuery *q)
{
    int i;
    for (i = 0; i < q->nseg; i++) {
        vkResetQueryPool(vkr.dev, s_qpool, q->seg[i], 1);      /* host reset: the batch that used it is done */
        s_qfree[s_nqfree++] = q->seg[i];
    }
    q->nseg = 0;
}

VkrQuery *vkr_query_create(void)
{
    VkrQuery *q = (VkrQuery *)calloc(1, sizeof *q);
    if (!s_qpool) {
        VkQueryPoolCreateInfo ci = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
        uint32_t i;
        ci.queryType = VK_QUERY_TYPE_OCCLUSION;
        ci.queryCount = QSLOTS;
        vkCreateQueryPool(vkr.dev, &ci, NULL, &s_qpool);
        vkResetQueryPool(vkr.dev, s_qpool, 0, QSLOTS);
        for (i = 0; i < QSLOTS; i++) s_qfree[i] = QSLOTS - 1 - i;
        s_nqfree = QSLOTS;
    }
    (void)s_reset; (void)s_nreset;
    return q;
}

void vkr_query_release(VkrQuery *q)
{
    int i;
    if (!q) return;
    for (i = 0; i < s_nactive; i++) if (s_active[i] == q) { seg_end(q); s_active[i] = s_active[--s_nactive]; break; }
    if (q->nseg) { vkr_wait(q->end_serial > q->seg[0] ? q->end_serial : g.serial); release_segments(q); }
    free(q);
}

void vkr_query_begin(VkrQuery *q)
{
    if (q->active) return;
    if (q->nseg) { vkr_wait(q->end_serial); release_segments(q); }
    q->active = 1;
    if (s_nactive < 64) s_active[s_nactive++] = q;
    if (pass.active) seg_begin(q);
}

void vkr_query_end(VkrQuery *q)
{
    int i;
    q->end_serial = g.serial;
    g.recorded = 1;
    if (!q->active) return;
    seg_end(q);
    q->active = 0;
    for (i = 0; i < s_nactive; i++) if (s_active[i] == q) { s_active[i] = s_active[--s_nactive]; break; }
}

int vkr_query_result(VkrQuery *q, uint64_t *samples, int dont_flush)
{
    uint64_t sum = 0, v;
    int i;
    if (!vkr_done(q->end_serial)) {
        if (q->end_serial >= g.serial) {
            if (dont_flush) return 0;
            vkr_submit();
        }
        if (!vkr_done(q->end_serial)) return 0;
    }
    for (i = 0; i < q->nseg; i++) {
        v = 0;
        vkGetQueryPoolResults(vkr.dev, s_qpool, q->seg[i], 1, sizeof v, &v, sizeof v,
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        sum += !s_qprecise && v ? (uint64_t)1 << 24 : v;
    }
    release_segments(q);
    if (samples) *samples = sum;
    return 1;
}

uint64_t vkr_event(void) { g.recorded = 1; return g.serial; }

/* ======================================================================== */
/* device                                                                   */
/* ======================================================================== */
static int s_want_window;
#ifndef __ANDROID__
/* the Linux desktop game sets this (linux-game/app_linux.c); weak, so the server links without it */
__attribute__((weak)) const char *const *vkr_desktop_instance_exts(uint32_t *n) { *n = 0; return NULL; }
#endif
void vkr_want_window(void) { s_want_window = 1; }

const char *vkr_device_name(void) { return vkr.dev ? vkr.props.deviceName : "Vulkan"; }

static int create_dummies(void)
{
    static const uint32_t zero[4] = { 0, 0, 0, 0 };
    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    VkBufferViewCreateInfo bvi = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO };
    uint32_t i;
    g.dummy_buf = vkr_buffer_create(65536, 0);
    g.dummy_img = vkr_image_create(1, 1, 1, 6, VK_FORMAT_R8G8B8A8_UNORM, VKR_IMG_SAMPLED | VKR_IMG_STORAGE, 1);
    if (!g.dummy_buf || !g.dummy_img) return 0;
    /* the plain 2D view as the default (the cube view is for cube slots) */
    g.dummy_cube = g.dummy_img->view;
    g.dummy_img->view = make_view(g.dummy_img->img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
                                  VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1, 0);
    for (i = 0; i < 6; i++) vkr_image_upload(g.dummy_img, 0, i, 0, 0, 1, 1, zero, 4);
    /* zeros: a slot the draw leaves empty reads 0, as D3D11's unbound constant buffers do (device memory comes
     * uninitialised on Mali: an empty window-clip buffer gave the pixel shader a rectangle count in the millions,
     * a loop the driver's watchdog cancelled after 2.3 s) */
    vkCmdFillBuffer(outside(), g.dummy_buf->buf, 0, VK_WHOLE_SIZE, 0);
    bvi.buffer = g.dummy_buf->buf;
    bvi.format = VK_FORMAT_R32_UINT;
    bvi.range = VK_WHOLE_SIZE;
    vkCreateBufferView(vkr.dev, &bvi, NULL, &g.dummy_texel);
    vkCreateSampler(vkr.dev, &sci, NULL, &g.dummy_sampler);
    return g.dummy_img->view && g.dummy_sampler;
}

int vkr_init(void)
{
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    uint32_t n, i, best = 0, next = 0, api = VK_API_VERSION_1_1;
    VkPhysicalDevice pd[8];
    VkQueueFamilyProperties qf[16];
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    VkPhysicalDeviceFeatures have, want;
    VkPhysicalDeviceDynamicRenderingFeaturesKHR dyn = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR };
    VkPhysicalDeviceHostQueryResetFeatures hqr = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES };
    const char *exts[8];
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    VkPipelineCacheCreateInfo pcci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    PFN_vkEnumerateInstanceVersion env;

    if (vkr.dev) return 1;
    pthread_mutex_init(&g.lock, NULL);
    env = (PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr(NULL, "vkEnumerateInstanceVersion");
    if (env) env(&api);
    app.pApplicationName = "halo2-recomp";
    app.apiVersion = api >= VK_API_VERSION_1_3 ? VK_API_VERSION_1_3 : VK_API_VERSION_1_1;
    ici.pApplicationInfo = &app;
    if (s_want_window) {
        static const char *iexts[2] = { "VK_KHR_surface",
#ifdef __ANDROID__
                                        "VK_KHR_android_surface"
#else
                                        "VK_KHR_xlib_surface"
#endif
        };
        ici.enabledExtensionCount = 2;
        ici.ppEnabledExtensionNames = iexts;
#ifndef __ANDROID__
        {   /* the Linux desktop game: the window system's own list (X11 or Wayland), from SDL (app_linux.c) */
            uint32_t dn = 0;
            const char *const *dx = vkr_desktop_instance_exts(&dn);
            if (dx && dn) { ici.enabledExtensionCount = dn; ici.ppEnabledExtensionNames = dx; }
        }
#endif
    }
    if (getenv("VKR_VALIDATE")) {
        static const char *layer = "VK_LAYER_KHRONOS_validation";
        ici.enabledLayerCount = 1;
        ici.ppEnabledLayerNames = &layer;
    }
    if (vkCreateInstance(&ici, NULL, &vkr.inst) != VK_SUCCESS) {
        if (!s_want_window) { VKR_LOG("no Vulkan instance\n"); return 0; }
        VKR_LOG("no window-system support; running without a window\n");
        s_want_window = 0;
        ici.enabledExtensionCount = 0;
        if (vkCreateInstance(&ici, NULL, &vkr.inst) != VK_SUCCESS) { VKR_LOG("no Vulkan instance\n"); return 0; }
    }
    n = 8;
    vkEnumeratePhysicalDevices(vkr.inst, &n, pd);
    if (!n) { VKR_LOG("no Vulkan device\n"); return 0; }
    {   /* a discrete GPU first (a laptop's Radeon or GeForce, not the Intel chip beside it), then an integrated one
         * (phones, the Steam Deck), then anything (llvmpipe). VKR_DEVICE=<number or part of the name> picks one. */
        const char *want = getenv("VKR_DEVICE");
        int score = -1;
        for (i = 0; i < n; i++) {
            VkPhysicalDeviceProperties p;
            int s;
            vkGetPhysicalDeviceProperties(pd[i], &p);
            s = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 :
                p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
            if (want && *want && ((want[0] >= '0' && want[0] <= '9' && !want[1] && (uint32_t)(want[0] - '0') == i) ||
                                  strstr(p.deviceName, want)))
                s = 10;
            VKR_LOG("device %u: %s (type %d)%s\n", i, p.deviceName, (int)p.deviceType, s == 10 ? " (VKR_DEVICE)" : "");
            if (s > score) { score = s; best = i; }
        }
    }
    vkr.phys = pd[best];
    vkGetPhysicalDeviceProperties(vkr.phys, &vkr.props);
    vkGetPhysicalDeviceMemoryProperties(vkr.phys, &vkr.mem);
    vkGetPhysicalDeviceFeatures(vkr.phys, &have);
    n = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(vkr.phys, &n, qf);
    for (i = 0; i < n; i++) if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
    vkr.qfam = i;

    memset(&want, 0, sizeof want);
    vkr.has_bc = have.textureCompressionBC && !getenv("VKR_NO_BC");
    vkr.has_etc2 = have.textureCompressionETC2 && !getenv("VKR_NO_ETC2");
    /* glslang crashes on SV_ClipDistance as a geometry-shader input: clip distances are a varying for now */
    vkr.has_clip = 0;
    vkr.has_aniso = have.samplerAnisotropy;
    vkr.has_depth_clamp = have.depthClamp;
    vkr.has_geom = have.geometryShader && !(getenv("VKR_NO_GEOM") && getenv("VKR_NO_GEOM")[0] == '1');
    vkr.has_dual_src = have.dualSrcBlend;
    vkr.has_independent_blend = have.independentBlend;
    want.textureCompressionBC = vkr.has_bc;
    want.textureCompressionETC2 = vkr.has_etc2;
    want.samplerAnisotropy = vkr.has_aniso;
    want.depthClamp = vkr.has_depth_clamp;
    want.geometryShader = vkr.has_geom;
    want.independentBlend = have.independentBlend;
    want.dualSrcBlend = have.dualSrcBlend;
    want.fragmentStoresAndAtomics = have.fragmentStoresAndAtomics;
    want.vertexPipelineStoresAndAtomics = have.vertexPipelineStoresAndAtomics;
    want.fullDrawIndexUint32 = have.fullDrawIndexUint32;
    want.imageCubeArray = have.imageCubeArray;
    want.shaderStorageImageWriteWithoutFormat = have.shaderStorageImageWriteWithoutFormat;
    want.shaderStorageImageReadWithoutFormat = have.shaderStorageImageReadWithoutFormat;
    want.occlusionQueryPrecise = have.occlusionQueryPrecise;
    s_qprecise = have.occlusionQueryPrecise == VK_TRUE;
    VKR_LOG("visibility counts: %s\n", s_qprecise ? "exact" : "yes or no only");
    vkd_hlsl_set_clip_emulation(1);
    {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(vkr.phys, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
        vkr.has_d24s8 = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
        vkGetPhysicalDeviceFormatProperties(vkr.phys, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
        vkr.has_d32s8 = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) &&
                        (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
    }
    {
        static VkExtensionProperties have_ext[512];
        uint32_t ne = 512, j;
        int core13 = vkr.props.apiVersion >= VK_API_VERSION_1_3 && app.apiVersion >= VK_API_VERSION_1_3;
        int has_dyn = core13, has_hqr_ext = 0, has_push = 0, has_cbc = 0;
        static VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc;
        vkEnumerateDeviceExtensionProperties(vkr.phys, NULL, &ne, have_ext);
        for (j = 0; j < ne; j++) {
            if (!strcmp(have_ext[j].extensionName, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) has_dyn = 1;
            if (!strcmp(have_ext[j].extensionName, VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME)) has_hqr_ext = 1;
            if (!strcmp(have_ext[j].extensionName, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) has_push = 1;
            if (!strcmp(have_ext[j].extensionName, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME)) has_cbc = 1;
        }
        /* NV2A texture borders take any colour; core Vulkan has three. Halo 2's object shadows clear their
         * texture to 00FFFFFF and border it with the same: as transparent black, the floor round every player
         * went dark out to the edges of the shadow's triangles. Needs the format-free form (one sampler serves
         * every texture format). VKR_NO_CUSTOM_BORDER=1: nearest of the three, as before. */
        if (has_cbc && vkr.props.apiVersion >= VK_API_VERSION_1_1 &&
            !(getenv("VKR_NO_CUSTOM_BORDER") && getenv("VKR_NO_CUSTOM_BORDER")[0] == '1')) {
            VkPhysicalDeviceFeatures2 f2;
            memset(&cbc, 0, sizeof cbc);
            memset(&f2, 0, sizeof f2);
            cbc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT;
            f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            f2.pNext = &cbc;
            vkGetPhysicalDeviceFeatures2(vkr.phys, &f2);
            vkr.has_custom_border = cbc.customBorderColors && cbc.customBorderColorWithoutFormat;
        }
        VKR_LOG("custom border colours: %s\n", vkr.has_custom_border ? "yes" : has_cbc ? "no (not format-free, or off)" : "no extension");
        {
            const char *e = getenv("VKR_NO_PUSH_DESC");
            int forced = e && (e[0] == '0' || e[0] == '1');
            s_no_push = !has_push || (forced ? e[0] == '1' : push_desc_unsafe());
            if (s_no_push)
                VKR_LOG("no push descriptors (%s): descriptor sets from pools\n",
                        !has_push ? "not offered" : forced ? "VKR_NO_PUSH_DESC=1" : "this driver's crash");
        }
        s_rp = !has_dyn || (getenv("VKR_RENDERPASS") && getenv("VKR_RENDERPASS")[0] == '1');
        if (!s_no_push) exts[next++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
        if (s_want_window) exts[next++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
#if defined(__ANDROID__) && defined(VK_GOOGLE_display_timing)
        if (s_want_window && vkr_has_ext(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME))
            exts[next++] = VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME;     /* even frame times (vk_output.c pace) */
#endif
        vkr.has_window = s_want_window;
        if (!s_rp && !core13) {
            exts[next++] = VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME;
            exts[next++] = VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME;
            exts[next++] = VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME;
        }
        if (!core13 && has_hqr_ext) exts[next++] = VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME;
        dyn.dynamicRendering = VK_TRUE;
        hqr.hostQueryReset = VK_TRUE;
        dyn.pNext = (core13 || has_hqr_ext) ? &hqr : NULL;
        dci.pNext = s_rp ? dyn.pNext : (void *)&dyn;
        if (vkr.has_custom_border) {
            exts[next++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
            cbc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT;
            cbc.customBorderColors = VK_TRUE;
            cbc.customBorderColorWithoutFormat = VK_TRUE;
            cbc.pNext = (void *)dci.pNext;
            dci.pNext = &cbc;
        }
        if (s_rp) VKR_LOG("no dynamic rendering%s: classic render passes\n", has_dyn ? " (VKR_RENDERPASS=1)" : "");
        if (!core13 && !has_hqr_ext) VKR_LOG("no host query reset: occlusion queries are not reset (results may be off)\n");
    }
    qci.queueFamilyIndex = vkr.qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = next;
    dci.ppEnabledExtensionNames = exts;
    dci.pEnabledFeatures = &want;
    {   /* which requested extensions the driver lacks (an older driver, e.g. Adreno 6xx on Vulkan 1.1) */
        static VkExtensionProperties have_ext[512];
        uint32_t ne = 512, k, j;
        vkEnumerateDeviceExtensionProperties(vkr.phys, NULL, &ne, have_ext);
        VKR_LOG("%s: Vulkan %u.%u.%u, driver %08x, %u device extensions\n", vkr.props.deviceName,
                VK_VERSION_MAJOR(vkr.props.apiVersion), VK_VERSION_MINOR(vkr.props.apiVersion),
                VK_VERSION_PATCH(vkr.props.apiVersion), vkr.props.driverVersion, ne);
        for (k = 0; k < next; k++) {
            for (j = 0; j < ne; j++) if (!strcmp(have_ext[j].extensionName, exts[k])) break;
            if (j == ne) VKR_LOG("  missing extension %s\n", exts[k]);
        }
        VKR_LOG("limits: VS out %u, GS in %u out %u total %u verts %u invocations %u, FS in %u\n",
                vkr.props.limits.maxVertexOutputComponents, vkr.props.limits.maxGeometryInputComponents,
                vkr.props.limits.maxGeometryOutputComponents, vkr.props.limits.maxGeometryTotalOutputComponents,
                vkr.props.limits.maxGeometryOutputVertices, vkr.props.limits.maxGeometryShaderInvocations,
                vkr.props.limits.maxFragmentInputComponents);
        if (getenv("VKR_LIST_EXT"))
            for (j = 0; j < ne; j++) VKR_LOG("  ext %s\n", have_ext[j].extensionName);
    }
    {
        VkResult r = vkCreateDevice(vkr.phys, &dci, NULL, &vkr.dev);
        if (r != VK_SUCCESS) { VKR_LOG("cannot create the device (VkResult %d)\n", (int)r); return 0; }
    }
    vkGetDeviceQueue(vkr.dev, vkr.qfam, 0, &vkr.queue);
    g.push_desc = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(vkr.dev, "vkCmdPushDescriptorSetKHR");
    g.begin_rendering = (PFN_vkCmdBeginRenderingKHR)vkGetDeviceProcAddr(vkr.dev, "vkCmdBeginRenderingKHR");
    g.end_rendering = (PFN_vkCmdEndRenderingKHR)vkGetDeviceProcAddr(vkr.dev, "vkCmdEndRenderingKHR");
    if (!g.begin_rendering) {
        g.begin_rendering = (PFN_vkCmdBeginRenderingKHR)vkGetDeviceProcAddr(vkr.dev, "vkCmdBeginRendering");
        g.end_rendering = (PFN_vkCmdEndRenderingKHR)vkGetDeviceProcAddr(vkr.dev, "vkCmdEndRendering");
    }
    s_reset_qpool = (PFN_vkResetQueryPool)vkGetDeviceProcAddr(vkr.dev, "vkResetQueryPool");
    if (!s_reset_qpool) s_reset_qpool = (PFN_vkResetQueryPool)vkGetDeviceProcAddr(vkr.dev, "vkResetQueryPoolEXT");
    if (s_no_push) g.push_desc = NULL;
    if ((!g.push_desc && !s_no_push) || (!g.begin_rendering && !s_rp)) {
        VKR_LOG("the device lacks push descriptors or dynamic rendering\n");
        vkDestroyDevice(vkr.dev, NULL);
        vkr.dev = VK_NULL_HANDLE;
        return 0;
    }
    vkq_procs(g.push_desc, g.begin_rendering, g.end_rendering);
    if (g.push_desc) g.push_desc = q_PushDescriptorSet;
    g.begin_rendering = q_BeginRendering;
    g.end_rendering = q_EndRendering;
    VKR_LOG("driver calls on %s\n", vkq_start(cmdq_wanted()) ? "a thread of their own" : "the drawing thread");
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = vkr.qfam;
    vkCreateCommandPool(vkr.dev, &pci, NULL, &g.pool);
    cai.commandPool = g.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = RING;
    vkAllocateCommandBuffers(vkr.dev, &cai, g.cmd);
    for (i = 0; i < RING; i++) {
        VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        vkCreateFence(vkr.dev, &fci, NULL, &g.fence[i]);
    }
    {   /* the pipeline cache from the last run (the driver checks the header and ignores data of another
         * device or driver version) */
        char p[1024];
        void *data = NULL;
        size_t n = 0;
        if (pcache_path(p, sizeof p)) {
            FILE *f = fopen(p, "rb");
            if (f) {
                if (!fseek(f, 0, SEEK_END)) {
                    long sz = ftell(f);
                    if (sz > 0 && sz < (64L << 20) && !fseek(f, 0, SEEK_SET) && (data = malloc((size_t)sz)) &&
                        fread(data, 1, (size_t)sz, f) == (size_t)sz)
                        n = (size_t)sz;
                }
                fclose(f);
            }
        }
        pcci.initialDataSize = n;
        pcci.pInitialData = n ? data : NULL;
        if (vkCreatePipelineCache(vkr.dev, &pcci, NULL, &g.pcache) != VK_SUCCESS && n) {
            pcci.initialDataSize = 0;
            pcci.pInitialData = NULL;
            vkCreatePipelineCache(vkr.dev, &pcci, NULL, &g.pcache);
            n = 0;
        }
        VKR_LOG("pipeline cache: %zu KB from the last run\n", n / 1024);
        s_pcache_had = n != 0;
        free(data);
    }
    pipe_workers();
    g.serial = 1;
    g.completed = 0;
    begin_cmd();
    if (!create_dummies()) { VKR_LOG("cannot create placeholder resources\n"); return 0; }
    VKR_LOG("device %s, Vulkan %u.%u.%u: BC %s, D24S8 %s, geometry shaders %s\n", vkr.props.deviceName,
            VK_VERSION_MAJOR(vkr.props.apiVersion), VK_VERSION_MINOR(vkr.props.apiVersion),
            VK_VERSION_PATCH(vkr.props.apiVersion), vkr.has_bc ? "native" : "decoded on upload",
            vkr.has_d24s8 ? "yes" : "no (D32S8)", vkr.has_geom ? "yes" : "no");
    vkr_pipes_prewarm(NULL);
    return 1;
}

void vkr_shutdown(void)
{
    if (!vkr.dev) return;
    vkr_wait_idle();
}

/* ======================================================================== */
/* formats and buffer copies                                                */
/* ======================================================================== */
int vkr_format_supported(VkFormat f, VkFormatFeatureFlags features)
{
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(vkr.phys, f, &fp);
    return (fp.optimalTilingFeatures & features) == features;
}

uint32_t vkr_format_bytes(VkFormat f) { return bc_number(f) ? 0 : format_bytes(f); }

void vkr_buffer_copy(VkrBuffer *dst, VkDeviceSize doff, VkrBuffer *src, VkDeviceSize soff, VkDeviceSize n)
{
    VkBufferCopy bc;
    if (!dst || !src || !n) return;
    bc.srcOffset = soff;
    bc.dstOffset = doff;
    bc.size = n;
    vkCmdCopyBuffer(outside(), src->buf, dst->buf, 1, &bc);
    dst->busy = dst->written = src->busy = g.serial;
}

/* ======================================================================== */
/* counters                                                                 */
/* ======================================================================== */
/* Saves the pipeline cache when new pipelines were made, at most every 15 s (a temporary file, then renamed:
 * an app killed mid-write keeps the old one). */
static void pcache_write(void)
{
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
    char p[1024], tmp[1100];
    size_t n = 0;
    void *data;
    FILE *f;
    pthread_mutex_lock(&one);
    if (pcache_path(p, sizeof p) && vkGetPipelineCacheData(vkr.dev, g.pcache, &n, NULL) == VK_SUCCESS && n &&
        (data = malloc(n)) != NULL) {
        if (vkGetPipelineCacheData(vkr.dev, g.pcache, &n, data) == VK_SUCCESS) {
            snprintf(tmp, sizeof tmp, "%s.tmp", p);
            if ((f = fopen(tmp, "wb")) != NULL) {
                int ok = fwrite(data, 1, n, f) == n;
                ok = !fclose(f) && ok;
                if (ok && !rename(tmp, p))
                    VKR_LOG("pipeline cache saved: %zu KB, %u pipelines made\n", n / 1024, s_pipes_made);
                else remove(tmp);
            }
        }
        free(data);
    }
    pthread_mutex_unlock(&one);
}

/* now: at quit, on this thread; else a worker writes it, so the picture does not wait for the storage */
static void pcache_save(int now)
{
    static unsigned saved_at;
    static double last;
    double t = now_ms();
    PipeJob *j;
    if (s_pipes_made == saved_at || (!now && t - last < 15000.0) || !g.pcache) return;
    last = t;
    saved_at = s_pipes_made;
    if (!now && s_pj_threads > 0 && (j = (PipeJob *)calloc(1, sizeof *j)) != NULL) {
        j->save = 1;
        pipe_queue(j, 0);
    } else
        pcache_write();
}

/* at quit (the app): what the last 15 s made, too */
void vkr_pcache_save_now(void) { pcache_save(1); recipe_save(); }

/* After the shaders are built (part1.c): the known pipelines, on the worker threads. */
void vkr_pipes_prewarm(const char *shipped)
{
    char p[1024], t[80], had[80] = "";
    uint32_t n, mine = 0, more = 0;
    FILE *f;
    const char *e = getenv("VKR_PREWARM");
    if (shipped) snprintf(s_warm_list, sizeof s_warm_list, "%s", shipped);
    /* the shaders and the device are ready in either order: the second one starts it */
    if (__sync_add_and_fetch(&s_warm_ready, 1) != 2 || !pipe_workers()) return;
    shipped = s_warm_list[0] ? s_warm_list : NULL;
    pthread_mutex_lock(&s_rcp_lock);
    if (recipe_path(p, sizeof p)) mine = recipe_read(p);
    s_rcp_saved = s_rcp_n;
    if (shipped) more = recipe_read(shipped);
    n = s_rcp_n;
    pthread_mutex_unlock(&s_rcp_lock);
    VKR_LOG("pipelines: %u known (%u from the shipped list)\n", mine + more, more);
    if (!n || (e && e[0] == '0')) return;
    if (warm_stamp(p, sizeof p, t, sizeof t, n) && s_pcache_had && (f = fopen(p, "rb")) != NULL) {
        size_t k = fread(had, 1, sizeof had - 1, f);
        had[k] = 0;
        fclose(f);
        if (!strcmp(had, t)) return;            /* done on an earlier start */
    }
    pthread_mutex_lock(&s_pj_lock);
    s_warm_t0 = now_ms();
    s_warm_n = n;
    pthread_cond_broadcast(&s_pj_work);
    pthread_mutex_unlock(&s_pj_lock);
}

/* VKR_AUTO_SCALE (default on, 0 = off): a GPU that cannot draw the game's 30 fps frame in time (over 30 ms of
 * GPU work per frame, ~2 windows of 60 frames) renders the 3D a step smaller: 7/8, 3/4, 2/3 of the scale it
 * started at (the player's setting), never below 0.5. It steps back up once the larger size is predicted
 * (GPU time x area ratio) to fit in 26 ms for the busiest of 30 windows (~1 min) at the current size; a step down
 * within 15 windows of a step up doubles that wait (up to 120 windows), so the size does not bounce in a match. The
 * main menu and the maps have separate sizes (see auto_scale_frame). HUD and text are drawn at the output size
 * either way. VKR_AUTO_SCALE_MS sets the budget. At 60 fps (the Android Frame rate setting) the budget is 15 ms and the
 * step up 11 (the 30 and 26 above halved, near enough). */
/* The steps below the player's size (their lv[] in auto_scale_frame), the smallest size allowed, and the budget at
 * 60 fps. The Linux game (desktop GPUs, the Steam Deck) has three more steps, but never goes below 2x (960 lines;
 * the user, 2026-12-14: 1x looks too soft on a PC screen), and its second step lands a 1080p screen's 2.25x on 2x
 * exactly; a player size of 2x or less is never lowered. A 12 ms budget at 60 fps: measured on a Radeon HD 8600M in
 * a System Link match, 13-14 ms of GPU a frame (inside 15) still let the game itself run at only 53-59 fps.
 * Android keeps its four steps (its sizes may go below 1x) and 15 ms. */
#ifdef H2_LINUX_GAME
#define AS_NLV 7
#define AS_FLOOR 1.999f
#define AS_MS60 12.0
static const float as_lv[AS_NLV] = { 1.0f, 0.8889f, 0.75f, 0.6667f, 0.5833f, 0.5f, 0.4444f };
#else
#define AS_NLV 4
#define AS_FLOOR 0.5f
#define AS_MS60 15.0
static const float as_lv[AS_NLV] = { 1.0f, 0.875f, 0.75f, 0.6667f };
#endif
static int auto_scale_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("VKR_AUTO_SCALE"); on = !(e && e[0] == '0'); }
    return on;
}
/* <install>/data/auto_scale.txt: the sizes the menu and the maps settled at, so the next start begins there instead
 * of at full size and stepping down over the first ~10 s of each (choppy). Kept for the player's scale it was made at. */
static int as_path(char *out, size_t n)
{
    const char *d = getenv("H2_DIR");
    int w;
    if (!d || !*d) return 0;
    w = snprintf(out, n, "%s/data/auto_scale.txt", d);
    return w > 0 && (size_t)w < n;
}
static int as_load(float top, int lvl[2])
{
    char p[1024];
    float t;
    int a, b, ok = 0;
    FILE *f;
    if (!as_path(p, sizeof p) || !(f = fopen(p, "r"))) return 0;
    if (fscanf(f, "%f %d %d", &t, &a, &b) == 3 && fabsf(t - top) < 0.001f && a >= 0 && a < AS_NLV && b >= 0 && b < AS_NLV &&
        (!a || top * as_lv[a] >= AS_FLOOR) && (!b || top * as_lv[b] >= AS_FLOOR)) {
        lvl[0] = a; lvl[1] = b; ok = 1;
    }
    fclose(f);
    return ok;
}
static void as_save(float top, int menu, int map)
{
    char p[1024];
    FILE *f;
    if (!as_path(p, sizeof p) || !(f = fopen(p, "w"))) return;
    fprintf(f, "%.4f %d %d\n", top, menu, map);
    fclose(f);
}
/* h2_diag.c: 1 while a map other than the main menu is loaded (weak: tools without the game have none) */
extern int h2_game_in_map(void) __attribute__((weak));
extern int app_auto_rate_60(void) __attribute__((weak));        /* android/app_menu.c */
extern void app_auto_rate_drop(const char *why) __attribute__((weak));
static void auto_scale_frame(void)
{
    const float *lv = as_lv;
    /* The main menu's 3D background costs more GPU than a match on some tablets (the onn: 38-52 ms vs 21-27 ms),
     * so the menus and the maps keep separate sizes: a step down in the menu does not carry into the match, and
     * each comes back at its own size. */
    typedef struct { unsigned since_up; int level, over, under, hold, nwin; double peak; } AsCtx;
    static AsCtx cx[2] = { { 1000, 0, 0, 0, 30, 0, 0 }, { 1000, 0, 0, 0, 30, 0, 0 } };
    static int cur = -1;
    static unsigned frames;
    static float top, mine;
    static double budget = -1;
    AsCtx *c;
    double avg;
    float now;
    int in_map;
    if (!auto_scale_on() || ++frames < 60) return;
    avg = s_auto_gpu / frames;
    frames = 0;
    s_auto_gpu = 0;
    {   /* VKR_AUTO_SCALE_MS, else the frame rate's: 30 ms at 30 fps, 15 at 60 (g_halo2_single_vblank, the 60 fps
         * setting; it can change in play, so read each window) */
        extern int g_halo2_single_vblank;
        static double env_ms = -1;
        if (env_ms < 0) env_ms = getenv("VKR_AUTO_SCALE_MS") ? atof(getenv("VKR_AUTO_SCALE_MS")) : 0.0;
        budget = env_ms > 0 ? env_ms : g_halo2_single_vblank ? AS_MS60 : 30.0;
    }
    now = gpu_scale_value();
    in_map = h2_game_in_map ? h2_game_in_map() != 0 : 0;
    if (!top || fabsf(now - mine) > 0.001f) {  /* first frame, or the player changed the scale: both start over */
        AsCtx fresh = { 1000, 0, 0, 0, 30, 0, 0 };
        int first = !top, lvl[2];
        top = mine = now;
        cx[0] = cx[1] = fresh;
        cur = in_map;
        if (first && as_load(top, lvl)) {   /* where the last run settled; each still steps up or down from there */
            cx[0].level = lvl[0];
            cx[1].level = lvl[1];
            if (cx[cur].level) {
                mine = top * lv[cx[cur].level];
                gpu_scale_set_value(mine);
            }
            VKR_LOG("auto scale: last run's sizes, menu %.3fx map %.3fx\n", top * lv[lvl[0]], top * lv[lvl[1]]);
            return;
        }
    }
    if (in_map != cur) {                /* into a map or back to the menu: that one's own size */
        cur = in_map;
        c = &cx[cur];
        c->over = c->under = c->nwin = 0;
        c->peak = 0;
        if (fabsf(top * lv[c->level] - mine) > 0.001f) {
            mine = top * lv[c->level];
            VKR_LOG("auto scale: %s -> %.3fx\n", cur ? "map loaded" : "main menu", mine);
            gpu_scale_set_value(mine);
        }
        return;                         /* this window straddled the switch */
    }
    c = &cx[cur];
    c->since_up++;
    c->nwin++;                          /* windows at this size, and the busiest of them */
    if (avg > c->peak) c->peak = avg;
    {   /* VKR_AUTO_SCALE_LOG=1: every window */
        static int lg = -1;
        if (lg < 0) lg = getenv("VKR_AUTO_SCALE_LOG") && getenv("VKR_AUTO_SCALE_LOG")[0] == '1';
        if (lg) VKR_LOG("auto scale window: %s GPU %.1f budget %.1f scale %.3f top %.3f level %d over %d under %d\n",
                        cur ? "map" : "menu", avg, budget, now, top, c->level, c->over, c->under);
    }
    if (avg > budget) { c->over++; c->under = 0; }
    else c->over = 0;
    /* up only when the busiest window of the last `hold` (~1 min) would fit at the larger size: quiet moments
     * (respawn, a wall) alone do not count */
    c->under = c->level > 0 && c->nwin >= c->hold &&
               c->peak * (lv[c->level - 1] / lv[c->level]) * (lv[c->level - 1] / lv[c->level]) < budget - 4.0
               ? c->hold : 0;
    if (c->nwin >= c->hold && !c->under) { c->nwin = 0; c->peak = 0; }   /* did not fit: judge the next block afresh */
    if (app_auto_rate_60 && app_auto_rate_60() && cur) {
        /* Frame rate Auto at 60, in play: never less sharp than the Xbox for it (the onn tablet held 60 only at
         * 0.67x, 2026-12-22). When 1x does not fit, over the last ten seconds or so, 30 fps at 1x is the better
         * picture. A player who picks 60 fps gets the smaller sizes. */
        static int hard;
        if (c->level > 0 && top * lv[c->level] < 0.999f && top > 0.999f) {      /* a size kept from 60 fps by choice */
            while (c->level > 0 && top * lv[c->level] < 0.999f) c->level--;
            c->over = c->under = c->nwin = 0;
            c->peak = 0;
            mine = top * lv[c->level];
            VKR_LOG("auto scale: map back to %.3fx (frame rate Auto)\n", mine);
            gpu_scale_set_value(mine);
            as_save(top, cx[0].level, cx[1].level);
            return;
        }
        if (top * lv[c->level + 1 < AS_NLV ? c->level + 1 : c->level] < 0.999f) {
            hard += avg > budget ? 1 : hard > 0 ? -1 : 0;
            if (hard >= 10) { hard = 0; app_auto_rate_drop("the GPU needs longer than a 60th of a second at 1x"); }
            c->over = 0;
        } else hard = 0;
    }
    if (c->over >= 2 && c->level < AS_NLV - 1 && top * lv[c->level + 1] >= AS_FLOOR) {
        c->level++;
        /* it went back up and over again soon after: wait twice as long before the next step up (up to ~4 min) */
        if (c->since_up <= 15 && c->hold < 120) c->hold *= 2;
        c->over = c->under = c->nwin = 0;
        c->peak = 0;
        mine = top * lv[c->level];
        VKR_LOG("auto scale: %s GPU %.1f ms/frame over %.0f ms -> %.3fx\n", cur ? "map" : "menu", avg, budget, mine);
        gpu_scale_set_value(mine);
        as_save(top, cx[0].level, cx[1].level);
    } else if (c->under >= c->hold && c->level > 0) {
        c->level--;
        c->since_up = 0;
        c->over = c->under = c->nwin = 0;
        c->peak = 0;
        mine = top * lv[c->level];
        VKR_LOG("auto scale: %s GPU %.1f ms/frame, room for more -> %.3fx\n", cur ? "map" : "menu", avg, mine);
        gpu_scale_set_value(mine);
        as_save(top, cx[0].level, cx[1].level);
    }
}

void vkr_stats_frame(void)
{
    static int on = -1, s_ab = -1;
    static unsigned frames;
    static double t0;
    slow_frame();
    pcache_save(0);
    pipe_frame();
    auto_scale_frame();
    if (on < 0) { on = getenv("VKR_STATS") && !strcmp(getenv("VKR_STATS"), "1"); t0 = now_ms(); }
    if (!on || ++frames < 120) return;
    {
        double f = frames, dt = now_ms() - t0;
        fprintf(stderr, "[VKR-STATS] %.1f ms/frame | per frame: draws %.0f passes %.1f submits %.1f waits %.1f (%.1f ms) "
                        "barriers %.1f uploads %.1f (%.0f KB) readbacks %.1f new pipelines %.1f feedback %.1f skipped %.1f | GPU %.1f ms%s\n",
                dt / f, st.draws / f, st.passes / f, st.submits / f, st.waits / f, st.wait_ms / f, st.barriers / f,
                st.uploads / f, st.upload_bytes / f / 1024.0, st.readbacks / f, st.pipes / f, st.feedback / f, st.skipped / f, st.gpu_ms / f,
                s_ab < 1 ? "" : s_ab_off ? " | ab off" : " | ab on");
        if (s_ab < 0) s_ab = getenv("VKR_AB") && getenv("VKR_AB")[0] == '1';
        if (s_ab == 1) {
            static unsigned n;
            if ((!ab_hires() && ab_scale() <= 0) || ++n % 3 == 0) s_ab_off = !s_ab_off;
        }
    }
    memset(&st, 0, sizeof st);
    frames = 0;
    t0 = now_ms();
}
