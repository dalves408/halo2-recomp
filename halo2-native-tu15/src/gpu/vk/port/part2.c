typedef struct {
    uint64_t layout, allocation, bounds;
} GuestSpanIdentity;

typedef struct {
    uint32_t va, pitch, bpp, w, h, pw, ph, aa_sx, aa_sy;
    unsigned scale_epoch;
    VkrImage *tex;
    VkImageView rtv;
    VkImageView srv;
    VkrImage *guest_tex;
    VkImageView guest_srv;
    VkrImage *sample_copy;
    VkImageView sample_copy_srv;
    uint64_t snap_wserial;          /* wserial the sample_copy stands for (snapshot_bound_surface) */
    unsigned snap_gen;              /* s_gen it was made in */
    uint8_t *guest_shadow;
    size_t guest_shadow_bytes;
    GuestSpanIdentity identity;
    unsigned guest_check_gen;
    int gpu_dirty;
    int guest_exact;
    int alias_uncertain;
    uint64_t wserial;               /* s_wserial at the last color write */
    unsigned write_gen;             /* s_gen at the last color write */
    uint32_t mclear_argb, mclear_seq; /* the last full clear mirrored to guest memory, and the host-write counter after it */
    int mclear_valid;
    VkrImage *msaa_tex;
    VkImageView msaa_rtv;
    UINT msaa_count;
    int msaa_dirty;
} Surf;

typedef struct {
    uint32_t va, w, h, pitch, format, surface_type, initialized, recreated;
    uint32_t logical_w[2], logical_h[2];
    unsigned scale_epoch;
    uint64_t revision, packed_revision;
    int packed_valid, packed_layout, gpu_dirty, guest_conflict;
    uint8_t *guest_shadow;
    size_t guest_shadow_bytes;
    GuestSpanIdentity identity;
    VkrImage *tex, *snapshot;
    VkImageView dsv;
    VkImageView srv, snapshot_srv;
    VkImageView stencil_srv, snapshot_stencil_srv, packed_srv;
    VkrImage *packed;
    VkImageView packed_uav;
    VkrImage *msaa_tex;
    VkImageView msaa_dsv;
    UINT msaa_count;
    int msaa_dirty;
    uint64_t zserial;               /* s_wserial at the last draw with this depth bound */
    uint64_t sbyte_serial;          /* wserial of the colour write that only stored its stencil byte (note_stencil_byte) */
    uint32_t sbyte_gen;             /* s_gen of that write */
    uint32_t bound_gen;             /* s_gen of that draw */
    uint32_t used_pitch, used_w, used_h; /* guest pitch and logical size it was last bound with */
} Depth;

static Surf s_surf[MAX_SURF];
static int s_nsurf;
static Depth s_depth[MAX_SURF];
static int s_ndepth;
static Surf *s_cur;
/* Widescreen: how much the 2D layer is squeezed across (4/3 over the picture
 * aspect; 1 = 4:3, nothing squeezed). halo2_gpu_set_ui_squeeze. */
static float s_ui_squeeze = 1.0f;
void halo2_gpu_set_ui_squeeze(float squeeze) { if (squeeze > 0.3f && squeeze <= 1.0f) s_ui_squeeze = squeeze; }
static Surf *s_last_presented; /* Last readback surface for flip-only resize preflight. */
static Depth *s_cur_depth;
static UINT s_msaa_want = 1;
static UINT s_msaa_ok_color[9];
static UINT s_msaa_ok_depth[9];
static int s_msaa_queried;
static uint32_t s_gen = 1;          /* frame number */

/* Probe and draw-list hooks used by the draw paths. All of them are inert
 * unless their RECOMP_DEBUG_* switch is set; they are declared outside the
 * RECOMP_DEBUG_TOOLS block so a build without the debug tools compiles. */
static void probe_check(uint32_t seq, const Nv2aXBatch *xb);
static int zeq_enabled(void);
static uint32_t s_probe_armed;   /* debug probe window start (0 = off) */
static uint32_t s_dl_seq;        /* draw sequence number (debug draw list) */
static void zeq_measure(const Nv2aRenderState *rs, UINT n, UINT start);
static VkrQuery *query_create(int type);   /* was D3D11_QUERY: part6 defines it */
static void probe_srv(uint32_t seq);

#ifdef RECOMP_DEBUG_TOOLS
#define DEBUG_NOTE_MAX 32
typedef struct {
    uint32_t frame, va, w, h, fmt, extra;
    uint64_t vsh;
    uint32_t indices;
    uint8_t soft;
    uint32_t stage_va[4], stage_w[4], stage_h[4], stage_fmt[4], stage_mode[4];
    uint32_t block_va, block_w, block_h, block_pitch, block_bpp, block_age;
    uint64_t block_wserial;
    char kind[24];
    char detail[120];
} DebugNote;
static DebugNote s_dbg_notes[DEBUG_NOTE_MAX];
static unsigned s_dbg_note_n, s_dbg_note_i;
static uint64_t s_dbg_vsh;
static uint32_t s_dbg_indices;
static uint32_t s_dbg_stage_va[4], s_dbg_stage_w[4], s_dbg_stage_h[4], s_dbg_stage_fmt[4], s_dbg_stage_mode[4];
static uint32_t s_dbg_block_va, s_dbg_block_w, s_dbg_block_h, s_dbg_block_pitch, s_dbg_block_bpp, s_dbg_block_age;
static uint64_t s_dbg_block_wserial;

static void debug_note_set_draw(uint64_t vsh, uint32_t indices, const Nv2aXBatch *xb)
{
    int st;
    uint32_t prog;
    if (!halo2_screenshot_enabled())
        return;
    s_dbg_vsh = vsh;
    s_dbg_indices = indices;
    prog = xb && xb->rc ? xb->rc->stage_program : 0;
    for (st = 0; st < 4; st++) {
        if (xb && xb->tex_valid[st]) {
            s_dbg_stage_va[st] = xb->tex[st].offset;
            s_dbg_stage_w[st] = xb->tex[st].width;
            s_dbg_stage_h[st] = xb->tex[st].height;
            s_dbg_stage_fmt[st] = xb->tex[st].color;
        } else {
            s_dbg_stage_va[st] = s_dbg_stage_w[st] = s_dbg_stage_h[st] = s_dbg_stage_fmt[st] = 0;
        }
        s_dbg_stage_mode[st] = (prog >> (st * 5)) & 0x1F;
    }
}

static void debug_note_set_block(const Surf *s)
{
    if (!halo2_screenshot_enabled())
        return;
    if (!s) {
        s_dbg_block_va = s_dbg_block_w = s_dbg_block_h = 0;
        s_dbg_block_pitch = s_dbg_block_bpp = s_dbg_block_age = 0;
        s_dbg_block_wserial = 0;
        return;
    }
    s_dbg_block_va = s->va;
    s_dbg_block_w = s->w;
    s_dbg_block_h = s->h;
    s_dbg_block_pitch = s->pitch;
    s_dbg_block_bpp = s->bpp;
    s_dbg_block_wserial = s->wserial;
    s_dbg_block_age = s->write_gen && s_gen >= s->write_gen ? s_gen - s->write_gen : 0;
}

static void dl_outcome(const char *outcome, const char *reason);
static void dl_reason(const char *prefix, const char *detail);
static void debug_note(const char *kind, const char *detail, uint32_t va,
                       uint32_t w, uint32_t h, uint32_t fmt, uint32_t extra)
{
    DebugNote *n;
    int st;
    /* Event ring is only for the sidecar. Leave the hot path alone unless
     * the debug screenshot env is on, and never snprintf here. */
    if (!halo2_screenshot_enabled())
        return;
    if (kind && strcmp(kind, "declined") == 0)
        dl_outcome("declined", detail);
    else if (kind && strcmp(kind, "alias") == 0)
        dl_reason("alias:", detail);
    else if (kind && strcmp(kind, "unsupported_tex") == 0)
        dl_reason("unsupported_tex:", detail);
    n = &s_dbg_notes[s_dbg_note_i % DEBUG_NOTE_MAX];
    s_dbg_note_i++;
    if (s_dbg_note_n < DEBUG_NOTE_MAX)
        s_dbg_note_n++;
    n->frame = s_gen;
    n->va = va;
    n->w = w;
    n->h = h;
    n->fmt = fmt;
    n->extra = extra;
    n->vsh = s_dbg_vsh;
    n->indices = s_dbg_indices;
    n->soft = 0;
    if (kind && (kind[0] == 's' && kind[1] == 'o' && kind[2] == 'f' && kind[3] == 't'))
        n->soft = 1;
    else if (detail && detail[0] == 's' && detail[1] == 'o' && detail[2] == 'f' && detail[3] == 't')
        n->soft = 1;
    for (st = 0; st < 4; st++) {
        n->stage_va[st] = s_dbg_stage_va[st];
        n->stage_w[st] = s_dbg_stage_w[st];
        n->stage_h[st] = s_dbg_stage_h[st];
        n->stage_fmt[st] = s_dbg_stage_fmt[st];
        n->stage_mode[st] = s_dbg_stage_mode[st];
    }
    n->block_va = s_dbg_block_va;
    n->block_w = s_dbg_block_w;
    n->block_h = s_dbg_block_h;
    n->block_pitch = s_dbg_block_pitch;
    n->block_bpp = s_dbg_block_bpp;
    n->block_age = s_dbg_block_age;
    n->block_wserial = s_dbg_block_wserial;
    n->kind[0] = 0;
    n->detail[0] = 0;
    if (kind) {
        size_t i;
        for (i = 0; kind[i] && i + 1 < sizeof n->kind; i++)
            n->kind[i] = kind[i];
        n->kind[i] = 0;
    }
    if (detail) {
        size_t i;
        for (i = 0; detail[i] && i + 1 < sizeof n->detail; i++)
            n->detail[i] = detail[i];
        n->detail[i] = 0;
    }
}

/* ---- debug-only per-frame draw list (DEL writes it beside the PNG) -------
 *
 * While RECOMP_DEBUG_SCREENSHOT=1 every draw the back end sees is recorded
 * into one of two frame buffers (the frame being built and the one before
 * it). DEL writes both to <shot>.draws.csv: render states, shader ids,
 * texture formats/addresses/results per stage, render target and the
 * outcome (drawn, culled, declined, texture-skip, CPU fallback) with the
 * reason. Capped at DL_CAP rows per frame; overflow is counted. */
#define DL_CAP 12000
typedef struct {
    uint32_t gen, seq;
    char path;                      /* V: vertex program on GPU, X: CPU-transformed, F: vsh -> CPU */
    uint64_t vsh;
    uint32_t count;
    uint32_t surf_va, surf_w, surf_h, surf_bpp, zeta_va;
    uint32_t stage_program, rc_control, final0, final1, dot_mapping, other_input;
    uint32_t tex_va[4], tex_w[4], tex_h[4], tex_fmt[4], tex_pitch[4];
    uint8_t tex_cube[4], tex_valid[4];
    char tex_res[4][24];
    uint32_t blend_en, blend_src, blend_dst, blend_eq, color_mask;
    uint32_t alpha_en, alpha_func, alpha_ref;
    uint32_t depth_en, depth_func, depth_write, cull_en, cull_face;
    uint32_t stencil_en, stencil_func, stencil_ref;
    uint32_t fog_en, fog_mode, fog_gen, fog_color;
    float fog_p0, fog_p1;
    char outcome[16];
    char reason[48];
    /* perf12: full combiner and sampler state, for shader/lighting triage */
    Nv2aCombiner rc;
    uint8_t has_rc;
    uint32_t tex_addr[4], tex_filter[4], tex_border_src[4], tex_border[4];
    uint8_t has_zeq;
    uint32_t poff_en;
    float poff_scale, poff_bias;
    uint64_t zeq_eq, zeq_le, zeq_ge;
} DlRec;
static DlRec *s_dl[2];
static unsigned s_dl_n[2], s_dl_drop[2];
static uint32_t s_dl_gen[2];
static int s_dl_cur;
static DlRec *s_dl_rec;

static void dl_copy(char *dst, size_t cap, const char *a, const char *b)
{
    size_t n = 0;
    while (a && *a && n + 1 < cap) dst[n++] = *a++;
    while (b && *b && n + 1 < cap) dst[n++] = *b++;
    dst[n] = 0;
}

static float dl_regf(uint32_t m)
{
    uint32_t v = nv2a_backend_reg(m);
    float f;
    memcpy(&f, &v, 4);
    return f;
}


