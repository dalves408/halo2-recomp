#include <sched.h>
#include <unistd.h>
#include "vk_output.h"

/* SwitchToThread: give the CPU away while the GPU works */
static void cpu_yield(void) { sched_yield(); }

static void query_error(const char *operation)
{
    /* a lost device is reported by vk_core itself (VK_ERROR_DEVICE_LOST) */
    fprintf(stderr, "[GPU-VK] %s failed; cannot safely complete outstanding GPU work\n", operation);
    fflush(stderr);
    abort();
}

/* An occlusion query. type is unused (part2 declares it as int, the D3D11_QUERY it was): D3D11
 * also made EVENT queries here, which are now serials from vkr_event(). */
static VkrQuery *query_create(int type)
{
    VkrQuery *q;
    (void)type;
    q = vkr_query_create();
    if (!q)
        query_error("vkr_query_create");
    return q;
}

/* perf12 debug, RECOMP_DEBUG_ZEQ=1: before each depth-EQUAL vertex-program
 * draw, count its samples under EQUAL, LESS_EQUAL and GREATER_EQUAL with
 * colour, depth and stencil writes off. LE-EQ is the number of pixels whose
 * depth comes out strictly nearer than the depth already stored, which for a
 * multi-pass light/decal over the same geometry is a mismatch (z-fight);
 * GE-EQ also counts honestly occluded pixels. Runs only in the two frames a
 * RECOMP_DEBUG_PROBE trigger arms (needs RECOMP_DEBUG_PROBE set). Slow (synchronous queries);
 * also adds to any guest occlusion query open at the time. */
static int zeq_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_DEBUG_ZEQ");
        on = e && e[0] == '1';
    }
    return on;
}

static RBlend s_zeq_blend_obj;            /* colour writes off */
static RBlend *s_zeq_blend;
static uint64_t s_zeq_tot[3];
static unsigned s_zeq_draws, s_zeq_bad, s_zeq_gen;

static uint64_t zeq_count(const Nv2aRenderState *rs, uint32_t func, UINT n, UINT start)
{
    Nv2aRenderState c = *rs;
    RDepth *ds;
    VkrQuery *q;
    uint64_t v = 0;
    c.depth_func = func;
    c.depth_write = 0;
    c.stencil_write_mask = 0;
    ds = get_ds(&c, 1);
    if (!ds) return 0;
    q = query_create(0);
    if (!q) return 0;
    rs_depth(ds, s_fragment.stencil);
    vkr_query_begin(q);
    rs_draw_indexed(n, start, 0);
    vkr_query_end(q);
    while (!vkr_query_result(q, &v, 0))
        cpu_yield();
    vkr_query_release(q);
    return v;
}

static void zeq_measure(const Nv2aRenderState *rs, UINT n, UINT start)
{
    uint64_t eq, le, ge;
    if (!s_zeq_blend) {
        memset(&s_zeq_blend_obj, 0, sizeof s_zeq_blend_obj);
        s_zeq_blend_obj.a.colorWriteMask = 0;
        s_zeq_blend = &s_zeq_blend_obj;
    }
    if (s_zeq_gen != s_gen) {
        if (s_zeq_draws)
            fprintf(stderr, "[ZEQ] frame %u: %u equal-depth draws, %u with near misses;"
                            " samples eq %llu, nearer %llu, farther-or-hidden %llu\n",
                    s_zeq_gen, s_zeq_draws, s_zeq_bad, (unsigned long long)s_zeq_tot[0],
                    (unsigned long long)s_zeq_tot[1], (unsigned long long)s_zeq_tot[2]);
        s_zeq_gen = s_gen;
        s_zeq_draws = s_zeq_bad = 0;
        memset(s_zeq_tot, 0, sizeof s_zeq_tot);
    }
    rs_blend(s_zeq_blend, s_fragment.factor);
    eq = zeq_count(rs, 0x202, n, start);
    le = zeq_count(rs, 0x203, n, start);
    ge = zeq_count(rs, 0x206, n, start);
    rs_blend(s_fragment.blend, s_fragment.factor);
    rs_depth(s_fragment.depth, s_fragment.stencil);
    s_zeq_draws++;
    s_zeq_tot[0] += eq;
    s_zeq_tot[1] += le > eq ? le - eq : 0;
    s_zeq_tot[2] += ge > eq ? ge - eq : 0;
    if (le > eq) s_zeq_bad++;
#ifdef RECOMP_DEBUG_TOOLS
    if (s_dl_rec) {
        s_dl_rec->has_zeq = 1;
        s_dl_rec->zeq_eq = eq;
        s_dl_rec->zeq_le = le > eq ? le - eq : 0;
        s_dl_rec->zeq_ge = ge > eq ? ge - eq : 0;
    }
#endif
}
/* debug: in the probe window, describe (and dump level 0 of) the view bound
 * to pixel-shader slot 0 before a draw. RECOMP_DEBUG_PROBE_SRV=1. */
static void probe_srv(uint32_t seq)
{
    VkImageView srv = R.d.srv[VKD_STAGE_PS][0];
    if (!srv) { fprintf(stderr, "[PROBE] draw %u srv0 none\n", seq); return; }
    /* VK-TODO: the PC build described the texture behind the view and dumped its level 0
     * (srv_<gen>_<seq>_f<fmt>_<w>x<h>_p<pitch>.bin); a VkImageView does not lead back to its
     * VkrImage, so only the view is named here. */
    fprintf(stderr, "[PROBE] draw %u srv0 view %p\n", seq, (void *)(uintptr_t)srv);
}
static VkrQuery *query_get(void)
{
    return s_q_free ? s_q_pool[--s_q_free] : query_create(0);
}

static void query_put(VkrQuery *q)
{
    if (s_q_free < MAX_QUERIES)
        s_q_pool[s_q_free++] = q;
    else
        vkr_query_release(q);
}

/* GPU work batches: each ends with an event, a vk_core serial (vkr_event) that is done once
 * everything recorded before it has finished on the GPU. */
#define MAX_GPU_WORK_BATCHES 8
#define MAX_GPU_WORK_OPERATIONS 128
static uint64_t s_work_events[MAX_GPU_WORK_BATCHES];
static struct {
    uint32_t address, value;
} s_work_release[MAX_GPU_WORK_BATCHES];
static unsigned s_work_head, s_work_count, s_work_operations;
static unsigned s_work_submitted, s_work_wait_count, s_work_peak;

static void d3d_poll_reports(void);

void nv2a_fence_published(void);

static void publish_semaphore(uint32_t address, uint32_t value)
{
    InterlockedExchange((volatile LONG *)GUEST(address), (LONG)value);
    nv2a_fence_published();         /* the game's thread may sleep until it (nv2a_pfb_flush.c) */
}

static int gpu_work_retire(int wait)
{
    uint64_t event = s_work_events[s_work_head];

    RPZ_BEGIN(rpz_wait);
    if (wait) {
        s_st.work_waits++;
        s_work_wait_count++;
    }
    while (!vkr_done(event)) {
        /* D3D's GetData without DONOTFLUSH sent the work. Here a poll sends the batch only when a
         * guest semaphore waits on it (the title may spin on it with nothing more to draw); a
         * wait always does. */
        if (event >= vkr_serial() && (wait || s_work_release[s_work_head].address))
            vkr_submit();
        if (!wait)
            return 0;
        d3d_poll_reports();
        cpu_yield();
    }
    if (wait)
        RPZ_END(RPZ_GPU_WAIT, rpz_wait);
    if (s_work_release[s_work_head].address) {
        publish_semaphore(s_work_release[s_work_head].address, s_work_release[s_work_head].value);
        s_work_release[s_work_head].address = 0;
    }
    s_work_events[s_work_head] = 0;
    s_work_head = (s_work_head + 1) % MAX_GPU_WORK_BATCHES;
    --s_work_count;
    return 1;
}

static void gpu_work_checkpoint(void)
{
    unsigned slot;

    static int merge = -1;
    if (!s_work_operations)
        return;
    /* A batch with no guest semaphore to release only bounds the work: the newest such batch grows instead of a
     * new one starting. Eight of them filled the ring and its wait sent the batch in the middle of the frame's
     * scene, which ends the render pass (on a tiler a store and load of the 3D picture: the onn at 2x, ~1 a frame).
     * RECOMP_GPU_WORK_MERGE=0: a batch every 128 operations again. */
    if (merge < 0) { const char *e = getenv("RECOMP_GPU_WORK_MERGE"); merge = !(e && e[0] == '0'); }
    if (merge && !vkr_ab_off() && s_work_count) {
        unsigned last = (s_work_head + s_work_count - 1) % MAX_GPU_WORK_BATCHES;
        if (!s_work_release[last].address) {
            s_work_events[last] = vkr_event();
            s_work_operations = 0;
            return;
        }
    }
    while (s_work_count == MAX_GPU_WORK_BATCHES)
        gpu_work_retire(1);
    slot = (s_work_head + s_work_count) % MAX_GPU_WORK_BATCHES;
    s_work_events[slot] = vkr_event();
    ++s_work_count;
    ++s_work_submitted;
    ++s_st.work_batches;
    if (s_work_peak < s_work_count)
        s_work_peak = s_work_count;
    s_work_operations = 0;
}

static int s_flush_draws = -1;
static unsigned s_flush_count;

static void gpu_work_begin(void)
{
    if (s_flush_draws < 0) {
        const char *e = getenv("RECOMP_GPU_FLUSH_DRAWS");
        uint32_t v = vkr.props.vendorID;
        /* Tile-based GPUs (ARM Mali, Qualcomm Adreno, Imagination PowerVR, Apple): off by default. */
        int tiled = v == 0x13B5 || v == 0x5143 || v == 0x1010 || v == 0x106B;
        s_flush_draws = e && *e ? atoi(e) : tiled ? 0 : 128;
    }
    /* Every N draws the batch goes to the GPU so it starts early (D3D11 Flush). In Vulkan this
     * also ends the render pass in progress: on a tile-based GPU each one stores the whole target to
     * memory and loads it back, ~6 a frame in a match (the onn's Mali, 2026-12-11), so it is off there.
     * RECOMP_GPU_FLUSH_DRAWS=n sets it (0 = off). */
    if (s_flush_draws > 0 && ++s_flush_count >= (unsigned)s_flush_draws) {
        s_flush_count = 0;
        if (!rpz_ab_off(32) && vkr_recorded())
            vkr_submit();
    }
    if (s_work_operations >= MAX_GPU_WORK_OPERATIONS)
        gpu_work_checkpoint();
    if (!s_work_operations && s_work_count == MAX_GPU_WORK_BATCHES)
        gpu_work_retire(1);
    ++s_work_operations;
}

static void gpu_work_finish(void)
{
    gpu_work_checkpoint();
    while (s_work_count)
        gpu_work_retire(1);
}

void bruteforce_d3d11_finish(void)
{
    if (s_dev)
        gpu_work_finish();
}

void bruteforce_d3d11_release(uint32_t address, uint32_t value)
{
    if (s_dev) {
        static int async = -1;
        if (async < 0) {
            const char *setting = getenv("RECOMP_GPU_ASYNC_FENCE");
            async = !setting || strcmp(setting, "0") != 0;
        }
        if (async) {
            while (s_work_count && gpu_work_retire(0))
                ;
            gpu_work_checkpoint();
            if (s_work_count) {
                unsigned last = (s_work_head + s_work_count - 1) % MAX_GPU_WORK_BATCHES;
                if (s_work_release[last].address) {
                    /* Keep releases ordered even when two share a draw boundary. */
                    s_work_operations = 1;
                    gpu_work_checkpoint();
                    last = (s_work_head + s_work_count - 1) % MAX_GPU_WORK_BATCHES;
                }
                s_work_release[last].address = address;
                s_work_release[last].value = value;
                return;
            }
        } else {
            gpu_work_finish();
        }
    }
    publish_semaphore(address, value);
}

static double query_divisor(void)
{
    double logical, physical;

    if (!s_cur || !s_cur->w || !s_cur->h)
        return 1.0;
    logical = (double)s_cur->w * s_cur->h;
    physical = (double)s_cur->pw * s_cur->ph;
    return physical > 0.0 ? physical / logical : 1.0;
}

static uint64_t normalize_query_count(uint64_t count, double divisor)
{
    return divisor < 0.999999 || divisor > 1.000001
               ? (uint64_t)((double)count / divisor + 0.5)
               : count;
}

static void query_begin(void)
{
    s_q_active = query_get();
    s_q_active_divisor = query_divisor();
    vkr_query_begin(s_q_active);
}

/* Wait for every ended query and add its count. */
static void query_drain(void)
{
    int i;
    double t0 = qpc_ms();
    RPZ_BEGIN(rpz_q);
    for (i = 0; i < s_q_npending; i++) {
        uint64_t n = 0;
        while (!vkr_query_result(s_q_pending[i], &n, 0))   /* sends the batch when needed */
            cpu_yield();
        s_q_total += normalize_query_count(n, s_q_pending_divisor[i]);
#ifdef H2_BUGCAPTURE
        if (s_capstats && s_capz_lines++ < 6000)
            fprintf(stderr, "[CAPZ] g%u query %llu samples / %.3f = %llu\n", s_gen, (unsigned long long)n,
                    s_q_pending_divisor[i], (unsigned long long)normalize_query_count(n, s_q_pending_divisor[i]));
#endif
        query_put(s_q_pending[i]);
    }
    s_q_npending = 0;
    s_q_wait_ms += qpc_ms() - t0;
    RPZ_END(RPZ_GPU_WAIT, rpz_q);
}

static void query_end(void)
{
    if (!s_q_active)
        return;
    vkr_query_end(s_q_active);
    if (s_q_npending == MAX_QUERIES)
        query_drain();
    s_q_pending[s_q_npending] = s_q_active;
    s_q_pending_divisor[s_q_npending++] = s_q_active_divisor;
    s_q_active = NULL;
}

static int query_suspend_clear(void)
{
    int counting = s_q_active != NULL;
    if (counting)
        query_end();
    return counting;
}

static void query_resume_clear(int counting)
{
    if (counting)
        query_begin();
}

/* Asynchronous visibility reports (the default; RECOMP_GPU_ZPASS=sync turns
 * them off): a report is written into guest memory when its queries
 * complete, polled from the NV2A thread's loop, instead of waiting for the
 * GPU at GET_REPORT. The title sees the result later in time, as it would
 * from the console's GPU, and D3D's own polling waits for it. Waiting at
 * every report kept the CPU and GPU taking turns: on Intel UHD graphics at 1x
 * (Metropolis, standing still) the default went from 45.8 to 54.2 fps. */
typedef struct {
    uint32_t va;
    uint64_t stamp;
    uint64_t prefix;
    int reset;                          /* a clear came before these queries */
    int nq;
    uint64_t event;                     /* vkr_event() after the queries */
    VkrQuery *q[MAX_QUERIES];
    double divisor[MAX_QUERIES];
} Report;
static Report *s_rep;                   /* ring of MAX_REPORTS */
static uint32_t s_rep_head, s_rep_tail;
static uint64_t s_rep_running;          /* the count since the last clear, resolved */
static int s_rep_reset_next;
static int s_zpass_async;
static double s_rep_last_flush;

static void report_write(const Report *r, uint64_t count)
{
    uint8_t *at = GUEST(r->va);
    uint32_t c = count > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)count, done = 0;
    memcpy(at, &r->stamp, 8);
    memcpy(at + 8, &c, 4);
    MemoryBarrier();
    memcpy(at + 12, &done, 4);
    s_rep_written++;
#ifdef H2_BUGCAPTURE
    if (s_capstats && s_capz_lines++ < 6000)
        fprintf(stderr, "[CAPZ] g%u report %08X %u\n", s_gen, r->va, c);
#endif
}

/* A report still waits for the GPU: make sure its batch has been sent (at most every 0.25 ms,
 * as the D3D11 Flush was; a batch already sent needs nothing). */
static void report_pending(uint64_t serial)
{
    double now = qpc_ms();
    if (now - s_rep_last_flush > 0.25) {
        if (serial >= vkr_serial())
            vkr_submit();
        s_rep_last_flush = now;
    }
    s_rep_flushes++;
}

/* Complete reports in command order, only after all preceding GPU work. */
static void d3d_poll_reports(void)
{
    LONG owner = InterlockedCompareExchange(&s_device_thread, 0, 0);
    if (!owner || (DWORD)owner != GetCurrentThreadId() || !s_rep)
        return;
    while (s_rep_head != s_rep_tail) {
        Report *r = &s_rep[s_rep_head % MAX_REPORTS];
        uint64_t sum = r->prefix;
        int i;
        if (!vkr_done(r->event)) {
            report_pending(r->event);
            return;
        }
        for (i = 0; i < r->nq; i++) {
            uint64_t n = 0;
            if (!vkr_query_result(r->q[i], &n, 1)) {
                report_pending(r->event);
                return;
            }
            sum += normalize_query_count(n, r->divisor[i]);
        }
        if (r->reset)
            s_rep_running = 0;
        s_rep_running += sum;
        report_write(r, s_rep_running);
        for (i = 0; i < r->nq; i++)
            query_put(r->q[i]);
        r->event = 0;
        s_rep_head++;
    }
}

static void d3d_poll(void)
{
    LONG owner = InterlockedCompareExchange(&s_device_thread, 0, 0);
    if (!owner || (DWORD)owner != GetCurrentThreadId())
        return;
    while (s_work_count && gpu_work_retire(0))
        ;
    d3d_poll_reports();
}

static int d3d_zpass_report(uint32_t report_va, uint64_t stamp)
{
    Report *r;
    int counting = s_q_active != NULL, i;

    if (!s_zpass_async || !s_dev)
        return 0;
    gpu_work_begin();
    if (!s_rep && !(s_rep = (Report *)calloc(MAX_REPORTS, sizeof *s_rep))) {
        fprintf(stderr, "[GPU-D3D11] cannot allocate asynchronous reports; using synchronous queries\n");
        s_zpass_async = 0;
        return 0;
    }
    if (s_rep_tail - s_rep_head == MAX_REPORTS)
        while (s_rep_tail - s_rep_head == MAX_REPORTS) {
            d3d_poll();
            cpu_yield();
        }
    query_end();
    r = &s_rep[s_rep_tail % MAX_REPORTS];
    r->va = report_va;
    r->stamp = stamp;
    r->prefix = s_q_total;
    r->reset = s_rep_reset_next;
    r->nq = s_q_npending;
    r->event = vkr_event();
    for (i = 0; i < s_q_npending; i++) {
        r->q[i] = s_q_pending[i];
        r->divisor[i] = s_q_pending_divisor[i];
    }
    s_q_npending = 0;
    s_q_total = 0;
    s_rep_reset_next = 0;
    s_rep_tail++;
    if (counting)
        query_begin();
    d3d_poll();
    return 1;
}

static void d3d_zpass(int op)
{
    if (!ensure_device())
        return;
    gpu_work_begin();
    if (s_zpass_async && op == NV2A_ZPASS_CLEAR) {
        /* Discarded queries may still be in flight, so never reuse them.
         * (vkr_query_release waits for a query the GPU still has.) */
        int counting = s_q_active != NULL, i;
        query_end();
        for (i = 0; i < s_q_npending; i++)
            vkr_query_release(s_q_pending[i]);
        s_q_npending = 0;
        s_q_total = 0;
        s_rep_reset_next = 1;
        if (counting)
            query_begin();
        return;
    }
#ifdef H2_BUGCAPTURE
    if (s_capstats && s_capz_lines++ < 6000)
        fprintf(stderr, "[CAPZ] g%u op %s\n", s_gen, op == NV2A_ZPASS_BEGIN ? "begin" : op == NV2A_ZPASS_END ? "end"
                : op == NV2A_ZPASS_CLEAR ? "clear" : "clear-value");
#endif
    if (op == NV2A_ZPASS_BEGIN) {
        query_end();
        query_begin();
    } else if (op == NV2A_ZPASS_END) {
        query_end();
    } else {                                /* CLEAR_REPORT_VALUE */
        int counting = s_q_active != NULL;
        query_end();
        query_drain();
        s_q_total = 0;
        if (counting)
            query_begin();
    }
}

static uint32_t d3d_zpass_count(void)
{
    int counting = s_q_active != NULL;
    if (!s_dev)
        return 0;
    gpu_work_begin();
    query_end();
    query_drain();
    if (counting)
        query_begin();
    s_q_reads++;
#ifdef H2_BUGCAPTURE
    if (s_capstats && s_capz_lines++ < 6000)
        fprintf(stderr, "[CAPZ] g%u read %llu\n", s_gen, (unsigned long long)s_q_total);
#endif
    return s_q_total > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)s_q_total;
}

/* ---- readback and flip ----------------------------------------------------- */

/* Host copies of a guest-sized surface (the PC build's staging textures). */
static VkrReadback s_staging;
static uint32_t s_staging_w, s_staging_h, s_staging_bpp;
static VkrImage *s_readback_resolve;
static uint32_t s_readback_resolve_w, s_readback_resolve_h, s_readback_resolve_bpp;
/* The frame for the screen (vk_output.h) when it must be resized from the surface first. The PC
 * build copied every frame into a texture shared with its presenter behind a keyed mutex; here
 * vkr_output_frame takes the image itself, so this image exists only for the scaled case. */
static VkrImage *s_present;
static uint32_t s_present_w, s_present_h;
static int s_present_failed;

/* host bytes per pixel of a surface's image */
static uint32_t surf_host_bpp(uint32_t bpp)
{
    uint32_t n = vkr_format_bytes(surf_format(bpp));
    return n ? n : 4;
}

static int readback_alloc_for(VkrReadback *rb, const Surf *sf)
{
    return vkr_readback_alloc(rb, (VkDeviceSize)sf->w * sf->h * surf_host_bpp(sf->bpp));
}

typedef struct {
    VkrImage *texture;
    uint32_t width, height;
} SharedPresent;

static void release_shared_candidate(SharedPresent *present)
{
    if (present->texture) vkr_image_release(present->texture);
    memset(present, 0, sizeof *present);
}

static void release_shared_present(void)
{
    if (s_present) vkr_image_release(s_present);
    s_present = NULL;
    s_present_w = s_present_h = 0;
}

static int create_shared_present(uint32_t width, uint32_t height, SharedPresent *present)
{
    memset(present, 0, sizeof *present);
    present->texture = scale_test_failure("shared-texture") ? NULL :
        vkr_image_create(width, height, 1, 1, VK_FORMAT_B8G8R8A8_UNORM,
                         VKR_IMG_SAMPLED | VKR_IMG_COLOR, 1);
    if (!present->texture) {
        fprintf(stderr, "[GPU-VK] presentation image %ux%u failed;"
                        " retaining prior presentation resources\n", width, height);
        release_shared_candidate(present);
        return 0;
    }
    present->width = width;
    present->height = height;
    return 1;
}

static void install_shared_present(SharedPresent *present)
{
    release_shared_present();
    s_present = present->texture;
    s_present_w = present->width;
    s_present_h = present->height;
    memset(present, 0, sizeof *present);
}

/* (No keyed mutex to take any more: nothing can be busy, only the image may need a new size.) */
static int prepare_shared_present(uint32_t width, uint32_t height, SharedPresent *candidate)
{
    memset(candidate, 0, sizeof *candidate);
    if (s_present_failed)
        return 0;
    if (s_present && s_present_w == width && s_present_h == height)
        return 1;
    return create_shared_present(width, height, candidate);
}