static void dl_begin(char path, uint64_t vsh, uint32_t count, const Nv2aSurface *s,
                     const Nv2aXBatch *xb)
{
    DlRec *r;
    int st;
    probe_check(s_dl_seq, xb);
    s_dl_rec = NULL;
    if (!halo2_screenshot_enabled())
        return;
    if (!s_dl[0]) {
        s_dl[0] = (DlRec *)calloc(DL_CAP, sizeof(DlRec));
        s_dl[1] = (DlRec *)calloc(DL_CAP, sizeof(DlRec));
        if (!s_dl[0] || !s_dl[1]) {
            free(s_dl[0]); free(s_dl[1]);
            s_dl[0] = s_dl[1] = NULL;
            return;
        }
        s_dl_gen[s_dl_cur] = s_gen;
    }
    if (s_dl_n[s_dl_cur] >= DL_CAP) {
        s_dl_drop[s_dl_cur]++;
        return;
    }
    r = &s_dl[s_dl_cur][s_dl_n[s_dl_cur]++];
    memset(r, 0, sizeof *r);
    s_dl_rec = r;
    r->gen = s_gen;
    r->seq = s_dl_seq++;
    r->path = path;
    r->vsh = vsh;
    r->count = count;
    if (s) {
        r->surf_va = s->color_va; r->surf_w = s->width; r->surf_h = s->height;
        r->surf_bpp = s->bytes_per_pixel;
    }
    if (xb && xb->state) {
        const Nv2aRenderState *rs = xb->state;
        r->zeta_va = rs->zeta_va;
        r->blend_en = rs->blend_enable; r->blend_src = rs->blend_src;
        r->blend_dst = rs->blend_dst; r->blend_eq = rs->blend_eq;
        r->color_mask = rs->color_mask;
        r->alpha_en = rs->alpha_test_enable; r->alpha_func = rs->alpha_func;
        r->alpha_ref = rs->alpha_ref;
        r->depth_en = rs->depth_test_enable; r->depth_func = rs->depth_func;
        r->depth_write = rs->depth_write;
        r->cull_en = rs->cull_enable; r->cull_face = rs->cull_face;
        r->stencil_en = rs->stencil_enable; r->stencil_func = rs->stencil_func;
        r->stencil_ref = rs->stencil_ref;
    }
    if (xb && xb->rc) {
        r->stage_program = xb->rc->stage_program;
        r->rc_control = xb->rc->control;
        r->final0 = xb->rc->final0;
        r->final1 = xb->rc->final1;
        r->rc = *xb->rc;
        r->has_rc = 1;
    }
    r->dot_mapping = nv2a_backend_reg(0x1E74);
    r->other_input = nv2a_backend_reg(0x1E78);
    r->fog_en = nv2a_backend_reg(0x02A4);
    r->fog_mode = nv2a_backend_reg(0x029C);
    r->fog_gen = nv2a_backend_reg(0x02A0);
    r->fog_color = nv2a_backend_reg(0x02A8);
    r->fog_p0 = dl_regf(0x09C0);
    r->fog_p1 = dl_regf(0x09C4);
    r->poff_en = nv2a_backend_reg(0x0384) | nv2a_backend_reg(0x0380) << 1 | nv2a_backend_reg(0x037C) << 2;
    r->poff_scale = dl_regf(0x0A78);
    r->poff_bias = dl_regf(0x0A7C);
    for (st = 0; st < 4; st++) {
        r->tex_res[st][0] = '-';
        if (!xb || !xb->tex_valid[st])
            continue;
        r->tex_valid[st] = 1;
        r->tex_va[st] = xb->tex[st].offset;
        r->tex_w[st] = xb->tex[st].width;
        r->tex_h[st] = xb->tex[st].height;
        r->tex_fmt[st] = xb->tex[st].color;
        r->tex_pitch[st] = xb->tex[st].pitch;
        r->tex_cube[st] = xb->tex_cube[st];
        r->tex_addr[st] = xb->tex[st].addr_u | (xb->tex[st].addr_v << 4);
        r->tex_filter[st] = xb->tex[st].filter;
        r->tex_border_src[st] = xb->tex[st].border_src;
        r->tex_border[st] = xb->tex[st].border;
    }
}

static void dl_stage(int st, int ok, const char *fail)
{
    if (!s_dl_rec || st < 0 || st > 3)
        return;
    if (ok)
        dl_copy(s_dl_rec->tex_res[st], sizeof s_dl_rec->tex_res[st],
                fail ? "stale:" : "ok", fail);
    else
        dl_copy(s_dl_rec->tex_res[st], sizeof s_dl_rec->tex_res[st],
                "soft:", fail ? fail : "invalid");
}

static void dl_outcome(const char *outcome, const char *reason)
{
    if (!s_dl_rec)
        return;
    if (outcome && (!s_dl_rec->outcome[0] || strcmp(s_dl_rec->outcome, "drawn") == 0 ||
                    strcmp(outcome, "drawn") != 0))
        dl_copy(s_dl_rec->outcome, sizeof s_dl_rec->outcome, outcome, NULL);
    if (reason && !s_dl_rec->reason[0])
        dl_copy(s_dl_rec->reason, sizeof s_dl_rec->reason, reason, NULL);
}

static void dl_reason(const char *prefix, const char *detail)
{
    if (s_dl_rec && !s_dl_rec->reason[0])
        dl_copy(s_dl_rec->reason, sizeof s_dl_rec->reason, prefix, detail);
}

static void dl_flip(void)
{
    if (!s_dl[0])
        return;
    s_dl_cur ^= 1;
    s_dl_n[s_dl_cur] = 0;
    s_dl_drop[s_dl_cur] = 0;
    s_dl_gen[s_dl_cur] = s_gen + 1;
    s_dl_rec = NULL;
}
#endif
static int s_tex_strict_bounds;
static int s_tex_physical_read;

typedef enum {
    GUEST_COPY_OK,
    GUEST_COPY_INVALID,
    GUEST_COPY_SHORT,
    GUEST_COPY_UNREGISTERED,
    GUEST_COPY_CHANGED,
    GUEST_COPY_UNREADABLE
} GuestCopyResult;

enum GuestBoundsPolicy {
    GUEST_BOUNDS_IGNORE,
    GUEST_BOUNDS_REQUIRED,
    GUEST_BOUNDS_TRACK_IF_REGISTERED
};

/* The RAM views and the separate contiguous/tiled views have distinct host
 * backing. Keep allocation identity in the appropriate backing domain. */
static int guest_data_span(uint32_t va, size_t bytes, uint64_t *physical)
{
    uint64_t mapped = xbox_GetMappedSize(), end, relative;
    uint64_t tiled_size = mapped < XBOX_CONTIG_SIZE ? mapped : XBOX_CONTIG_SIZE;
    if (!mapped || !va || !bytes || bytes > XBOX_CONTIG_SIZE)
        return 0;
    end = (uint64_t)va + bytes;
    if (va < XBOX_CONTIG_BASE && (uint64_t)va < mapped * (1ull + XBOX_NUM_MIRRORS)) {
        relative = va % mapped;
        if (end > XBOX_CONTIG_BASE || bytes > mapped - relative)
            return 0;
        *physical = relative;
        return 1;
    }
    if (va >= XBOX_CONTIG_BASE &&
        (uint64_t)va < (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE) {
        relative = (uint64_t)va - XBOX_CONTIG_BASE;
        if (bytes > XBOX_CONTIG_SIZE - relative)
            return 0;
        *physical = relative;
        return 2;
    }
    if (va >= XBOX_TILED_BASE &&
        (uint64_t)va < (uint64_t)XBOX_TILED_BASE + tiled_size) {
        relative = (uint64_t)va - XBOX_TILED_BASE;
        if (bytes > tiled_size - relative)
            return 0;
        *physical = relative;
        return 2;
    }
    return 0;
}

static uint64_t guest_allocation_identity(uint32_t va, uint32_t *remaining)
{
    uint64_t physical;
    int domain = guest_data_span(va, 1, &physical);
    if (domain == 1)
        return xbox_HeapBlockIdentity((uint32_t)physical, remaining);
    if (domain == 2)
        return xbox_ContiguousBlockIdentity(XBOX_CONTIG_BASE + (uint32_t)physical, remaining);
    if (remaining)
        *remaining = 0;
    return 0;
}

static void rla_touch(uint32_t va, uint64_t bytes);   /* async relayout, below */
static void rla_touch_mode(uint32_t va, uint64_t bytes, int write);
static int s_rla_hold;      /* get_surf is seeding a relayout's successor from guest memory as it is */

static GuestCopyResult checked_guest_copy(uint32_t va, size_t bytes, void *dest,
                                          int bounds_policy, GuestSpanIdentity *identity,
                                          enum GuestReadKind kind)
{
    GuestSpanIdentity before = {0}, after = {0};
    uint32_t remaining, after_remaining;
    uintptr_t offset = (uintptr_t)xbox_GetMemoryOffset(), host;
    uint64_t physical, start = 0;
    SIZE_T copied = 0;
    GuestCopyResult result = GUEST_COPY_INVALID;
    int perf = g_bruteforce_perf_counters_enabled;
    uint64_t read_start = 0;
    BOOL readable;

    if (!s_rla_hold)
        rla_touch(va, bytes);

    if (perf) start = bruteforce_perf_clock();
    if (!guest_data_span(va, bytes, &physical) || offset > UINTPTR_MAX - va)
        goto done;
    host = offset + va;
    if (bytes > UINTPTR_MAX - host)
        goto done;
    before.layout = xbox_MemoryLayoutGeneration();
    if (!before.layout)
        goto done;
    before.allocation = guest_allocation_identity(va, &remaining);
    if (remaining && (!before.allocation || bytes > remaining)) {
        result = GUEST_COPY_SHORT;
        goto done;
    }
    if (bounds_policy != GUEST_BOUNDS_IGNORE) {
        before.bounds = xbox_GuestBoundsIdentity(va, &remaining);
        if (!before.bounds && bounds_policy == GUEST_BOUNDS_REQUIRED) {
            result = GUEST_COPY_UNREGISTERED;
            goto done;
        }
        if (before.bounds && bytes > remaining) {
            result = GUEST_COPY_SHORT;
            goto done;
        }
    }
    if (perf)
        read_start = bruteforce_perf_clock();
#ifdef __ANDROID__
    {   /* Android: the span is mapped guest RAM (guest_data_span), which the title itself reads directly, so a
         * plain copy; the self process_vm_readv was ~1/3 of the command thread on the Moto G (2026-12-11).
         * VKR_RPM_SYSCALL=1 goes back to the checked syscall. */
        static int sys = -1;
        if (sys < 0) sys = getenv("VKR_RPM_SYSCALL") && getenv("VKR_RPM_SYSCALL")[0] == '1';
        if (sys) {
            readable = ReadProcessMemory(GetCurrentProcess(), (const void *)host, dest, bytes, &copied);
        } else {
            memcpy(dest, (const void *)host, bytes);
            copied = bytes;
            readable = TRUE;
        }
    }
#else
    readable = ReadProcessMemory(GetCurrentProcess(), (const void *)host, dest, bytes, &copied);
#endif
    if (perf) {
        s_st.guest_reads[kind].calls++;
        s_st.guest_reads[kind].bytes += copied;
        s_st.guest_reads[kind].ticks += bruteforce_perf_clock() - read_start;
    }
    if (!readable || copied != bytes) {
        result = GUEST_COPY_UNREADABLE;
        goto done;
    }
    after.layout = xbox_MemoryLayoutGeneration();
    after.allocation = guest_allocation_identity(va, &after_remaining);
    if (bounds_policy != GUEST_BOUNDS_IGNORE)
        after.bounds = xbox_GuestBoundsIdentity(va, &remaining);
    if (before.layout != after.layout || before.allocation != after.allocation ||
        before.bounds != after.bounds || (after_remaining && bytes > after_remaining) ||
        (after.bounds && bytes > remaining)) {
        result = GUEST_COPY_CHANGED;
        goto done;
    }
    if (identity) *identity = before;
    result = GUEST_COPY_OK;
done:
    if (perf)
        bruteforce_perf_record_guest_range(result == GUEST_COPY_OK, 0, 0, 0,
                                           bruteforce_perf_clock() - start, 0);
    return result;
}

static int guest_identity_still_valid(uint32_t va, size_t bytes, int bounds_policy,
                                      const GuestSpanIdentity *expected)
{
    uint32_t remaining;
    uint64_t allocation, bounds = 0;
    if (!expected->layout || xbox_MemoryLayoutGeneration() != expected->layout)
        return 0;
    allocation = guest_allocation_identity(va, &remaining);
    if (allocation != expected->allocation || (remaining && bytes > remaining))
        return 0;
    if (bounds_policy != GUEST_BOUNDS_IGNORE) {
        bounds = xbox_GuestBoundsIdentity(va, &remaining);
        if ((!bounds && bounds_policy == GUEST_BOUNDS_REQUIRED) ||
            (bounds && bytes > remaining))
            return 0;
    }
    return bounds == expected->bounds &&
           xbox_MemoryLayoutGeneration() == expected->layout;
}

static int guest_physical_bytes_match(uint32_t va, const void *snapshot, size_t bytes,
                                      const GuestSpanIdentity *expected)
{
    uint64_t physical;
    if (!s_rla_hold)
        rla_touch(va, bytes);
    return s_tex_physical_read && !s_tex_strict_bounds && snapshot && expected->allocation &&
           guest_data_span(va, bytes, &physical) == 2 &&
           guest_identity_still_valid(va, bytes, GUEST_BOUNDS_IGNORE, expected) &&
           xbox_ContiguousGpuBytesEqual((uint32_t)physical, snapshot, bytes) &&
           guest_identity_still_valid(va, bytes, GUEST_BOUNDS_IGNORE, expected);
}

/* Test: RECOMP_GPU_TEXVERIFY_LOG=1 counts the byte compares that re-verify cached textures
 * (calls, bytes, how many found a change, by size) and logs them every 600 frames. */
static int s_tvlog = -1;
static uint64_t s_tv_calls, s_tv_bytes, s_tv_changed, s_tv_changed_bytes, s_tv_size[6];
static uint64_t s_tv_sampled;
static uint32_t s_tv_gen0;
static int tex_verify_bytes(uint32_t va, const void *snapshot, size_t bytes, const GuestSpanIdentity *expected,
                            unsigned gen)
{
    int same = guest_physical_bytes_match(va, snapshot, bytes, expected);
    if (s_tvlog < 0)
        s_tvlog = getenv("RECOMP_GPU_TEXVERIFY_LOG") && getenv("RECOMP_GPU_TEXVERIFY_LOG")[0] == '1';
    if (s_tvlog) {
        s_tv_calls++;
        s_tv_bytes += bytes;
        s_tv_size[bytes < 4096 ? 0 : bytes < 32768 ? 1 : bytes < 131072 ? 2 : bytes < 524288 ? 3 : bytes < 2097152 ? 4 : 5]++;
        if (!same) { s_tv_changed++; s_tv_changed_bytes += bytes; }
        if (gen - s_tv_gen0 >= 600u) {
            double f = (double)(gen - s_tv_gen0);
            fprintf(stderr, "[TEXVERIFY] per frame: %.1f sampled only, %.1f full compares, %.2f MB, %.2f found changed (%.3f MB);"
                            " sizes <4K %.1f <32K %.1f <128K %.1f <512K %.1f <2M %.1f more %.1f\n",
                    s_tv_sampled / f, s_tv_calls / f, s_tv_bytes / f / 1048576.0, s_tv_changed / f, s_tv_changed_bytes / f / 1048576.0,
                    s_tv_size[0] / f, s_tv_size[1] / f, s_tv_size[2] / f, s_tv_size[3] / f, s_tv_size[4] / f, s_tv_size[5] / f);
            s_tv_calls = s_tv_bytes = s_tv_changed = s_tv_changed_bytes = s_tv_sampled = 0;
            memset(s_tv_size, 0, sizeof s_tv_size);
            s_tv_gen0 = gen;
        }
    }
    return same;
}

static int query_suspend_clear(void);
static void query_resume_clear(int counting);
static void bind_targets(Surf *s, Depth *d);
static void surf_resolve(Surf *s);
static void gpu_work_begin(void);
static void gpu_work_checkpoint(void);
static void gpu_work_finish(void);

static void restore_targets(void)
{
    if (s_cur)
        bind_targets(s_cur, s_cur_depth);
    else
        rs_targets(NULL, VK_NULL_HANDLE, NULL, VK_NULL_HANDLE);
}

/* Debug: RECOMP_GPU_TOGGLE_DIR=<dir> turns a fix off while <dir>/<name>
 * exists (polled about every 1024 calls), for live A/B tests:
 * wbuffer_off, argb_off, bias_off. */
static int toggle_off(const char *name, unsigned *poll, int *state)
{
    static const char *dir;
    static int init;
    char path[512];
    if (!init) {
        dir = getenv("RECOMP_GPU_TOGGLE_DIR");
        init = 1;
    }
    if (!dir)
        return 0;
    if (((*poll)++ & 1023u) == 0) {
        int now;
        snprintf(path, sizeof path, "%s/%s", dir, name);
        now = GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
        if (now != *state)
            fprintf(stderr, "[TOGGLE] %s %s\n", name, now ? "set" : "cleared");
        *state = now;
    }
    return *state;
}

static int depth_argb_alias_on(void)
{
    static int on = -1, off_state;
    static unsigned poll;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_DEPTH_ARGB");
        on = !(e && e[0] == '0');
    }
    return on && !toggle_off("argb_off", &poll, &off_state);
}