/* vk_output takes a frame now without waiting: wait up to about a refresh for it */
static int output_ready_wait(void)
{
    double t0;
    if (vkr_output_ready())
        return 1;
    t0 = qpc_ms();
    while (qpc_ms() - t0 < 20.0) {
        usleep(500);
        if (vkr_output_ready())
            return 1;
    }
    return 0;
}

/* The flipped frame to the screen on the GPU (vk_output.h), without a trip through guest memory. */
static void publish_shared_present(Surf *sf)
{
    uint32_t width = sf->pw, height = sf->ph;
    VkrImage *frame;

    s_shared_ok = 0;
    if (!s_direct_present || s_present_failed)
        return;
    if (sf->bpp != 4 || sf->pitch != sf->w * 4)
        return;
    if (gpu_scale_requested()) {
        if (gpu_scale_native() && !gpu_scale_fixed_output(NULL, NULL))
            gpu_scale_output_size(&width, &height);
        else {
            uint32_t ow = 0, oh = 0;
            if (vkr_output_size(&ow, &oh) && ow && oh) {
                width = ow;
                height = oh;
            }
        }
    }
    /* Wait (up to a refresh) for the output to take the frame rather than give
     * up at once: on the PC a frame that gave up went out as the 640x480 CPU
     * copy, and at 3x+ those blurry frames between sharp ones read as menu
     * flicker (a test laptop, 2026-11-25). */
    if (!output_ready_wait()) {
        s_st.present_busy++;
        return;
    }
    surf_resolve_raw(sf);
    if (sf->pw == width && sf->ph == height) {
        frame = sf->tex;            /* vk_output reads it in this batch: no copy needed */
    } else {
        SharedPresent candidate;
        enum GpuScaleBlitMode mode =
            sf->pw > width || sf->ph > height ? GPU_SCALE_BLIT_BOX
                                              : GPU_SCALE_BLIT_CATMULL_ROM;
        if (!prepare_shared_present(width, height, &candidate))
            return;
        if (candidate.texture)
            install_shared_present(&candidate);
        if (!d3d_scale_blit(sf->srv, sf->pw, sf->ph, s_present, width, height, mode)) {
            fprintf(stderr, "[GPU-VK] final scaled presentation resolve failed;"
                            " presentation stopped\n");
            s_present_failed = 1;
            return;
        }
        frame = s_present;
    }
#ifdef RECOMP_DEBUG_TOOLS
    aa_test_trigger();
#endif
    if (halo2_fxaa_enabled() || halo2_smaa_enabled()) {
        /* FXAA and SMAA set their own shaders, constants, samplers and
         * output state and do not put them back. */
        s_pipe.valid = 0;
        s_fragment.valid = 0;
        if (halo2_smaa_enabled())
            frame = vkr_smaa_apply(frame, width, height);
    }
#ifdef RECOMP_DEBUG_TOOLS
    /* VK-TODO: screenshot copy of frame (screenshot.c takes D3D11 objects) */
#endif
    if (vkr_output_frame(frame, width, height, xbox_FramebufferWindowNextFrameId())) {
        s_st.present_shared++;
        s_shared_ok = 1;
    }
    if (vkr_recorded())
        vkr_submit();               /* the PC build flushed here before handing the frame over */
}

typedef struct {
    VkrImage *texture;
    uint32_t width, height, bpp;
} ReadbackResolve;

static void release_readback_candidate(ReadbackResolve *resolve)
{
    if (resolve->texture) vkr_image_release(resolve->texture);
    memset(resolve, 0, sizeof *resolve);
}

static int create_readback_resolve(const Surf *sf, ReadbackResolve *resolve)
{
    memset(resolve, 0, sizeof *resolve);
    resolve->texture = scale_test_failure("readback-texture") ? NULL :
        vkr_image_create(sf->w, sf->h, 1, 1, surf_format(sf->bpp), VKR_IMG_COLOR | VKR_IMG_SAMPLED, 1);
    if (!resolve->texture) {
        fprintf(stderr, "[GPU-SCALE] readback resolve creation failed;"
                        " retaining prior readback resources\n");
        release_readback_candidate(resolve);
        return 0;
    }
    resolve->width = sf->w;
    resolve->height = sf->h;
    resolve->bpp = sf->bpp;
    return 1;
}

static void install_readback_resolve(ReadbackResolve *resolve)
{
    if (s_readback_resolve) vkr_image_release(s_readback_resolve);
    s_readback_resolve = resolve->texture;
    s_readback_resolve_w = resolve->width;
    s_readback_resolve_h = resolve->height;
    s_readback_resolve_bpp = resolve->bpp;
    memset(resolve, 0, sizeof *resolve);
}

static int create_staging_texture(const Surf *sf, VkrReadback *texture)
{
    memset(texture, 0, sizeof *texture);
    if (scale_test_failure("staging-texture") || !readback_alloc_for(texture, sf)) {
        fprintf(stderr, "[GPU-VK] readback buffer creation failed;"
                        " retaining prior readback resources\n");
        return 0;
    }
    return 1;
}

static void install_staging_texture(VkrReadback *texture, const Surf *sf)
{
    vkr_readback_free(&s_staging);
    s_staging = *texture;
    memset(texture, 0, sizeof *texture);
    s_staging_w = sf->w;
    s_staging_h = sf->h;
    s_staging_bpp = sf->bpp;
}

static VkrImage *readback_source(Surf *sf)
{
    surf_resolve(sf);
    if (sf->pw == sf->w && sf->ph == sf->h)
        return sf->tex;
    if (!s_readback_resolve || s_readback_resolve_w != sf->w ||
        s_readback_resolve_h != sf->h || s_readback_resolve_bpp != sf->bpp) {
        ReadbackResolve candidate;
        if (!create_readback_resolve(sf, &candidate))
            return NULL;
        install_readback_resolve(&candidate);
    }
    if (!d3d_scale_blit(sf->srv, sf->pw, sf->ph, s_readback_resolve,
                        sf->w, sf->h,
                        sf->pw > sf->w || sf->ph > sf->h ? GPU_SCALE_BLIT_BOX
                                                         : GPU_SCALE_BLIT_BILINEAR)) {
        fprintf(stderr, "[GPU-SCALE] guest-sized readback resolve failed\n");
        return NULL;
    }
    return s_readback_resolve;
}
/* ---- debug surface probe (perf12) ----------------------------------------
 * RECOMP_DEBUG_PROBE=va[,va...] (hex) and RECOMP_DEBUG_PROBE_TRIGGER=<file>:
 * when the trigger file appears it is deleted and, for the next two frames,
 * each listed colour surface is copied out before any draw that follows a
 * write to it, and each listed address that is sampled as a texture without
 * a surface behind it is decoded once from guest memory. Raw BGRA8 (or
 * B5G6R5 for 16-bit surfaces) goes to RECOMP_DEBUG_PROBE_DIR as
 * probe_<gen>_<seq>_<S|T>_<va>_<w>x<h>_<bpp>.raw. Off unless set. */
static uint32_t s_probe_va[8];
static uint64_t s_probe_ws[8];
static int s_probe_tex_done[8];
static int s_probe_n = -1;
static unsigned s_probe_count;
static uint32_t s_probe_polled;

static void probe_init(void)
{
    const char *e = getenv("RECOMP_DEBUG_PROBE");
    s_probe_n = 0;
    while (e && *e && s_probe_n < 8) {
        char *end;
        unsigned long v = strtoul(e, &end, 16);
        if (end == e) break;
        s_probe_va[s_probe_n++] = (uint32_t)v;
        e = *end == ',' ? end + 1 : end;
    }
}

static void probe_write(const char *kind, uint32_t va, uint32_t seq, uint32_t w,
                        uint32_t h, uint32_t bpp, const void *data, size_t pitch)
{
    const char *dir = getenv("RECOMP_DEBUG_PROBE_DIR");
    char path[512];
    FILE *f;
    uint32_t y;
    snprintf(path, sizeof path, "%s\\probe_%u_%05u_%s_%08X_%ux%u_%u.raw",
             dir && *dir ? dir : ".", s_gen, seq, kind, va, w, h, bpp);
    f = fopen(path, "wb");
    if (!f) return;
    for (y = 0; y < h; ++y)
        fwrite((const uint8_t *)data + (size_t)y * pitch, 1, (size_t)w * bpp, f);
    fclose(f);
    s_probe_count++;
}

static void probe_dump_surf(Surf *sf, uint32_t seq)
{
    VkrReadback st;
    const uint8_t *p;
    VkrImage *src;
    src = readback_source(sf);
    if (!src) return;
    if (!readback_alloc_for(&st, sf)) return;
    vkr_readback_image(&st, src, 0, 0, 0, 0, sf->w, sf->h);
    p = vkr_readback_map(&st, 0);          /* debug: waits for the GPU */
    if (p)
        probe_write("S", sf->va, seq, sf->w, sf->h, sf->bpp == 2 ? 2 : 4, p, st.pitch);
    vkr_readback_free(&st);
    if (s_cur)
        bind_targets(s_cur, s_cur_depth);
}