static int depth_views_enabled(void)
{
    return s_depth_texture || s_stencil_alias;
}

static void release_depth(Depth *d)
{
    /* the views (packed_uav, packed_srv, *_srv, dsv, msaa_dsv) die with their images */
    if (d->packed) vkr_image_release(d->packed);
    if (d->snapshot) vkr_image_release(d->snapshot);
    if (d->tex) vkr_image_release(d->tex);
    if (d->msaa_tex) vkr_image_release(d->msaa_tex);
    d->packed_uav = d->packed_srv = VK_NULL_HANDLE;
    d->snapshot_stencil_srv = d->stencil_srv = d->snapshot_srv = VK_NULL_HANDLE;
    d->srv = d->dsv = VK_NULL_HANDLE;
    free(d->guest_shadow);
    d->guest_shadow = NULL;
    d->msaa_dsv = NULL;
    d->msaa_tex = NULL;
    d->msaa_count = 1;
}

static VkFormat surf_format(uint32_t bpp)
{
    return bpp == 2 ? VK_FORMAT_R5G6B5_UNORM_PACK16 : VK_FORMAT_B8G8R8A8_UNORM;
}

/* Changes whenever a surface comes, goes or is made again: each of these passes release_surf or create_surf. */
static uint32_t s_surf_rev = 1;

static void release_surf(Surf *s)
{
    s_surf_rev++;
    /* views die with their images */
    if (s->sample_copy) vkr_image_release(s->sample_copy);
    if (s->tex) vkr_image_release(s->tex);
    if (s->msaa_tex) vkr_image_release(s->msaa_tex);
    s->sample_copy_srv = NULL; s->sample_copy = NULL;
    s->srv = NULL; s->rtv = NULL; s->tex = NULL;
    s->msaa_rtv = NULL; s->msaa_tex = NULL;
    s->msaa_count = 1; s->msaa_dirty = 0;
}

static UINT msaa_supported(const UINT *table, UINT want)
{
    UINT n = want;
    if (n <= 1)
        return 1;
    while (n > 1) {
        if (n < 9 && table[n])
            return n;
        n >>= 1;
    }
    return 1;
}

static UINT msaa_color_samples(void)
{
    return msaa_supported(s_msaa_ok_color, s_msaa_want);
}

static UINT msaa_depth_samples(void)
{
    if (depth_views_enabled())
        return 1;
    return msaa_supported(s_msaa_ok_depth, s_msaa_want);
}

static void msaa_query_device(void)
{
    UINT n;
    /* called from ensure_device before s_dev is set: the Vulkan device is what must exist */
    if (!vkr.dev || s_msaa_queried)
        return;
    memset(s_msaa_ok_color, 0, sizeof s_msaa_ok_color);
    memset(s_msaa_ok_depth, 0, sizeof s_msaa_ok_depth);
    s_msaa_ok_color[1] = s_msaa_ok_depth[1] = 1;
    for (n = 2; n <= 8; n <<= 1) {
        /* VK-TODO: MSAA targets (vkr_image_create samples > 1, resolves of colour and depth)
         * are not wired up yet: only 1x is reported. The device limits
         * (vkr.props.limits.framebufferColorSampleCounts / framebufferDepthSampleCounts)
         * say what it could do. */
        (void)n;
    }
    s_msaa_queried = 1;
    fprintf(stderr, "[GPU-D3D11] MSAA support 2x=%s 4x=%s 8x=%s (color); depth 2x=%s 4x=%s 8x=%s\n",
            s_msaa_ok_color[2] ? "yes" : "no",
            s_msaa_ok_color[4] ? "yes" : "no",
            s_msaa_ok_color[8] ? "yes" : "no",
            s_msaa_ok_depth[2] ? "yes" : "no",
            s_msaa_ok_depth[4] ? "yes" : "no",
            s_msaa_ok_depth[8] ? "yes" : "no");
}

static void tex_index_rebuild(void);
static void tex_reload_for_pack(int on);

/* The hi-res textures setting, live (settings.c, at a flip): the cached
 * textures that change -- the replacements when it goes off, all of them
 * when it goes on -- are dropped and upload again on their next use. */
void halo2_gpu_set_hires(int on)
{
    on = on ? 1 : 0;
    if (on == texpack_active())
        return;
    texpack_set_active(on);
    tex_reload_for_pack(on);
}

void halo2_gpu_set_aniso(int level)
{
    int enable_mips = 0;
    if (level >= 16) level = 16;
    else if (level >= 8) level = 8;
    else if (level >= 4) level = 4;
    else if (level >= 2) level = 2;
    else level = 0;
    s_tex_aniso = level;
    /* Turning aniso on also turns on mip chains, which are part of the
     * texture-descriptor hash. Rebuild the index before any further lookup
     * or evict, or remove will walk the wrong bucket and abort. Mips stay
     * on if aniso is later turned off, so the keys stay stable. */
    if (level >= 2 && !s_tex_mips) {
        s_tex_mips = 1;
        enable_mips = 1;
    }
    if (enable_mips) {
        tex_index_rebuild();
        fprintf(stderr, "[GPU-MIPS] anisotropic filtering %dx enabled;"
                        " rebuilt texture descriptor index\n", s_tex_aniso);
        fflush(stderr);
    }
}

int halo2_gpu_aniso(void)
{
    return s_tex_aniso;
}

void halo2_gpu_set_msaa(int samples)
{
    UINT n = 1;
    if (samples >= 8) n = 8;
    else if (samples >= 4) n = 4;
    else if (samples >= 2) n = 2;
    if (n == s_msaa_want)
        return;
    s_msaa_want = n;
    /* Existing surfaces rebuild on the next bind if their sample count differs. */
    fprintf(stderr, "[GPU-D3D11] MSAA set to %ux\n", (unsigned)n);
}

int halo2_gpu_msaa(void)
{
    return (int)s_msaa_want;
}

void halo2_gpu_set_smaa(int on)
{
    halo2_smaa_set_enabled(on ? 1 : 0);
    if (on && !s_direct_present) {
        s_direct_present = 1;
        fprintf(stderr, "[GPU-D3D11] shared GPU presentation enabled for SMAA\n");
    }
    fprintf(stderr, "[SMAA] %s\n", on ? "enabled (applied at present)" : "disabled");
}

#ifdef RECOMP_DEBUG_TOOLS
/* Test: RECOMP_DEBUG_AA_TRIGGER=<file> switches anti-aliasing live when the file appears
 * (off, fxaa, smaa, smaa_low|medium|high|ultra, msaa2, msaa4, msaa8), so one paused scene
 * can be captured in every mode. The file is deleted once read. */
static void aa_test_trigger(void)
{
    static const char *path = (const char *)-1;
    static unsigned poll;
    char mode[32] = "";
    FILE *f;
    if (path == (const char *)-1)
        path = getenv("RECOMP_DEBUG_AA_TRIGGER");
    if (!path || !*path || (poll++ & 7u))
        return;
    f = fopen(path, "r");
    if (!f)
        return;
    if (!fgets(mode, sizeof mode, f))
        mode[0] = 0;
    fclose(f);
    DeleteFileA(path);
    mode[strcspn(mode, "\r\n ")] = 0;
    halo2_gpu_set_fxaa(!strcmp(mode, "fxaa"));
    if (!strncmp(mode, "smaa_", 5)) {
        _putenv_s("RECOMP_GPU_SMAA_PRESET", mode + 5);
        halo2_smaa_shutdown();          /* rebuilt with the preset on next use */
    }
    halo2_gpu_set_smaa(!strncmp(mode, "smaa", 4));
    halo2_gpu_set_msaa(!strncmp(mode, "msaa", 4) ? atoi(mode + 4) : 1);
    fprintf(stderr, "[AA-TEST] mode %s\n", mode);
}
#endif

void halo2_gpu_set_fxaa(int on)
{
    halo2_fxaa_set_enabled(on ? 1 : 0);
    if (halo2_fxaa_enabled()) {
        if (!s_direct_present) {
            s_direct_present = 1;
            fprintf(stderr, "[GPU-D3D11] shared GPU presentation enabled for FXAA\n");
        }
        fprintf(stderr, "[FXAA] enabled (applied at present)\n");
    } else
        fprintf(stderr, "[FXAA] disabled\n");
    fflush(stderr);
}

int halo2_gpu_msaa_supported(int samples)
{
    UINT n = (UINT)samples;
    if (n <= 1)
        return 1;
    if (n > 8 || !s_msaa_queried)
        return 0;
    return s_msaa_ok_color[n] && s_msaa_ok_depth[n];
}

static void surf_resolve_raw(Surf *s)
{
    if (!s || !s->msaa_dirty || !s->msaa_tex || !s->tex || !s_dev)
        return;
    rs_targets(NULL, VK_NULL_HANDLE, NULL, VK_NULL_HANDLE);
    vkr_image_resolve(s->tex, s->msaa_tex);
    s->msaa_dirty = 0;
}

static void surf_resolve(Surf *s)
{
    surf_resolve_raw(s);
    if (s_cur)
        bind_targets(s_cur, s_cur_depth);
}

static int create_color_msaa(Surf *s)
{
    UINT n;

    s->msaa_tex = NULL;
    s->msaa_rtv = NULL;
    s->msaa_count = 1;
    s->msaa_dirty = 0;
    n = msaa_color_samples();
    if (n <= 1 || s->bpp != 4)
        return 1;
    if (msaa_depth_samples() < n)
        n = msaa_depth_samples();
    if (n <= 1)
        return 1;
    s->msaa_tex = vkr_image_create(s->pw, s->ph, 1, 1, surf_format(s->bpp), VKR_IMG_COLOR, n);
    if (!s->msaa_tex)
        return 1; /* keep single-sample */
    s->msaa_rtv = s->msaa_tex->target;
    if (!s->msaa_rtv) {
        vkr_image_release(s->msaa_tex);
        s->msaa_tex = NULL;
        return 1;
    }
    s->msaa_count = n;
    return 1;
}

static int depth_argb_alias_on(void);
static int depth_views_enabled(void);
/* Depth textures carry a shader view: the full alias modes, or the
 * lightweight depth-as-colour alias (no guest-memory tracking). */
static int depth_srv_capable(void) { return depth_views_enabled() || depth_argb_alias_on(); }
static int create_depth_msaa(Depth *d)
{
    UINT n;

    d->msaa_tex = NULL;
    d->msaa_dsv = NULL;
    d->msaa_count = 1;
    d->msaa_dirty = 0;
    n = msaa_depth_samples();
    if (n <= 1)
        return 1;
    /* D3D11 made this typeless so ResolveSubresource could copy into the resolved R24G8
     * texture; a Vulkan D24S8 image resolves into another D24S8 image as it is. */
    d->msaa_tex = vkr_image_create(d->w, d->h, 1, 1, VK_FORMAT_D24_UNORM_S8_UINT,
                                   VKR_IMG_DEPTH, n);
    if (!d->msaa_tex)
        return 1;
    d->msaa_dsv = d->msaa_tex->target;
    if (!d->msaa_dsv) {
        vkr_image_release(d->msaa_tex);
        d->msaa_tex = NULL;
        return 1;
    }
    vkr_image_clear_depth(d->msaa_tex, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, vkr_depth_enc(1.0f), 0);
    d->msaa_count = n;
    return 1;
}

static void release_surf_guest(Surf *s)
{
    if (s->guest_tex) vkr_image_release(s->guest_tex);   /* guest_srv dies with it */
    free(s->guest_shadow);
    s->guest_srv = NULL;
    s->guest_tex = NULL;
    s->guest_shadow = NULL;
    s->guest_shadow_bytes = 0;
    s->guest_check_gen = 0;
    s->gpu_dirty = 0;
    s->guest_exact = 0;
}

static size_t surf_guest_row(const Surf *s)
{
    size_t row = (size_t)s->w * s->bpp;
    return row <= s->pitch ? row : s->pitch;
}

static int ensure_guest_shadow(Surf *s)
{
    size_t row = surf_guest_row(s);
    size_t bytes;
    uint8_t *shadow;

    if (!row || !s->h || s->h > SIZE_MAX / row)
        return 0;
    bytes = row * s->h;
    if (s->guest_shadow && s->guest_shadow_bytes == bytes)
        return 1;
    shadow = (uint8_t *)realloc(s->guest_shadow, bytes);
    if (!shadow) {
        fprintf(stderr, "[GPU-D3D11] cannot allocate %zu-byte guest color shadow for %08X\n",
                bytes, s->va);
        return 0;
    }
    s->guest_shadow = shadow;
    s->guest_shadow_bytes = bytes;
    return 1;
}

static uint8_t *s_surface_probe;
static size_t s_surface_probe_cap;

static int surface_guest_span(const Surf *s, size_t *span)
{
    size_t row = surf_guest_row(s);
    if (!row || !s->h ||
        (s->pitch && (size_t)(s->h - 1) > (SIZE_MAX - row) / s->pitch))
        return 0;
    *span = (size_t)(s->h - 1) * s->pitch + row;
    return 1;
}

static int copy_guest_surface(const Surf *s, GuestSpanIdentity *identity)
{
    size_t span;
    uint8_t *probe;
    if (!surface_guest_span(s, &span))
        return 0;
    if (span > s_surface_probe_cap) {
        probe = (uint8_t *)realloc(s_surface_probe, span);
        if (!probe) return 0;
        s_surface_probe = probe;
        s_surface_probe_cap = span;
    }
    return checked_guest_copy(s->va, span, s_surface_probe,
                              s_tex_strict_bounds ? GUEST_BOUNDS_TRACK_IF_REGISTERED
                                                  : GUEST_BOUNDS_IGNORE,
                              identity, GUEST_READ_SURFACE) == GUEST_COPY_OK;
}

static int same_guest_identity(const GuestSpanIdentity *a, const GuestSpanIdentity *b)
{
    return a->layout && a->layout == b->layout && a->allocation == b->allocation &&
           a->bounds == b->bounds;
}

static int surf_identity_current(const Surf *s)
{
    size_t span;
    return surface_guest_span(s, &span) &&
           guest_identity_still_valid(s->va, span,
               s_tex_strict_bounds ? GUEST_BOUNDS_TRACK_IF_REGISTERED : GUEST_BOUNDS_IGNORE,
               &s->identity);
}

static void shadow_from_probe(Surf *s)
{
    size_t row = surf_guest_row(s);
    uint32_t y;
    for (y = 0; y < s->h; ++y)
        memcpy(s->guest_shadow + (size_t)y * row,
               s_surface_probe + (size_t)y * s->pitch, row);
}

static int snapshot_guest_surface(Surf *s)
{
    GuestSpanIdentity identity;

    if (!ensure_guest_shadow(s) || !copy_guest_surface(s, &identity) ||
        (s->identity.layout && !same_guest_identity(&s->identity, &identity)))
        return 0;
    s->identity = identity;
    shadow_from_probe(s);
    return 1;
}

static int rla_defer_for(const Surf *s);   /* async relayout, below */
static int s_rla_dirty_check;              /* sync_guest_surface on a GPU-drawn surface: the answer cannot change the draw */
static int guest_surface_changed_impl(const Surf *s);

/* Did guest memory change under the surface? A pending relayout readback overlapping it lands first
 * (rla_touch), which waits for the GPU to finish everything queued before the copy: on a slow GPU most
 * of a frame, every frame (Halo 2 relayouts one buffer twice a frame). The relayout's successor -- that
 * buffer in its new layout -- is compared as it is instead: its shadow and guest memory both still hold
 * the bytes from before the readback, and the landing updates both together (rla_successor_shadow), so
 * the answer is the one the landed bytes would give. RECOMP_GPU_RLA_DEFER=0 restores the wait. */
static const Surf *s_rla_checking;     /* debug: the surface guest_surface_changed is checking */
static int guest_surface_changed(const Surf *s)
{
    int r, hold = s_rla_hold;
    s_rla_checking = s;
    if (!hold && rla_defer_for(s))
        s_rla_hold = 1;
    r = guest_surface_changed_impl(s);
    s_rla_hold = hold;
    s_rla_checking = NULL;
    return r;
}

static int guest_surface_changed_impl(const Surf *s)
{
    size_t row = surf_guest_row(s);
    uint32_t y;
    GuestSpanIdentity identity;

    if (s->pitch == row && s->guest_shadow_bytes == row * s->h &&
        guest_physical_bytes_match(s->va, s->guest_shadow, s->guest_shadow_bytes, &s->identity)) {
        s_st.surface_physical_hits++;
        return 0;
    }
    if (!copy_guest_surface(s, &identity) || !same_guest_identity(&s->identity, &identity))
        return -1;
    if (!s->guest_shadow || s->guest_shadow_bytes != row * s->h)
        return 1;
    for (y = 0; y < s->h; ++y)
        if (memcmp(s->guest_shadow + (size_t)y * row,
                   s_surface_probe + (size_t)y * s->pitch, row))
            return 1;
    return 0;
}

/* The preceding checked read rejects existing guards. SEH writes respect
 * read-only protection, unlike debugger-oriented WriteProcessMemory on some
 * executable pages. */
/* Bumped by every backend write to guest memory: a texture verified
 * against guest bytes this frame is verified again after one. */
static volatile LONG s_tex_epoch = 1;
/* The guest ranges those writes covered, by epoch, so a write only re-arms
 * the compare for textures it overlaps. Addresses are compared modulo
 * 64 MB, which folds the contiguous (0x80000000/0xF0000000) and physical
 * views of a page together: aliases can only add overlaps, never hide one. */
#define TEX_WR_RING 64
#define TEX_WR_MASK 0x03FFFFFFu
static struct { uint32_t lo, hi; LONG epoch; } s_tex_wr[TEX_WR_RING];

static int guarded_guest_write(void *destination, const void *source, size_t bytes)
{
    rla_touch_mode((uint32_t)((uintptr_t)destination - (uintptr_t)GUEST(0)), bytes, 1);
    xbox_NoteGuestWrite((uint32_t)((uintptr_t)destination - (uintptr_t)GUEST(0)), (uint32_t)bytes);
    {
        LONG e = InterlockedIncrement(&s_tex_epoch);
        uintptr_t va = (uintptr_t)destination - (uintptr_t)GUEST(0);
        uint32_t lo = (uint32_t)va & TEX_WR_MASK;
        uint64_t hi = (uint64_t)lo + bytes;
        int slot = (int)((uint32_t)e % TEX_WR_RING);
        s_tex_wr[slot].lo = hi > TEX_WR_MASK + 1ull ? 0 : lo;       /* wraps: everything */
        s_tex_wr[slot].hi = hi > TEX_WR_MASK + 1ull ? TEX_WR_MASK + 1u : (uint32_t)hi;
        s_tex_wr[slot].epoch = e;
    }
    __try {
        memcpy(destination, source, bytes);
        return 1;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ||
                GetExceptionCode() == EXCEPTION_GUARD_PAGE
                    ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return 0;
    }
}

#ifdef BRUTEFORCE_D3D11_TESTING
int bruteforce_d3d11_test_guarded_write(void *destination, const void *source, size_t bytes)
{
    return guarded_guest_write(destination, source, bytes);
}
#endif

/* RECOMP_GPU_SURFACE_FAST (default on, A/B bit 16): the backend's own writes
 * of a color surface into guest memory are trusted instead of re-read. A
 * guest CPU write racing one of those writes is seen at the next frame. */
static int surf_fast_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_SURFACE_FAST");
        on = !(e && e[0] == '0');
    }
    return on && !rpz_ab_off(16);
}

static int surf_write_identity(Surf *s, size_t span, GuestSpanIdentity *identity)
{
    if (surf_fast_enabled() && s->identity.layout &&
        guest_identity_still_valid(s->va, span,
            s_tex_strict_bounds ? GUEST_BOUNDS_TRACK_IF_REGISTERED : GUEST_BOUNDS_IGNORE,
            &s->identity)) {
        *identity = s->identity;
        return 1;
    }
    return copy_guest_surface(s, identity) && same_guest_identity(&s->identity, identity);
}

static int checked_write_guest_surface(Surf *s, const void *source, size_t source_pitch)
{
    GuestSpanIdentity identity;
    size_t row = surf_guest_row(s), span, bytes;
    uint32_t y, rows;
    static unsigned rejected;

    if (!source || !surface_guest_span(s, &span) || source_pitch < row ||
        (s->h - 1) > (SIZE_MAX - row) / source_pitch ||
        !surf_write_identity(s, span, &identity))
        goto failed;
    rows = s->pitch == row && source_pitch == row ? s->h : 1;
    bytes = row * rows;
    for (y = 0; y < s->h; y += rows) {
        if (!guarded_guest_write(GUEST(s->va) + (size_t)y * s->pitch,
                                 (const uint8_t *)source + (size_t)y * source_pitch, bytes))
            goto failed;
    }
    if (!guest_identity_still_valid(s->va, span,
            s_tex_strict_bounds ? GUEST_BOUNDS_TRACK_IF_REGISTERED : GUEST_BOUNDS_IGNORE,
            &identity))
        goto failed;
    return 1;
failed:
    if (rejected < 32) {
        ++rejected;
        fprintf(stderr, "[GPU-D3D11] checked guest color write for %08X failed or changed%s\n",
                s->va, rejected == 32 ? " (further reports suppressed)" : "");
    }
    return 0;
}

static int validate_seed_shadow(Surf *s)
{
    int changed = guest_surface_changed(s);
    if (changed < 0)
        return 0;
    if (changed) {
        s->gpu_dirty = 1;
        s->guest_check_gen = 0;
    }
    return 1;
}

/* Seeded from guest memory: whatever the title (or the boot) left there.
 * After this the GPU copy is authoritative. */
static int create_surf(Surf *s, VkImageView gpu_seed,
                       uint32_t gpu_seed_width, uint32_t gpu_seed_height)
{
    VkrImage *seed = NULL;
    VkImageView seed_srv = NULL;
    int failed;

    s_surf_rev++;
    s->sample_copy = NULL;
    s->sample_copy_srv = NULL;
    s->tex = scale_test_failure("color-texture") ? NULL :
             vkr_image_create(s->pw, s->ph, 1, 1, surf_format(s->bpp),
                              VKR_IMG_COLOR | VKR_IMG_SAMPLED, 1);
    if (!s->tex) {
        fprintf(stderr, "[GPU-VK] creating color surface failed\n");
        return 0;
    }
    if (s->pw == s->w && s->ph == s->h && s->pitch >= s->w * s->bpp)
        vkr_image_upload(s->tex, 0, 0, 0, 0, s->w, s->h, s->guest_shadow,
                         (uint32_t)surf_guest_row(s));
#ifdef BRUTEFORCE_D3D11_TESTING
    if (scale_test_failure("guest-change-seed"))
        *(uint32_t *)GUEST(s->va) ^= 1u;
#endif
    s->rtv = scale_test_failure("color-rtv") ? VK_NULL_HANDLE : s->tex->target;
    if (!s->rtv) {
        fprintf(stderr, "[GPU-VK] creating color render-target view failed\n");
        release_surf(s);
        return 0;
    }
    s->srv = scale_test_failure("color-srv") ? VK_NULL_HANDLE : s->tex->view;
    if (!s->srv) {
        fprintf(stderr, "[GPU-VK] creating color shader-resource view failed\n");
        release_surf(s);
        return 0;
    }
    if (!create_color_msaa(s)) {
        release_surf(s);
        return 0;
    }
    if (gpu_seed) {
        int counting, ok;
        enum GpuScaleBlitMode mode =
            gpu_seed_width > s->pw || gpu_seed_height > s->ph ? GPU_SCALE_BLIT_BOX
                                                               : GPU_SCALE_BLIT_BILINEAR;
        counting = query_suspend_clear();
        ok = !scale_test_failure("color-migrate") &&
             d3d_scale_blit(gpu_seed, gpu_seed_width, gpu_seed_height,
                            s->tex, s->pw, s->ph, mode);
        restore_targets();
        query_resume_clear(counting);
        if (!ok) {
            fprintf(stderr, "[GPU-SCALE] migrating scaled color surface %08X failed\n", s->va);
            release_surf(s);
            return 0;
        }
    } else if ((s->pw != s->w || s->ph != s->h) && s->pitch >= s->w * s->bpp) {
        seed = vkr_image_create(s->w, s->h, 1, 1, surf_format(s->bpp), VKR_IMG_SAMPLED, 1);
        failed = !seed;
        if (!failed) {
            vkr_image_upload(seed, 0, 0, 0, 0, s->w, s->h, s->guest_shadow,
                             (uint32_t)surf_guest_row(s));
            seed_srv = seed->view;
            failed = !seed_srv;
        }
        if (!failed) {
            int counting = query_suspend_clear();
            int ok = d3d_scale_blit(seed_srv, s->w, s->h, s->tex, s->pw, s->ph,
                                    GPU_SCALE_BLIT_BILINEAR);
            restore_targets();
            query_resume_clear(counting);
            if (!ok)
                failed = 1;
        }
        if (failed) {
            fprintf(stderr, "[GPU-SCALE] scaled color seed for %08X failed\n", s->va);
            if (seed) vkr_image_release(seed);
            release_surf(s);
            return 0;
        }
        vkr_image_release(seed);    /* after the blit that reads it (deferred) */
    }
    s->guest_exact = 0;
    if (s->msaa_rtv && s->srv) {
        int counting = query_suspend_clear();
        int ok = d3d_scale_blit(s->srv, s->pw, s->ph, s->msaa_tex, s->pw, s->ph,
                                GPU_SCALE_BLIT_BILINEAR);
        restore_targets();
        query_resume_clear(counting);
        if (ok)
            s->msaa_dirty = 0;
    }
    return s->rtv && s->srv;
}

static Surf *find_surf(uint32_t va)
{
    int i;
    for (i = 0; i < s_nsurf; i++)
        if (s_surf[i].va == va && s_surf[i].tex && surf_identity_current(&s_surf[i]))
            return &s_surf[i];
    return NULL;
}

/* A surface's width is its pitch in pixels where that is at least the clip
 * width, so a texture reading the same memory with that pitch sees the same
 * layout. */
static int surf_relayout_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_SURF_RELAYOUT");
        on = !(e && e[0] == '0');
    }
    return on && !rpz_ab_off(64);
}

static unsigned s_relayout_rb, s_relayout_rb_fail;
unsigned s_relayout_rb_n(void) { return s_relayout_rb; }
unsigned s_relayout_rb_fail_n(void) { return s_relayout_rb_fail; }

static VkrImage *readback_source(Surf *sf);