static void probe_check(uint32_t seq, const Nv2aXBatch *xb)
{
    const char *trig;
    int i, st;
    if (s_probe_n < 0) probe_init();
    if (!s_probe_n) return;
    trig = getenv("RECOMP_DEBUG_PROBE_TRIGGER");
    if (!s_probe_armed && s_probe_polled != s_gen && trig && *trig &&
        access(trig, F_OK) == 0) {
        remove(trig);
        s_probe_armed = s_gen + 1;
        s_probe_count = 0;
        memset(s_probe_ws, 0, sizeof s_probe_ws);
        memset(s_probe_tex_done, 0, sizeof s_probe_tex_done);
        fprintf(stderr, "[PROBE] armed for frames %u-%u\n", s_probe_armed, s_probe_armed + 1);
    }
    s_probe_polled = s_gen;            /* the trigger file is polled once a frame */
    {   /* RECOMP_DEBUG_PROBE_ON_TEX=va or WxH: arm once, the first time a draw samples
         * that address (or a texture of that size); the texture joins the probe list. */
        static int on_tex_done;
        const char *ot = getenv("RECOMP_DEBUG_PROBE_ON_TEX");
        if (!s_probe_armed && !on_tex_done && ot && *ot && xb) {
            unsigned ww = 0, wh = 0;
            uint32_t want = 0;
            if (sscanf(ot, "%ux%u", &ww, &wh) != 2) { ww = wh = 0; want = (uint32_t)strtoul(ot, NULL, 16); }
            for (st = 0; st < 4; ++st)
                if (xb->tex_valid[st] && (ww ? xb->tex[st].width == ww && xb->tex[st].height == wh
                                             : xb->tex[st].offset == want)) {
                    want = xb->tex[st].offset;
                    if (s_probe_n < 8) s_probe_va[s_probe_n++] = want;
                    on_tex_done = 1;
                    s_probe_armed = s_gen + 1;
                    s_probe_count = 0;
                    memset(s_probe_ws, 0, sizeof s_probe_ws);
                    memset(s_probe_tex_done, 0, sizeof s_probe_tex_done);
                    {   /* also take a DEL capture of the same frames */
                        const char *sst = getenv("RECOMP_DEBUG_SCREENSHOT_TRIGGER");
                        FILE *tf = sst && *sst ? fopen(sst, "w") : NULL;
                        if (tf) fclose(tf);
                    }
                    fprintf(stderr, "[PROBE] armed by texture %08X for frames %u-%u\n",
                            want, s_probe_armed, s_probe_armed + 1);
                    break;
                }
        }
    }
    if (!s_probe_armed) return;
    if (s_gen > s_probe_armed + 1) {
        fprintf(stderr, "[PROBE] done: %u dumps\n", s_probe_count);
        if (s_zeq_draws)
            fprintf(stderr, "[ZEQ] frame %u: %u equal-depth draws, %u with near misses;"
                            " samples eq %llu, nearer %llu, farther-or-hidden %llu\n",
                    s_zeq_gen, s_zeq_draws, s_zeq_bad, (unsigned long long)s_zeq_tot[0],
                    (unsigned long long)s_zeq_tot[1], (unsigned long long)s_zeq_tot[2]);
        s_zeq_draws = s_zeq_bad = 0;
        memset(s_zeq_tot, 0, sizeof s_zeq_tot);
        s_probe_armed = 0;
        return;
    }
    if (xb && xb->state && s_gen >= s_probe_armed) {   /* log SET_CLIP_MIN/MAX changes */
        static float lmin = -1.0f, lmax = -1.0f;
        static uint32_t lzc = ~0u, lrt = ~0u;
        uint32_t zc = nv2a_backend_reg(0x1D78);   /* SET_ZMIN_MAX_CONTROL */
        uint32_t rt = s_cur ? s_cur->va : 0;
        if (xb->state->depth_min != lmin || xb->state->depth_max != lmax || zc != lzc || rt != lrt) {
            lmin = xb->state->depth_min; lmax = xb->state->depth_max; lzc = zc; lrt = rt;
            fprintf(stderr, "[PROBE] frame %u draw %u rt %08X: clip min %.1f max %.1f (zmax %.0f) zminmax_control %08X control0 %08X surface_format %08X\n",
                    s_gen, seq, rt, lmin, lmax, zeta_max(), zc, nv2a_backend_reg(0x0290),
                    nv2a_backend_reg(0x0208));
        }
    }
    {   /* RECOMP_DEBUG_PROBE_MAX: dump cap per window (default 240) */
        static unsigned probe_max;
        if (!probe_max) {
            const char *pm = getenv("RECOMP_DEBUG_PROBE_MAX");
            probe_max = pm && atoi(pm) > 0 ? (unsigned)atoi(pm) : 240u;
        }
        if (s_gen < s_probe_armed || s_probe_count >= probe_max) return;
    }
    if (xb && getenv("RECOMP_DEBUG_PROBE_ALLTEX")) {
        /* every distinct non-surface texture sampled in the window, once */
        static uint32_t seen[48];
        static unsigned nseen, seen_armed;
        if (seen_armed != s_probe_armed) { seen_armed = s_probe_armed; nseen = 0; }
        for (st = 0; st < 4; ++st) {
            const Nv2aTexture *t = &xb->tex[st];
            unsigned k;
            uint32_t *px;
            if (!xb->tex_valid[st] || nseen >= 48 || find_surf(t->offset) ||
                !t->width || !t->height || t->width * t->height > 2048u * 2048u)
                continue;
            for (k = 0; k < nseen && seen[k] != t->offset; ++k) ;
            if (k < nseen) continue;
            seen[nseen++] = t->offset;
            px = (uint32_t *)malloc((size_t)t->width * t->height * 4);
            if (px && nv2a_backend_decode_texture(t, px)) {
                char kind[16];
                snprintf(kind, sizeof kind, "T%02X", t->color);
                probe_write(kind, t->offset, seq, t->width, t->height, 4, px,
                            (size_t)t->width * 4);
            }
            free(px);
        }
    }
    if (xb && xb->state && getenv("RECOMP_DEBUG_PROBE_STATE")) {
        /* one line per draw in the probe window: what this draw (seq) is */
        const Nv2aRenderState *r = xb->state;
        char tx[4][48];
        for (st = 0; st < 4; ++st)
            if (xb->tex_valid[st])
                snprintf(tx[st], sizeof tx[st], "%08X:%02X:%ux%u:a%X", xb->tex[st].offset,
                         xb->tex[st].color, xb->tex[st].width, xb->tex[st].height,
                         nv2a_backend_reg(0x1B04 + 0x40u * (unsigned)st) & 0xFFFu);
            else
                snprintf(tx[st], sizeof tx[st], "-");
        fprintf(stderr, "[PROBESTATE] frame %u draw %u rt %08X blend %u %X/%X/%X depth %u %X w%u"
                        " prog %08X final %08X %08X t0 %s t1 %s t2 %s t3 %s\n",
                s_gen, seq, s_cur ? s_cur->va : 0, r->blend_enable, r->blend_src, r->blend_dst,
                r->blend_eq, r->depth_test_enable, r->depth_func, r->depth_write,
                nv2a_backend_reg(0x1E70), nv2a_backend_reg(0x0288), nv2a_backend_reg(0x028C),
                tx[0], tx[1], tx[2], tx[3]);
    }
    for (i = 0; i < s_probe_n; ++i) {
        Surf *sf = find_surf(s_probe_va[i]);
        if (sf && sf->wserial != s_probe_ws[i]) {
            s_probe_ws[i] = sf->wserial;
            probe_dump_surf(sf, seq);
        }
        if (!sf && xb && !s_probe_tex_done[i]) {
            for (st = 0; st < 4; ++st) {
                const Nv2aTexture *t = &xb->tex[st];
                uint32_t *px;
                if (!xb->tex_valid[st] || t->offset != s_probe_va[i] ||
                    !t->width || !t->height || t->width * t->height > 4096u * 4096u)
                    continue;
                px = (uint32_t *)malloc((size_t)t->width * t->height * 4);
                if (px && nv2a_backend_decode_texture(t, px)) {
                    char kind[16];
                    snprintf(kind, sizeof kind, "T%02X", t->color);
                    probe_write(kind, t->offset, seq, t->width, t->height, 4, px,
                                (size_t)t->width * 4);
                }
                free(px);
                s_probe_tex_done[i] = 1;
                break;
            }
        }
    }
}
static int apply_native_output(uint32_t width, uint32_t height, Surf *presented,
                               int require_shared)
{
    GpuScaleUpdate update;
    Surf colors[MAX_SURF];
    Depth depths[MAX_SURF];
    int replace_color[MAX_SURF] = {0}, replace_depth[MAX_SURF] = {0};
    SharedPresent shared = {0};
    ReadbackResolve resolve = {0};
    VkrReadback staging = {0};
    Surf *readback = presented;
    int counting, recreated_depths = 0, i;

    if (!gpu_scale_prepare_output(width, height, &update))
        return 0;
    if (!update.changed)
        return 1;
    if (!s_dev) {
        fprintf(stderr, "[GPU-SCALE] output change requires an initialized Vulkan device;"
                        " retaining prior configuration\n");
        return 0;
    }
    memset(colors, 0, sizeof colors);
    memset(depths, 0, sizeof depths);
    counting = query_suspend_clear();
    if (require_shared &&
        !prepare_shared_present(width, height, &shared))
        goto failed;
    if (update.scale_changed) {
        for (i = 0; i < s_nsurf; ++i) {
            Surf *old = &s_surf[i];
            uint32_t pw, ph;
            if (!gpu_scale_surface_size_for(update.scale, old->w, old->h,
                                            old->aa_sx, old->aa_sy, &pw, &ph))
                goto failed;
            if (old->pw == pw && old->ph == ph)
                continue;
            colors[i] = *old;
            colors[i].pw = pw;
            colors[i].ph = ph;
            colors[i].scale_epoch = update.epoch;
            colors[i].tex = NULL;
            colors[i].rtv = NULL;
            colors[i].srv = NULL;
            if (!create_surf(&colors[i], old->srv, old->pw, old->ph))
                goto failed;
            replace_color[i] = 1;
            if (presented == old)
                readback = &colors[i];
        }
        for (i = 0; i < s_ndepth; ++i) {
            Depth *old = &s_depth[i], *next = &depths[i];
            uint32_t w, h;
            if (!depth_size_for(old, update.scale, &w, &h))
                goto failed;
            if (old->w == w && old->h == h)
                continue;
            next->va = old->va;
            next->w = w;
            next->h = h;
            next->pitch = old->pitch;
            next->format = old->format;
            next->surface_type = old->surface_type;
            next->recreated = 1;
            next->scale_epoch = update.epoch;
            memcpy(next->logical_w, old->logical_w, sizeof next->logical_w);
            memcpy(next->logical_h, old->logical_h, sizeof next->logical_h);
            if (!create_depth_resource(next, 1))
                goto failed;
            replace_depth[i] = 1;
        }
    }
    if (readback) {
        if ((readback->pw != readback->w || readback->ph != readback->h) &&
            (!s_readback_resolve || s_readback_resolve_w != readback->w ||
             s_readback_resolve_h != readback->h || s_readback_resolve_bpp != readback->bpp) &&
            !create_readback_resolve(readback, &resolve))
            goto failed;
        if ((!s_staging.buf || s_staging_w != readback->w || s_staging_h != readback->h ||
             s_staging_bpp != readback->bpp) && !create_staging_texture(readback, &staging))
            goto failed;
    }
    if (!gpu_scale_commit_output(&update))
        goto failed;
    for (i = 0; i < s_nsurf; ++i) {
        if (replace_color[i]) {
            release_surf(&s_surf[i]);
            s_surf[i] = colors[i];
        }
        s_surf[i].scale_epoch = update.epoch;
    }
    for (i = 0; i < s_ndepth; ++i) {
        if (replace_depth[i]) {
            release_depth(&s_depth[i]);
            s_depth[i] = depths[i];
            ++recreated_depths;
        }
        s_depth[i].scale_epoch = update.epoch;
    }
    if (shared.texture)
        install_shared_present(&shared);
    if (resolve.texture)
        install_readback_resolve(&resolve);
    if (staging.buf)
        install_staging_texture(&staging, presented);
    if (recreated_depths)
        fprintf(stderr, "[GPU-SCALE] %d resized depth/stencil surface(s) require guest"
                        " reinitialization; depth/stencil migration is not implemented\n",
                recreated_depths);
    if (s_cur)
        bind_targets(s_cur, s_cur_depth);
    else
        rs_targets(NULL, VK_NULL_HANDLE, NULL, VK_NULL_HANDLE);
    query_resume_clear(counting);
    return 1;

failed:
    for (i = 0; i < s_nsurf; ++i)
        if (replace_color[i])
            release_surf(&colors[i]);
    for (i = 0; i < s_ndepth; ++i)
        if (replace_depth[i])
            release_depth(&depths[i]);
    vkr_readback_free(&staging);
    release_readback_candidate(&resolve);
    release_shared_candidate(&shared);
    if (s_cur)
        bind_targets(s_cur, s_cur_depth);
    else
        rs_targets(NULL, VK_NULL_HANDLE, NULL, VK_NULL_HANDLE);
    query_resume_clear(counting);
    fprintf(stderr, "[GPU-SCALE] output picture %ux%u not committed;"
                    " retaining scale %.3f, epoch %u and prior resources\n",
            width, height, gpu_scale_value(), gpu_scale_epoch());
    return 0;
}

static void update_native_output(Surf *presented)
{
    uint32_t width = 0, height = 0;
    if (gpu_scale_native() && !gpu_scale_fixed_output(NULL, NULL) &&
        vkr_output_size(&width, &height) && width && height)
        apply_native_output(width, height, presented,
                            s_direct_present && vkr_output_ready());
}

/* Delayed flip readbacks: the copy is recorded at one flip and read at a later one, when the GPU
 * has finished it (vkr_readback_map without waiting). A ring of slots, oldest first: a GPU running
 * more than a frame behind keeps several copies in flight instead of making the flip wait. */