enum {
    RELAYOUT_FAIL_NO_TEX = 0,
    RELAYOUT_FAIL_PITCH,
    RELAYOUT_FAIL_TOO_LARGE,
    RELAYOUT_FAIL_SHADOW,
    RELAYOUT_FAIL_DOWNSAMPLE,
    RELAYOUT_FAIL_STAGING,
    RELAYOUT_FAIL_WRITE
};
static unsigned s_relayout_fail_why[7];
static const char *const s_relayout_why_name[7] = {
    "no_device_or_tex", "row_exceeds_pitch", "too_large", "no_shadow",
    "scale_downsample", "create_staging", "map_or_write"
};

static void relayout_fail(Surf *s, int why)
{
    s_relayout_rb_fail++;
    if ((unsigned)why < 7)
        s_relayout_fail_why[why]++;
#ifdef RECOMP_DEBUG_TOOLS
    debug_note("relayout", (unsigned)why < 7 ? s_relayout_why_name[why] : "unknown",
               s ? s->va : 0, s ? s->w : 0, s ? s->h : 0, s ? s->pitch : 0,
               (uint32_t)why);
#endif
    {
        static unsigned detailed;
        if (detailed < 40) {
            ++detailed;
            fprintf(stderr, "[RELAYOUT] fail %s va=%08X guest %ux%u phys %ux%u pitch %u bpp %u\n",
                    (unsigned)why < 7 ? s_relayout_why_name[why] : "?",
                    s ? s->va : 0, s ? s->w : 0, s ? s->h : 0,
                    s ? s->pw : 0, s ? s->ph : 0, s ? s->pitch : 0, s ? s->bpp : 0);
        }
    }
}

/* Readback buffers for relayout readbacks, by guest size. A buffer a queued readback
 * still holds (pending or in the backlog) is never handed out again; a replaced buffer
 * is freed once the GPU is done with it. */
static int rla_buffer_busy(const VkrReadback *rb);
static void rla_complete(void);
static VkrReadback *relayout_staging(uint32_t w, uint32_t h, uint32_t bpp)
{
    /* 12: the backlog keeps up to RLA_BACKLOG_MAX + 1 in use (rla_buffer_busy), two sizes in turn. */
    static struct { uint32_t w, h, bpp; VkrReadback rb; } cache[12];
    static int next;
    VkrReadback *st;
    int i;
    for (i = 0; i < 12; ++i)
        if (cache[i].rb.buf && cache[i].w == w && cache[i].h == h && cache[i].bpp == bpp &&
            !rla_buffer_busy(&cache[i].rb))
            return &cache[i].rb;
    for (i = 0; i < 12 && rla_buffer_busy(&cache[next].rb); ++i)
        next = (next + 1) % 12;
    if (i == 12)
        rla_complete();             /* every buffer in use: land them all */
    st = &cache[next].rb;
    if (st->buf)
        vkr_readback_free(st);
    cache[next].w = cache[next].h = cache[next].bpp = 0;
    if (!vkr_readback_alloc(st, (VkDeviceSize)w * h * bpp))
        return NULL;
    cache[next].w = w;
    cache[next].h = h;
    cache[next].bpp = bpp;
    next = (next + 1) % 12;
    return st;
}

static int relayout_checks(Surf *s)
{
    /* Guest images can be 640x480x4 (1.2 MB), so the old 1 MB cap rejected
     * every full framebuffer. Scale > 1x also used to bail because pw!=w. */
    if (!s_dev || !s->tex) {
        relayout_fail(s, RELAYOUT_FAIL_NO_TEX);
        return 0;
    }
    if ((uint64_t)s->w * s->bpp > s->pitch) {
        relayout_fail(s, RELAYOUT_FAIL_PITCH);
        return 0;
    }
    if ((uint64_t)s->pitch * s->h > (16u << 20)) {
        relayout_fail(s, RELAYOUT_FAIL_TOO_LARGE);
        return 0;
    }
    if (!ensure_guest_shadow(s)) {
        relayout_fail(s, RELAYOUT_FAIL_SHADOW);
        return 0;
    }
    return 1;
}

static void rla_complete(void);

static int relayout_readback(Surf *s)
{
    VkrReadback *st;
    VkrImage *src;
    const uint8_t *data;
    size_t row = surf_guest_row(s);
    uint32_t y;
    int ok = 0;

    rla_complete();
    if (!relayout_checks(s))
        return 0;
    if (!(st = relayout_staging(s->w, s->h, s->bpp))) {
        relayout_fail(s, RELAYOUT_FAIL_STAGING);
        return 0;
    }
    surf_resolve(s);
    src = s->tex;
    if (s->pw != s->w || s->ph != s->h) {
        src = readback_source(s);
        if (!src) {
            relayout_fail(s, RELAYOUT_FAIL_DOWNSAMPLE);
            return 0;
        }
    }
    vkr_readback_image(st, src, 0, 0, 0, 0, s->w, s->h);
    data = vkr_readback_map(st, 0);     /* waits for the copy, as Map did */
    if (data) {
        if (checked_write_guest_surface(s, data, st->pitch)) {
            for (y = 0; y < s->h; ++y)
                memcpy(s->guest_shadow + (size_t)y * row,
                       data + (size_t)y * st->pitch, row);
            s->gpu_dirty = 0;
            s->guest_exact = 0;
            s->guest_check_gen = s_gen;
            ok = 1;
        }
    }
    if (ok) s_relayout_rb++; else relayout_fail(s, RELAYOUT_FAIL_WRITE);
    return ok;
}

static int relayout_readback_timed(Surf *s)
{
    RPZ_BEGIN(rpz_u2);
    int r = relayout_readback(s);
    RPZ_END(RPZ_USER2, rpz_u2);
    return r;
}

/* ---- relayout without waiting for the GPU ---------------------------------
 *
 * Halo 2 draws two passes a frame into one buffer (82B1B000) with different
 * layouts, 128x128 and 160x120. Each switch read the old layout back
 * (CopyResource + Map, which waits for everything the GPU has queued) so the
 * new layout could be seeded from guest memory: two pipeline drains a frame,
 * about 8% of the command thread on a Pentium J5005.
 *
 * Now the copy to the staging texture is queued and the CPU carries on. At 1x
 * the new layout is seeded on the GPU from the old texture
 * (gpu_relayout_blit: the same bytes at the same guest addresses, which is
 * what the guest-memory seed gave); above 1x the new layout already starts
 * from the old texture (migrate). The staged bytes reach guest memory later:
 * after the next flip's readback (when the GPU has finished anyway), at the
 * next relayout, or before the backend reads or writes guest memory that
 * overlaps them. The successor surface's shadow gets the same bytes then, as
 * the synchronous path's snapshot would have given it.
 * RECOMP_GPU_RELAYOUT_ASYNC=0 restores the synchronous readback. */
typedef struct {
    int pending;
    uint32_t va, w, h, pitch, bpp;
    GuestSpanIdentity identity;
    VkrReadback *st;                /* a relayout_staging buffer, not reused while pending */
    uint32_t lo;                    /* guest range, masked as s_tex_wr */
    uint64_t hi;
    int succ;                       /* successor surface slot, or -1 */
    uint32_t succ_w, succ_h, succ_pitch, succ_bpp;
    uint32_t skip;                  /* leading guest bytes written since (rla_touch_mode): kept as they are */
} RlaPending;
static RlaPending s_rla;
/* Older relayout readbacks still on the GPU, oldest first (RECOMP_GPU_RLA_BACKLOG, default 4, 0 = off).
 * Halo 2 relayouts 82B1B000 twice a frame; with one pending readback the second relayout waited for the
 * first's copy, which on a slow GPU is most of a frame behind: the CPU then waited for the GPU every frame.
 * Now a relayout queues the previous readback behind it; they land in order once their copies are done
 * (rla_poll: each relayout and flip, no waiting), and all of them before anything touches their bytes
 * (rla_touch) or any caller of rla_complete. */
#define RLA_BACKLOG_MAX 4
static RlaPending s_rla_back[RLA_BACKLOG_MAX];
static int s_rla_nback, s_rla_landing;
static unsigned s_rla_queued_behind;
static uint8_t *s_rla_buf;
static size_t s_rla_buf_cap;
static unsigned s_rla_issued, s_rla_done, s_rla_dropped, s_rla_early, s_rla_sync, s_rla_covered, s_rla_trimmed, s_rla_deferred;

/* RECOMP_GPU_RELAYOUT_TRIM=0: a write over the start of staged bytes completes them first (test) */
static int rla_trim_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_RELAYOUT_TRIM");
        on = !(e && e[0] == '0');
    }
    return on;
}
unsigned rla_stat(int i)
{
    return i == 0 ? s_rla_issued : i == 1 ? s_rla_done : i == 2 ? s_rla_dropped :
           i == 3 ? s_rla_early : i == 4 ? s_rla_sync : i == 7 ? s_rla_deferred : i == 8 ? s_rla_queued_behind : s_rla_covered;
}

static int relayout_async_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_RELAYOUT_ASYNC");
        on = !(e && e[0] == '0');
    }
    return on;
}

/* The successor's shadow gets the staged bytes where its rows cover them. The successor is whatever surface has its
 * place by now: a copy that waited in the backlog can land after the buffer changed layout again. Left out, that
 * surface saw its memory change, was taken as uncertain and read as nothing: on an Adreno 740 the glow (82B1B000,
 * 160x120 and 128x128 in turn) was missing from single frames, which looked like flashing lights (2026-12-24). */
static void rla_successor_shadow(const uint8_t *data, size_t data_pitch)
{
    Surf *b;
    size_t arow = (size_t)s_rla.w * s_rla.bpp, brow;
    uint32_t y;
    if (s_rla.succ < 0 || s_rla.succ >= s_nsurf)
        return;
    b = &s_surf[s_rla.succ];
    if (b->va != s_rla.va || !b->guest_shadow || !b->pitch)
        return;
    brow = surf_guest_row(b);
    if (b->guest_shadow_bytes != brow * b->h)
        return;
    for (y = 0; y < s_rla.h; ++y) {
        size_t base = (size_t)y * s_rla.pitch, g = base, end = base + arow;
        const uint8_t *src = data + (size_t)y * data_pitch;
        while (g < end) {
            size_t by = g / b->pitch, bx = g % b->pitch, n;
            if (by >= b->h)
                return;
            n = b->pitch - bx;                    /* bytes to the end of this guest row */
            if (n > end - g)
                n = end - g;
            if (bx < brow) {
                size_t m = brow - bx < n ? brow - bx : n;
                memcpy(b->guest_shadow + by * brow + bx, src + (g - base), m);
            }
            g += n;
        }
    }
}

static void rla_complete_one(void)
{
    const uint8_t *data;
    size_t pitch;
    Surf tmp;
    int ok = 0;
    if (!s_rla.pending)
        return;
    s_rla.pending = 0;                  /* the writes below come back through the hooks */
    if ((data = vkr_readback_map(s_rla.st, 0)) != NULL) {   /* waits, as Map did */
        pitch = s_rla.st->pitch;
        if (s_rla.skip) {
            /* The leading bytes were written after the copy was queued (the successor's clear):
             * those come from guest memory as it is now, the rest from the staged copy. */
            size_t row = (size_t)s_rla.w * s_rla.bpp, need = row * s_rla.h;
            uint32_t y;
            if (row > s_rla.pitch)
                row = s_rla.pitch;
            need = row * s_rla.h;
            if (need > s_rla_buf_cap) {
                uint8_t *nb = (uint8_t *)realloc(s_rla_buf, need);
                if (!nb)
                    goto unmap;
                s_rla_buf = nb;
                s_rla_buf_cap = need;
            }
            for (y = 0; y < s_rla.h; ++y) {
                size_t g = (size_t)y * s_rla.pitch;
                uint8_t *dst = s_rla_buf + (size_t)y * row;
                memcpy(dst, data + (size_t)y * pitch, row);
                if (g < s_rla.skip) {
                    size_t n = s_rla.skip - g < row ? s_rla.skip - g : row;
                    __try {
                        memcpy(dst, GUEST(s_rla.va) + g, n);
                    } __except (EXCEPTION_EXECUTE_HANDLER) {
                        goto unmap;
                    }
                }
            }
            data = s_rla_buf;
            pitch = row;
        }
        memset(&tmp, 0, sizeof tmp);
        tmp.va = s_rla.va;
        tmp.w = s_rla.w;
        tmp.h = s_rla.h;
        tmp.pitch = s_rla.pitch;
        tmp.bpp = s_rla.bpp;
        tmp.identity = s_rla.identity;
        if (checked_write_guest_surface(&tmp, data, pitch)) {
            rla_successor_shadow(data, pitch);
            ok = 1;
        }
unmap:
        ;
    }
    s_rla.st = NULL;                    /* the buffer stays in relayout_staging's cache */
    if (ok) {
        s_rla_done++;
        s_relayout_rb++;
    } else {
        s_rla_dropped++;
        s_relayout_rb_fail++;
    }
}

static int rla_backlog_max(void)
{
    static int n = -1;
    if (n < 0) {
        const char *e = getenv("RECOMP_GPU_RLA_BACKLOG");
        n = e ? atoi(e) : 4;
        if (n < 0) n = 0;
        if (n > RLA_BACKLOG_MAX) n = RLA_BACKLOG_MAX;
    }
    return n;
}

/* Land the backlog, oldest first: all of it (wait), or only the copies the GPU has finished. */
static void rla_land_backlog(int wait)
{
    RlaPending cur;
    int i, n = 0;
    if (s_rla_landing)
        return;
    s_rla_landing = 1;
    cur = s_rla;
    for (i = 0; i < s_rla_nback; i++) {
        if (!wait && s_rla_back[i].st && !vkr_done(s_rla_back[i].st->serial))
            break;
        s_rla = s_rla_back[i];
        rla_complete_one();
        n++;
    }
    s_rla = cur;
    if (n) {
        memmove(s_rla_back, s_rla_back + n, (size_t)(s_rla_nback - n) * sizeof s_rla_back[0]);
        s_rla_nback -= n;
    }
    s_rla_landing = 0;
}

/* Everything queued lands now, in order (waits for the GPU if it must). */
static void rla_complete(void)
{
    rla_land_backlog(1);
    if (!s_rla_landing)
        rla_complete_one();
}