#define ARB_SLOTS 3
static struct {
    VkrReadback rb[ARB_SLOTS];
    uint32_t w, h, bpp;
    int head, count;                    /* pending slots: head .. head+count-1 */
    struct {
        uint32_t va, pitch;
        GuestSpanIdentity id;
        uint64_t wserial;
    } slot[ARB_SLOTS];
} s_arb;
static unsigned s_arb_async, s_arb_done, s_arb_dropped;
unsigned arb_stat(int i) { return i == 0 ? s_arb_async : i == 1 ? s_arb_done : s_arb_dropped; }
#ifdef RECOMP_DEBUG_TOOLS
/* Per-category tallies for one frame of the draw list. */
typedef struct { char key[64]; unsigned n; } DlTally;
static void dl_tally(DlTally *t, unsigned cap, unsigned *nt, const char *key)
{
    unsigned i;
    for (i = 0; i < *nt; i++)
        if (strcmp(t[i].key, key) == 0) { t[i].n++; return; }
    if (*nt < cap) {
        dl_copy(t[*nt].key, sizeof t[*nt].key, key, NULL);
        t[*nt].n = 1;
        (*nt)++;
    }
}

static void dl_tally_print(FILE *f, const char *title, DlTally *t, unsigned nt)
{
    unsigned i, j;
    for (i = 0; i < nt; i++)               /* small n: selection sort by count */
        for (j = i + 1; j < nt; j++)
            if (t[j].n > t[i].n) { DlTally x = t[i]; t[i] = t[j]; t[j] = x; }
    fprintf(f, "  %s:", title);
    for (i = 0; i < nt && i < 24; i++)
        fprintf(f, " %s=%u", t[i].key, t[i].n);
    if (nt > 24)
        fprintf(f, " (+%u more)", nt - 24);
    fprintf(f, "\n");
}

static const char *const s_texmode_name[19] = {
    "none", "2D", "3D", "cube", "pass", "clip", "bumpenv", "bumpenv_lum", "brdf",
    "dot_st", "dot_zw", "dot_rflct_diff", "dot_rflct_spec", "dot_str_3d",
    "dot_str_cube", "dep_ar", "dep_gb", "dot_product", "dot_rflct_spec_const"
};

static void dl_summary(FILE *f, int which)
{
    static DlTally outc[64], reason[128], soft[128], modes[64], blend[64], fog[32], rt[64];
    unsigned no = 0, nr = 0, ns = 0, nm = 0, nb = 0, nf = 0, nrt = 0, i;
    char key[96];
    const DlRec *r = s_dl[which];
    fprintf(f, "frame_draws gen %u: %u recorded, %u over the %u cap\n",
            s_dl_gen[which], s_dl_n[which], s_dl_drop[which], DL_CAP);
    for (i = 0; i < s_dl_n[which]; i++, r++) {
        int st;
        snprintf(key, sizeof key, "%c:%s", r->path, r->outcome[0] ? r->outcome : "unknown");
        dl_tally(outc, 64, &no, key);
        if (r->reason[0])
            dl_tally(reason, 128, &nr, r->reason);
        for (st = 0; st < 4; st++) {
            uint32_t m = (r->stage_program >> (st * 5)) & 0x1F;
            if (strncmp(r->tex_res[st], "soft:", 5) == 0 || strncmp(r->tex_res[st], "stale:", 6) == 0)
                dl_tally(soft, 128, &ns, r->tex_res[st]);
            if (m) {
                snprintf(key, sizeof key, "s%d:%s", st, m < 19 ? s_texmode_name[m] : "?");
                dl_tally(modes, 64, &nm, key);
            }
        }
        if (r->blend_en)
            snprintf(key, sizeof key, "%X/%X/%X", r->blend_src, r->blend_dst, r->blend_eq);
        else
            snprintf(key, sizeof key, "off");
        dl_tally(blend, 64, &nb, key);
        if (r->fog_en)
            snprintf(key, sizeof key, "mode%X_gen%X", r->fog_mode, r->fog_gen);
        else
            snprintf(key, sizeof key, "off");
        dl_tally(fog, 32, &nf, key);
        snprintf(key, sizeof key, "%08X_%ux%u", r->surf_va, r->surf_w, r->surf_h);
        dl_tally(rt, 64, &nrt, key);
    }
    dl_tally_print(f, "outcome", outc, no);
    dl_tally_print(f, "reasons", reason, nr);
    dl_tally_print(f, "texture_stage_fallbacks", soft, ns);
    dl_tally_print(f, "texture_modes", modes, nm);
    dl_tally_print(f, "blend(src/dst/eq)", blend, nb);
    dl_tally_print(f, "fog", fog, nf);
    dl_tally_print(f, "render_targets", rt, nrt);
}

static void dl_write_rows(FILE *f, int which)
{
    unsigned i;
    const DlRec *r = s_dl[which];
    for (i = 0; i < s_dl_n[which]; i++, r++) {
        int st;
        fprintf(f, "%u,%u,%c,%016llX,%u,%s,%s,%08X,%ux%u,%u,%08X,%08X,%08X,%08X,%08X,%03X,%08X,",
                r->gen, r->seq, r->path, (unsigned long long)r->vsh, r->count,
                r->outcome[0] ? r->outcome : "unknown", r->reason,
                r->surf_va, r->surf_w, r->surf_h, r->surf_bpp, r->zeta_va,
                r->stage_program, r->rc_control, r->final0, r->final1,
                r->dot_mapping & 0xFFF, r->other_input);
        for (st = 0; st < 4; st++) {
            uint32_t m = (r->stage_program >> (st * 5)) & 0x1F;
            if (r->tex_valid[st])
                fprintf(f, "%s,%08X,%ux%u,%02X,%u,%u,%s,", m < 19 ? s_texmode_name[m] : "?",
                        r->tex_va[st], r->tex_w[st], r->tex_h[st], r->tex_fmt[st],
                        r->tex_pitch[st], r->tex_cube[st], r->tex_res[st]);
            else
                fprintf(f, "%s,,,,,,%s,", m < 19 ? s_texmode_name[m] : "?", r->tex_res[st]);
        }
        fprintf(f, "%u,%X,%X,%X,%08X,%u,%X,%u,%u,%X,%u,%u,%X,%u,%X,%u,%u,%X,%X,%06X,%g,%g",
                r->blend_en, r->blend_src, r->blend_dst, r->blend_eq, r->color_mask,
                r->alpha_en, r->alpha_func, r->alpha_ref,
                r->depth_en, r->depth_func, r->depth_write, r->cull_en, r->cull_face,
                r->stencil_en, r->stencil_func, r->stencil_ref,
                r->fog_en, r->fog_mode, r->fog_gen, r->fog_color & 0xFFFFFF,
                (double)r->fog_p0, (double)r->fog_p1);
        /* perf12 extra columns */
        for (st = 0; st < 4; st++)
            fprintf(f, ",%02X,%08X,%u,%08X", r->tex_addr[st], r->tex_filter[st],
                    r->tex_border_src[st], r->tex_border[st]);
        fprintf(f, ",");
        if (r->has_rc) {
            unsigned n = r->rc.control & 0xF, i;
            if (n > 8) n = 8;
            for (i = 0; i < n; i++)
                fprintf(f, "%s%08X/%08X/%08X/%08X/%08X/%08X", i ? "|" : "",
                        r->rc.color_icw[i], r->rc.alpha_icw[i], r->rc.color_ocw[i],
                        r->rc.alpha_ocw[i], r->rc.factor0[i], r->rc.factor1[i]);
            fprintf(f, ",%08X,%08X", r->rc.final_c0, r->rc.final_c1);
        } else {
            fprintf(f, ",,");
        }
        fprintf(f, ",%X,%g,%g", r->poff_en, (double)r->poff_scale, (double)r->poff_bias);
        if (r->has_zeq)
            fprintf(f, ",%llu,%llu,%llu", (unsigned long long)r->zeq_eq,
                    (unsigned long long)r->zeq_le, (unsigned long long)r->zeq_ge);
        else
            fprintf(f, ",,,");
        fprintf(f, "\n");
    }
}

/* DEL: settings, per-category counters for the last two frames into the
 * sidecar, and the full draw list to <png>.draws.csv. */
void halo2_debug_drawlist_write(const char *png_path, FILE *sidecar)
{
    char path[1024];
    size_t len;
    const char *dot;
    FILE *f;
    const Halo2Settings *hs = halo2_settings_get();
    int prev = s_dl_cur ^ 1;

    if (sidecar) {
        if (hs)
            fprintf(sidecar, "settings: scale=%dx fullscreen=%d vsync=%d aniso=%d aa=%d"
                             " (live: scale=%.2fx msaa=%u aniso=%d mips=%d)\n",
                    hs->resolution_scale, hs->fullscreen, hs->vsync, hs->anisotropy, hs->aa,
                    gpu_scale_value(), (unsigned)s_msaa_want, s_tex_aniso, s_tex_mips);
        fprintf(sidecar, "last_apply: %s\n", halo2_settings_last_apply()
                ? halo2_settings_last_apply() : "(none)");
        if (s_dl[0]) {
            fprintf(sidecar, "frame_draw_summary (previous frame, then the frame being built):\n");
            dl_summary(sidecar, prev);
            dl_summary(sidecar, s_dl_cur);
        } else {
            fprintf(sidecar, "frame_draw_summary: (no draws recorded yet)\n");
        }
    }
    if (!s_dl[0] || !png_path)
        return;
    len = strlen(png_path);
    if (len + 16 >= sizeof path)
        return;
    memcpy(path, png_path, len + 1);
    dot = strrchr(path, '.');
    if (!dot)
        return;
    memcpy((char *)dot, ".draws.csv", 11);
    f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "[SCREENSHOT] could not write draw list %s\n", path);
        return;
    }
    fprintf(f, "# Halo 2 debug draw list (RECOMP_DEBUG_TOOLS): previous frame gen %u (%u draws,"
               " %u over cap) then current frame gen %u (%u draws, %u over cap)\n",
            s_dl_gen[prev], s_dl_n[prev], s_dl_drop[prev],
            s_dl_gen[s_dl_cur], s_dl_n[s_dl_cur], s_dl_drop[s_dl_cur]);
    fprintf(f, "# path V=vertex program on GPU, X=CPU-transformed batch, F=vertex program fell back"
               " to CPU. tex result: ok, stale:<why> (last-good view), soft:<why> (stage reads 0)."
               " NV2A enums: blend GL factors, compare 0x200+func, fog mode 0x2601 linear"
               " 0x800 exp 0x801 exp2.\n");
    fprintf(f, "gen,seq,path,vsh,count,outcome,reason,rt_va,rt_size,rt_bpp,zeta_va,stage_program,"
               "rc_control,final0,final1,dot_mapping,other_input");
    {
        int st;
        for (st = 0; st < 4; st++)
            fprintf(f, ",t%d_mode,t%d_va,t%d_size,t%d_fmt,t%d_pitch,t%d_cube,t%d_result",
                    st, st, st, st, st, st, st);
    }
    fprintf(f, ",blend_en,blend_src,blend_dst,blend_eq,color_mask,alpha_en,alpha_func,alpha_ref,"
               "depth_en,depth_func,depth_write,cull_en,cull_face,stencil_en,stencil_func,"
               "stencil_ref,fog_en,fog_mode,fog_gen,fog_color,fog_p0,fog_p1");
    {
        int st;
        for (st = 0; st < 4; st++)
            fprintf(f, ",t%d_addr,t%d_filter,t%d_border_src,t%d_border", st, st, st, st);
    }
    fprintf(f, ",rc_stages(cicw/aicw/cocw/aocw/f0/f1),final_c0,final_c1,poff_en(fill|line<<1|point<<2),poff_scale,poff_bias,zeq_eq,zeq_nearer,zeq_farther\n");
    dl_write_rows(f, prev);
    dl_write_rows(f, s_dl_cur);
    fclose(f);
    fprintf(stderr, "[SCREENSHOT] draw list %s\n", path);
}
#endif /* RECOMP_DEBUG_TOOLS */