/* Whatever the GPU has finished lands, in order; nothing waits. */
static void rla_poll(void)
{
    rla_land_backlog(0);
    if (!s_rla_nback && s_rla.pending && (!s_rla.st || vkr_done(s_rla.st->serial)))
        rla_complete_one();
}

/* Make room for a new relayout readback: the pending one lands if its copy is done and nothing older
 * waits, else it joins the backlog; a full backlog lands everything (wait). */
static void rla_make_room(void)
{
    rla_poll();
    if (!s_rla.pending)
        return;
    if (s_rla_nback < rla_backlog_max()) {
        s_rla_back[s_rla_nback++] = s_rla;
        s_rla.pending = 0;
        s_rla.st = NULL;
        s_rla_queued_behind++;
        return;
    }
    rla_complete();
}

static int rla_buffer_busy(const VkrReadback *rb)
{
    int i;
    if (s_rla.pending && s_rla.st == rb)
        return 1;
    for (i = 0; i < s_rla_nback; i++)
        if (s_rla_back[i].st == rb)
            return 1;
    return 0;
}

/* Before the backend touches guest bytes [va, va+bytes): staged bytes there go
 * first. A write that covers all of them (a full clear of the successor) makes
 * them moot: they are dropped instead, with no wait. A write that covers their
 * start (2026-11-26: the 128x128 clear after the 160x120 pass, every frame) trims
 * them: no wait, and those bytes are left as written (s_rla.skip). */
/* A backend write over [lo, hi) and a queued readback it overlaps: a write covering all of its bytes makes
 * them moot (dropped: pending 0); one covering their start trims them (those bytes stay as written). 1: so
 * handled, nothing to land; 0: the readback must land before the write. */
static int rla_write_absorb(RlaPending *e, uint32_t lo, uint64_t hi)
{
    if (hi <= TEX_WR_MASK + 1ull && lo <= e->lo && hi >= e->hi) {
        e->pending = 0;
        e->st = NULL;                   /* the buffer stays in relayout_staging's cache */
        s_rla_covered++;
        return 1;
    }
    if (rla_trim_enabled() && hi <= TEX_WR_MASK + 1ull && lo <= e->lo && hi > e->lo &&
        e->lo >= (e->va & TEX_WR_MASK) && e->hi - (e->va & TEX_WR_MASK) <= UINT32_MAX) {
        e->skip = (uint32_t)(hi - (e->va & TEX_WR_MASK));
        e->lo = (uint32_t)hi;
        s_rla_trimmed++;
        return 1;
    }
    return 0;
}

static void rla_touch_mode(uint32_t va, uint64_t bytes, int write)
{
    uint32_t lo;
    uint64_t hi;
    if (s_rla_nback && bytes && !s_rla_landing) {
        int i, j, land = 0;
        uint32_t l = va & TEX_WR_MASK;
        uint64_t h = (uint64_t)l + bytes;
        for (i = 0; i < s_rla_nback; i++)
            if (h > TEX_WR_MASK + 1ull || (l < s_rla_back[i].hi && s_rla_back[i].lo < h))
                if (!write || !rla_write_absorb(&s_rla_back[i], l, h))
                    land = 1;
        for (i = j = 0; i < s_rla_nback; i++)       /* dropped entries leave the backlog */
            if (s_rla_back[i].pending)
                s_rla_back[j++] = s_rla_back[i];
        s_rla_nback = j;
        if (land) {
            s_rla_early++;
            rla_land_backlog(1);
        }
    }
    if (!s_rla.pending || !bytes)
        return;
    lo = va & TEX_WR_MASK;
    hi = (uint64_t)lo + bytes;
    if (hi > TEX_WR_MASK + 1ull || (lo < s_rla.hi && s_rla.lo < hi)) {
        if (write && rla_write_absorb(&s_rla, lo, (uint64_t)hi))
            return;
        s_rla_early++;
        {   /* debug: RECOMP_GPU_RLA_LOG=<n> logs the first n early landings */
            static int lim = -1, logged;
            if (lim < 0) { const char *e = getenv("RECOMP_GPU_RLA_LOG"); lim = e ? atoi(e) : 0; }
            if (logged < lim) {
                const Surf *c = s_rla_checking;
                ++logged;
                fprintf(stderr, "[RLA-LOG] g%u early: touch %08X+%llu w%d; pending %08X %ux%u p%u (range %08X..%08llX) succ %d;"
                                " checking %s %08X %ux%u p%u slot %d\n", s_gen, va, (unsigned long long)bytes, write,
                        s_rla.va, s_rla.w, s_rla.h, s_rla.pitch, s_rla.lo, (unsigned long long)s_rla.hi, s_rla.succ,
                        c ? "surface" : "-", c ? c->va : 0, c ? c->w : 0, c ? c->h : 0, c ? c->pitch : 0,
                        c ? (int)(c - s_surf) : -1);
            }
        }
        rla_complete();
    }
}

static void rla_touch(uint32_t va, uint64_t bytes)
{
    rla_touch_mode(va, bytes, 0);
}

static int rla_defer_for(const Surf *s)
{
    static int on = -1;
    const Surf *b;
    if (on < 0) { const char *e = getenv("RECOMP_GPU_RLA_DEFER"); on = !(e && e[0] == '0'); }
    if (!on || !s_rla.pending)
        return 0;
    if (s_rla_dirty_check) {
        s_rla_deferred++;
        return 1;
    }
    if (s_rla.succ < 0 || s_rla.succ >= s_nsurf)
        return 0;
    b = &s_surf[s_rla.succ];
    if (s != b || b->va != s_rla.va || b->w != s_rla.succ_w || b->h != s_rla.succ_h ||
        b->pitch != s_rla.succ_pitch || b->bpp != s_rla.succ_bpp)
        return 0;
    s_rla_deferred++;
    return 1;
}

/* Queue the old layout's readback. 1: queued (at 1x the caller then seeds the
 * successor on the GPU); 0: use the synchronous readback. */
static int relayout_issue(Surf *s, int need_gpu_seed)
{
    VkrReadback *st;
    VkrImage *src;
    size_t span;
    rla_make_room();
    if (need_gpu_seed && (s->bpp != 4 || s->pitch % 4 || s->pw != s->w || s->ph != s->h))
        return 0;
    if (!relayout_checks(s) || !surface_guest_span(s, &span) ||
        !(st = relayout_staging(s->w, s->h, s->bpp)))
        return 0;
    surf_resolve(s);
    src = s->tex;
    if (s->pw != s->w || s->ph != s->h) {
        src = readback_source(s);
        if (!src)
            return 0;
    }
    vkr_readback_image(st, src, 0, 0, 0, 0, s->w, s->h);    /* queued; read in rla_complete */
    s_rla.st = st;
    s_rla.va = s->va;
    s_rla.w = s->w;
    s_rla.h = s->h;
    s_rla.pitch = s->pitch;
    s_rla.bpp = s->bpp;
    s_rla.identity = s->identity;
    s_rla.lo = s->va & TEX_WR_MASK;
    s_rla.hi = (uint64_t)s_rla.lo + span;
    if (s_rla.hi > TEX_WR_MASK + 1ull) {        /* wraps the mask: everything overlaps */
        s_rla.lo = 0;
        s_rla.hi = TEX_WR_MASK + 1ull;
    }
    s_rla.succ = -1;
    s_rla.skip = 0;
    s_rla.pending = 1;
    s->gpu_dirty = 0;                   /* as the synchronous readback leaves it */
    s->guest_exact = 0;
    s->guest_check_gen = s_gen;
    s_rla_issued++;
    return 1;
}

/* The successor at 1x: its texture holds guest memory as it is now (seeded by
 * create_surf); the old layout's bytes go over it where the old one covered. */
static int relayout_gpu_seed(Surf *old, Surf *next)
{
    uint32_t k[6];
    int counting, ok;
    if (next->bpp != 4 || next->pitch % 4 || next->pw != next->w || next->ph != next->h ||
        !old->srv || !next->rtv)
        return 0;
    /* The blit resources are made with a render scale above 1x; at 1x on first use. */
    if (!vkr_scale_init())
        return 0;
    k[0] = next->pitch / 4;
    k[1] = old->pitch / 4;
    k[2] = old->w;
    k[3] = old->h;
    k[4] = 1;
    k[5] = 1;
    counting = query_suspend_clear();
    s_fragment.valid = 0;
    s_pipe.valid = 0;
    ok = vkr_relayout_blit(old->srv, next->tex, next->pw, next->ph, k);
    if (ok && next->msaa_rtv && next->srv) {
        ok = d3d_scale_blit(next->srv, next->pw, next->ph, next->msaa_tex, next->pw, next->ph,
                            GPU_SCALE_BLIT_BILINEAR);
        if (ok)
            next->msaa_dirty = 0;
    }
    restore_targets();
    query_resume_clear(counting);
    return ok;
}

static Surf *get_surf(const Nv2aSurface *in)
{
    uint32_t bpp = in->bytes_per_pixel ? in->bytes_per_pixel : 4;
    /* The surface reaches the far edge of its clip, which need not start at (0,0) (split screen). */
    uint32_t w = in->pitch && in->pitch / bpp >= in->clip_x + in->width ? in->pitch / bpp : in->clip_x + in->width;
    uint32_t h = in->clip_y + in->height;
    uint32_t aa_sx = in->aa_sx > 1 ? in->aa_sx : 1;
    uint32_t aa_sy = in->aa_sy > 1 ? in->aa_sy : 1;
    uint32_t pw, ph;
    Surf *s = NULL;
    int i, stale;

    if (aa_sx > 2 || aa_sy > 2) {
        fprintf(stderr, "[GPU-SCALE] unsupported guest anti-aliasing factors %ux%u\n",
                aa_sx, aa_sy);
        return NULL;
    }
    for (i = 0; i < s_nsurf; i++)
        if (s_surf[i].va == in->color_va) { s = &s_surf[i]; break; }
    stale = s && !surf_identity_current(s);
    if (s && !stale &&
        (!surf_relayout_enabled() || (s->pitch == in->pitch && s->bpp == bpp))) {
        w = w > s->w ? w : s->w;
        h = h > s->h ? h : s->h;
    }
    if (!gpu_scale_surface_size(w, h, aa_sx, aa_sy, &pw, &ph))
        return NULL;
    if (s && (stale || s->bpp != bpp || s->w != w || s->h != h || s->pw != pw || s->ph != ph ||
              s->pitch != in->pitch || !s->tex || s->msaa_count != msaa_color_samples())) {
        Surf replacement = *s;
        int guest_layout_changed =
            stale || s->bpp != bpp || s->w != w || s->h != h || s->pitch != in->pitch;
        int migrate = !stale && gpu_scale_requested() && s->srv;
        int uncertain = 0, rla = 0, rla_seeded = 0;
        {   /* debug: RECOMP_GPU_RELAYOUT_LOG=<n> logs the first n layout switches */
            static int lim = -1, logged;
            if (lim < 0) { const char *e = getenv("RECOMP_GPU_RELAYOUT_LOG"); lim = e ? atoi(e) : 0; }
            if (logged < lim && guest_layout_changed && !stale) {
                ++logged;
                fprintf(stderr, "[RELAYOUT-LOG] g%u %08X %ux%u p%u b%u dirty %d -> %ux%u p%u b%u\n",
                        s_gen, s->va, s->w, s->h, s->pitch, s->bpp, s->gpu_dirty, w, h,
                        in->pitch, bpp);
            }
        }
        if (guest_layout_changed && !stale && s->tex && s->gpu_dirty && surf_relayout_enabled()) {
            if (relayout_async_enabled() &&
                (migrate || (bpp == 4 && in->pitch % 4 == 0 && pw == w && ph == h)) &&
                relayout_issue(s, !migrate)) {
                rla = 1;
                s_rla_hold = 1;
                s->alias_uncertain = 0;
            } else if (relayout_readback_timed(s))
                s->alias_uncertain = 0;
        }
        if (guest_layout_changed && !stale && s->tex) {
            /* After a queued readback guest memory is as the synchronous one
             * leaves it once the bytes land, so it counts as unchanged. */
            int changed = rla ? (surf_identity_current(s) ? 0 : -1) : guest_surface_changed(s);
            if (changed < 0 || (changed && s->gpu_dirty) || (s->gpu_dirty && !migrate))
                uncertain = 1;
            if (changed > 0 && !s->gpu_dirty)
                migrate = 0;
        }
        if (stale)
            memset(&replacement, 0, sizeof replacement);
        replacement.va = in->color_va;
        replacement.bpp = bpp;
        replacement.w = w;
        replacement.h = h;
        replacement.pw = pw;
        replacement.ph = ph;
        replacement.aa_sx = aa_sx;
        replacement.aa_sy = aa_sy;
        replacement.scale_epoch = gpu_scale_epoch();
        replacement.pitch = in->pitch;
        replacement.tex = NULL;
        replacement.rtv = NULL;
        replacement.srv = NULL;
        replacement.sample_copy = NULL;
        replacement.sample_copy_srv = NULL;
        replacement.msaa_tex = NULL;
        replacement.msaa_rtv = NULL;
        replacement.msaa_count = 1;
        replacement.msaa_dirty = 0;
        if (guest_layout_changed) {
            replacement.guest_tex = NULL;
            replacement.guest_srv = NULL;
            replacement.guest_shadow = NULL;
            replacement.guest_shadow_bytes = 0;
            replacement.guest_check_gen = 0;
            replacement.gpu_dirty = migrate != 0;
            replacement.guest_exact = 0;
            replacement.alias_uncertain = !stale && (s->alias_uncertain || uncertain);
        }
        if ((guest_layout_changed && !snapshot_guest_surface(&replacement)) ||
            !create_surf(&replacement, migrate ? s->srv : NULL,
                         s->pw, s->ph) ||
            (guest_layout_changed && !validate_seed_shadow(&replacement))) {
            release_surf(&replacement);
            if (guest_layout_changed)
                release_surf_guest(&replacement);
            if (rla) {      /* the old surface stays: the bytes land in it now */
                s_rla_hold = 0;
                s_rla.succ = (int)(s - s_surf);
                s_rla.succ_w = s->w; s_rla.succ_h = s->h;
                s_rla.succ_pitch = s->pitch; s_rla.succ_bpp = s->bpp;
                s_rla_sync++;
                rla_complete();
            }
            fprintf(stderr, "[GPU-D3D11] retaining prior color resources for %08X\n", s->va);
            return NULL;
        }
        if (rla && !migrate) {
            rla_seeded = relayout_gpu_seed(s, &replacement);
            if (rla_seeded)
                replacement.gpu_dirty = 1;
        }
        if (guest_layout_changed && migrate && guest_surface_changed(s) != 0)
            replacement.alias_uncertain = 1;
        if (rtlog_on())
            fprintf(stderr, "[RTLOG] g%u replace %08X stale %d layout %d migrate %d\n", s_gen, s->va,
                    stale, guest_layout_changed, migrate);
        if (s_cur == s)
            s_cur = NULL;
        if (stale && s_last_presented == s)
            s_last_presented = NULL;
        release_surf(s);
        if (guest_layout_changed)
            release_surf_guest(s);
        *s = replacement;
        if (rla) {
            s_rla_hold = 0;
            s_rla.succ = (int)(s - s_surf);
            s_rla.succ_w = s->w; s_rla.succ_h = s->h;
            s_rla.succ_pitch = s->pitch; s_rla.succ_bpp = s->bpp;
            /* Its seed was compared with guest memory just now (validate_seed_shadow). */
            s->guest_check_gen = s_gen;
            if (!migrate && !rla_seeded) {
                /* No GPU seed: land the bytes now and seed from them, as before. */
                s_rla_sync++;
                rla_complete();
                if (s->guest_shadow && s->tex && s->pw == s->w && s->ph == s->h)
                    vkr_image_upload(s->tex, 0, 0, 0, 0, s->w, s->h, s->guest_shadow,
                                     (uint32_t)surf_guest_row(s));
            }
        }
    }
    if (s) {
        s->aa_sx = aa_sx;
        s->aa_sy = aa_sy;
        s->scale_epoch = gpu_scale_epoch();
    }
    if (!s) {
        if (s_nsurf == MAX_SURF) {
            fprintf(stderr, "[GPU-D3D11] color surface limit reached for %08X\n", in->color_va);
            return NULL;
        }
        s = &s_surf[s_nsurf++];
        memset(s, 0, sizeof *s);
        s->va = in->color_va;
        s->pitch = in->pitch;
        s->bpp = bpp;
        s->w = w;
        s->h = h;
        s->pw = pw;
        s->ph = ph;
        s->aa_sx = aa_sx;
        s->aa_sy = aa_sy;
        s->scale_epoch = gpu_scale_epoch();
        if (!snapshot_guest_surface(s) || !create_surf(s, NULL, 0, 0) ||
            !validate_seed_shadow(s)) {
            release_surf(s);
            release_surf_guest(s);
            s_nsurf--;
            return NULL;
        }
    }
    return s;
}