#ifdef RECOMP_DEBUG_TOOLS
void halo2_debug_sidecar_gpu(FILE *f)

{
    extern unsigned s_relayout_rb_n(void), s_relayout_rb_fail_n(void);
    extern unsigned arb_stat(int);
    unsigned i, start, count;
    const Surf *presented = s_last_presented ? s_last_presented : s_cur;

    fprintf(f, "frame_gen: %u\n", s_gen);
    fprintf(f, "flips_lifetime: %u\n", s_flip_life);
    fprintf(f, "flips_in_stats_window: %u\n", s_st.flips);
    fprintf(f, "present: %ux%u (scaled output image %s)\n",
            s_present_w, s_present_h, s_present ? "yes" : "no");
    if (presented)
        fprintf(f, "guest_surface: va=0x%08X %ux%u physical %ux%u bpp=%u pitch=%u dirty=%d\n",
                presented->va, presented->w, presented->h, presented->pw, presented->ph,
                presented->bpp, presented->pitch, presented->gpu_dirty);
    else
        fprintf(f, "guest_surface: (none)\n");
    if (s_dev) {
        const VkPhysicalDeviceProperties *p = &vkr.props;
        VkDeviceSize vram = 0;
        uint32_t h;
        for (h = 0; h < vkr.mem.memoryHeapCount; h++)
            if (vkr.mem.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                vram += vkr.mem.memoryHeaps[h].size;
        fprintf(f, "adapter: %s\n", p->deviceName);
        fprintf(f, "adapter_id: vendor=0x%04X device=0x%04X\n", p->vendorID, p->deviceID);
        fprintf(f, "adapter_driver: 0x%08X\n", p->driverVersion);
        fprintf(f, "adapter_vram_bytes: %llu\n", (unsigned long long)vram);
        fprintf(f, "vulkan_api: %u.%u.%u\n", VK_API_VERSION_MAJOR(p->apiVersion),
                VK_API_VERSION_MINOR(p->apiVersion), VK_API_VERSION_PATCH(p->apiVersion));
    } else {
        fprintf(f, "adapter: (no device)\n");
    }

    fprintf(f, "stats_window:\n");
    fprintf(f, "  draws: %u (extended %u, vsh %u raw %u cpu_fallback %u) triangles %u\n",
            s_st.draws, s_st.xdraws, s_st.vdraws, s_st.vraw, s_st.vfall, s_st.tris);
    fprintf(f, "  clears %u uploads %u rtt %u overlap_rtt %u ps_compiles %u\n",
            s_st.clears, s_st.uploads, s_st.rtt, s_st.overlap_rtt, s_st.ps_compiles);
    fprintf(f, "  declined_batches: no_color_surface=%u begin=%u guest_sync_clip=%u"
              " texture=%u (cpu_skipped=%u) combiner_shader=%u\n",
            s_xrej[0], s_xrej[1], s_xrej[2], s_xrej[3], s_texrej_skips, s_xrej[4]);
    fprintf(f, "  alias_rejects: allocation_gone=%u alias_uncertain=%u sync_failed=%u"
              " dirty_non_exact=%u dirty_beside_exact=%u strict_bounds=%u no_view=%u\n",
            s_arej[0], s_arej[1], s_arej[2], s_arej[3], s_arej[4], s_arej[5], s_arej[6]);
    fprintf(f, "  tex_unsupported: %u (cached hits %u) stale_fallback=%u soft=%u stale_surface=%u\n",
            s_st.tex_unsupported, s_st.tex_unsupported_hits,
            s_st.tex_stale_fallback, s_st.tex_soft, s_st.tex_stale_surface);
    fprintf(f, "  textures: gpu=%u cpu=%u bc=%u direct=%u stale_pitch=%u\n",
            s_st.tex_gpu, s_st.tex_cpu, s_st.tex_bc, s_st.tex_direct, s_st.tex_pitch);
    fprintf(f, "  depth: seeds=%u samples=%u snapshots=%u rejected=%u"
              " stencil_aliases=%u conversions=%u\n",
            s_st.depth_seeds, s_st.depth_samples, s_st.depth_snapshots, s_st.depth_rejected,
            s_st.stencil_samples, s_st.stencil_conversions);
    fprintf(f, "  guest_uploads=%u guest_conflicts=%u shared_presents=%u present_busy=%u\n",
            s_st.guest_uploads, s_st.guest_conflicts, s_st.present_shared, s_st.present_busy);
    fprintf(f, "  readbacks=%u coherent=%u work_batches=%u waits=%u relayout_rb=%u fail=%u"
              " write_order_wins=%u delayed_rb=%u done=%u dropped=%u msaa_resolve=%u\n",
            s_st.readbacks, s_st.readback_coherent, s_st.work_batches, s_st.work_waits,
            s_relayout_rb_n(), s_relayout_rb_fail_n(), s_order_wins,
            arb_stat(0), arb_stat(1), arb_stat(2), s_st.msaa_resolve_samples);
    fprintf(f, "recent_events (alias/unsupported/rejects, newest last, cap %u):\n", DEBUG_NOTE_MAX);
    count = s_dbg_note_n;
    start = count ? (s_dbg_note_i - count) % DEBUG_NOTE_MAX : 0;
    if (!count)
        fprintf(f, "  (none recorded)\n");
    for (i = 0; i < count; i++) {
        const DebugNote *n = &s_dbg_notes[(start + i) % DEBUG_NOTE_MAX];
        {
            const char *cls = n->soft ? "soft" : "hard";
            int st;
            if (n->kind[0] == 's' && n->kind[1] == 't' && n->kind[2] == 'a')
                cls = "stale";
            fprintf(f, "  frame %u %s %s va=0x%08X %ux%u fmt=0x%02X extra=%u %s"
                       " vsh=0x%016llX idx=%u stages=",
                    n->frame, cls, n->kind, n->va, n->w, n->h, n->fmt, n->extra, n->detail,
                    (unsigned long long)n->vsh, n->indices);
            for (st = 0; st < 4; st++)
                fprintf(f, " [%d:va=0x%08X %ux%u fmt=0x%02X mode=%u]",
                        st, n->stage_va[st], n->stage_w[st], n->stage_h[st],
                        n->stage_fmt[st], n->stage_mode[st]);
            fprintf(f, " block=va=0x%08X %ux%u pitch=%u bpp=%u wserial=%llu age=%u",
                    n->block_va, n->block_w, n->block_h, n->block_pitch, n->block_bpp,
                    (unsigned long long)n->block_wserial, n->block_age);
            fprintf(f, "\n");
        }
    }
}
#endif


static int async_rb_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_ASYNC_READBACK");
        /* Guest memory lags the presented frame (by a flip or more). Opt-in on the PC; on by
         * default in the Vulkan build, where the synchronous copy was the measured bottleneck
         * (~27 ms a frame waiting for the GPU): RECOMP_GPU_ASYNC_READBACK=0 turns it off. */
        on = !(e && e[0] == '0');
        if (on && s_direct_present)
            fprintf(stderr, "[GPU-VK] delayed flip readback enabled (GPU-presented flips;"
                            " guest framebuffer lags the screen)\n");
    }
    return on && !rpz_ab_off(256);
}

static int arb_ensure(const Surf *sf)
{
    int i;
    if (s_arb.rb[0].buf && s_arb.w == sf->w && s_arb.h == sf->h && s_arb.bpp == sf->bpp)
        return 1;
    if (s_arb.count)
        return 0;
    for (i = 0; i < ARB_SLOTS; ++i)
        vkr_readback_free(&s_arb.rb[i]);
    for (i = 0; i < ARB_SLOTS; ++i) {
        if (!readback_alloc_for(&s_arb.rb[i], sf)) {
            int j;
            for (j = 0; j < ARB_SLOTS; ++j)
                vkr_readback_free(&s_arb.rb[j]);
            return 0;
        }
    }
    s_arb.head = 0;
    s_arb.w = sf->w;
    s_arb.h = sf->h;
    s_arb.bpp = sf->bpp;
    return 1;
}

/* Write pending frames into guest memory, oldest first: those the GPU has finished, waiting
 * only for the oldest `wait` of them (0: never wait; ARB_SLOTS: all). */
static void arb_complete(int wait)
{
    while (s_arb.count) {
        int slot = s_arb.head;
        VkrReadback *rb = &s_arb.rb[slot];
        const uint8_t *data = vkr_readback_map(rb, wait <= 0);
        Surf *sf;
        size_t row;
        uint32_t y;

        if (!data)
            return;                         /* still drawing: a later flip takes it */
        s_arb.head = (s_arb.head + 1) % ARB_SLOTS;
        s_arb.count--;
        wait--;
        sf = find_surf(s_arb.slot[slot].va);
        if (!sf || sf->w != s_arb.w || sf->h != s_arb.h || sf->bpp != s_arb.bpp ||
            sf->pitch != s_arb.slot[slot].pitch ||
            !same_guest_identity(&sf->identity, &s_arb.slot[slot].id) ||
            !ensure_guest_shadow(sf)) {
            s_arb_dropped++;
            continue;
        }
        row = surf_guest_row(sf);
        if (checked_write_guest_surface(sf, data, rb->pitch)) {
            for (y = 0; y < sf->h; ++y)
                memcpy(sf->guest_shadow + (size_t)y * row, data + (size_t)y * rb->pitch, row);
            sf->guest_check_gen = s_gen;
            sf->guest_exact = 0;
            if (sf->wserial == s_arb.slot[slot].wserial) {   /* not drawn since the copy */
                sf->gpu_dirty = 0;
                sf->alias_uncertain = 0;
            }
            s_arb_done++;
            if (arbdbg())
                fprintf(stderr, "[ARBDBG]   wrote %08X guest now %08X\n", sf->va, arbdbg_sum(sf->va, sf->pitch, sf->h));
        } else {
            sf->guest_check_gen = 0;
            s_arb_dropped++;
        }
    }
}

static unsigned s_arbdbg_n;
static int arbdbg(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RECOMP_ARB_DEBUG"); on = e && e[0] == '1'; }
    return on && (s_arbdbg_n % 1500) < 10;
}
static uint32_t arbdbg_sum(uint32_t va, uint32_t pitch, uint32_t h)
{
    const uint32_t *p = (const uint32_t *)GUEST(va + pitch * (h / 2));
    uint32_t i, x = 0;
    for (i = 0; i < 64; ++i) x = x * 31 + p[i * 2];
    return x;
}
/* Put a colour surface's pixels in guest memory. present: it is the frame the
 * title flipped, so it also goes to the screen (vk_output, on the GPU), is the
 * last presented surface, and may be read back asynchronously. Every other
 * readback (a small render target the title samples as a texture) only copies:
 * presenting it showed a cutscene's 320x240 blur target on every other frame,
 * stretched past the letterbox (Arbiter intro on a GTX 1650, 2026-11-24). */
/* VKR_FLIP_LAZY: on by default on Android (2026-12-11), see d3d_readback_ex and d3d_flip_readback */
static int flip_lazy(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("VKR_FLIP_LAZY");
#ifdef __ANDROID__
        on = !(e && e[0] == '0');
#else
        on = e && e[0] == '1';
#endif
    }
    return on;
}