static int readable_guest_range(uint32_t va, uint64_t bytes)
{
    const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                           PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    uint64_t guest_end = (uint64_t)va + bytes;
    uintptr_t offset = (uintptr_t)xbox_GetMemoryOffset(), p, end;
    uint64_t total_start = 0, query_start = 0, query_ticks = 0;
    unsigned queries = 0, query_failures = 0, regions = 0;
    int accepted = 0;
    int perf = g_bruteforce_perf_counters_enabled;

    if (perf)
        total_start = bruteforce_perf_clock();
    if (!va || !bytes || bytes > XBOX_CONTIG_SIZE ||
        !(guest_end <= XBOX_CONTIG_SIZE ||
          (va >= XBOX_CONTIG_BASE && guest_end <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)) ||
        offset > UINTPTR_MAX - va)
        goto done;
    p = offset + va;
    if (bytes > UINTPTR_MAX - p)
        goto done;
    end = p + (uintptr_t)bytes;
    while (p < end) {
        MEMORY_BASIC_INFORMATION info;
        uintptr_t base, available;
        SIZE_T query_result;
        if (perf)
            query_start = bruteforce_perf_clock();
        queries++;
        query_result = VirtualQuery((const void *)p, &info, sizeof info);
        if (perf)
            query_ticks += bruteforce_perf_clock() - query_start;
        if (query_result != sizeof info) {
            query_failures++;
            goto done;
        }
        regions++;
        if (info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
            !(info.Protect & readable))
            goto done;
        base = (uintptr_t)info.BaseAddress;
        if (p < base || p - base >= info.RegionSize)
            goto done;
        available = info.RegionSize - (p - base);
        p += available < end - p ? available : end - p;
    }
    accepted = 1;

done:
    if (perf)
        bruteforce_perf_record_guest_range(accepted, queries, query_failures, regions,
                                           bruteforce_perf_clock() - total_start, query_ticks);
    return accepted;
}

static int depth_guest_span(const Depth *d, size_t *span)
{
    uint64_t row = (uint64_t)d->w * 4;
    uint64_t bytes;
    if (!d->w || !d->h || d->format != 2 || d->surface_type != 1 ||
        d->pitch < row)
        return 0;
    bytes = (uint64_t)(d->h - 1) * d->pitch + row;
    if (bytes > SIZE_MAX || bytes > XBOX_CONTIG_SIZE)
        return 0;
    *span = (size_t)bytes;
    return 1;
}

static int capture_depth_guest(Depth *d)
{
    GuestSpanIdentity identity;
    uint8_t *shadow;
    size_t span;
    if (!depth_guest_span(d, &span) || !readable_guest_range(d->va, span))
        return 0;
    shadow = (uint8_t *)malloc(span);
    if (!shadow)
        return 0;
    if (checked_guest_copy(d->va, span, shadow, GUEST_BOUNDS_TRACK_IF_REGISTERED,
                           &identity, GUEST_READ_DEPTH) != GUEST_COPY_OK) {
        free(shadow);
        return 0;
    }
    if (d->identity.layout == identity.layout && d->identity.allocation &&
        !identity.allocation) {
        free(shadow);
        return 0;
    }
    free(d->guest_shadow);
    d->guest_shadow = shadow;
    d->guest_shadow_bytes = span;
    d->identity = identity;
    return 1;
}

/* A different nonzero allocation identity, or a new memory layout, proves
 * the previous resource belonged to an ended guest lifetime. */
static int depth_new_lifetime(const Depth *d, const GuestSpanIdentity *current)
{
    return d->identity.layout && current->layout &&
           (d->identity.layout != current->layout ||
            (d->identity.allocation && current->allocation &&
             d->identity.allocation != current->allocation));
}

/* -1: unreadable or unverifiable, 0: unchanged, 1: changed, 2: new lifetime. */
static int probe_depth_guest(const Depth *d)
{
    GuestSpanIdentity identity;
    size_t span;
    uint8_t *probe;
    if (!d->guest_shadow || !depth_guest_span(d, &span) ||
        span != d->guest_shadow_bytes || !readable_guest_range(d->va, span))
        return -1;
    if (span > s_surface_probe_cap) {
        probe = (uint8_t *)realloc(s_surface_probe, span);
        if (!probe) return -1;
        s_surface_probe = probe;
        s_surface_probe_cap = span;
    }
    if (checked_guest_copy(d->va, span, s_surface_probe,
                           GUEST_BOUNDS_TRACK_IF_REGISTERED, &identity,
                           GUEST_READ_DEPTH) != GUEST_COPY_OK)
        return -1;
    if (d->identity.layout == identity.layout && d->identity.allocation &&
        !identity.allocation)
        return -1;
    if (depth_new_lifetime(d, &identity))
        return 2;
    if (!same_guest_identity(&d->identity, &identity) ||
        memcmp(d->guest_shadow, s_surface_probe, span))
        return 1;
    return 0;
}

/* Xbox Z24S8 stores depth in the high 24 bits; D3D11 R24G8 stores it in
 * the low 24. Only a checked snapshot may seed a GPU depth resource. */
static uint32_t *depth_seed(const Depth *d)
{
    uint32_t *seed, x, y;
    size_t row = (size_t)d->w * 4;
    if (!d->guest_shadow || d->h > SIZE_MAX / row)
        return NULL;
    seed = (uint32_t *)malloc(row * d->h);
    if (!seed) {
        fprintf(stderr, "[GPU-D3D11] cannot allocate depth seed for surface %08X\n", d->va);
        return NULL;
    }
    for (y = 0; y < d->h; y++) {
        const uint8_t *src = d->guest_shadow + (size_t)y * d->pitch;
        for (x = 0; x < d->w; x++) {
            uint32_t value;
            memcpy(&value, src + (size_t)x * 4, sizeof value);
            seed[(size_t)y * d->w + x] = (value >> 8) | (value << 24);
        }
    }
    return seed;
}

static void depth_record_use(Depth *d, const Surf *surf)
{
    unsigned x = surf->aa_sx > 1, y = surf->aa_sy > 1;
    if (d->logical_w[x] < surf->w) d->logical_w[x] = surf->w;
    if (d->logical_h[y] < surf->h) d->logical_h[y] = surf->h;
}

static int depth_size_for(const Depth *d, float scale, uint32_t *width, uint32_t *height)
{
    uint32_t w = 0, h = 0;
    unsigned x, y;
    for (x = 0; x < 2; ++x)
        for (y = 0; y < 2; ++y) {
            uint32_t pw, ph;
            if (!d->logical_w[x] || !d->logical_h[y])
                continue;
            if (!gpu_scale_surface_size_for(scale, d->logical_w[x], d->logical_h[y],
                                            x + 1, y + 1, &pw, &ph))
                return 0;
            if (w < pw) w = pw;
            if (h < ph) h = ph;
        }
    if (!w || !h)
        return 0;
    *width = w;
    *height = h;
    return 1;
}

static int create_depth_resource(Depth *d, int existing)
{
    uint32_t *seed = NULL;
    int seeded = 0;
    uint32_t flags = VKR_IMG_DEPTH | (depth_srv_capable() ? VKR_IMG_SAMPLED : 0);
    const char *what = "creating depth texture";

    /* D3D11 made it R24G8_TYPELESS when it needs a shader view; a Vulkan D24S8 image has
     * the sampled depth/stencil views itself (vk_core falls back to D32S8 where needed). */
    if (depth_views_enabled() && !gpu_scale_requested() &&
        d->format == 2 && d->surface_type == 1) {
        if (capture_depth_guest(d) && !existing)
            seed = depth_seed(d);
        if (!d->guest_shadow || (!existing && !seed))
            d->guest_conflict = 1;
    }
    d->tex = scale_test_failure("depth-texture") ? NULL :
             vkr_image_create(d->w, d->h, 1, 1, VK_FORMAT_D24_UNORM_S8_UINT, flags, 1);
    if (!d->tex)
        goto failed;
    if (seed) {
        /* The seed is D24S8 words (depth low 24 bits, stencil high 8), the D3D initial data. */
        vkr_image_upload_depth(d->tex, 0, 0, d->w, d->h, seed, d->w * 4);
        d->initialized = 3;
        seeded = 1;
        free(seed);
        seed = NULL;
    }
    what = "creating depth-stencil view";
    d->dsv = scale_test_failure("depth-view") ? VK_NULL_HANDLE : d->tex->target;
    if (!d->dsv)
        goto failed;
    if (depth_srv_capable()) {
        /* R24_UNORM_X8_TYPELESS view: the depth aspect */
        what = "creating depth shader-resource view";
        d->srv = scale_test_failure("depth-srv") ? VK_NULL_HANDLE : d->tex->depth_view;
        if (!d->srv)
            goto failed;
    }
#ifdef BRUTEFORCE_D3D11_TESTING
    if (seeded && scale_test_failure("depth-seed-race"))
        *(uint32_t *)GUEST(d->va) ^= 1u;
#endif
    if (seeded && probe_depth_guest(d) != 0) {
        what = "depth seed changed in guest memory";
        goto failed;
    }
    if (seeded)
        s_st.depth_seeds++;
    if (!create_depth_msaa(d)) {
        what = "creating multisampled depth";
        goto failed;
    }
    return 1;

failed:
    free(seed);
    fprintf(stderr, "[GPU-D3D11] depth surface creation failed (%s)\n", what);
    release_depth(d);
    memset(d, 0, sizeof *d);
    return 0;
}

static void depth_reject(const char *reason, uint32_t va, uint32_t other)
{
    static unsigned reports;
    s_st.depth_rejected++;
    if (reports < 32) {
        ++reports;
        fprintf(stderr, "[GPU-D3D11] depth ownership rejected: %s (%08X, %08X)%s\n",
                reason, va, other, reports == 32 ? " (further reports suppressed)" : "");
    }
}

static void retire_depth(Depth *d)
{
    if (s_cur_depth == d) {
        if (s_cur)
            bind_targets(s_cur, NULL);
        else
            s_cur_depth = NULL;
    }
    release_depth(d);
    memset(d, 0, sizeof *d);
}

static int depth_reseed(Depth *d)
{
    Depth replacement;
    int bound = s_cur && s_cur_depth == d;
    memset(&replacement, 0, sizeof replacement);
    replacement.va = d->va;
    replacement.w = d->w;
    replacement.h = d->h;
    replacement.pitch = d->pitch;
    replacement.format = d->format;
    replacement.surface_type = d->surface_type;
    replacement.scale_epoch = d->scale_epoch;
    replacement.recreated = 1;
    replacement.revision = d->revision + 1;
    replacement.identity = d->identity;
    memcpy(replacement.logical_w, d->logical_w, sizeof replacement.logical_w);
    memcpy(replacement.logical_h, d->logical_h, sizeof replacement.logical_h);
    if (!create_depth_resource(&replacement, 0))
        return 0;
    if (replacement.initialized != 3 || replacement.guest_conflict) {
        release_depth(&replacement);
        return 0;
    }
    release_depth(d);
    *d = replacement;
    if (bound)
        bind_targets(s_cur, d);
    return 1;
}

static int sync_depth_guest(Depth *d)
{
    int change;
    if (!depth_views_enabled() || gpu_scale_requested() ||
        d->format != 2 || d->surface_type != 1)
        return 1;
    change = probe_depth_guest(d);
    if (change == 2 || (!d->gpu_dirty && change >= 0 &&
                        (change != 0 || d->guest_conflict))) {
        if (depth_reseed(d))
            return 1;
    } else if (change == 0 && !d->guest_conflict) {
        return 1;
    }
    d->guest_conflict = 1;
    depth_reject(change < 0 ? "guest depth range unreadable or unverifiable" :
                 "guest bytes or identity conflict with GPU depth", d->va, 0);
    return 0;
}