static int d3d_readback_ex(uint32_t color_va, int present)
{
    Surf *sf = find_surf(color_va);
    VkrImage *source;
    const uint8_t *data;
    size_t data_pitch;
    GuestSpanIdentity identity;
    uint32_t y, row;
    double t0 = qpc_ms();
    int ok = 0, counting, exact, matches = 1, fast = 0;

    if (!sf || !s_dev)
        return 0;
    gpu_work_begin();
    if (present) {
        s_last_presented = sf;
        update_native_output(sf);
    }
    counting = query_suspend_clear();
    /* Android (flip_lazy): a GPU-drawn frame keeps the GPU's pixels whatever the guest wrote (sync_guest_surface
     * returns "preserving the GPU frame"), so the full-frame guest compare, and the relayout wait it can
     * trigger, is skipped. VKR_FLIP_LAZY=0 restores it. */
    if (!(present && sf->gpu_dirty && flip_lazy()) && !sync_guest_surface(sf, 1))
        goto done;
    if (present)
        publish_shared_present(sf);
    else
        s_shared_ok = 0;                            /* no async readback: the title reads it now */
#ifdef H2_BUGCAPTURE   /* before the flip-readback skip below: the Linux game skips it on every flip */
    if (present)
        capstats_frame();
    if (present)
        h2cap_frame();                              /* Delete: the player bug capture's steps, once a flip */
#endif
    {   /* A frame the window shows from the GPU is not copied back into guest memory: the Android
         * presenter only shows GPU images, and the per-flip copy and its waits cost the Moto G ~10 ms a
         * frame (17.0 -> 20.6 fps, 2026-12-11). VKR_NO_FLIP_READBACK=0 copies it again. */
        static int skip = -1;
        if (skip < 0) {
            const char *e = getenv("VKR_NO_FLIP_READBACK");
#if defined(__ANDROID__) || defined(H2_LINUX_GAME)     /* the Linux game shows GPU images only too */
            skip = !(e && e[0] == '0');
#else
            skip = e && e[0] == '1';
#endif
        }
        if (skip && present && s_shared_ok) {
            ok = 1;
            goto done;
        }
    }
#ifdef RECOMP_DEBUG_TOOLS
    /* VK-TODO: screenshots (halo2_screenshot_try_copy / _finalize take D3D11 objects) */
#endif
    s_arbdbg_n++;
    if (arbdbg())
        fprintf(stderr, "[ARBDBG] #%u gen %u rb va %08X %ux%u p%u bpp%u pw%u ph%u shared %d pend %d pva %08X dirty %d guest %08X\n",
                s_arbdbg_n, (unsigned)s_gen, color_va, sf->w, sf->h, sf->pitch, sf->bpp, sf->pw, sf->ph,
                s_shared_ok, s_arb.count,
                s_arb.count ? s_arb.slot[(s_arb.head + s_arb.count - 1) % ARB_SLOTS].va : 0,
                sf->gpu_dirty, arbdbg_sum(sf->va, sf->pitch, sf->h));
    if (s_shared_ok && async_rb_enabled() && (sf->bpp == 4 || sf->bpp == 2)) {
        VkrImage *src;
        arb_complete(0);
        if (s_arb.count == ARB_SLOTS)
            arb_complete(1);    /* no free slot: the oldest copy is flips old by now; take it */
        src = readback_source(sf);
        if (src && arb_ensure(sf)) {
            int slot = (s_arb.head + s_arb.count) % ARB_SLOTS;
            vkr_readback_image(&s_arb.rb[slot], src, 0, 0, 0, 0, sf->w, sf->h);
            s_arb.slot[slot].va = sf->va;
            s_arb.slot[slot].pitch = sf->pitch;
            s_arb.slot[slot].id = sf->identity;
            s_arb.slot[slot].wserial = sf->wserial;
            s_arb.count++;
            vkr_submit();       /* start the copy now; a later flip reads it */
            sf->guest_exact = 0;
            s_arb_async++;
            s_st.readbacks++;
            s_st.readback_ms += qpc_ms() - t0;
            ok = 1;
            goto done;
        }
    }
    arb_complete(ARB_SLOTS);    /* a synchronous readback comes after every delayed one */
    if (s_skip_clean_readback && !gpu_scale_requested() && sf->guest_exact && !sf->gpu_dirty &&
        !getenv("RECOMP_FRAME_STATS") && !getenv("RECOMP_FB_DUMP") &&
        !getenv("RECOMP_FB_DUMP_FLIPS") && !getenv("RECOMP_PRESENTER_CAPTURE")) {
        gpu_work_finish();
        if (!guest_surface_changed(sf)) {
            s_st.readback_coherent++;
            s_st.readback_ms += qpc_ms() - t0;
            ok = 1;
            goto done;
        }
        sf->guest_exact = 0;
    }
    source = readback_source(sf);
    if (!source)
        goto done;
    if (!s_staging.buf || s_staging_w != sf->w || s_staging_h != sf->h || s_staging_bpp != sf->bpp) {
        VkrReadback candidate;
        if (!create_staging_texture(sf, &candidate))
            goto done;
        install_staging_texture(&candidate, sf);
    }
    vkr_readback_image(&s_staging, source, 0, 0, 0, 0, sf->w, sf->h);
    {
        RPZ_BEGIN(rpz_map);
        data = vkr_readback_map(&s_staging, 0);     /* the title reads it now: wait for the GPU */
        RPZ_END(RPZ_GPU_WAIT, rpz_map);
    }
    if (!data) {
        fprintf(stderr, "[GPU-VK] readback map failed\n");
        goto done;
    }
    data_pitch = s_staging.pitch;
    row = sf->w * sf->bpp;
    if (row > sf->pitch)
        row = sf->pitch;
    if (!checked_write_guest_surface(sf, data, data_pitch)) {
        sf->guest_check_gen = 0;
        sf->gpu_dirty = 1;
        sf->guest_exact = 0;
        sf->alias_uncertain = 1;
        goto done;
    }
    fast = surf_fast_enabled();
    if (fast ? !surf_identity_current(sf)
             : (!copy_guest_surface(sf, &identity) || !same_guest_identity(&sf->identity, &identity))) {
        sf->guest_check_gen = 0;
        sf->gpu_dirty = 1;
        sf->guest_exact = 0;
        sf->alias_uncertain = 1;
        goto done;
    }
    for (y = 0; y < sf->h; y++) {
        const uint8_t *gpu_row = data + (size_t)y * data_pitch;
        if (!fast && memcmp(s_surface_probe + (size_t)y * sf->pitch, gpu_row, row))
            matches = 0;
        memcpy(sf->guest_shadow + (size_t)y * row, gpu_row, row);
    }
    exact = matches && s_skip_clean_readback && sf->bpp == 4 && sf->pitch >= sf->w * 4 &&
            sf->pw == sf->w && sf->ph == sf->h;
    sf->guest_check_gen = matches ? s_gen : 0;
    sf->gpu_dirty = !matches;
    sf->guest_exact = exact;
    sf->alias_uncertain = !matches;
    s_st.readbacks++;
    s_st.readback_ms += qpc_ms() - t0;
    if (!matches) {
        static unsigned rejected;
        if (rejected < 16) {
            ++rejected;
            fprintf(stderr, "[GPU-VK] guest color surface %08X changed during readback%s\n",
                    sf->va, rejected == 16 ? " (further reports suppressed)" : "");
        }
        goto done;
    }
    ok = 1;
done:
    if (s_cur)
        bind_targets(s_cur, s_cur_depth);
    query_resume_clear(counting);
    return ok;
}

static int d3d_flip_readback(uint32_t color_va)
{
    if (rtlog_on()) {
        fprintf(stderr, "[RTLOG] g%u flip readback %08X\n", s_gen, color_va);
        rtdump_surface(find_surf(color_va), "flip");
    }
    int tracked = find_surf(color_va) != NULL;
    int ok = d3d_readback_ex(color_va, 1);
    /* queued relayout bytes: the GPU is past them by now (on the PC). On Android the GPU often is not, and
     * waiting here held the CPU to the GPU every frame; with flip_lazy they are taken once the copy is done,
     * or when something needs them (rla_touch, the next relayout). */
    if (!flip_lazy())
        rla_complete();
    else
        rla_poll();
    if (tracked && !ok) {
        fprintf(stderr, "[GPU-VK] cannot make tracked color surface %08X guest-visible;"
                        " stopping before presentation, dumps or frame statistics\n", color_va);
        fflush(stderr);
        abort();
    }
    return ok;
}

void app_menu_flip(void);   /* vk_stubs.c / the Android app's menu */
int vkr_ab_hires(void);     /* vk_core.c: VKR_AB_HIRES test, -1 when off */
void texpack_set_etc(int on);  /* vk_tex_pack.c: VKR_AB_ETC test */

static void d3d_flip(void)
{
    btn_layout_check();                     /* the controller pictures follow the prompt style (part3.c) */
    s_pipe.valid = 0;
    pump_live_settings();
    app_menu_flip();
    {   /* VKR_AB_SCALE (vk_core.c): the render scale in turn */
        extern int vkr_ab_scale_x100(void);
        static float start = -1.0f;
        static int last = -1;
        int want = vkr_ab_scale_x100();
        if (want >= 0 && want != last) {
            if (start < 0.0f) start = gpu_scale_value();
            last = want;
            gpu_scale_set_value(want ? want / 100.0f : start);
        }
    }
    if (vkr_ab_hires() >= 0) {
        static int abetc = -1, last = -1;
        if (abetc < 0) abetc = getenv("VKR_AB_ETC") && getenv("VKR_AB_ETC")[0] == '1';
        if (!abetc)
            halo2_gpu_set_hires(vkr_ab_hires());
        else if (last != !vkr_ab_hires()) {     /* "ab off" = hi-res as RGBA8, "ab on" = ETC2 */
            last = !vkr_ab_hires();
            texpack_set_etc(!last);
            halo2_gpu_set_hires(0);
            halo2_gpu_set_hires(1);
        }
    }
    if (s_dev)
        gpu_work_begin();
    update_native_output(s_last_presented ? s_last_presented : s_cur);
    if (s_dev)
        gpu_work_checkpoint();
#ifdef RECOMP_DEBUG_TOOLS
    dl_flip();
#endif
    s_gen++;
    stats_flip();
    if (s_dev)
        vkr_stats_frame();
}
static const Nv2aBackend s_backend = { d3d_clear, d3d_draw, d3d_flip };
/* vsh_readback (stream output, a debug check) is not in the Vulkan build */
static const Nv2aBackendExt s_backend_ext = { d3d_xdraw, d3d_xdraw_vsh, NULL,
                                              d3d_vsh_raw_ok, d3d_flip_readback, d3d_zpass,
                                              d3d_zpass_count, d3d_zpass_report, d3d_poll,
                                              NV2A_BACKEND_CAP_WINDOW_CLIP };

int bruteforce_d3d11_install(void)
{
    static int installed;
    const char *warp = getenv("RECOMP_D3D11_WARP");
    const char *mulzero = getenv("RECOMP_GPU_VSH_MULZERO");
    const char *tex_gpu = getenv("RECOMP_GPU_TEX_DECODE");
    const char *tex_log = getenv("RECOMP_GPU_TEXLOG");
    const char *tex_approx = getenv("RECOMP_GPU_TEX_CACHE_APPROX");
    const char *tex_index = getenv("RECOMP_GPU_TEX_INDEX");
    const char *tex_bounds = getenv("RECOMP_GPU_TEXTURE_BOUNDS");
    const char *tex_mips = getenv("RECOMP_GPU_MIPS");
    const char *tex_aniso = getenv("RECOMP_GPU_ANISO");
    const char *tex_fxaa = getenv("RECOMP_GPU_FXAA");
    const char *tex_msaa = getenv("RECOMP_GPU_MSAA");
    const char *shader_diag = getenv("RECOMP_GPU_SHADER_DIAG");
    const char *depth_texture = getenv("RECOMP_GPU_DEPTH_TEXTURE");
    const char *stencil_alias = getenv("RECOMP_GPU_STENCIL_ALIAS");
    const char *direct_present = getenv("RECOMP_GPU_DIRECT_PRESENT");
    const char *skip_clean_readback = getenv("RECOMP_GPU_SKIP_CLEAN_READBACK");
    GpuScaleConfig scale;
    Tex *tex;

    if (installed)
        return 1;
#ifdef RECOMP_DEBUG_TOOLS
    halo2_screenshot_runtime_init();
#endif

    if (depth_texture && *depth_texture && strcmp(depth_texture, "0") != 0 &&
        strcmp(depth_texture, "1") != 0) {
        fprintf(stderr, "[GPU-D3D11] RECOMP_GPU_DEPTH_TEXTURE must be 0 or 1\n");
        return 0;
    }
    if (stencil_alias && *stencil_alias && strcmp(stencil_alias, "0") != 0 &&
        strcmp(stencil_alias, "1") != 0) {
        fprintf(stderr, "[GPU-D3D11] RECOMP_GPU_STENCIL_ALIAS must be 0 or 1\n");
        return 0;
    }
    if (direct_present && *direct_present && strcmp(direct_present, "0") != 0 &&
        strcmp(direct_present, "1") != 0) {
        fprintf(stderr, "[GPU-D3D11] RECOMP_GPU_DIRECT_PRESENT must be 0 or 1\n");
        return 0;
    }
    if (skip_clean_readback && *skip_clean_readback &&
        strcmp(skip_clean_readback, "0") != 0 && strcmp(skip_clean_readback, "1") != 0) {
        fprintf(stderr, "[GPU-D3D11] RECOMP_GPU_SKIP_CLEAN_READBACK must be 0 or 1\n");
        return 0;
    }
    if (tex_approx && *tex_approx && strcmp(tex_approx, "0") != 0 &&
        strcmp(tex_approx, "1") != 0) {
        fprintf(stderr, "[GPU-D3D11] RECOMP_GPU_TEX_CACHE_APPROX must be 0 or 1\n");
        return 0;
    }
    if (tex_index && *tex_index && strcmp(tex_index, "0") != 0 &&
        strcmp(tex_index, "1") != 0) {
        fprintf(stderr, "[GPU-D3D11] RECOMP_GPU_TEX_INDEX must be 0 or 1\n");
        return 0;
    }
    if (tex_bounds && *tex_bounds && strcmp(tex_bounds, "0") != 0 &&
        strcmp(tex_bounds, "1") != 0) {
        fprintf(stderr, "[GPU-D3D11] RECOMP_GPU_TEXTURE_BOUNDS must be 0 or 1\n");
        return 0;
    }
    if (tex_mips && *tex_mips && strcmp(tex_mips, "0") != 0 &&
        strcmp(tex_mips, "1") != 0) {
        fprintf(stderr, "[GPU-D3D11] RECOMP_GPU_MIPS must be 0 or 1\n");
        return 0;
    }
    if (tex_aniso && *tex_aniso &&
        strcmp(tex_aniso, "0") != 0 && strcmp(tex_aniso, "1") != 0 &&
        strcmp(tex_aniso, "2") != 0 && strcmp(tex_aniso, "4") != 0 &&
        strcmp(tex_aniso, "8") != 0 && strcmp(tex_aniso, "16") != 0) {
        fprintf(stderr, "[GPU-D3D11] RECOMP_GPU_ANISO must be 0, 1 (legacy 8x), 2, 4, 8 or 16\n");
        return 0;
    }
    if (tex_fxaa && *tex_fxaa && strcmp(tex_fxaa, "0") != 0 && strcmp(tex_fxaa, "1") != 0) {
        fprintf(stderr, "[GPU-D3D11] RECOMP_GPU_FXAA must be 0 or 1\n");
        return 0;
    }
    if (tex_msaa && *tex_msaa &&
        strcmp(tex_msaa, "0") != 0 && strcmp(tex_msaa, "1") != 0 &&
        strcmp(tex_msaa, "2") != 0 && strcmp(tex_msaa, "4") != 0 &&
        strcmp(tex_msaa, "8") != 0) {
        fprintf(stderr, "[GPU-D3D11] RECOMP_GPU_MSAA must be 0, 1 (off), 2, 4 or 8\n");
        return 0;
    }
    if (shader_diag && *shader_diag && strcmp(shader_diag, "0") != 0 &&
        strcmp(shader_diag, "1") != 0) {
        fprintf(stderr, "[GPU-D3D11] RECOMP_GPU_SHADER_DIAG must be 0 or 1\n");
        return 0;
    }
    if (!gpu_scale_prepare_config(&scale))
        return 0;
    if (scale.requested && direct_present && strcmp(direct_present, "0") == 0) {
        fprintf(stderr, "[GPU-SCALE] scaled rendering requires GPU presentation;"
                        " RECOMP_GPU_DIRECT_PRESENT cannot be 0\n");
        return 0;
    }
    if (scale.requested &&
        ((depth_texture && strcmp(depth_texture, "1") == 0) ||
         (stencil_alias && strcmp(stencil_alias, "1") == 0))) {
        fprintf(stderr, "[GPU-SCALE] scaled depth/stencil texture aliases are not supported;"
                        " disable RECOMP_GPU_DEPTH_TEXTURE and RECOMP_GPU_STENCIL_ALIAS\n");
        return 0;
    }
    if (!gpu_pscache_init())
        return 0;
    {
        static int prebuild_started;
        if (!prebuild_started) {
            prebuild_started = 1;
            rc_prebuild_start();
        }
    }
    tex = (Tex *)calloc(MAX_TEX, sizeof *tex);
    if (!tex) {
        fprintf(stderr, "[GPU-VK] cannot allocate the texture cache;"
                        " configuration not committed\n");
        return 0;
    }
    if (!scale.requested && !gpu_scale_commit_config(&scale)) {
        fprintf(stderr, "[GPU-SCALE] cannot commit the Vulkan configuration\n");
        free(tex);
        return 0;
    }
    if (scale.requested) {
        s_pending_scale = scale;
        s_scale_pending = 1;
    }
    s_warp = warp && strcmp(warp, "1") == 0;
    s_tex = tex;
    s_ntex = 0;
    s_tex_snapshot_bytes = 0;
    memset(s_tex_index, 0, sizeof s_tex_index);
    s_depth_texture = depth_texture && strcmp(depth_texture, "1") == 0;
    s_stencil_alias = stencil_alias && strcmp(stencil_alias, "1") == 0;
    s_skip_clean_readback = skip_clean_readback && strcmp(skip_clean_readback, "1") == 0;
    /* The Vulkan build has no CPU presenter (frames reach the screen only through vk_output):
     * GPU presentation is on unless RECOMP_GPU_DIRECT_PRESENT=0 (then frames only go to guest
     * memory). The PC build defaulted it on only for scaled rendering. */
    s_direct_present = !(direct_present && strcmp(direct_present, "0") == 0);
    s_tex_gpu = !tex_gpu || strcmp(tex_gpu, "0") != 0;
    s_tex_log = tex_log && strcmp(tex_log, "1") == 0;
    s_tex_approx = tex_approx && strcmp(tex_approx, "1") == 0;
    s_tex_index_enabled = !tex_index || strcmp(tex_index, "0") != 0;
    s_tex_strict_bounds = tex_bounds && strcmp(tex_bounds, "1") == 0;
    const char *physical_reads = getenv("RECOMP_GPU_PHYSICAL_TEXTURE_READS");
    s_tex_physical_read = physical_reads && strcmp(physical_reads, "1") == 0;
    s_tex_mips = tex_mips && strcmp(tex_mips, "1") == 0;
    if (!tex_aniso || !*tex_aniso || strcmp(tex_aniso, "0") == 0)
        s_tex_aniso = 0;
    else if (strcmp(tex_aniso, "1") == 0)
        s_tex_aniso = 8; /* legacy RECOMP_GPU_ANISO=1 */
    else
        s_tex_aniso = atoi(tex_aniso);
    if (s_tex_aniso >= 2 && !s_tex_mips)
        s_tex_mips = 1;
    halo2_fxaa_set_enabled(tex_fxaa && strcmp(tex_fxaa, "1") == 0);
    halo2_smaa_set_enabled(getenv("RECOMP_GPU_SMAA") && strcmp(getenv("RECOMP_GPU_SMAA"), "1") == 0);
    if ((halo2_fxaa_enabled() || halo2_smaa_enabled()) && !(direct_present && strcmp(direct_present, "0") == 0))
        s_direct_present = 1;
    if (!tex_msaa || !*tex_msaa || strcmp(tex_msaa, "0") == 0 || strcmp(tex_msaa, "1") == 0)
        s_msaa_want = 1;
    else
        s_msaa_want = (UINT)atoi(tex_msaa);
    s_shader_diag = shader_diag && strcmp(shader_diag, "1") == 0;
    if (s_tex_approx)
        fprintf(stderr, "[GPU-D3D11] experimental approximate texture cache enabled;"
                        " texture rewrites can be missed\n");
    if (!s_tex_index_enabled)
        fprintf(stderr, "[GPU-D3D11] exact texture descriptor index disabled;"
                        " using diagnostic linear reference lookup\n");
    if (s_tex_strict_bounds)
        fprintf(stderr, "[GPU-D3D11] texture spans require registered logical bounds\n");
    if (s_tex_mips)
        fprintf(stderr, "[GPU-MIPS] experimental guest mip chains enabled;"
                        " CPU reference remains level 0\n");
    if (s_tex_aniso)
        fprintf(stderr, "[GPU-MIPS] anisotropic filtering %dx %s\n",
                s_tex_aniso,
                s_tex_mips ? "enabled for eligible mipped samplers"
                           : "inactive without mip chains");
    if (s_msaa_want > 1)
        fprintf(stderr, "[GPU-D3D11] requested MSAA %ux (clamped to device support at create)\n",
                (unsigned)s_msaa_want);
    if (halo2_smaa_enabled())
        fprintf(stderr, "[SMAA] enabled (applied at present, in place of FXAA)\n");
    else if (halo2_fxaa_enabled())
        fprintf(stderr, "[FXAA] enabled (applied at present)\n");
    s_vsh_flags = mulzero && strcmp(mulzero, "1") == 0 ? GPU_VSH_MULZERO : 0;
    s_vsh_sync = getenv("RECOMP_GPU_VSH_SYNC") && strcmp(getenv("RECOMP_GPU_VSH_SYNC"), "1") == 0;
    s_zpass_async = !getenv("RECOMP_GPU_ZPASS") || strcmp(getenv("RECOMP_GPU_ZPASS"), "sync") != 0;
#ifdef H2_BUGCAPTURE
    /* The capture build (a player's PC: no RECOMP_* switches): data\zpass_sync.txt waits for every visibility
     * report, to test whether glows flicker because a report is still pending when the game reads it (#13). */
    if (GetFileAttributesA("data\\zpass_sync.txt") != INVALID_FILE_ATTRIBUTES)
        s_zpass_async = 0;
    fprintf(stderr, "[GPU-D3D11] visibility reports: %s\n", s_zpass_async ? "asynchronous" : "synchronous (zpass_sync.txt)");
#endif
    nv2a_backend_ext_register(&s_backend_ext);
    nv2a_backend_register(&s_backend);
    installed = 1;
    fprintf(stderr, "[GPU] Vulkan back end registered (the PC renderer's RECOMP_GPU=d3d11 path%s)\n",
            s_warp ? ", RECOMP_D3D11_WARP ignored" : "");
    if (s_depth_texture)
        fprintf(stderr, "[GPU-D3D11] experimental D24 depth texture aliases enabled\n");
    if (s_stencil_alias)
        fprintf(stderr, "[GPU-D3D11] experimental packed D24S8 texture aliases enabled\n");
    if (s_direct_present)
        fprintf(stderr, "[GPU-VK] GPU presentation (vk_output) enabled;"
                        " guest visibility retained\n");
    if (s_skip_clean_readback)
        fprintf(stderr, "[GPU-D3D11] exact guest-coherent 32-bit readback elision enabled;"
                        " dirty, scaled and diagnostic frames retain readback\n");
    return 1;
}