/* A full depth+stencil clear can discard the old GPU planes, but only after
 * establishing a fresh, checked baseline for subsequent guest-write checks. */
static int rebaseline_depth(Depth *d)
{
    Depth snapshot = *d;
    snapshot.guest_shadow = NULL;
    snapshot.guest_shadow_bytes = 0;
    if (!capture_depth_guest(&snapshot))
        goto failed;
#ifdef BRUTEFORCE_D3D11_TESTING
    if (scale_test_failure("depth-baseline-race"))
        *(uint32_t *)GUEST(snapshot.va) ^= 1u;
#endif
    if (probe_depth_guest(&snapshot) != 0)
        goto failed;
    free(d->guest_shadow);
    d->guest_shadow = snapshot.guest_shadow;
    d->guest_shadow_bytes = snapshot.guest_shadow_bytes;
    d->identity = snapshot.identity;
    d->guest_conflict = 0;
    return 1;

failed:
    free(snapshot.guest_shadow);
    depth_reject("cannot establish guest baseline for full clear", d->va, 0);
    return 0;
}

static int physical_range(uint64_t start, uint64_t span, uint64_t *physical);

static int guest_ranges_overlap(uint32_t a, uint64_t aspan, uint32_t b, uint64_t bspan)
{
    uint64_t ap = 0, bp = 0;
    int av, bv;
    if (!aspan || !bspan || (uint64_t)a + aspan > 0x100000000ull ||
        (uint64_t)b + bspan > 0x100000000ull)
        return 1;
    av = physical_range(a, aspan, &ap);
    bv = physical_range(b, bspan, &bp);
    /* A failed physical_range is unknown, not a hit. Treating it as overlap
     * made every texture collide with an unmapped or overflowed surface. */
    return ((uint64_t)a < (uint64_t)b + bspan && (uint64_t)b < (uint64_t)a + aspan) ||
           (av > 0 && bv > 0 && ap < bp + bspan && bp < ap + aspan);
}

static int depth_known_stale(const Depth *d)
{
    uint32_t remaining;
    uint64_t allocation, layout;
    if (!d->identity.layout)
        return 0;
    layout = xbox_MemoryLayoutGeneration();
    allocation = guest_allocation_identity(d->va, &remaining);
    return (layout && layout != d->identity.layout) ||
           (d->identity.allocation && allocation && allocation != d->identity.allocation);
}

static int tracked_allocation_lost(uint32_t va, const GuestSpanIdentity *identity)
{
    uint32_t remaining;
    return identity->allocation && identity->layout == xbox_MemoryLayoutGeneration() &&
           !guest_allocation_identity(va, &remaining);
}

static uint64_t depth_owner_span(const Depth *d)
{
    uint32_t height = d->logical_h[0] > d->logical_h[1]
                    ? d->logical_h[0] : d->logical_h[1];
    return (uint64_t)d->pitch * height;
}

static int depth_owners_compatible(uint32_t va, uint64_t span, Depth *same,
                                   const Surf *target)
{
    int i;
    for (i = 0; i < s_ndepth; ++i) {
        Depth *other = &s_depth[i];
        if (!other->tex || other == same)
            continue;
        if (depth_known_stale(other)) {
            retire_depth(other);
            continue;
        }
        if (!guest_ranges_overlap(va, span, other->va, depth_owner_span(other)))
            continue;
        if (other->gpu_dirty || other->guest_conflict ||
            tracked_allocation_lost(other->va, &other->identity)) {
            depth_reject("overlapping GPU depth owners", va, other->va);
            return 0;
        }
        retire_depth(other);
    }
    for (i = 0; i < s_nsurf; ++i) {
        Surf *other = &s_surf[i];
        size_t other_span;
        int current;
        if (!other->tex)
            continue;
        current = surf_identity_current(other);
        if (!current && !tracked_allocation_lost(other->va, &other->identity))
            continue;
        if (!surface_guest_span(other, &other_span) ||
            guest_ranges_overlap(va, span, other->va, other_span)) {
            if (!current || other == target || other->gpu_dirty || other->alias_uncertain) {
                depth_reject("overlapping color and depth owners", va, other->va);
                return 0;
            }
            if (s_cur == other) {
                rs_targets(NULL, VK_NULL_HANDLE, NULL, VK_NULL_HANDLE);
                s_cur = NULL;
                s_cur_depth = NULL;
            }
            if (s_last_presented == other)
                s_last_presented = NULL;
            release_surf(other);
            release_surf_guest(other);
        }
    }
    return 1;
}

static int color_depth_compatible(const Nv2aSurface *in)
{
    uint32_t bpp = in->bytes_per_pixel ? in->bytes_per_pixel : 4;
    uint32_t width = in->pitch && in->pitch / bpp >= in->width
                   ? in->pitch / bpp : in->width;
    uint32_t height = in->height;
    uint64_t row, span;
    int i;
    for (i = 0; i < s_nsurf; ++i) {
        Surf *existing = &s_surf[i];
        if (existing->tex && existing->va == in->color_va && surf_identity_current(existing)) {
            if (width < existing->w) width = existing->w;
            if (height < existing->h) height = existing->h;
            break;
        }
    }
    row = (uint64_t)width * bpp;
    span = height && in->pitch
         ? (uint64_t)(height - 1) * in->pitch +
           (row < in->pitch ? row : in->pitch) : 0;
    for (i = 0; i < s_ndepth; ++i) {
        Depth *other = &s_depth[i];
        if (!other->tex)
            continue;
        if (depth_known_stale(other)) {
            retire_depth(other);
            continue;
        }
        if (!guest_ranges_overlap(in->color_va, span, other->va, depth_owner_span(other)))
            continue;
        if (other->gpu_dirty || other->guest_conflict ||
            tracked_allocation_lost(other->va, &other->identity)) {
            depth_reject("color overlaps GPU depth owner", in->color_va, other->va);
            return 0;
        }
        retire_depth(other);
    }
    return 1;
}

static Depth *get_depth(uint32_t va, const Surf *surf)
{
    uint32_t w = surf->pw, h = surf->ph;
    uint32_t pitch = nv2a_backend_reg(0x020C) >> 16;
    uint32_t surface_format = nv2a_backend_reg(0x0208);
    uint32_t format = (surface_format >> 4) & 0xF;
    uint32_t surface_type = (surface_format >> 8) & 0xF;
    Depth *d = NULL, *empty = NULL, replacement;
    uint32_t guest_height = surf->h;
    int existing, same_layout, unsafe_recreation, i;

    if (!va)
        return NULL;
    for (i = 0; i < s_ndepth; i++) {
        if (s_depth[i].tex && s_depth[i].va == va) { d = &s_depth[i]; break; }
        if (!s_depth[i].tex && !empty) empty = &s_depth[i];
    }
    if (d && depth_views_enabled() && depth_known_stale(d)) {
        retire_depth(d);
        empty = d;
        d = NULL;
    }
    existing = d != NULL;
    same_layout = d && (!depth_views_enabled() ||
                        (d->pitch == pitch && d->format == format &&
                         d->surface_type == surface_type));
    if (d) {
        if (guest_height < d->logical_h[0]) guest_height = d->logical_h[0];
        if (guest_height < d->logical_h[1]) guest_height = d->logical_h[1];
    }
    if (depth_views_enabled() &&
        !depth_owners_compatible(va, (uint64_t)pitch * guest_height, d, surf))
        return NULL;
    if (d && d->scale_epoch == gpu_scale_epoch() && d->w >= w && d->h >= h && same_layout &&
        d->msaa_count == msaa_depth_samples()) {
        depth_record_use(d, surf);
        d->used_pitch = pitch; d->used_w = surf->w; d->used_h = surf->h;
        return d;
    }
    if (!d && !empty && s_ndepth == MAX_SURF) {
        fprintf(stderr, "[GPU-D3D11] depth surface limit reached for %08X\n", va);
        return NULL;
    }
    memset(&replacement, 0, sizeof replacement);
    if (same_layout) {
        memcpy(replacement.logical_w, d->logical_w, sizeof replacement.logical_w);
        memcpy(replacement.logical_h, d->logical_h, sizeof replacement.logical_h);
        if (d->scale_epoch == gpu_scale_epoch()) {
            if (w < d->w) w = d->w;
            if (h < d->h) h = d->h;
        }
    }
    replacement.va = va; replacement.w = w; replacement.h = h; replacement.pitch = pitch;
    replacement.format = format; replacement.surface_type = surface_type;
    replacement.recreated = existing;
    replacement.scale_epoch = gpu_scale_epoch();
    unsafe_recreation = depth_views_enabled() && d && (d->gpu_dirty || d->guest_conflict);
    if (unsafe_recreation &&
        (gpu_scale_requested() || format != 2 || surface_type != 1)) {
        depth_reject("dirty depth transition to unsupported layout", va, va);
        return NULL;
    }
    if (d) {
        replacement.revision = d->revision + 1;
        replacement.identity = d->identity;
    }
    depth_record_use(&replacement, surf);
    if (!create_depth_resource(&replacement, depth_views_enabled() ? unsafe_recreation : existing)) {
        if (d)
            fprintf(stderr, "[GPU-D3D11] retaining prior depth resources for %08X\n", va);
        return NULL;
    }
    if (unsafe_recreation) {
        replacement.gpu_dirty = 1;
        replacement.guest_conflict = 1;
    }
    if (d) {
        if (s_cur_depth == d) {
            if (s_cur)
                bind_targets(s_cur, NULL);
            else
                s_cur_depth = NULL;
        }
        release_depth(d);
    } else {
        d = empty ? empty : &s_depth[s_ndepth++];
    }
    *d = replacement;
    d->used_pitch = pitch; d->used_w = surf->w; d->used_h = surf->h;
    return d;
}

/* The RAM mirrors, contiguous window and tiled aperture may name the same
 * bytes. A span crossing one of their backing boundaries is indeterminate. */
static int physical_range(uint64_t start, uint64_t span, uint64_t *physical)
{
    uint64_t mapped = xbox_GetMappedSize(), end = start + span;
    uint64_t tiled_size = mapped < 0x0D000000u ? mapped : 0x0D000000u;
    uint64_t relative;

    if (!mapped || end > 0x100000000ull)
        return -1;
    if (start >= XBOX_CONTIG_BASE && start < (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE) {
        relative = start - XBOX_CONTIG_BASE;
        if (span > XBOX_CONTIG_SIZE - relative || relative + span > mapped)
            return -1;
    } else if (start >= XBOX_TILED_BASE && start < (uint64_t)XBOX_TILED_BASE + tiled_size) {
        relative = start - XBOX_TILED_BASE;
        if (span > tiled_size - relative)
            return -1;
    } else if (start < mapped * (1ull + XBOX_NUM_MIRRORS) && start < XBOX_CONTIG_BASE) {
        relative = start % mapped;
        if (span > mapped - relative)
            return -1;
    } else {
        if ((start < XBOX_CONTIG_BASE && end > XBOX_CONTIG_BASE) ||
            (start < XBOX_TILED_BASE && end > XBOX_TILED_BASE))
            return -1;
        return 0;
    }
    *physical = relative;
    return 1;
}

static Depth *overlapping_depth(const Nv2aTexture *t, int cube, int *ambiguous)
{
    GpuTextureLayout layout;
    uint64_t start = t->offset, end = start;
    uint64_t physical_start = 0;
    Depth *match = NULL;
    int i, physical_valid = 0;
    int valid = gpu_texture_layout(t, cube ? 6 : 1, s_tex_mips, &layout);

    *ambiguous = !valid;
    if (valid) {
        end += layout.span;
        physical_valid = physical_range(start, layout.span, &physical_start);
        if (physical_valid < 0)
            *ambiguous = 1;
    }
    for (i = 0; i < s_ndepth; i++) {
        Depth *d = &s_depth[i];
        uint32_t guest_height = d->logical_h[0] > d->logical_h[1]
                              ? d->logical_h[0] : d->logical_h[1];
        uint64_t depth_span = (uint64_t)d->pitch * guest_height;
        uint64_t depth_end = (uint64_t)d->va + depth_span, depth_physical = 0;
        int depth_physical_valid, overlaps;
        if (!d->tex)
            continue;
        if (depth_views_enabled() && depth_known_stale(d)) {
            retire_depth(d);
            continue;
        }
        depth_physical_valid = physical_range(d->va, depth_span, &depth_physical);
        overlaps = !valid || !depth_span || physical_valid < 0 || depth_physical_valid < 0 ||
                   (start < depth_end && d->va < end) ||
                   (physical_valid > 0 && depth_physical_valid > 0 &&
                    physical_start < depth_physical + depth_span &&
                    depth_physical < physical_start + layout.span);
        if (overlaps) {
            if (!depth_span || physical_valid < 0 || depth_physical_valid < 0)
                *ambiguous = 1;
            if (match)
                *ambiguous = 1;
            else
                match = d;
        }
    }
    return match;
}

#ifdef BRUTEFORCE_D3D11_TESTING
int bruteforce_d3d11_test_depth_overlap(const Nv2aTexture *texture, int cube, int *ambiguous)
{
    return overlapping_depth(texture, cube, ambiguous) != NULL;
}
#endif

static int depth_guest_size_matches(const Depth *d, const Nv2aTexture *t)
{
    unsigned x, y;
    if (t->width == d->w && t->height == d->h)
        return 1;
    /* d->w/h are the physical (scaled) size. A guest-sized depth texture
     * still samples correctly with 0-1 UVs from the higher-resolution SRV. */
    for (x = 0; x < 2; ++x)
        for (y = 0; y < 2; ++y)
            if (d->logical_w[x] == t->width && d->logical_h[y] == t->height)
                return 1;
    return 0;
}

/* A smaller surface drawn last into a bigger depth buffer at the same address (the buffer is kept, the
 * draw uses its top-left corner): Halo 2's second light of a room draws a 192..320 square shadow map
 * where the first light's 512 one lives, and samples it with its own size and pitch. */
