static int depth_texture_is_last_use(const Depth *d, const Nv2aTexture *t)
{
    return d->used_pitch && t->pitch == d->used_pitch &&
           t->width == d->used_w && t->height == d->used_h;
}

static Depth *check_depth_texture(const Nv2aTexture *t, int cube, unsigned levels,
                                  unsigned initialized)
{
    static int warned;
    Depth *d = NULL, *overlap;
    int ambiguous;
    int i;

    for (i = 0; i < s_ndepth; i++)
        if (s_depth[i].tex && s_depth[i].va == t->offset) { d = &s_depth[i]; break; }
    overlap = overlapping_depth(t, cube, &ambiguous);
    if (!d || !d->srv || cube || levels > 1 || ambiguous || overlap != d ||
        d->format != 2 || d->surface_type != 1 ||
        !((depth_guest_size_matches(d, t) && t->pitch == d->pitch) ||
          depth_texture_is_last_use(d, t)) ||
        t->pitch < t->width * 4) {
        s_st.depth_rejected++;
        if (!warned++) {
            fprintf(stderr, "[GPU-D3D11] depth texture alias rejected: va %08X %ux%u"
                            " pitch %u levels %u cube %d; surface %s %ux%u pitch %u"
                            " format %u type %u; ambiguous overlap %d, scaled %d\n",
                    t->offset, t->width, t->height, t->pitch, levels, cube,
                    d ? "tracked" : "missing", d ? d->w : 0, d ? d->h : 0,
                    d ? d->pitch : 0, d ? d->format : 0, d ? d->surface_type : 0,
                    ambiguous, gpu_scale_requested());
        }
        return NULL;
    }
    if (!sync_depth_guest(d))
        return NULL;
    if ((d->initialized & initialized) != initialized) {
        static int warned_uninitialized;
        s_st.depth_rejected++;
        if (!warned_uninitialized++)
            fprintf(stderr, "[GPU-D3D11] depth texture alias rejected: surface %08X"
                            " has not been initialized from guest memory or a GPU depth clear"
                            " (required planes %u, initialized %u; %ux%u pitch %u,"
                            " type %u, recreated %u)\n",
                    d->va, initialized, d->initialized, d->w, d->h, d->pitch,
                    d->surface_type, d->recreated);
        return NULL;
    }
    return d;
}

static void depth_resolve_raw(Depth *d)
{
    if (!d || !d->msaa_dirty || !d->msaa_tex || !d->tex || !s_dev)
        return;
    rs_targets(NULL, VK_NULL_HANDLE, NULL, VK_NULL_HANDLE);
    /* D3D resolved through an R24_UNORM_X8 view when depth SRVs were on (D24S8 otherwise); Vulkan
     * resolves the image itself. VK-TODO: vkr_image_resolve resolves colour aspects only; an MSAA
     * depth resolve needs vkCmdResolveImage with depth (or a resolve attachment). MSAA is 1 sample
     * in the Vulkan build for now, so msaa_tex stays NULL and this does not run. */
    vkr_image_resolve(d->tex, d->msaa_tex);
    d->msaa_dirty = 0;
}

static VkImageView depth_view(Depth *d)
{
    s_st.depth_samples++;
    if (d->msaa_dirty) {
        s_st.msaa_resolve_samples++;
#ifdef RECOMP_DEBUG_TOOLS
        debug_note("msaa_resolve", d == s_cur_depth ? "depth_bound" : "depth_unbound",
                   d->va, d->w, d->h, 0, d->msaa_count);
#endif
        depth_resolve_raw(d);
        restore_targets();
    }
    if (d != s_cur_depth) {
        vkr_image_sampled(d->tex);      /* out of its attachment layout (vk_core.c dlay) */
        return d->srv;
    }
    if (!d->snapshot) {
        /* the same depth image (its format, after vk_core's D24S8 fallback), sampled only */
        d->snapshot = vkr_image_create(d->tex->w, d->tex->h, 1, 1, d->tex->format,
                                       VKR_IMG_SAMPLED, d->tex->samples);
        if (!d->snapshot)
            goto failed;
        d->snapshot_srv = d->snapshot->depth_view;      /* D3D: R24_UNORM_X8_TYPELESS view */
        if (!d->snapshot_srv)
            goto failed;
    }
    rs_targets(NULL, VK_NULL_HANDLE, NULL, VK_NULL_HANDLE);
    vkr_image_copy(d->snapshot, 0, 0, 0, 0, d->tex, 0, 0, 0, 0, d->tex->w, d->tex->h);
    restore_targets();
    s_st.depth_snapshots++;
    return d->snapshot_srv;

failed:
    fprintf(stderr, "[GPU-VK] depth snapshot creation failed\n");
    if (d->snapshot) vkr_image_release(d->snapshot);
    d->snapshot = NULL;
    d->snapshot_srv = VK_NULL_HANDLE;
    d->snapshot_stencil_srv = VK_NULL_HANDLE;
    return VK_NULL_HANDLE;
}

static VkImageView get_depth_texture(const Nv2aTexture *t, int cube,
                                                    unsigned levels)
{
    Depth *d = check_depth_texture(t, cube, levels, 1);
    return d ? depth_view(d) : NULL;
}

static int required_depth_alias(const Nv2aTexture *t, int cube)
{
    int ambiguous;
    return (s_depth_texture && t->color == 0x2E) ||
           (depth_views_enabled() && overlapping_depth(t, cube, &ambiguous));
}

static const char s_depth_packed_hlsl[] =
    "Texture2D<float> depth_tex : register(t0);\n"
    "Texture2D<uint2> stencil_tex : register(t1);\n"
    "[[vk::image_format(\"rgba8\")]] RWTexture2D<float4> packed_tex : register(u0);\n"
    "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
    "  uint w, h; packed_tex.GetDimensions(w, h);\n"
    "  if (id.x >= w || id.y >= h) return;\n"
    "  int3 p = int3(id.xy, 0);\n"
    "  uint z = (uint)round(saturate(depth_tex.Load(p)) * 16777215.0f);\n"
"#ifdef RZ\n"   /* reversed depth (VKR_RZ): the word is 0.0009765625 over the texel */
"  z = (uint)min(round(0.0009765625 / max(depth_tex.Load(p), 1e-30)), 16777215.0f);\n"
"#endif\n"
    "  uint s = stencil_tex.Load(p).r;\n"    /* Vulkan stencil view: .r (D3D's X24_G8 view: .g) */
    "  packed_tex[id.xy] = float4((z >> 16) & 255u, (z >> 8) & 255u,"
    " z & 255u, s) / 255.0f;\n"
    "}\n";

/* Layout 1: the guest's Z24S8 word ((z << 8) | s, little-endian) sampled as
 * an A8R8G8B8 colour texture, which the back end views as B8G8R8A8: r = z
 * bits 8-15, g = z bits 0-7, b = stencil, a = z bits 16-23. Halo 2's patchy
 * fog reads the depth buffer this way. */
static const char s_depth_argb_hlsl[] =
    "Texture2D<float> depth_tex : register(t0);\n"
    "Texture2D<uint2> stencil_tex : register(t1);\n"
    "[[vk::image_format(\"rgba8\")]] RWTexture2D<float4> packed_tex : register(u0);\n"
    "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
    "  uint w, h; packed_tex.GetDimensions(w, h);\n"
    "  if (id.x >= w || id.y >= h) return;\n"
    "  int3 p = int3(id.xy, 0);\n"
    "  uint z = (uint)round(saturate(depth_tex.Load(p)) * 16777215.0f);\n"
"#ifdef RZ\n"   /* reversed depth (VKR_RZ): the word is 0.0009765625 over the texel */
"  z = (uint)min(round(0.0009765625 / max(depth_tex.Load(p), 1e-30)), 16777215.0f);\n"
"#endif\n"
    "  uint s = stencil_tex.Load(p).r;\n"    /* Vulkan stencil view: .r (D3D's X24_G8 view: .g) */
    "  packed_tex[id.xy] = float4((z >> 8) & 255u, z & 255u, s,"
    " (z >> 16) & 255u) / 255.0f;\n"
    "}\n";

/* Layout 2: layout 1 with the stencil byte a colour write stored there (note_stencil_byte). */
static const char s_depth_argb_byte_hlsl[] =
    "Texture2D<float> depth_tex : register(t0);\n"
    "Texture2D<float4> byte_tex : register(t1);\n"
    "[[vk::image_format(\"rgba8\")]] RWTexture2D<float4> packed_tex : register(u0);\n"
    "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
    "  uint w, h; packed_tex.GetDimensions(w, h);\n"
    "  if (id.x >= w || id.y >= h) return;\n"
    "  int3 p = int3(id.xy, 0);\n"
    "  uint z = (uint)round(saturate(depth_tex.Load(p)) * 16777215.0f);\n"
"#ifdef RZ\n"   /* reversed depth (VKR_RZ): the word is 0.0009765625 over the texel */
"  z = (uint)min(round(0.0009765625 / max(depth_tex.Load(p), 1e-30)), 16777215.0f);\n"
"#endif\n"
    "  uint bw, bh; byte_tex.GetDimensions(bw, bh);\n"
    "  uint s = (uint)round(byte_tex.Load(int3(id.x * bw / w, id.y * bh / h, 0)).b * 255.0f);\n"
    "  packed_tex[id.xy] = float4((z >> 8) & 255u, z & 255u, s,"
    " (z >> 16) & 255u) / 255.0f;\n"
    "}\n";

static VkrShader *s_depth_packed_cs, *s_depth_argb_cs, *s_depth_argb_byte_cs;
static int s_depth_packed_failed, s_depth_argb_failed, s_depth_argb_byte_failed;

static VkrShader *packed_depth_cs(int layout)
{
    VkdShaderBlob *code = NULL;
    VkrShader **cs = layout == 2 ? &s_depth_argb_byte_cs : layout ? &s_depth_argb_cs : &s_depth_packed_cs;
    int *failed = layout == 2 ? &s_depth_argb_byte_failed : layout ? &s_depth_argb_failed : &s_depth_packed_failed;
    const char *src = layout == 2 ? s_depth_argb_byte_hlsl : layout ? s_depth_argb_hlsl : s_depth_packed_hlsl;
    size_t n = layout == 2 ? sizeof s_depth_argb_byte_hlsl - 1 : layout ? sizeof s_depth_argb_hlsl - 1 : sizeof s_depth_packed_hlsl - 1;

    static char rz_src[2048];
    if (*cs || *failed)
        return *cs;
    if (vkr_rz() && n + 16 < sizeof rz_src) {   /* reversed depth: the #ifdef RZ line */
        n = (size_t)snprintf(rz_src, sizeof rz_src, "#define RZ 1\n%s", src);
        src = rz_src;
    }
    if (!compile(src, n, layout == 2 ? "depth_argb_byte" : layout ? "depth_argb" : "depth_packed", "main", "cs_5_0", &code)) {
        *failed = 1;
        return NULL;
    }
    *cs = shader_from_blob(code, BLOB_SIZE(code));
    free(code);
    if (!*cs) {
        fprintf(stderr, "[GPU-VK] packed depth shader creation failed\n");
        *failed = 1;
        *cs = NULL;
    }
    return *cs;
}

static int prepare_packed_depth(Depth *d, int layout)
{
    if (!packed_depth_cs(layout))
        return 0;
    if (d->packed)
        return d->packed_srv && d->packed_uav;
    /* sampled by the draw, written by the compute shader (u0) */
    d->packed = vkr_image_create(d->w, d->h, 1, 1, VK_FORMAT_R8G8B8A8_UNORM,
                                 VKR_IMG_SAMPLED | VKR_IMG_STORAGE, 1);
    if (d->packed) {
        d->packed_srv = d->packed->view;
        d->packed_uav = d->packed->view;    /* the image has storage usage: the same view serves */
    }
    if (!d->packed || !d->packed_srv || !d->packed_uav) {
        fprintf(stderr, "[GPU-VK] packed depth texture creation failed\n");
        if (d->packed) vkr_image_release(d->packed);
        d->packed_uav = VK_NULL_HANDLE; d->packed_srv = VK_NULL_HANDLE; d->packed = NULL;
        return 0;
    }
    return 1;
}

/* The colour surface that holds depth surface d's stencil byte (note_stencil_byte), while nothing wrote it since. */
static Surf *stencil_byte_surf(const Depth *d)
{
    int i;
    if (!d->sbyte_serial || d->sbyte_gen != s_gen)
        return NULL;
    for (i = 0; i < s_nsurf; i++)
        if (&s_surf[i] != s_cur && s_surf[i].tex && s_surf[i].srv && s_surf[i].va == d->va &&
            s_surf[i].wserial == d->sbyte_serial)
            return &s_surf[i];
    return NULL;
}

static VkImageView get_packed_depth_texture(const Nv2aTexture *t, int cube,
                                                           unsigned levels, int layout)
{
    Depth *d = check_depth_texture(t, cube, levels, layout ? 1 : 3);
    Surf *byte_surf = NULL;
    VkImageView views[2];
    VkImageView *stencil;
    VkImageView uav[8] = { VK_NULL_HANDLE };
    VkrDraw res;
    VkrImage *source;
    unsigned i;

    if (d && layout == 1 && (byte_surf = stencil_byte_surf(d)) != NULL)
        layout = 2;
    if (!d || !prepare_packed_depth(d, layout))
        return NULL;
    s_st.stencil_samples++;
    if (d->packed_valid && d->packed_revision == d->revision && d->packed_layout == layout)
        return d->packed_srv;
    views[0] = depth_view(d);
    if (!views[0])
        return NULL;
    source = d == s_cur_depth ? d->snapshot : d->tex;
    stencil = d == s_cur_depth ? &d->snapshot_stencil_srv : &d->stencil_srv;
    if (!*stencil) {
        /* D3D: an X24_TYPELESS_G8_UINT view; vk_core makes the stencil-aspect view with the image */
        *stencil = source ? source->stencil_view : VK_NULL_HANDLE;
        if (!*stencil) {
            fprintf(stderr, "[GPU-VK] stencil view creation failed\n");
            return VK_NULL_HANDLE;
        }
    }
    views[1] = *stencil;
    if (byte_surf) {
        if (byte_surf->msaa_dirty)
            surf_resolve(byte_surf);
        views[1] = byte_surf->srv;
    }
    for (i = 0; i < 4; i++)
        rs_srv(VKD_STAGE_PS, i, VK_NULL_HANDLE);
    s_fragment.srv_valid = 0;
    memset(&res, 0, sizeof res);
    res.srv[VKD_STAGE_CS][0] = views[0];
    res.srv[VKD_STAGE_CS][1] = views[1];
    uav[0] = d->packed_uav;
    if (!vkr_dispatch(packed_depth_cs(layout), &res, uav, NULL, (d->w + 7) / 8, (d->h + 7) / 8, 1))
        return VK_NULL_HANDLE;
    d->packed->busy = d->packed->written = vkr_serial();  /* vkr_dispatch does not track storage writes */
    d->packed_revision = d->revision;
    d->packed_layout = layout;
    d->packed_valid = 1;
    s_st.stencil_conversions++;
    return d->packed_srv;
}

static void reject_depth_mode(uint32_t mode, int cube, int base)
{
    static uint32_t warned_base, warned_extended;
    static int warned_cube;
    uint32_t *warned = base ? &warned_base : &warned_extended;
    s_st.depth_rejected++;
    if (cube) {
        if (!warned_cube++)
            fprintf(stderr, "[GPU-D3D11] depth cube textures are unsupported\n");
    } else if (!(*warned & (1u << mode))) {
        *warned |= 1u << mode;
        fprintf(stderr, "[GPU-D3D11] depth texture stage mode %u is unsupported on %s draws\n",
                mode, base ? "base" : "extended");
    }
}

static int shadow_alias_lit(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RECOMP_SHADOW_ALIAS"); on = e && strcmp(e, "lit") == 0; }
    return on;
}

#ifdef H2_BUGCAPTURE
/* The player bug capture (bugcapture.c, Delete): it arms the render log for two frames and has the
 * picture dump write JPEGs into its own folder instead of data\rtdump BMPs. */
static uint32_t s_rtlog_arm;
static int s_rtlog_from_trigger;        /* the render log was started by data\rtlog.trigger: 8 frames */
static char s_rtdump_dir[MAX_PATH];
void halo2_rtlog_arm(const char *dump_dir)
{
    snprintf(s_rtdump_dir, sizeof s_rtdump_dir, "%s", dump_dir ? dump_dir : "");
    if (dump_dir)                                   /* NULL: only back to data\rtdump for later triggers */
        s_rtlog_arm = s_gen + 1;
}

/* While the capture records what goes on screen (halo2_capstats(1)), every frame gets a [CAPF] line --
 * draws, indices, and the texture stages by what they sampled: a hi-res replacement, the game's own texture
 * although the pack has one, a replacement still loading, the game's own for alpha kill -- and every texture
 * the pack has a [CAPTEX] line when what its stages sample changes. For a part of the picture that flickers
 * between two looks (a fogged building, issue #13) and frames where draws go missing. */
static int s_capstats;
static unsigned s_capz_lines;           /* [CAPZ] lines this capture: the visibility counts (the sun's glare) */
static uint64_t s_fp_list, s_fp_col, s_fp_tex, s_fp_vk, s_fp_vk2;  /* per-frame fingerprints ([CAPF] fp ...) */
static uint64_t fp_mix(uint64_t h, const void *p, size_t n)
{
    const unsigned char *c = (const unsigned char *)p;
    while (n--) { h ^= *c++; h *= 0x100000001B3ull; }
    return h;
}
static struct { unsigned draws, stages, hires, orig, pending, akill, uploads, zok, zstale, nconst;
                uint32_t bcol[4]; uint64_t idx; } s_cf;
#define CAPTEX_N 4096u
static uint64_t s_captex_key[CAPTEX_N];
static uint8_t s_captex_state[CAPTEX_N];
static unsigned s_captex_lines;

void halo2_capstats(int on)
{
    s_capstats = on;
    memset(&s_cf, 0, sizeof s_cf);
    memset(s_captex_key, 0, sizeof s_captex_key);
    s_captex_lines = 0;
    s_capz_lines = 0;
    fprintf(stderr, "[CAPF] %s at g%u\n", on ? "start" : "stop", s_gen);
}

static void capstats_draw(unsigned nidx)
{
    s_cf.draws++;
    s_cf.idx += nidx;
}

static void capstats_frame(void)
{
    if (!s_capstats)
        return;
    fprintf(stderr, "[CAPF] g%u fp list %08X col %08X tex %08X vk %08X vkc %08X\n", s_gen, (unsigned)(s_fp_list >> 32),
            (unsigned)(s_fp_col >> 32), (unsigned)(s_fp_tex >> 32), (unsigned)(s_fp_vk >> 32), (unsigned)(s_fp_vk2 >> 32));
    s_fp_list = s_fp_col = s_fp_tex = s_fp_vk = s_fp_vk2 = 0xCBF29CE484222325ull;
    fprintf(stderr, "[CAPF] g%u draws %u idx %llu stages %u hires %u orig %u pending %u akill %u uploads %u"
                    " zcolour %u/%u stale constblend %u %08X %08X %08X %08X\n",
            s_gen, s_cf.draws, (unsigned long long)s_cf.idx, s_cf.stages, s_cf.hires, s_cf.orig, s_cf.pending,
            s_cf.akill, s_cf.uploads, s_cf.zok, s_cf.zstale, s_cf.nconst, s_cf.bcol[0], s_cf.bcol[1], s_cf.bcol[2],
            s_cf.bcol[3]);
    memset(&s_cf, 0, sizeof s_cf);
}
#endif

static int rtlog_now(void)
{
    static long start = -1;
    static const char *trig = (const char *)-1;
    static uint32_t polled;
    if (start < 0) {
        const char *e = getenv("RECOMP_RTLOG_GEN");
        start = e && *e ? atol(e) : 0;
    }
#ifdef H2_BUGCAPTURE
    if (s_rtlog_arm) {
        start = (long)s_rtlog_arm;
        s_rtlog_arm = 0;
        s_rtlog_from_trigger = 0;
        fprintf(stderr, "[RTLOG] armed for frames %ld-%ld (bug capture)\n", start, start + 1);
    }
#endif
    /* RECOMP_RTLOG_TRIGGER=<file>: when the file appears, log the next two frames (and delete it) -- for a
     * picture that only shows up in play, such as split screen. Checked once a frame. */
    /* Default: data\rtlog.trigger in the install folder (the working directory), so a player's
     * game can be logged at a glitch however it was started. */
    if (trig == (const char *)-1) {
        /* Copied: a pointer from getenv() goes stale when a setting is changed in F1 (_putenv_s). */
        static char path[MAX_PATH];
        const char *e = getenv("RECOMP_RTLOG_TRIGGER");
        snprintf(path, sizeof path, "%s", e && *e ? e : "data\\rtlog.trigger");
        trig = path;
    }
    if (trig && *trig && polled != s_gen) {
        polled = s_gen;
        if (GetFileAttributesA(trig) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileA(trig);
            start = (long)s_gen + 1;
#ifdef H2_BUGCAPTURE
            s_rtlog_from_trigger = 1;
#endif
            fprintf(stderr, "[RTLOG] armed for frames %ld-%ld\n", start, start + 1);
        }
    }
#ifdef H2_BUGCAPTURE
    {   /* capture build: data\\rtlog.trigger (set over SSH while the player stands at a glitch) logs 8 frames */
        if (start && s_gen >= (uint32_t)start && s_gen < (uint32_t)start + (s_rtlog_from_trigger ? 8 : 2))
            return 1;
    }
#endif
    return (start && s_gen >= (uint32_t)start && s_gen < (uint32_t)start + 2) ||
           (s_probe_armed && s_gen >= s_probe_armed && s_gen < s_probe_armed + 2);
}

/* the answer only changes between frames (the capture build may be armed at any moment) */
static inline int rtlog_on(void)
{
#ifdef H2_BUGCAPTURE
    return rtlog_now();
#else
    static uint32_t seen;
    static int now;
    if (s_probe_armed || seen != s_gen || !s_gen) { now = rtlog_now(); seen = s_gen; }
    return now;
#endif
}

/* The draw being prepared samples this surface's snapshot (snapshot_bound_surface); cleared by its write. */
static Surf *s_snap_draw;
/* The bound depth surface took part in the draw just counted in s_wserial. */
static void note_depth_use(void)
{
    /* a write by a draw that read the target's snapshot, right after the write the snapshot stands for: the
     * snapshot still stands for "the target, apart from draws that read it" (see snapshot_bound_surface) */
    if (s_snap_draw && s_snap_draw == s_cur && s_cur->snap_wserial + 1 == s_cur->wserial)
        s_cur->snap_wserial = s_cur->wserial;
    s_snap_draw = NULL;
    if (s_cur_depth) {
        s_cur_depth->zserial = s_wserial;
        s_cur_depth->bound_gen = s_gen;
    }
}

/* A colour texture over depth surface d samples the depth word only while
 * the memory is still the depth buffer: d was drawn with this frame or the
 * last, and no colour target at the same address was written after that.
 * Halo 2's loading screen reuses the zeta memory (834A0000) as colour; read
 * as packed depth it lost its blue channel (yellow scanner bar). */
static int depth_still_current(const Depth *d)
{
    int i;
    if (!d->bound_gen || d->bound_gen + 1 < s_gen)
        return 0;
    for (i = 0; i < s_nsurf; i++)
        if (s_surf[i].tex && s_surf[i].va == d->va && s_surf[i].wserial > d->zserial &&
            s_surf[i].wserial != d->sbyte_serial)
            return 0;
    return 1;
}

/* Render log picture dump: in the first frame of each trigger, each colour target is
 * saved as a BMP when the game moves off it (and the shown one at the flip),
 * to data\rtdump\g<frame>_<n>_<address>_<w>x<h>_<why>.bmp -- what every pass
 * drew, for a glitch that only shows in play. At most 80 pictures. */
static void rtdump_surface(Surf *s, const char *why)
{
    static uint32_t first_gen;
    static unsigned n;
    VkrReadback rb;
    const uint8_t *data;
    VkFormat format;
    uint32_t width, height;
    char path[MAX_PATH];
    FILE *f;
    uint32_t x, y, row;
    if (!s || !s->tex || !rtlog_on())
        return;
#ifdef H2_BUGCAPTURE
    /* capture build, an 8-frame trigger: every frame's shown picture too, so bright and dark frames can be told apart */
    if (s_rtlog_from_trigger) {
        if (!first_gen || s_gen > first_gen + 7) {
            first_gen = s_gen;
            n = 0;
        }
        if ((s_gen != first_gen && strcmp(why, "flip") != 0) || n >= 90)
            return;
    } else
#endif
    {
    if (!first_gen || s_gen > first_gen + 1) {   /* a new trigger: start a new set */
        first_gen = s_gen;
        n = 0;
    }
    if (s_gen != first_gen || n >= 80)
        return;
    }
    if (s->msaa_dirty)
        return;
    format = s->tex->format;
    width = s->tex->w;
    height = s->tex->h;
    if (s->tex->samples != 1 || (format != VK_FORMAT_B8G8R8A8_UNORM &&
                                 format != VK_FORMAT_R5G6B5_UNORM_PACK16))
        return;
    /* a host copy of the surface, waited for (debug only) */
    if (!vkr_readback_alloc(&rb, (VkDeviceSize)width * height * 4))
        return;
    vkr_readback_image(&rb, s->tex, 0, 0, 0, 0, width, height);
    data = vkr_readback_map(&rb, 0);
    if (!data) {
        vkr_readback_free(&rb);
        return;
    }
#ifdef H2_BUGCAPTURE
    if (s_rtdump_dir[0]) {                       /* bug capture: a JPEG at most 1280 across, in its folder */
        uint8_t *bgra = (uint8_t *)malloc((size_t)width * height * 4);
        if (bgra) {
            for (y = 0; y < height; y++) {
                const uint8_t *src = data + (size_t)y * rb.pitch;
                uint8_t *dst = bgra + (size_t)y * width * 4;
                for (x = 0; x < width; x++) {
                    if (format == VK_FORMAT_B8G8R8A8_UNORM) {
                        dst[x * 4] = src[x * 4]; dst[x * 4 + 1] = src[x * 4 + 1]; dst[x * 4 + 2] = src[x * 4 + 2];
                    } else {
                        uint16_t v = (uint16_t)(src[x * 2] | src[x * 2 + 1] << 8);
                        dst[x * 4] = (uint8_t)((v & 31) << 3); dst[x * 4 + 1] = (uint8_t)(((v >> 5) & 63) << 2);
                        dst[x * 4 + 2] = (uint8_t)((v >> 11) << 3);
                    }
                    dst[x * 4 + 3] = 255;
                }
            }
            snprintf(path, sizeof path, "%s\\g%u_%02u_%08X_%ux%u_%s.jpg", s_rtdump_dir, s_gen, n++, s->va,
                     s->w, s->h, why);
            if (h2cap_write_jpg(path, bgra, width, height, width * 4, 1280))
                fprintf(stderr, "[RTLOG] g%u dump %s\n", s_gen, path);
            free(bgra);
        }
        vkr_readback_free(&rb);
        return;
    }
#endif
    CreateDirectoryA("data\\rtdump", NULL);
    snprintf(path, sizeof path, "data\\rtdump\\g%u_%02u_%08X_%ux%u_%s.bmp", s_gen, n++, s->va,
             s->w, s->h, why);
    f = fopen(path, "wb");
    if (f) {
        uint8_t h[54] = { 'B', 'M' };
        uint8_t *line;
        row = (width * 3 + 3) & ~3u;
#define PUT32(o, v) do { uint32_t _v = (uint32_t)(v); h[o] = (uint8_t)_v; h[o + 1] = (uint8_t)(_v >> 8); \
        h[o + 2] = (uint8_t)(_v >> 16); h[o + 3] = (uint8_t)(_v >> 24); } while (0)
        PUT32(2, 54 + row * height); PUT32(10, 54); PUT32(14, 40); PUT32(18, width);
        PUT32(22, height); h[26] = 1; h[28] = 24; PUT32(34, row * height);
#undef PUT32
        fwrite(h, 1, 54, f);
        int dump_alpha = getenv("RECOMP_RTLOG_ALPHA") != NULL;   /* test: write the alpha channel as grey */
        line = (uint8_t *)calloc(1, row);
        for (y = height; line && y-- > 0;) {
            const uint8_t *src = data + (size_t)y * rb.pitch;
            for (x = 0; x < width; x++) {
                if (format == VK_FORMAT_B8G8R8A8_UNORM && dump_alpha) {
                    line[x * 3] = line[x * 3 + 1] = line[x * 3 + 2] = src[x * 4 + 3];   /* test: alpha as grey */
                } else if (format == VK_FORMAT_B8G8R8A8_UNORM) {
                    line[x * 3] = src[x * 4]; line[x * 3 + 1] = src[x * 4 + 1]; line[x * 3 + 2] = src[x * 4 + 2];
                } else {
                    uint16_t v = (uint16_t)(src[x * 2] | src[x * 2 + 1] << 8);
                    line[x * 3] = (uint8_t)((v & 31) << 3); line[x * 3 + 1] = (uint8_t)(((v >> 5) & 63) << 2);
                    line[x * 3 + 2] = (uint8_t)((v >> 11) << 3);
                }
            }
            fwrite(line, 1, row, f);
        }
        free(line);
        fclose(f);
        fprintf(stderr, "[RTLOG] g%u dump %s\n", s_gen, path);
    }
    vkr_readback_free(&rb);
}

static void bind_targets(Surf *s, Depth *d)
{
    if (rtlog_on() && s != s_cur)
        rtdump_surface(s_cur, "left");
    if (rtlog_on() && s != s_cur)
        fprintf(stderr, "[RTLOG] g%u bind %08X %ux%u phys %ux%u aa %ux%u pitch %u bpp %u dirty %d unc %d"
                " depth %08X %ux%u\n", s_gen,
                s->va, s->w, s->h, s->pw, s->ph, s->aa_sx, s->aa_sy, s->pitch, s->bpp, s->gpu_dirty,
                s->alias_uncertain, d ? d->va : 0, d ? d->w : 0, d ? d->h : 0);
    unsigned i;

    /* A surface about to be drawn into must not stay bound as a texture. */
    for (i = 0; i < 4; i++)
        rs_srv(VKD_STAGE_PS, i, VK_NULL_HANDLE);
    s_fragment.srv_valid = 0;
    if (s->msaa_rtv && (!d || (d->msaa_dsv && d->msaa_count == s->msaa_count))) {
        rs_targets(s->msaa_tex, s->msaa_rtv, d ? d->msaa_tex : NULL, d ? d->msaa_dsv : VK_NULL_HANDLE);
        s->msaa_dirty = 1;
        if (d)
            d->msaa_dirty = 1;
    } else {
        if (s->msaa_dirty)
            surf_resolve_raw(s);
        rs_targets(s->tex, s->rtv, d ? d->tex : NULL, d ? d->dsv : VK_NULL_HANDLE);
    }
    rs_viewport(0.0f, 0.0f, (float)s->pw, (float)s->ph, 0.0f, 1.0f);
    s_cur = s;
    s_cur_depth = d;
}

static LONG scale_edge(uint32_t value, uint32_t logical, uint32_t physical)
{
    return logical ? (LONG)(((uint64_t)value * physical + logical / 2) / logical) : 0;
}

/* The surface clip, as the CPU rasteriser bounds its triangles: its origin too, since split-screen views draw
 * into the lower or right part of the frame. */
static void apply_scissor(const Nv2aSurface *s)
{
    VkRect2D r;
    uint32_t left = s->clip_x < s_cur->w ? s->clip_x : s_cur->w;
    uint32_t top = s->clip_y < s_cur->h ? s->clip_y : s_cur->h;
    uint32_t right = s->clip_x + s->width < s_cur->w ? s->clip_x + s->width : s_cur->w;
    uint32_t bottom = s->clip_y + s->height < s_cur->h ? s->clip_y + s->height : s_cur->h;
    LONG l = scale_edge(left, s_cur->w, s_cur->pw);
    LONG t = scale_edge(top, s_cur->h, s_cur->ph);
    LONG rr = scale_edge(right, s_cur->w, s_cur->pw);
    LONG b = scale_edge(bottom, s_cur->h, s_cur->ph);
    memset(&r, 0, sizeof r);
    r.offset.x = (int32_t)l;
    r.offset.y = (int32_t)t;
    r.extent.width = rr > l ? (uint32_t)(rr - l) : 0;
    r.extent.height = b > t ? (uint32_t)(b - t) : 0;
    if (rtlog_on())
        fprintf(stderr, "[RTLOG] g%u clip %08X %u,%u %ux%u of %ux%u\n", s_gen, s_cur->va, s->clip_x, s->clip_y,
                s->width, s->height, s_cur->w, s_cur->h);
    if (bind_cache_on() && s_fragment.valid && s_fragment.scissor_valid &&
        !memcmp(&s_fragment.scissor, &r, sizeof r))
        return;
    rs_scissor((int32_t)l, (int32_t)t, (int32_t)rr, (int32_t)b);
    s_fragment.scissor = r;
    s_fragment.scissor_valid = 1;
}

/* The clear's rectangle in physical pixels. Vulkan: offset + extent (D3D: left/top/right/bottom);
 * an empty or inverted rectangle has a zero extent. */
static void surface_clear_rect(const Nv2aSurface *s, const Surf *surf, VkRect2D *rect)
{
    uint32_t bounds[4];
    LONG left, top, right, bottom;
    if (nv2a_backend_clear_rect(bounds)) {
        uint32_t sx = s->aa_sx > 1 ? 2 : 1, sy = s->aa_sy > 1 ? 2 : 1;
        uint32_t x0 = bounds[0] * sx, y0 = bounds[1] * sy;
        uint32_t x1 = bounds[2] * sx, y1 = bounds[3] * sy;
        x0 = x0 < surf->w ? x0 : surf->w;
        y0 = y0 < surf->h ? y0 : surf->h;
        x1 = x1 < surf->w ? x1 : surf->w;
        y1 = y1 < surf->h ? y1 : surf->h;
        left = scale_edge(x0, surf->w, surf->pw);
        top = scale_edge(y0, surf->h, surf->ph);
        right = scale_edge(x1, surf->w, surf->pw);
        bottom = scale_edge(y1, surf->h, surf->ph);
    } else {
        left = top = 0;
        right = (LONG)surf->pw;
        bottom = (LONG)surf->ph;
    }
    rect->offset.x = (int32_t)left;
    rect->offset.y = (int32_t)top;
    rect->extent.width = right > left ? (uint32_t)(right - left) : 0;
    rect->extent.height = bottom > top ? (uint32_t)(bottom - top) : 0;
}

static void pump_live_settings(void);

static int begin(const Nv2aSurface *s, const Nv2aRenderState *rs, uint32_t clear_flags)
{
    Surf *surf;
    Depth *d;

    pump_live_settings();
    if (!ensure_device() || !s || !s->color_va)
        return 0;
    gpu_work_begin();
    if (depth_views_enabled() && !color_depth_compatible(s))
        return 0;
    surf = get_surf(s);
    if (!surf)
        return 0;
    d = rs && (!depth_views_enabled() || !clear_flags || (clear_flags & 3))
      ? get_depth(rs->zeta_va, surf) : NULL;
    if (rs && rs->zeta_va && !d &&
        (!depth_views_enabled() || !clear_flags || (clear_flags & 3)))
        return 0;
    if (d && !sync_depth_guest(d)) {
        VkRect2D rect;
        surface_clear_rect(s, surf, &rect);
        if ((clear_flags & 3) != 3 || rect.offset.x != 0 || rect.offset.y != 0 ||
            rect.extent.width != d->w || rect.extent.height != d->h ||
            !rebaseline_depth(d))
            return 0;
    }
    if (surf != s_cur || d != s_cur_depth) {
        int counting = surf != s_cur ? query_suspend_clear() : 0;
        bind_targets(surf, d);
        query_resume_clear(counting);
    }
    apply_scissor(s);
    return 1;
}

static int ensure_guest_texture(Surf *s)
{
    if (s->guest_tex && s->guest_srv)
        return 1;
    s->guest_tex = vkr_image_create(s->w, s->h, 1, 1, surf_format(s->bpp), VKR_IMG_SAMPLED, 1);
    s->guest_srv = s->guest_tex ? s->guest_tex->view : VK_NULL_HANDLE;
    if (!s->guest_tex || !s->guest_srv) {
        fprintf(stderr, "[GPU-VK] guest color upload texture for %08X failed\n", s->va);
        if (s->guest_tex) vkr_image_release(s->guest_tex);
        s->guest_srv = VK_NULL_HANDLE;
        s->guest_tex = NULL;
        return 0;
    }
    return 1;
}

static int upload_guest_surface(Surf *s)
{
    Surf *restore = s_cur;
    Depth *restore_depth = s_cur_depth;
    int counting, ok;

    if ((uint64_t)s->w * s->bpp > s->pitch)
        return 0;
    if (rtlog_on())
        fprintf(stderr, "[RTLOG] g%u guest upload %08X %ux%u\n", s_gen, s->va, s->w, s->h);
    if (s->pw == s->w && s->ph == s->h) {
        vkr_image_upload(s->tex, 0, 0, 0, 0, s->w, s->h, s_surface_probe, s->pitch);
        return 1;
    }
    if (!ensure_guest_texture(s))
        return 0;
    vkr_image_upload(s->guest_tex, 0, 0, 0, 0, s->w, s->h, s_surface_probe, s->pitch);
    counting = query_suspend_clear();
    ok = d3d_scale_blit(s->guest_srv, s->w, s->h, s->tex, s->pw, s->ph,
                        GPU_SCALE_BLIT_BILINEAR);
    if (!ok) {
        fprintf(stderr, "[GPU-D3D11] guest color upload for %08X failed\n", s->va);
        if (restore)
            bind_targets(restore, restore_depth);
        else
            rs_targets(NULL, VK_NULL_HANDLE, NULL, VK_NULL_HANDLE);
        query_resume_clear(counting);
        return 0;
    }
    if (restore)
        bind_targets(restore, restore_depth);
    else
        rs_targets(NULL, VK_NULL_HANDLE, NULL, VK_NULL_HANDLE);
    query_resume_clear(counting);
    return 1;
}

static int sync_guest_surface(Surf *s, int force)
{
    static int warned_conflict;
    int changed;

    if (!force && s->guest_check_gen == s_gen)
        return 1;
    /* A surface the GPU has drawn keeps the GPU's picture whether or not guest memory changed (below):
     * the answer only counts conflicts, so a pending relayout readback overlapping it need not land
     * first (rla_defer_for). Halo 2's 160x120 layout of 82B1B000 runs 11 KB into 82B2B000's 128x128
     * target, which waited for the whole GPU queue at its first draw of every frame. */
    s_rla_dirty_check = s->gpu_dirty;
    changed = guest_surface_changed(s);
    s_rla_dirty_check = 0;
    if (changed < 0)
        return 0;
    s->guest_check_gen = s_gen;
    if (!changed)
        return 1;
    if (s->gpu_dirty) {
        s_st.guest_conflicts++;
        if (!warned_conflict++)
            fprintf(stderr, "[GPU-D3D11] guest writes raced GPU color work on surface %08X;"
                            " preserving the GPU frame\n", s->va);
        return 2;
    }
    if (!upload_guest_surface(s))
        return 0;
    shadow_from_probe(s);
#ifdef BRUTEFORCE_D3D11_TESTING
    if (scale_test_failure("guest-change-upload"))
        *(uint32_t *)GUEST(s->va) ^= 1u;
#endif
    s->guest_exact = 0;
    s_st.guest_uploads++;
    changed = guest_surface_changed(s);
    if (changed) {
        s->gpu_dirty = 1;
        s->guest_check_gen = 0;
        return changed < 0 ? 0 : 2;
    }
    return 1;
}

/* A surface the GPU drew keeps the GPU's picture whatever guest memory says, so where the caller only asks "may I use
 * it" (a target about to be drawn to, a texture that is this very surface) the compare of its bytes has no say: it was
 * 7% of the GPU-command thread on a Unisoc T7280 (The Cairo Station). Only its identity is checked.
 * test: RECOMP_GPU_SYNC_FULL=1, as before 2026-12-25. */
static int sync_drawn_surface(Surf *s)
{
    static int full = -1;
    if (full < 0) full = getenv("RECOMP_GPU_SYNC_FULL") != NULL;
    if (full || !s->gpu_dirty || s->guest_check_gen == s_gen || !surf_identity_current(s))
        return sync_guest_surface(s, 0);
    s->guest_check_gen = s_gen;
    return 1;
}

static uint32_t guest_clear_value(const Surf *s, uint32_t argb)
{
    if (s->bpp == 2)
        return ((argb >> 8) & 0xF800u) | ((argb >> 5) & 0x07E0u) |
               ((argb >> 3) & 0x001Fu);
    return argb;
}

static void shadow_from_clear(Surf *s, uint32_t argb)
{
    uint32_t value = guest_clear_value(s, argb);
    size_t i, count = (size_t)s->w * s->h;
    /* typed stores: a per-pixel memcpy of a run-time size was a call per pixel */
    if (s->bpp == 4) {
        uint32_t *p = (uint32_t *)s->guest_shadow;
        for (i = 0; i < count; ++i) p[i] = value;
    } else if (s->bpp == 2) {
        uint16_t *p = (uint16_t *)s->guest_shadow;
        for (i = 0; i < count; ++i) p[i] = (uint16_t)value;
    } else {
        for (i = 0; i < count; ++i)
            memcpy(s->guest_shadow + i * s->bpp, &value, s->bpp);
    }
}

/* The guest copy of a surface still holds the full clear mirrored last time, with the same colour
 * (2026-11-26): writing it again was ~7% of the GPU-command thread in the Cairo intro (the same
 * targets are cleared to the same colour every frame while drawing happens on the GPU copy only).
 * Holds when nothing on the host wrote those pages since (xbox_NoteGuestWrite: the back end's
 * readbacks, file reads) and a sampled compare finds no game CPU write. Contiguous surfaces only;
 * RECOMP_GPU_CLEAR_SKIP=0 always writes (test). */
static int mirror_clear_still_there(Surf *s, uint32_t argb)
{
    static int on = -1;
    size_t span;
    uint64_t physical;
    if (on < 0) {
        const char *v = getenv("RECOMP_GPU_CLEAR_SKIP");
        on = !(v && v[0] == '0');
    }
    if (!on || !s->mclear_valid || s->mclear_argb != argb || !surf_fast_enabled() ||
        !s_tex_physical_read || s_tex_strict_bounds || s->pitch != surf_guest_row(s) ||
        !surface_guest_span(s, &span) || span != s->guest_shadow_bytes)
        return 0;
    rla_touch_mode(s->va, span, 1);     /* what the write would do first; a completion is a host write */
    return !xbox_GuestWrittenSince(s->va, (uint32_t)span, s->mclear_seq) &&
           surf_identity_current(s) &&
           guest_data_span(s->va, span, &physical) == 2 &&
           xbox_ContiguousGpuBytesSampleEqual((uint32_t)physical, s->guest_shadow, span);
}

static int mirror_full_color_clear(Surf *s, uint32_t argb)
{
    int changed;

    if ((s->bpp != 2 && s->bpp != 4) ||
        (uint64_t)s->w * s->bpp > s->pitch || !ensure_guest_shadow(s))
        return 0;
    shadow_from_clear(s, argb);
    if (!mirror_clear_still_there(s, argb)) {
        s->mclear_valid = 0;
        if (!checked_write_guest_surface(s, s->guest_shadow, surf_guest_row(s)))
            return 0;
        s->mclear_valid = 1;
        s->mclear_argb = argb;
        s->mclear_seq = xbox_GuestWriteSeq();
    }
#ifdef BRUTEFORCE_D3D11_TESTING
    if (scale_test_failure("guest-change-mirror"))
        *(uint32_t *)GUEST(s->va) ^= 1u;
#endif
    if (surf_fast_enabled()) {
        changed = 0;
        s->guest_check_gen = s_gen;
    } else {
        changed = guest_surface_changed(s);
        if (changed < 0)
            return 0;
        s->guest_check_gen = 0;
    }
    s->gpu_dirty = changed != 0;
    s->guest_exact = !changed && s_skip_clean_readback && s->bpp == 4 && s->pitch >= s->w * 4 &&
                     s->pw == s->w && s->ph == s->h;
    return 1;
}

/* ---- textures ------------------------------------------------------------ */

#define MAX_TEX 2048
#define TEX_INDEX_BUCKETS 4096
#define MAX_TEX_SNAPSHOT_BYTES (128u << 20)
typedef struct {
    uint32_t offset, w, h, pitch, color, levels, uploaded_levels, palette, palette_entries;
    uint64_t hash, sparse, palette_hash;
    GuestSpanIdentity source_identity, palette_identity;
    uint32_t gen, stable, last_use;
    uint32_t vgen, vepoch;          /* frame and write epoch of the last full compare */
    uint32_t sv_gen, sv_seq;        /* frame and host-write counter of the last full compare that matched */
    uint8_t sv_clean, sv_dynamic;   /* full compares in a row that matched; changed after settling */
    const uint8_t *sv_snap;         /* the snapshot those counts are about */
    uint64_t pack_hash;             /* hi-res pack key while its replacement loads */
    uint8_t pack_pending;           /* the replacement was still loading: ask again on use */
    VkrImage *pack_tex;             /* tex, when it is the pack's (tex_pack_let_go) */
    uint64_t content_key;           /* exact content of the upload (tex_content_key), 0: none */
    size_t content_bytes;           /* its guest size, for the parked-texture budget */
    const uint8_t *vsnap;
    int index_next;
    int index_bucket;          /* bucket used at insert, or -1 */
    uint8_t cube, unsupported, indexed;
    uint8_t hires, lod_extra;       /* view is a texture-pack replacement (tex_pack.c) */
    uint8_t wide_kind;              /* widescreen handling, WIDE_* (wide_kind_of) */
    uint8_t btn_layout, btn_profile;    /* a controller picture: the prompt style + 1 it was drawn in (btn_layout_check) */
    /* With a hi-res replacement: the game's own texture, kept for a stage
     * with alpha kill (upscaling and BC7 move alpha off exactly 0). */
    VkrImage *orig_tex;
    VkImageView orig_srv;
    uint32_t orig_levels;
    uint32_t view_levels;           /* mip levels of that view */
    uint8_t *snapshot;
    size_t snapshot_bytes;
    VkrImage *tex;
    VkImageView srv;
} Tex;

static Tex *s_tex;
static int s_ntex;
static int s_tex_index[TEX_INDEX_BUCKETS];
static uint32_t *s_decode;
static size_t s_decode_cap;
static uint8_t *s_tex_probe;
static size_t s_tex_probe_cap;
static size_t s_tex_snapshot_bytes;
static GpuTextureDecoder s_texture_decoder;
static int s_tex_gpu = 1, s_tex_log, s_tex_approx, s_tex_index_enabled = 1;

/* RECOMP_TEST_LIVE_SETTINGS=1 waits until the texture cache looks in-game,
 * applies scale 5x + MSAA 4x + aniso 8x + FXAA, then re-toggles those
 * settings so evictions run under the same pressure as a reported crash. */
static void maybe_test_live_settings(void)
{
    static int started;
    static unsigned last_gen, cycle;
    const char *e;
    Halo2Settings t;
    /* Called for every draw: getenv scans the whole environment (strchr was
     * ~12% of the GPU thread in Outskirts), so read it once. */
    static int enabled = -1;
    if (enabled < 0) {
        e = getenv("RECOMP_TEST_LIVE_SETTINGS");
        enabled = e && *e && strcmp(e, "0") != 0;
    }
    if (!enabled)
        return;
    if (!started) {
        if (s_ntex < 150 || s_gen < 5000u)
            return;
        started = 1;
        last_gen = s_gen;
        halo2_settings_copy(&t);
        t.resolution_scale = 5;
        t.anisotropy = 8;
        t.aa = 1;
        fprintf(stderr, "[SETTINGS] test live apply queued (scale=5x aniso=8 aa=smaa ntex=%d gen=%u)\n",
                s_ntex, s_gen);
        fflush(stderr);
        halo2_settings_apply(&t, 0);
        return;
    }
    if (s_gen == last_gen || (s_gen - last_gen) < 90u)
        return;
    last_gen = s_gen;
    ++cycle;
    halo2_settings_copy(&t);
    t.resolution_scale = 5;
    t.anisotropy = (cycle % 2u) ? 8 : 1;
    t.aa = (int)(cycle % 2u);
    fprintf(stderr, "[SETTINGS] test live cycle %u queued (scale=5x aniso=%d aa=%d ntex=%d gen=%u)\n",
            cycle, t.anisotropy, t.aa, s_ntex, s_gen);
    fflush(stderr);
    halo2_settings_apply(&t, 0);
}

/* RECOMP_TEST_LIVE_SCALE=0,2,0 (test switch): applies each listed resolution
 * scale in turn (0 = Native), one every 3000 draws (the first at
 * RECOMP_TEST_LIVE_SCALE_AT, default 3000), as the settings menu would. */
static void maybe_test_live_scale(void)
{
    static const char *list;
    static int init;
    static unsigned next = 3000u;
    Halo2Settings t;
    if (!init) {
        init = 1;
        list = getenv("RECOMP_TEST_LIVE_SCALE");
        if (list && !*list) list = NULL;
        if (getenv("RECOMP_TEST_LIVE_SCALE_AT"))       /* first switch at this draw count */
            next = (unsigned)strtoul(getenv("RECOMP_TEST_LIVE_SCALE_AT"), NULL, 10);
    }
    if (!list || s_gen < next)
        return;
    next = s_gen + 3000u;
    halo2_settings_copy(&t);
    t.resolution_scale = atoi(list);
    fprintf(stderr, "[SETTINGS] test live scale -> %d (gen=%u)\n", t.resolution_scale, s_gen);
    fflush(stderr);
    halo2_settings_apply(&t, 0);
    list = strchr(list, ',');
    if (list) ++list;
}

static void pump_live_settings(void)
{
    halo2_settings_pump();
    maybe_test_live_settings();
    maybe_test_live_scale();
    halo2_settings_pump();
}


/* RECOMP_TEX_VERIFY_ONCE (default on): a cached texture whose guest bytes
 * matched its snapshot earlier in this frame, with no backend write to guest
 * memory since and the same allocation identity, is not compared again until
 * the next flip. The exact compare was ~25% of the GPU thread in gameplay.
 * A CPU write to a texture between two of its draws in one frame is seen at
 * the next frame instead of the next draw. */
static int tex_verify_once_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_TEX_VERIFY_ONCE");
        on = !(e && e[0] == '0');
    }
    return on;
}

/* No backend write since the texture's last compare overlaps [va, va+bytes). */
static int tex_range_untouched(uint32_t since, uint32_t now, uint32_t va, size_t bytes)
{
    uint32_t lo = va & TEX_WR_MASK, ep;
    uint64_t hi = (uint64_t)lo + bytes;
    if (!bytes) return 1;
    if (now - since > TEX_WR_RING || hi > TEX_WR_MASK + 1ull) return 0;
    for (ep = since + 1; ep != now + 1; ++ep) {
        int slot = (int)(ep % TEX_WR_RING);
        if ((uint32_t)s_tex_wr[slot].epoch != ep) return 0;
        if (s_tex_wr[slot].lo < hi && lo < s_tex_wr[slot].hi) return 0;
    }
    return 1;
}

static int tex_verified(Tex *e, uint32_t va, size_t bytes,
                        uint32_t palette, size_t palette_bytes)
{
    uint32_t now = (uint32_t)s_tex_epoch;
    if (!(tex_verify_once_enabled() && !rpz_ab_off(1) && s_tex_physical_read &&
          !s_tex_strict_bounds && e->vgen == s_gen &&
          e->vsnap == e->snapshot && e->snapshot))
        return 0;
    if (e->vepoch != now) {
        if (!tex_range_untouched(e->vepoch, now, va, bytes) ||
            !tex_range_untouched(e->vepoch, now, palette, palette_bytes))
            return 0;
        e->vepoch = now;
    }
    return guest_identity_still_valid(va, bytes, GUEST_BOUNDS_IGNORE, &e->source_identity) &&
           (!palette_bytes ||
            guest_identity_still_valid(palette, palette_bytes, GUEST_BOUNDS_IGNORE,
                                       &e->palette_identity));
}

static int tex_mark_verified(Tex *e, LONG epoch)
{
    e->vgen = s_gen;
    e->vepoch = (uint32_t)epoch;
    e->vsnap = e->snapshot;
    return 1;
}

/* A cached texture's guest bytes still the snapshot's (2026-11-26). Comparing every texture in
 * full each frame was ~13% of the GPU-command thread in Outskirts (147 textures, 5.8 MB a frame)
 * and almost never found a change. So a texture whose full compares matched 3 times in a row
 * is "settled": each frame it gets a sampled compare (17 pieces of 32 bytes) and a full one
 * every 16-31 frames (staggered by address), and any host write to its pages since its last
 * full compare (a file read, the back end's own writes; xbox_NoteGuestWrite) forces a full one.
 * A texture that changes after settling without such a write is written by the game itself
 * (a video frame, a glyph cache): it is compared in full every frame from then on.
 * RECOMP_GPU_TEX_SETTLE=0 compares everything in full (test). */
static int s_tex_settle = -1;
/* VKR_TEX_TRACE=1 (profiling): why textures take the full compare. [0] calls [1] sampled ok [2] dynamic
 * [3] not yet clean [4] full-compare due [5] no allocation id [6] host write [7] not contiguous memory
 * [8] sample mismatch/identity [9] full compare equal [10] full compare changed [11] no cache entry
 * [12] size differs [13] glyph cache */
static unsigned s_tt[16];
static int s_tt_on = -1;
static void tex_trace_tick(void)
{
    if (s_tt_on < 0) s_tt_on = getenv("VKR_TEX_TRACE") && getenv("VKR_TEX_TRACE")[0] == '1';
    if (s_tt_on && ++s_tt[15] % 50000 == 0)
        fprintf(stderr, "[TEXTRACE] settled-calls %u sampled %u | dynamic %u unclean %u due %u noalloc %u hostwrite %u"
                        " notcontig %u sample-miss %u | full equal %u changed %u | nocache %u size %u glyph %u\n",
                s_tt[0], s_tt[1], s_tt[2], s_tt[3], s_tt[4], s_tt[5], s_tt[6], s_tt[7], s_tt[8], s_tt[9],
                s_tt[10], s_tt[11], s_tt[12], s_tt[13]);
}
static int tex_verify_settled(Tex *e, uint32_t va, size_t bytes)
{
    uint64_t physical;
    uint32_t seq;
    if (s_tex_settle < 0) {
        const char *v = getenv("RECOMP_GPU_TEX_SETTLE");
        s_tex_settle = !(v && v[0] == '0');
    }
    if (s_tt_on == 1) {
        s_tt[0]++;
        if (e->sv_dynamic) s_tt[2]++;
        else if (e->sv_clean < 3 || e->sv_snap != e->snapshot) s_tt[3]++;
        else if (!(s_gen - e->sv_gen < 16u + ((va >> 12) & 15u))) s_tt[4]++;
        else if (!e->source_identity.allocation) s_tt[5]++;
        else if (xbox_GuestWrittenSince(va, (uint32_t)bytes, e->sv_seq)) s_tt[6]++;
    }
    if (s_tex_settle && !e->sv_dynamic && e->sv_clean >= 3 && e->sv_snap == e->snapshot &&
        s_gen - e->sv_gen < 16u + ((va >> 12) & 15u) && s_tex_physical_read && !s_tex_strict_bounds &&
        e->source_identity.allocation && !xbox_GuestWrittenSince(va, (uint32_t)bytes, e->sv_seq)) {
        if (!s_rla_hold)
            rla_touch(va, bytes);
        if (guest_data_span(va, bytes, &physical) == 2 &&
            guest_identity_still_valid(va, bytes, GUEST_BOUNDS_IGNORE, &e->source_identity) &&
            xbox_ContiguousGpuBytesSampleEqual((uint32_t)physical, e->snapshot, bytes)) {
            s_tv_sampled++;
            if (s_tt_on == 1) s_tt[1]++;
            return 1;
        }
        if (s_tt_on == 1) s_tt[8]++;
    }
    seq = xbox_GuestWriteSeq();         /* before the compare: a write during it is seen next time */
    if (tex_verify_bytes(va, e->snapshot, bytes, &e->source_identity, s_gen)) {
        if (s_tt_on == 1) s_tt[9]++;
        if (e->sv_snap != e->snapshot) {
            e->sv_snap = e->snapshot;
            e->sv_clean = 0;
            e->sv_dynamic = 0;
        }
        if (e->sv_clean < 255)
            e->sv_clean++;
        e->sv_gen = s_gen;
        e->sv_seq = seq;
        return 1;
    }
    if (s_tt_on == 1) s_tt[10]++;
    if (e->sv_clean >= 3 && !xbox_GuestWrittenSince(va, (uint32_t)bytes, e->sv_seq))
        e->sv_dynamic = 1;
    e->sv_clean = 0;
    return 0;
}

static uint64_t hash_bytes(const uint8_t *p, size_t n)
{
    uint64_t h = 1469598103934665603ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        h = (h ^ v) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    for (; i < n; i++)
        h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

static unsigned tex_key_bucket_values(uint32_t offset, uint32_t width, uint32_t height,
                                      uint32_t pitch, uint32_t color, int cube,
                                      uint32_t palette, unsigned palette_entries,
                                      uint32_t levels, unsigned uploaded_levels)
{
    uint32_t key[] = {
        offset, width, height, pitch, color, (uint32_t)cube, palette, palette_entries,
        (cube || s_tex_mips) ? levels : 0,
        s_tex_mips ? uploaded_levels : 0,
    };
    uint64_t hash = hash_bytes((const uint8_t *)key, sizeof key);
    return (unsigned)((hash ^ (hash >> 32)) & (TEX_INDEX_BUCKETS - 1));
}

static unsigned tex_key_bucket(const Nv2aTexture *t, int cube, unsigned palette_entries,
                               unsigned uploaded_levels)
{
    return tex_key_bucket_values(t->offset, t->width, t->height, t->pitch, t->color,
                                 cube, t->palette, palette_entries, t->levels,
                                 uploaded_levels);
}

static unsigned tex_entry_bucket(const Tex *e)
{
    return tex_key_bucket_values(e->offset, e->w, e->h, e->pitch, e->color, e->cube,
                                 e->palette, e->palette_entries, e->levels,
                                 e->uploaded_levels);
}

static int tex_key_matches(const Tex *e, const Nv2aTexture *t, int cube,
                           unsigned palette_entries, unsigned uploaded_levels)
{
    return e->offset == t->offset && e->w == t->width && e->h == t->height &&
           e->color == t->color && e->pitch == t->pitch && e->cube == (uint8_t)cube &&
           e->palette == t->palette && e->palette_entries == palette_entries &&
           (!(cube || s_tex_mips) || e->levels == t->levels) &&
           (!s_tex_mips || e->uploaded_levels == uploaded_levels);
}

static void tex_index_rebuild(void);

static void tex_index_corrupt(const char *operation, int index)
{
    fprintf(stderr, "[GPU-D3D11] texture descriptor index corrupt during %s at slot %d;"
                    " rebuilding index instead of aborting\n",
            operation, index);
    fflush(stderr);
    tex_index_rebuild();
}

static Tex *tex_index_find(const Nv2aTexture *t, int cube, unsigned palette_entries,
                           unsigned uploaded_levels, unsigned *probes)
{
    int link = s_tex_index[tex_key_bucket(t, cube, palette_entries, uploaded_levels)];
    if (probes)
        *probes = 0;
    while (link) {
        Tex *e;
        if (link < 1 || link > s_ntex) {
            fprintf(stderr, "[GPU-D3D11] texture descriptor index corrupt during lookup at slot %d;"
                            " rebuilding index\n", link - 1);
            fflush(stderr);
            tex_index_rebuild();
            return NULL;
        }
        e = &s_tex[link - 1];
        if (probes)
            ++*probes;
        if (tex_key_matches(e, t, cube, palette_entries, uploaded_levels))
            return e;
        link = e->index_next;
    }
    return NULL;
}

static Tex *tex_descriptor_find(const Nv2aTexture *t, int cube, unsigned palette_entries,
                                unsigned uploaded_levels, unsigned *probes)
{
    int i;
    if (s_tex_index_enabled)
        return tex_index_find(t, cube, palette_entries, uploaded_levels, probes);
    if (probes)
        *probes = 0;
    for (i = 0; i < s_ntex; ++i) {
        if (probes)
            ++*probes;
        if (tex_key_matches(&s_tex[i], t, cube, palette_entries, uploaded_levels))
            return &s_tex[i];
    }
    return NULL;
}

static int tex_index_unlink(Tex *e);

static void tex_index_insert(Tex *e)
{
    int index = (int)(e - s_tex);
    unsigned bucket;
    if (!s_tex_index_enabled)
        return;
    if (index < 0 || index >= s_ntex) {
        fprintf(stderr, "[GPU-D3D11] texture descriptor index refuse insert at slot %d\n", index);
        fflush(stderr);
        return;
    }
    if (e->indexed)
        tex_index_unlink(e);
    bucket = tex_entry_bucket(e);
    e->index_bucket = (int)bucket;
    e->index_next = s_tex_index[bucket];
    s_tex_index[bucket] = index + 1;
    e->indexed = 1;
}

static int tex_index_unlink(Tex *e)
{
    int index = (int)(e - s_tex);
    int *link;
    int bucket;
    if (!s_tex_index_enabled)
        return 1;
    if (index < 0 || index >= s_ntex)
        return 0;
    if (!e->indexed) {
        e->index_next = 0;
        e->index_bucket = -1;
        return 1;
    }
    /* Unlink from the bucket recorded at insert time, not a recomputed hash.
     * Live settings can change s_tex_mips (and so the hash) long before an
     * eviction walks this entry; using the new hash is what produced
     * "remove missing" at slot 1654 and later slot 0. */
    bucket = e->index_bucket;
    if (bucket < 0 || bucket >= TEX_INDEX_BUCKETS)
        return 0;
    link = &s_tex_index[bucket];
    while (*link) {
        Tex *candidate;
        if (*link < 1 || *link > s_ntex)
            return 0;
        if (*link == index + 1) {
            *link = e->index_next;
            e->index_next = 0;
            e->index_bucket = -1;
            e->indexed = 0;
            return 1;
        }
        candidate = &s_tex[*link - 1];
        link = &candidate->index_next;
    }
    return 0;
}

static int s_tex_index_rebuilding;

static void tex_index_rebuild(void)
{
    int i;
    if (!s_tex_index_enabled || s_tex_index_rebuilding)
        return;
    s_tex_index_rebuilding = 1;
    memset(s_tex_index, 0, sizeof s_tex_index);
    for (i = 0; i < s_ntex; ++i) {
        s_tex[i].index_next = 0;
        s_tex[i].index_bucket = -1;
        s_tex[i].indexed = 0;
        tex_index_insert(&s_tex[i]);
    }
    s_tex_index_rebuilding = 0;
    fprintf(stderr, "[GPU-D3D11] rebuilt texture descriptor index (%d entries)\n", s_ntex);
    fflush(stderr);
}

static void tex_index_remove(Tex *e)
{
    int index = (int)(e - s_tex);
    if (!s_tex_index_enabled)
        return;
    if (index < 0 || index >= s_ntex) {
        fprintf(stderr, "[GPU-D3D11] texture descriptor index refuse remove at slot %d\n", index);
        fflush(stderr);
        return;
    }
    if (tex_index_unlink(e))
        return;
    fprintf(stderr, "[GPU-D3D11] texture descriptor missing during remove at slot %d;"
                    " rebuilding index\n", index);
    fflush(stderr);
    tex_index_rebuild();
    if (!tex_index_unlink(e)) {
        fprintf(stderr, "[GPU-D3D11] texture descriptor still missing at slot %d after rebuild;"
                        " ignoring\n", index);
        fflush(stderr);
        e->index_next = 0;
        e->index_bucket = -1;
        e->indexed = 0;
    }
}

static uint64_t tex_hash(const uint8_t *p, uint32_t color, size_t n)
{
    if (!n)
        return 0;
    s_st.tex_approx_hash_bytes += n;
    return hash_bytes(p, n) ^ ((uint64_t)color << 56);
}

/* RECOMP_TEX_HASH_LOG=<file>: append one line per distinct texture uploaded,
 * "hash width height color cube offset", where hash is hash_bytes() over the
 * face-0 level-0 guest bytes. This is the key the hi-res texture pack names
 * carry (analysis/textures/README.md). Off unless the variable is set. */
static void tex_hash_log(const Nv2aTexture *t, int cube, const GpuTextureLayout *layout,
                         const uint8_t *snapshot)
{
    static int state = -1;
    static FILE *f;
    static uint64_t seen[1u << 16];
    const GpuTextureSubresource *s0;
    uint64_t key;
    unsigned i;

    if (state < 0) {
        const char *path = getenv("RECOMP_TEX_HASH_LOG");
        f = path && *path ? fopen(path, "a") : NULL;
        state = f != NULL;
    }
    if (!state)
        return;
    s0 = &layout->subresource[0][0];
    if (!s0->size)
        return;
    key = hash_bytes(snapshot + s0->offset, s0->size);
    for (i = (unsigned)(key ^ (key >> 32) ^ t->width ^ (t->height << 13)) & 0xFFFFu;;
         i = (i + 1) & 0xFFFFu) {
        uint64_t tag = key ^ ((uint64_t)t->width << 40) ^ ((uint64_t)t->height << 20) ^ 1;
        if (seen[i] == tag)
            return;
        if (!seen[i]) {
            seen[i] = tag;
            break;
        }
    }
    fprintf(f, "%016llx %u %u %02x %d %08x%s", (unsigned long long)key, t->width, t->height,
            t->color, cube, t->offset, "\n");
    fflush(f);
}

/* 128 eight-byte samples spread over the texture. */
static uint64_t tex_sparse(const uint8_t *p, size_t n)
{
    size_t i;
    uint64_t h = 1469598103934665603ull;
    if (n < 8)
        return 0;
    for (i = 0; i < 128; i++) {
        uint64_t v;
        size_t off = ((n - 8) * i / 127) & ~(size_t)7;
        memcpy(&v, p + off, 8);
        h = (h ^ v) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    return h;
}

static void release_tex_snapshot(Tex *e)
{
    if (e->snapshot) {
        free(e->snapshot);
        s_tex_snapshot_bytes -= e->snapshot_bytes;
        e->snapshot = NULL;
        e->snapshot_bytes = 0;
    }
}

/* Levels of a cache entry's view, and the LOD shift its sampler needs: a
 * hi-res replacement has `lod_extra` more levels above the game's level 0,
 * so the game's max-LOD clamp moves down the chain by as many levels. Read by
 * the draw that called get_texture(), right after it returns. */
static unsigned s_tex_lod_extra;

/* Widescreen (vsh_hlsl.c's geometry shader) treats a few HUD textures by
 * what they are, known from the hash of their level-0 bytes (the names in
 * the texture extraction's manifest):
 *   WIDE_MARKER -- drawn over a point of the 3D view (the arrow over a
 *     co-op partner, nav points, and every lens flare: the glows on weapons,
 *     lights and headlights): squeezed about its own centre, so it keeps its
 *     shape and stays on its target, which the wider camera already placed.
 *     Lens flares are 2D sprites with depth testing off; squeezed toward the
 *     screen centre like the HUD, a weapon's glow sat beside the weapon (GitHub issue #13).
 *     The lens flares (the list's second part and every small alias) are WIDE_KEEP: the game
 *     sizes them by the widened camera's aspect, so they are round as drawn, and squeezing
 *     them again made them tall ovals in play (GitHub issue #42; cutscenes, not squeezed, were
 *     round);
 *   WIDE_SCOPE -- the zoom overlays (scope masks, binoculars): squeezed
 *     about the screen centre like the HUD, which they do not pass as;
 *   WIDE_KEEP -- the box over a vehicle or object to go to (icon_border, stretched into line
 *     pieces around the object's projected point): left as drawn, so it stays on its object and
 *     its corners stay closed (GitHub issue #13). */
enum { WIDE_NONE, WIDE_MARKER, WIDE_SCOPE, WIDE_KEEP };
static unsigned s_tex_wide_kind;     /* of the texture get_texture() last returned */
static unsigned s_draw_wide_kind;    /* of the draw being prepared: the largest of its stages */

static uint8_t wide_kind_of(uint64_t h)
{
    static const uint64_t marker[] = {
        0x06cb9e49273ad1f7ull, 0x4c46850734292b85ull, 0x234dd3704a29a9eaull, 0x5bfc312935c9c07cull,
        0x4f6074e9526f36cbull, 0x06521ef4196f5787ull, 0xb676b38e651cf235ull, 0x904dc9b01e1db72dull,
        0xff71ab3bcfab0445ull, 0x8a90a0d26dc857a4ull, 0x3c99ab5ff5ebadabull, 0xd0236cd560725870ull,
        0xa6dacbb81dc29071ull,
        /* lens flares: tags under effects\bitmaps\lens_flares\ and the Warthog's headlight_flares (38, from the
         * texture extraction's manifest.csv) */
        0x03ac3c319c934dc1ull, 0x074344faf8fa6735ull, 0x090e516bfb5daa12ull, 0x16e9962e5c003548ull,
        0x2df94f08ba3ddcd5ull, 0x2ec4d072507bb094ull, 0x3833dfcbafca2591ull, 0x3898f4dbba467f44ull,
        0x38aa8eccc30e0e35ull, 0x4ac5b43fa56b09c2ull, 0x4af9b9b3ed6b6a00ull, 0x4d797c48e059796full,
        0x4e4b10a36abdd3ffull, 0x4ea68b3d2d74ce90ull, 0x5aadc2609e1d91a5ull, 0x5bb48fc6a4a97ae2ull,
        0x62096246ea8154f7ull, 0x628f661e2b2f0253ull, 0x639323caf8fd6d9eull, 0x669fc3762b7dcd50ull,
        0x67dc78bc95290dcdull, 0x796694461c111301ull, 0x9484666c3cd9dac1ull, 0x94afb4266470bea5ull,
        0xab5de3c7f8be725bull, 0xabb0a467ba8f04b8ull, 0xb3471400b0e5b551ull, 0xb34ff5ac5a462972ull,
        0xc392a805ca0aafb1ull, 0xc5f1c69184eec90aull, 0xc7d803b73dfa22f7ull, 0xccfccfc423335671ull,
        0xd90e5da5cffe71ddull, 0xf0c1b8b373d7f582ull, 0xf37da4b5a75f478aull, 0xf477d8ae2ad54bdfull,
        0xf87b130de182afb2ull, 0xfc931595d8fce12cull };

    /* the same textures loaded at a smaller size (the game streams a lower mip as level 0, so level 0 hashes
     * differently): analysis/textures/mip_aliases.txt, every alias of the list above. GitHub issue #32: the
     * Scarab's 64x64 glow (074344faf8fa6735 at 128x128) went to the screen edge with the HUD (hpvictus 2026-12-16). */
    static const uint64_t marker_small[] = {
        0x062477d562a4fa93ull, 0x07d7c199fcf33374ull, 0x0a94c1a96b160cccull, 0x0c7cb4ab2020aaacull,
        0x11861fadd1c2ccd7ull, 0x131949e23202ac87ull, 0x17c9fb6378ab0d23ull, 0x182ef69b2f2c8e42ull,
        0x1b00981ad86a72e9ull, 0x1de3bcf82b495d9cull, 0x2383762ef3b42610ull, 0x243ec35775389c74ull,
        0x28d5f6d68da71354ull, 0x2930743d66e21dceull, 0x2f15554d0bac4012ull, 0x2f54970abbf50409ull,
        0x3021ba450dd451a6ull, 0x3791cac27e6f0710ull, 0x389b020fca4fddc0ull, 0x50e315663328a698ull,
        0x60944333e61e2c9dull, 0x6100aad0da700b97ull, 0x61452e4a6d70d765ull, 0x622fc6b4bf571e0aull,
        0x6547b793ecde9128ull, 0x6a3365aace3ec8c9ull, 0x6a45929a251c3629ull, 0x6d71891c1f2c77bbull,
        0x76694734d9b0b1feull, 0x773c4d30cea59db2ull, 0x7f196bd8fe437f4cull, 0x7f5c6d9df1e8e8b7ull,
        0x800cb91d3c3eb308ull, 0x87a46c338931434aull, 0x8dcfaab3f4f9d017ull, 0x8e901761efdb1230ull,
        0x8ed8c4e42dc43dc3ull, 0x91063e8d82f66164ull, 0x9215981e85a3a0a3ull, 0x95623418b349eba0ull,
        0x98675eb0ed288d5full, 0xac0666f9bf6c9b9dull, 0xacfff4195623e12aull, 0xaf9fe6cdd3c08dcbull,
        0xb0b202a9276d484cull, 0xb2c1e199137e6b62ull, 0xb6a49df653f1ee77ull, 0xb91fc7ca64ad1023ull,
        0xbc1531331077eab9ull, 0xbd01c0c10146f2c1ull, 0xbe8982cab44e40d4ull, 0xc06fc0f4bfac27e1ull,
        0xc22a78860c8e2c98ull, 0xc5fabc58a1b21a20ull, 0xc90854a83e4ec017ull, 0xcae5cb22903541c5ull,
        0xcd9bdf1151e6adfaull, 0xce31391c1a73a8ccull, 0xce73452185141923ull, 0xce74862ecb05734eull,
        0xce8793a9159ca7ecull, 0xcf0aecaba1556955ull, 0xcfff80c3cb217221ull, 0xd3ba9b9975b96484ull,
        0xd3cffdc86547db25ull, 0xd3ebb08c10e0b64dull, 0xd64b4646cda8feb2ull, 0xd6cf3bfbb16d93fdull,
        0xd8e90de41bedb956ull, 0xd9b396f5e8cd25b7ull, 0xdaaa957730c724b5ull, 0xdb653698b997d92cull,
        0xde68c32af5d55460ull, 0xdf29dd6e1c487e4dull, 0xdf2b719a13e668ddull, 0xe061bb4e49263d82ull,
        0xe0dd47ba93b76ff6ull, 0xe19d4e559a39c7dfull, 0xe24d256177d22177ull, 0xe329e1f5dcde7921ull,
        0xe37cf1bdae7bcce0ull, 0xe5cfdb447e95fd74ull, 0xe9299f29feb3103full, 0xe969e51503eb6cb0ull,
        0xeb3a7c8b7a8f7ee6ull, 0xeb6fa797fc99f9f1ull, 0xebd19543f9c419b7ull, 0xed99ebb3cc4b3920ull,
        0xf55f054b04f2793cull, 0xf8ede6f83f301718ull };

    /* the box over a vehicle or object to go to: ui\hud\bitmaps\new_hud\icon_border (2x4),
     * stretched into 9 line pieces a frame around the object; seen only in frames showing the box */
    static const uint64_t keep = 0x6e730add30c05452ull;
    static const uint64_t scope[] = {
        0x06c24b5f3956bac3ull, 0x09d5a4838e522cf3ull, 0x0c67dd7280d647a8ull, 0x191d45eaa21bc2d6ull,
        0x2425fe2e2f8aeeb9ull, 0x26a4301114d49ffeull, 0x3998a933ed21f54cull, 0x3c7b5c7f7113ad19ull,
        0x40e4859a1c14f2e4ull, 0x44af05238fabc3a9ull, 0x45273e544c385d54ull, 0x47982751367e793cull,
        0x4f232baad68810e9ull, 0x523490614e292654ull, 0x6051bd2653ebf85bull, 0x6e0bd8d8d0f506d8ull,
        0x7a77b656aae0d35aull, 0x8ac7c6031fbfe734ull, 0x91bd66399556cc9bull, 0x91c0075a57babcb8ull,
        0x95149b384fa0f8b9ull, 0x98f71cc4300cc95cull, 0x9ea2db7e2363356full, 0xa7bc7f14008bf64full,
        0xaadb5c97b9c1391bull, 0xcc9378e5aa7e6078ull, 0xe6f0f2973986b4c4ull, 0xeb404e8f8e1c5b25ull,
        0xf25c6a41d132cc5cull, 0xf4bd387f553fc2e1ull, 0xf53a8c5baf0ffd78ull };
    size_t i;
    for (i = 0; i < sizeof marker / sizeof marker[0]; i++)
        if (marker[i] == h) return i < 13 ? WIDE_MARKER : WIDE_KEEP;   /* the 13 HUD markers first, then lens flares */
    for (i = 0; i < sizeof marker_small / sizeof marker_small[0]; i++)
        if (marker_small[i] == h) return WIDE_KEEP;                    /* all of them are lens flares */
    for (i = 0; i < sizeof scope / sizeof scope[0]; i++)
        if (scope[i] == h) return WIDE_SCOPE;
    if (h == keep)
        return WIDE_KEEP;
    return WIDE_NONE;
}

static const Tex *s_tex_last;       /* the entry get_texture() last returned */

static unsigned tex_levels_out(const Tex *e)
{
    s_tex_last = e;
    s_tex_wide_kind = e->wide_kind;
    if (e->hires) {
        s_tex_lod_extra = e->lod_extra;
        return e->view_levels;
    }
    return e->uploaded_levels ? e->uploaded_levels : 1;
}

/* control0 (NV097 texture control 0) with its min/max LOD clamps (4.8 fixed
 * point, bits 18-29 and 6-17) moved down `extra` levels for a hi-res view.
 * A min clamp of 0 stays 0, so the replacement's top level is reachable. */
static uint32_t tex_lod_control(uint32_t control0, unsigned extra)
{
    uint32_t min_lod = (control0 >> 18) & 0xFFFu, max_lod = (control0 >> 6) & 0xFFFu;
    if (!extra)
        return control0;
    if (min_lod)
        min_lod = min_lod + extra * 256 > 0xFFF ? 0xFFF : min_lod + extra * 256;
    max_lod = max_lod + extra * 256 > 0xFFF ? 0xFFF : max_lod + extra * 256;
    return (control0 & ~((0xFFFu << 18) | (0xFFFu << 6))) | min_lod << 18 | max_lod << 6;
}

/* Parked textures (2026-11-26): the game evicts textures to fit its 64 MB and streams the same
 * ones in again; in the Cairo intro about half of ~3,800 decodes and uploads (320 of 750 ms on
 * the GPU-command thread) were content uploaded before. When an entry goes, its own GPU texture
 * (not a hi-res or sharp-text copy) is parked under its exact content key, and an upload of the
 * same content takes it back instead of decoding again. Bounded by guest size (256 MB), least
 * recently parked first; cleared with the device. RECOMP_GPU_TEX_PARK=0 turns it off (test). A GPU without BC holds
 * them unpacked, 4 to 8 times that size: on a device with 2 GB or less the bound is 16 MB (2026-12-27: the campaign
 * filled a 1.8 GB phone and its swap). RECOMP_GPU_TEX_PARK_MB sets it. */
#define PARK_MAX 8192
static size_t park_budget(void)
{
    static size_t b;
    if (!b) {
        const char *e = getenv("RECOMP_GPU_TEX_PARK_MB");
        long mb = e ? atol(e) : 0;
        if (mb <= 0) {
            mb = 256;
#ifdef __ANDROID__
            {
                long pg = sysconf(_SC_PHYS_PAGES), sz = sysconf(_SC_PAGESIZE);
                if (!vkr_has_bc() && pg > 0 && sz > 0 && (uint64_t)pg * (uint64_t)sz < (2200ull << 20)) mb = 16;
            }
#endif
        }
        b = (size_t)mb << 20;
        if (mb != 256) fprintf(stderr, "[GPU-VK] unloaded textures kept: up to %ld MB\n", mb);
    }
    return b;
}
typedef struct {
    uint64_t key;
    VkrImage *tex;
    VkImageView srv;
    size_t bytes;
    uint32_t seq;
} Parked;
static Parked *s_park;
static int s_npark, s_park_on = -1;
static size_t s_park_bytes;
static uint32_t s_park_seq;
static unsigned s_park_hits, s_park_puts;

static int park_enabled(void)
{
    if (s_park_on < 0) {
        const char *e = getenv("RECOMP_GPU_TEX_PARK");
        s_park_on = !(e && e[0] == '0');
        if (s_park_on && !(s_park = (Parked *)calloc(PARK_MAX, sizeof *s_park)))
            s_park_on = 0;
    }
    return s_park_on;
}

static void park_drop(int i)
{
    vkr_image_release(s_park[i].tex);   /* its view goes with it */
    s_park_bytes -= s_park[i].bytes;
    s_park[i] = s_park[--s_npark];
}

static void park_clear(void)
{
    while (s_npark)
        park_drop(s_npark - 1);
}

/* Takes over the caller's references; 0: not parked (the caller releases them). */
static int park_put(uint64_t key, VkrImage *tex, VkImageView srv, size_t bytes)
{
    int i;
    if (!key || !tex || !srv || !park_enabled() || bytes > park_budget() / 4)
        return 0;
    for (i = 0; i < s_npark; i++)
        if (s_park[i].key == key)
            return 0;                   /* already parked: this copy goes */
    while (s_npark && (s_npark == PARK_MAX || s_park_bytes + bytes > park_budget())) {
        int old = 0;
        for (i = 1; i < s_npark; i++)
            if (s_park[i].seq < s_park[old].seq)
                old = i;
        park_drop(old);
    }
    s_park[s_npark].key = key;
    s_park[s_npark].tex = tex;
    s_park[s_npark].srv = srv;
    s_park[s_npark].bytes = bytes;
    s_park[s_npark].seq = ++s_park_seq;
    s_park_bytes += bytes;
    s_npark++;
    s_park_puts++;
    return 1;
}

/* Hands back the parked copy of this content, if there is one (the caller owns it). */
static int park_take(uint64_t key, VkrImage **tex, VkImageView *srv)
{
    int i;
    if (!key || !s_npark)
        return 0;
    for (i = 0; i < s_npark; i++)
        if (s_park[i].key == key) {
            *tex = s_park[i].tex;
            *srv = s_park[i].srv;
            s_park_bytes -= s_park[i].bytes;
            s_park[i] = s_park[--s_npark];
            s_park_hits++;
            return 1;
        }
    return 0;
}

static void release_tex(Tex *e)
{
    /* the game's own texture: orig_* when a hi-res or sharp-text copy was swapped in */
    e->pack_tex = NULL;
    if (e->content_key && (e->orig_tex ? e->orig_srv != NULL : e->srv != NULL) &&
        park_put(e->content_key, e->orig_tex ? e->orig_tex : e->tex,
                 e->orig_tex ? e->orig_srv : e->srv, e->content_bytes)) {
        if (e->orig_tex) {              /* the copy goes; the game's texture is parked */
            if (e->tex) vkr_image_release(e->tex);
        }
        e->orig_srv = VK_NULL_HANDLE;
        e->orig_tex = NULL;
        e->srv = VK_NULL_HANDLE;
        e->tex = NULL;
        e->content_key = 0;
        release_tex_snapshot(e);
        return;
    }
    /* views die with their images */
    if (e->tex) vkr_image_release(e->tex);
    if (e->orig_tex) vkr_image_release(e->orig_tex);
    e->orig_srv = VK_NULL_HANDLE;
    e->orig_tex = NULL;
    release_tex_snapshot(e);
    e->srv = VK_NULL_HANDLE;
    e->tex = NULL;
}

static void retain_tex_snapshot(Tex *e, uint8_t *snapshot, size_t bytes)
{
    int i, lru;
    if (bytes > MAX_TEX_SNAPSHOT_BYTES) {
        free(snapshot);
        return;
    }
    while (s_tex_snapshot_bytes > MAX_TEX_SNAPSHOT_BYTES - bytes) {
        lru = -1;
        for (i = 0; i < s_ntex; ++i)
            if (&s_tex[i] != e && s_tex[i].snapshot
                && (lru < 0 || s_tex[i].last_use < s_tex[lru].last_use))
                lru = i;
        if (lru < 0) {
            free(snapshot);
            return;
        }
        if (g_bruteforce_perf_counters_enabled)
            bruteforce_perf_record_texture_snapshot_eviction();
        release_tex_snapshot(&s_tex[lru]);
    }
    e->snapshot = snapshot;
    e->snapshot_bytes = bytes;
    s_tex_snapshot_bytes += bytes;
}

/* A slot for a texture: its old entry, a free one, or the least recently
 * used. */
static Tex *tex_slot(Tex *e)
{
    int i, lru = 0;
    if (e) {
        tex_index_remove(e);
        release_tex(e);
        return e;
    }
    if (s_ntex < MAX_TEX) {
        Tex *fresh = &s_tex[s_ntex++];
        fresh->index_next = 0;
        fresh->index_bucket = -1;
        fresh->indexed = 0;
        return fresh;
    }
    for (i = 1; i < s_ntex; i++)
        if (s_tex[i].last_use < s_tex[lru].last_use)
            lru = i;
    if (g_bruteforce_perf_counters_enabled)
        bruteforce_perf_record_texture_eviction();
    tex_index_remove(&s_tex[lru]);
    release_tex(&s_tex[lru]);
    return &s_tex[lru];
}

static void discard_tex(Tex *e)
{
    int index = (int)(e - s_tex);
    int last = s_ntex - 1;
    if (g_bruteforce_perf_counters_enabled)
        bruteforce_perf_record_texture_discard();
    tex_index_remove(e);
    release_tex(e);
    if (index != last) {
        tex_index_remove(&s_tex[last]);
        s_tex[index] = s_tex[last];
        tex_index_insert(&s_tex[index]);
    }
    memset(&s_tex[last], 0, sizeof s_tex[last]);
    s_ntex = last;
}

/* The controller pictures in the button prompts' style (issue #29 on the PC's d3d11_backend.c; Android and Linux,
 * issue #53): the Button Layout screen's Controller S (ui\\...\\player_profile\\button_config, DXT3 256x256) and the
 * Edit Profile / player join screens' controller (edit_profile bitmap 0), known by the hash of their bytes, are
 * drawn again by h2_button_layout.c (a DualShock 4, a DualSense, a Switch Pro Controller, Joy-Cons, key caps) at 4x.
 * Weak: a build without h2_button_layout.c (the servers) keeps the game's pictures. */
#define BTN_LAYOUT_HASH 0x31a557a50eb15e2dull
#define BTN_PROFILE_HASH 0x97181fe1a9bfb937ull
extern int h2_btn_style(void) __attribute__((weak));
extern const uint8_t *h2_btn_layout_image(int style, int *size) __attribute__((weak));
extern const uint8_t *h2_btn_profile_image(int style, int *size) __attribute__((weak));
extern const uint8_t *h2_btn_signin_image(int style, int duke, int *w, int *h) __attribute__((weak));
/* The player join screens' controllers (4way_multiplayer_signin\controller_signin bitmaps 1 and 2: a Controller S
 * and a Duke, 87 x 71 and 84 x 71 linear A8R8G8B8), drawn by h2_btn_signin_image at 4x. */
#define BTN_SIGNIN_S_HASH 0xc3770ca7a364c885ull
#define BTN_SIGNIN_DUKE_HASH 0xb2685b7c33185710ull

extern void h2_btn_prepare(int style) __attribute__((weak));     /* draws a style's pictures on a thread */
extern int h2_btn_ready(int style, int kind) __attribute__((weak));
static int s_btn_pending;       /* a cached picture waits for its drawing (Tex.btn_profile bit 7) */

static int btn_style_now(void) { return h2_btn_style ? h2_btn_style() : 0; }

/* kind: 0 Button Layout, 1 Edit Profile, 2 join screen Controller S, 3 join screen Duke */
static int btn_layout_build(int style, int kind, VkrImage **otex, VkImageView *osrv, unsigned *olevels)
{
    int w = 0, h = 0;
    unsigned levels = 0;
    VkrImage *im;
    const uint8_t *img = NULL;
    if (kind >= 2)
        img = h2_btn_signin_image ? h2_btn_signin_image(style, kind == 3, &w, &h) : NULL;
    else if (h2_btn_layout_image && h2_btn_profile_image) {
        img = kind ? h2_btn_profile_image(style, &w) : h2_btn_layout_image(style, &w);
        h = w;
    }
    if (!img || w <= 0 || h <= 0)
        return 0;
    while (((w > h ? w : h) >> levels) > 0) levels++;
    im = vkr_image_create((uint32_t)w, (uint32_t)h, levels, 1, VK_FORMAT_R8G8B8A8_UNORM,
                          VKR_IMG_SAMPLED | VKR_IMG_COLOR, 1);
    if (!im)
        return 0;
    vkr_image_upload(im, 0, 0, 0, 0, (uint32_t)w, (uint32_t)h, img, (uint32_t)w * 4);
    vkr_image_gen_mips(im);
    *otex = im;
    *osrv = im->view;
    *olevels = levels;
    return 1;
}

/* At a flip: when the style changed, the pictures are made again on their next use. */
static void btn_layout_check(void)
{
    static int seen = -1;
    int st = btn_style_now(), i, n = 0;
    if (st == seen) {
        if (!s_btn_pending || !h2_btn_ready)
            return;
        s_btn_pending = 0;                  /* pictures whose drawing has finished: made again on their next use */
        for (i = s_ntex - 1; i >= 0; --i)
            if (s_tex[i].btn_layout && (s_tex[i].btn_profile & 0x80)) {
                if (h2_btn_ready(st, s_tex[i].btn_profile & 3))
                    discard_tex(&s_tex[i]);
                else
                    s_btn_pending = 1;
            }
        return;
    }
    seen = st;
    s_btn_pending = 0;
    if (st && h2_btn_prepare)
        h2_btn_prepare(st);                 /* start drawing this style's pictures before a screen needs them */
    for (i = s_ntex - 1; i >= 0; --i)
        if (s_tex[i].btn_layout && s_tex[i].btn_layout != st + 1) {
            discard_tex(&s_tex[i]);
            n++;
        }
    if (n)
        fprintf(stderr, "[BUTTONS] controller pictures: style %d, %d cached copy(ies) dropped\n", st, n);
}

static void tex_reload_for_pack(int on)
{
    int i, n = 0;
    for (i = s_ntex - 1; i >= 0; --i) {
        Tex *e = &s_tex[i];
        if (e->unsupported || (!on && !e->hires))
            continue;
        discard_tex(e);
        n++;
    }
    s_tex_lod_extra = 0;
    fprintf(stderr, "[TEXPACK] hi-res textures %s: %d cached texture(s) reload\n", on ? "on" : "off", n);
    fflush(stderr);
}

static void set_tex_key(Tex *e, const Nv2aTexture *t, int cube, unsigned palette_entries,
                        unsigned uploaded_levels)
{
    e->offset = t->offset; e->w = t->width; e->h = t->height;
    e->color = t->color; e->pitch = t->pitch; e->cube = (uint8_t)cube;
    e->levels = t->levels; e->uploaded_levels = uploaded_levels;
    e->palette = t->palette; e->palette_entries = palette_entries;
    e->last_use = s_gen;
    tex_index_insert(e);
}

static int ensure_decode(size_t texels)
{
    if (texels <= s_decode_cap)
        return 1;
    if (texels > SIZE_MAX / sizeof *s_decode)
        return 0;
    free(s_decode);
    s_decode = (uint32_t *)malloc(texels * 4);
    s_decode_cap = s_decode ? texels : 0;
    return s_decode != NULL;
}

static int ensure_tex_probe(size_t bytes)
{
    uint8_t *probe;
    if (bytes <= s_tex_probe_cap)
        return 1;
    probe = (uint8_t *)realloc(s_tex_probe, bytes);
    if (!probe)
        return 0;
    s_tex_probe = probe;
    s_tex_probe_cap = bytes;
    return 1;
}

static void report_texture_copy_failure(GuestCopyResult result, uint32_t va,
                                        size_t bytes, int palette, int p8)
{
    static unsigned reports;
    const char *part = palette ? "palette" : "texture";
    if (!p8) {
        if (reports >= 32)
            return;
        ++reports;
    }
    if (result == GUEST_COPY_SHORT)
        fprintf(stderr, "[GPU-D3D11] %s%s allocation is too short for %zu bytes at 0x%08X\n",
                p8 ? "P8 " : "", part, bytes, va);
    else if (result == GUEST_COPY_UNREGISTERED)
        fprintf(stderr, "[GPU-D3D11] %s%s span at 0x%08X (%zu bytes) lacks registered bounds\n",
                p8 ? "P8 " : "", part, va, bytes);
    else if (result == GUEST_COPY_CHANGED)
        fprintf(stderr, "[GPU-D3D11] %s%s span at 0x%08X (%zu bytes) changed allocation"
                        " or mapping during the checked read\n",
                p8 ? "P8 " : "", part, va, bytes);
    else
        fprintf(stderr, "[GPU-D3D11] %s%s span at 0x%08X (%zu bytes) is not readable\n",
                p8 ? "P8 " : "", part, va, bytes);
    if (p8) {
        fflush(stderr);
        abort();
    }
}

static void mip_fallback(const char *reason, const Nv2aTexture *t, unsigned stage)
{
    static unsigned reports;
    if (reports++ < 32)
        fprintf(stderr, "[GPU-MIPS] stage %u texture 0x%08X format 0x%02X: %s%s\n",
                stage, t->offset, t->color, reason,
                reports == 32 ? " (further mip fallback reports suppressed)" : "");
}

static int mip_filter_requested(uint32_t filter)
{
    uint32_t min_filter = (filter >> 16) & 0xFFu;
    return min_filter >= 3 && min_filter <= 6;
}

typedef enum {
    TEX_UPLOAD_FAILED,
    TEX_UPLOAD_OK,
    TEX_UPLOAD_UNSUPPORTED
} TextureUploadResult;

/* DXT blocks go as BC1-3; the other supported formats use the compute or
 * reference CPU decoder. D3D subresources are ordered by face, then level. */
static TextureUploadResult upload(Tex *e, const Nv2aTexture *t, int cube,
                                  const GpuTextureLayout *layout,
                                  const uint8_t *source, const uint8_t *palette,
                                  unsigned palette_entries, const char **path)
{
    /* each subresource's data and row pitch (NULL: not uploaded), as D3D's initial data */
    struct { const void *data; uint32_t pitch; } init[GPU_TEXTURE_MAX_FACES * GPU_TEXTURE_MAX_LEVELS];
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t flags = VKR_IMG_SAMPLED | (cube ? VKR_IMG_CUBE : 0);
    int bc = 0;
    int dxt = (int)d3d8_format_dxt_block_bytes(t->color);
    unsigned face, level;
    int decoded_gpu = 0, attempted_gpu = 0;

    memset(init, 0, sizeof init);
    if (dxt && !t->pitch && (t->width & 3) == 0 && (t->height & 3) == 0) {
        /* BC1 with its 1-bit alpha (DXGI BC1_UNORM); vk_core decodes on upload where BC cannot be sampled */
        format = t->color == 0x0C ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK
               : t->color == 0x0E ? VK_FORMAT_BC2_UNORM_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
        bc = 1;
        for (face = 0; face < layout->faces; ++face)
            for (level = 0; level < layout->levels; ++level) {
                const GpuTextureSubresource *sub = &layout->subresource[face][level];
                unsigned index = level + face * layout->levels;
                init[index].data = source + sub->offset;
                init[index].pitch = (uint32_t)sub->row_pitch;
            }
        *path = "BC";
        s_st.tex_bc++;
    } else if (t->color == 0x12 && t->pitch >= t->width * 4) {
        format = VK_FORMAT_B8G8R8A8_UNORM;
        for (face = 0; face < layout->faces; ++face) {
            const GpuTextureSubresource *sub = &layout->subresource[face][0];
            unsigned index = face * layout->levels;
            init[index].data = source + sub->offset;
            init[index].pitch = (uint32_t)sub->row_pitch;
        }
        *path = "direct";
        s_st.tex_direct++;
    } else {
        if (s_tex_gpu && gpu_texture_decode_supported(t)) {
            attempted_gpu = 1;
            decoded_gpu = vkr_texture_decode(&s_texture_decoder, t, layout,
                                              source, layout->span, palette, palette_entries,
                                              &e->tex);
            if (!decoded_gpu)
                fprintf(stderr, "[GPU-D3D11] falling back to CPU texture decoding\n");
        }
        if (decoded_gpu) {
            format = VK_FORMAT_R8G8B8A8_UNORM;
            *path = "GPU";
            s_st.tex_gpu++;
        } else {
            size_t total_texels = 0, used_texels = 0;
            format = VK_FORMAT_B8G8R8A8_UNORM;
            for (face = 0; face < layout->faces; ++face)
                for (level = 0; level < layout->levels; ++level) {
                    const GpuTextureSubresource *sub = &layout->subresource[face][level];
                    size_t texels = (size_t)sub->width * sub->height;
                    if (texels > SIZE_MAX - total_texels)
                        return TEX_UPLOAD_FAILED;
                    total_texels += texels;
                }
            if (!ensure_decode(total_texels)) {
                fprintf(stderr, "[GPU-D3D11] cannot allocate CPU texture decode buffer\n");
                return TEX_UPLOAD_FAILED;
            }
            for (face = 0; face < layout->faces; ++face)
                for (level = 0; level < layout->levels; ++level) {
                    const GpuTextureSubresource *sub = &layout->subresource[face][level];
                    size_t texels = (size_t)sub->width * sub->height;
                    unsigned index = level + face * layout->levels;
                    Nv2aTexture image = *t;
                    if (t->color == 0x0B) {
                        if (!gpu_texture_decode_p8_cpu(layout, face, level, source, layout->span,
                                                       palette, palette_entries,
                                                       s_decode + used_texels, texels))
                            return TEX_UPLOAD_FAILED;
                    } else {
                        image.width = sub->width;
                        image.height = sub->height;
                        image.pitch = layout->storage == GPU_TEXTURE_LINEAR
                                    ? (uint32_t)sub->row_pitch : 0;
                        image.levels = 1;
                        if (!nv2a_backend_decode_texture_data(&image, source + sub->offset,
                                                               sub->size, s_decode + used_texels,
                                                               texels)) {
                            static unsigned failures;
                            if (failures++ < 10)
                                fprintf(stderr, "[GPU-D3D11] cannot decode texture format 0x%02X"
                                                " at 0x%08X%s\n", t->color, t->offset,
                                        failures == 10 ? " (further failures suppressed)" : "");
                            /* An attempted GPU decode may have failed transiently. */
                            return attempted_gpu ? TEX_UPLOAD_FAILED : TEX_UPLOAD_UNSUPPORTED;
                        }
                    }
                    init[index].data = s_decode + used_texels;
                    init[index].pitch = sub->width * 4;
                    used_texels += texels;
                }
            *path = "CPU";
            s_st.tex_cpu++;
        }
    }
    if (!decoded_gpu) {
        e->tex = bc ? vkr_image_create_bc(t->width, t->height, layout->levels, layout->faces, format, flags)
                    : vkr_image_create(t->width, t->height, layout->levels, layout->faces, format, flags, 1);
        if (!e->tex) {
            fprintf(stderr, "[GPU-VK] texture upload failed (%ux%u format %d)\n", t->width, t->height,
                    (int)format);
            return TEX_UPLOAD_FAILED;
        }
        for (face = 0; face < layout->faces; ++face)
            for (level = 0; level < layout->levels; ++level) {
                const GpuTextureSubresource *sub = &layout->subresource[face][level];
                unsigned index = level + face * layout->levels;
                if (init[index].data)
                    vkr_image_upload(e->tex, level, face, 0, 0, sub->width, sub->height,
                                     init[index].data, init[index].pitch);
            }
    }
    /* D3D made a cube or 2D view of every level; vk_core's sampled view is that (a cube for
     * VKR_IMG_CUBE images: vkr_texture_decode must create cube maps with VKR_IMG_CUBE) */
    e->srv = e->tex->view;
    if (!e->srv) {
        fprintf(stderr, "[GPU-VK] texture view creation failed\n");
        release_tex(e);
        return TEX_UPLOAD_FAILED;
    }
    s_st.uploads++;
    return TEX_UPLOAD_OK;
}

static int s_texture_hard_reject;

static VkImageView snapshot_bound_surface(Surf *s)
{
    int fresh = !s->sample_copy;
    if (!s->sample_copy) {
        /* the surface's own size, levels and format, sampled only */
        s->sample_copy = vkr_image_create(s->tex->w, s->tex->h, s->tex->levels, s->tex->layers,
                                          s->tex->format, VKR_IMG_SAMPLED, s->tex->samples);
        s->sample_copy_srv = s->sample_copy ? s->sample_copy->view : VK_NULL_HANDLE;
        if (!s->sample_copy || !s->sample_copy_srv) {
            fprintf(stderr, "[GPU-VK] color alias snapshot creation failed\n");
            if (s->sample_copy) vkr_image_release(s->sample_copy);
            s->sample_copy = NULL;
            s->sample_copy_srv = VK_NULL_HANDLE;
            return VK_NULL_HANDLE;
        }
    }
    /* VKR_SNAP_SHARE=1 (test, default off; <H2_DIR>/snapshare.txt switches it while running): draws in a row that each read the target they draw into (Halo 2's
     * screen-space effects, 2-8 a frame in a match) share one copy made before the first, instead of a copy each.
     * A copy ends the render pass: on a tiled GPU each stored the whole picture and its depth and loaded them
     * again, ~1.4 ms at 1600x720 on the Moto G 5G's Adreno 619 (11-15% of its GPU time in a match, 2026-12-14).
     * Each such draw then sees the picture without the others of its run, as engines with one screen grab a
     * frame do. Any other write to the target, or a new frame, makes a fresh copy. Off by default: in matches
     * (2026-12-14) a frame mostly made one copy (nothing to share); runs of 8 came only with water filling the
     * view, and the picture with sharing on was not yet compared there. */
    {
        static int share = -1;
        static unsigned checked_gen, frame_gen, frame_n, multi_frames, multi_reads, most;
        if (frame_gen != s_gen) {               /* reads of the bound target per frame: runs of them are water */
            if (frame_n >= 2) { multi_frames++; multi_reads += frame_n; }
            if (frame_n > most) most = frame_n;
            frame_gen = s_gen;
            frame_n = 0;
        }
        frame_n++;
        if (share < 0) { const char *e = getenv("VKR_SNAP_SHARE"); share = e && e[0] == '1'; }
        if (s_gen - checked_gen >= 300) {       /* every ~10 s: counts, and <H2_DIR>/snapshare.txt (0/1, test A/B) */
            const char *d = getenv("H2_DIR");
            char p[600];
            FILE *f;
            checked_gen = s_gen;
            if (d && snprintf(p, sizeof p, "%s/snapshare.txt", d) < (int)sizeof p && (f = fopen(p, "r"))) {
                int c = fgetc(f);
                fclose(f);
                if ((c == '0' || c == '1') && share != c - '0') {
                    share = c - '0';
                    fprintf(stderr, "[GPU-VK] target snapshot sharing %s\n", share ? "on" : "off");
                }
            }
            if (multi_frames || share)
                fprintf(stderr, "[GPU-VK] target snapshots: %u copies, %u draws shared one (sharing %s); "
                        "last ~10 s: %u frames read the target 2+ times (%u reads, most %u)\n",
                        s_st.snap_copies, s_st.snap_shared, share ? "on" : "off", multi_frames, multi_reads, most);
            multi_frames = multi_reads = most = 0;
        }
        if (share && !fresh && s->snap_gen == s_gen && s->snap_wserial == s->wserial && s->wserial) {
            s_snap_draw = s;
            s_st.snap_shared++;
            return s->sample_copy_srv;
        }
    }
    surf_resolve_raw(s);
    rs_targets(NULL, VK_NULL_HANDLE, NULL, VK_NULL_HANDLE);
    vkr_image_copy(s->sample_copy, 0, 0, 0, 0, s->tex, 0, 0, 0, 0, s->tex->w, s->tex->h);
    restore_targets();
    s->snap_wserial = s->wserial;
    s->snap_gen = s_gen;
    s_snap_draw = s;
    s_st.snap_copies++;
    return s->sample_copy_srv;
}

/* A GPU-owned overlap may not be read from stale guest bytes. An exact,
 * layout-compatible surface can be sampled after reconciling its guest
 * shadow; the currently bound target needs a separate ordered GPU copy. */
static int surf_order_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_SURF_ORDER");
        on = !(e && e[0] == '0');
    }
    return on && !rpz_ab_off(128);
}

/* NV2A cannot render into palettized or compressed formats. A gpu_dirty
 * surface overlapping one of these is a stale color-buffer record over
 * reused texture-cache memory (character skins, first-person arms).
 * G8B8 (0x28, 0x17) is here too: Halo 2 uses it for the water's ripple maps alone. Rejected, 4 of the 15
 * read as zero, and the lake flickered on The Great Journey (GitHub issue #64). */
static int texture_is_non_rt_format(uint32_t color)
{
    return color == 0x0B || color == 0x0C || color == 0x0E || color == 0x0F ||
           color == 0x28 || color == 0x17;
}

static int surface_exact_color_alias(const Surf *s, const Nv2aTexture *t, int cube)
{
    return !cube && (uint64_t)s->w * s->bpp <= s->pitch &&
           t->offset == s->va && t->width == s->w && t->height == s->h &&
           (t->pitch == s->pitch ||
            (t->color == 0x06 && !t->pitch && s->pitch == s->w * 4)) &&
           /* 0x1E: linear X8R8G8B8, the same bytes with alpha ignored.
            * XDK D3D samples a supersampled back buffer that way when its
            * Present filters it into the front buffer (Halo 2's disc
            * downloader); rejected, the front buffer stayed black. */
           ((s->bpp == 4 && (t->color == 0x12 || t->color == 0x06 || t->color == 0x1E ||
                             (t->color == 0x2E && !s_depth_texture))) ||
            (s->bpp == 2 && t->color == 0x11));
}

/* Clear a stale RT record when guest bytes have moved on (or cannot be
 * confirmed). Leave the bound target and an unchanged guest image alone. */
static void retire_stale_non_rt_overlap(Surf *s)
{
    int changed;
    if (!s || s == s_cur)
        return;
    changed = guest_surface_changed(s);
    if (changed != 0) {
        s->gpu_dirty = 0;
        s->guest_exact = 0;
        s->guest_check_gen = 0;
        s_st.tex_stale_surface++;
    }
}

static int d3d_readback_ex(uint32_t color_va, int present);

/* A texture that lies wholly inside a small GPU-newer color target that is
 * not its exact alias: the target's row is padded wider than the texture
 * (same address and pitch, 106 of 112 pixels used). Halo 2's disc downloader
 * renders its button hints and the selection bar into such targets (106x32
 * in 112x32, 71x32 in 80x32, 280x22 in 288x22) and draws them as textures;
 * rejected, the A/B hints and the highlight never appeared. Put the target's
 * pixels back in guest memory and let the texture load from there, at its
 * own size. Bounded to small targets, where a readback costs nothing. */
static int pull_small_overlap(Surf *s, uint64_t start, uint64_t end)
{
    uint64_t lo = s->va, hi = (uint64_t)s->va + (uint64_t)s->pitch * s->h;
    if (s == s_cur || !s->gpu_dirty || s->pitch * s->h > (1u << 20))
        return 0;
    if (start < lo || end > hi)
        return 0;
    {   /* test: RECOMP_GPU_SMALL_READBACK_OLD=1, the readback as before 2026-11-24 (presented, may go async) */
        static int old = -1;
        static uint8_t *keep;           /* the shadow, then the guest's bytes: what the CPU wrote is where they differ */
        static size_t keep_size;
        size_t row = surf_guest_row(s), bytes = row * s->h, i;
        uint32_t y;
        int merge = 0;
        if (old < 0) old = getenv("RECOMP_GPU_SMALL_READBACK_OLD") != NULL;
        /* The title wrote into the target after the GPU drew it: the disc downloader's button hints are a glow from the
         * GPU with the words put in by the CPU, and the readback wiped the words. Those pixels stay the CPU's. */
        if (s->guest_shadow && s->guest_shadow_bytes == bytes && s->bpp && guest_surface_changed(s) == 1) {
            if (keep_size < bytes * 2) {
                uint8_t *p = (uint8_t *)realloc(keep, bytes * 2);
                if (p) { keep = p; keep_size = bytes * 2; }
            }
            if (keep_size >= bytes * 2) {
                memcpy(keep, s->guest_shadow, bytes);
                for (y = 0; y < s->h; ++y)
                    memcpy(keep + bytes + y * row, s_surface_probe + (size_t)y * s->pitch, row);
                merge = 1;
            }
        }
        if (!d3d_readback_ex(s->va, old))
            return 0;
        if (merge && !s->gpu_dirty && s->guest_shadow && s->guest_shadow_bytes == bytes) {
            for (i = 0; i + s->bpp <= bytes; i += s->bpp)       /* keep = the GPU's pixel, or the CPU's where it wrote */
                if (!memcmp(keep + i, keep + bytes + i, s->bpp))
                    memcpy(keep + i, s->guest_shadow + i, s->bpp);
                else
                    memcpy(keep + i, keep + bytes + i, s->bpp);
            checked_write_guest_surface(s, keep, row);
            s->guest_exact = 0;
            s->guest_check_gen = 0;     /* the GPU's copy lacks those pixels: the next sync uploads them */
        }
        return 1;
    }
}

/* The texture is another surface's exact twin, drawn after s: that one owns every texel, and s is an older record
 * over reused memory. Halo 2's 320x240 glow step lies inside a 512x512 target drawn before it; pulling that one back
 * cost 50 ms of waiting for the GPU per draw on a Mali-G57 (The Heretic's opening), for pixels nobody read.
 * test: RECOMP_GPU_PULL_OLDER=1, as before 2026-12-25. */
static int newer_exact_alias(const Surf *s, const Nv2aTexture *t, int cube)
{
    static int off = -1;
    int i;
    if (off < 0) off = getenv("RECOMP_GPU_PULL_OLDER") != NULL;
    if (off || cube || !s->wserial || t->color == 0x2E || !surf_order_enabled())
        return 0;
    for (i = 0; i < s_nsurf; ++i) {
        const Surf *e = &s_surf[i];
        if (e != s && e->tex && e->gpu_dirty && !e->alias_uncertain && e->wserial > s->wserial &&
            surface_exact_color_alias(e, t, cube) && surf_identity_current(e))
            return 1;
    }
    return 0;
}

/* gpu_texture_layout, remembered: a layout is 2.5 KB of table that depends on the texture's shape alone, and a level uses
 * a few dozen shapes thousands of times a frame. NULL: not a valid layout. Good until the next call. */
static const GpuTextureLayout *tex_layout_of(const Nv2aTexture *t, int faces, int mips)
{
    static struct { uint32_t k[6]; int ok; GpuTextureLayout l; } memo[128];
    uint32_t k[6] = { t->color | 0x80000000u, t->width | t->height << 16, t->pitch, t->levels, (uint32_t)faces, (uint32_t)(mips != 0) };
    uint32_t h = (k[0] * 31u ^ k[1] * 0x9E3779B1u ^ k[2] * 0x85EBCA77u ^ k[3] * 0xC2B2AE3Du ^ k[4] * 97u ^ k[5]);
    h = (h ^ h >> 15 ^ h >> 7) & 127u;
    if (memcmp(memo[h].k, k, sizeof k)) {
        memcpy(memo[h].k, k, sizeof k);
        memo[h].ok = gpu_texture_layout(t, faces, mips, &memo[h].l);
    }
    return memo[h].ok ? &memo[h].l : NULL;
}

/* A color surface nothing has drawn for two seconds, over memory the CPU has written since: a movie decodes into
 * the memory of a finished effect's surface. Its record then said "raced" at every picture and each one was
 * rejected: the title's attract movie stayed a plain grey screen (2026-12-29). The CPU's bytes are the newer ones. */
static int retire_old_overwritten(Surf *s, const Nv2aTexture *t)
{
    if (s == s_cur || !s->gpu_dirty || s_gen - s->write_gen < 120u ||
        t->color == 0x2E || t->color == 0x2F || t->color == 0x30 || t->color == 0x31)
        return 0;
    s->gpu_dirty = 0;
    s->guest_exact = 0;
    s->guest_check_gen = 0;
    s_st.tex_stale_surface++;
    return 1;
}

static int color_texture_alias(const Nv2aTexture *t, int cube,
                               const GpuTextureLayout *layout,
                               VkImageView *view)
{
    /* Textures that touch no surface at all (nearly all of them): true until a surface comes, goes or moves. Asked for
     * every texture of every draw, the walk over all surfaces was 5% of the drawing thread. */
    static struct { uint64_t span, mapped; uint32_t va, rev; } clear_of[512];
    const uint32_t slot = (t->offset >> 7 ^ t->offset >> 16) & 511u;
    uint64_t start = t->offset, end = start + layout->span, phys = 0;
    int physical;
    int i, touched = 0, overlaps = 0, dirty_overlap = 0;
    Surf *exact = NULL;
    static unsigned rejected;
    int why = 0, bad = -1, other_bad = -1, sync_bad = -1;
    uint64_t newest_other = 0, newest_sync = 0;

    *view = NULL;
    if (clear_of[slot].rev == s_surf_rev && clear_of[slot].va == t->offset && clear_of[slot].span == layout->span &&
        clear_of[slot].mapped == xbox_GetMappedSize())
        return 0;
    physical = physical_range(start, layout->span, &phys);
    for (i = 0; i < s_nsurf; ++i) {
        Surf *s = &s_surf[i];
        uint64_t span, surface_end, surface_phys = 0;
        int sp, overlap, sync;
        if (!s->tex)
            continue;
        span = (uint64_t)(s->h - 1) * s->pitch + surf_guest_row(s);
        surface_end = (uint64_t)s->va + span;
        sp = physical_range(s->va, span, &surface_phys);
        /* VA overlap, or a known physical alias. A failed physical_range
         * is unknown, not a hit (it used to make every texture overlap
         * every unmapped or overflowed surface). */
        overlap = (start < surface_end && (uint64_t)s->va < end);
        if (!overlap && physical > 0 && sp > 0)
            overlap = (phys < surface_phys + span &&
                       surface_phys < phys + layout->span);
        if (!overlap)
            continue;
        touched = 1;
        if (!surf_identity_current(s)) {
            uint32_t remaining;
            if (s->identity.layout == xbox_MemoryLayoutGeneration() &&
                s->identity.allocation &&
                !guest_allocation_identity(t->offset, &remaining))
                { why = 0; bad = s_nsurf > i ? i : -1; goto reject; }
            continue;
        }
        if (s->alias_uncertain)
            { why = 1; bad = s_nsurf > i ? i : -1; goto reject; }
        ++overlaps;
        if (surface_exact_color_alias(s, t, cube))
            exact = s;
        else
            s_st.overlap_rtt++;
        sync = exact == s && surf_fast_enabled() ? sync_drawn_surface(s) : sync_guest_surface(s, !surf_fast_enabled());
        if (sync != 1) {
            /* Exact color-buffer alias: sync 2 keeps the GPU frame after a
             * guest race; sync 0 cannot read guest. Sample the GPU view
             * so this pass still runs, instead of rejecting the draw. */
            if (exact == s && (s->gpu_dirty || s->srv))
                ;
            else if (texture_is_non_rt_format(t->color)) {
                retire_stale_non_rt_overlap(s);
                continue;
            } else if (sync == 2 && exact != s && retire_old_overwritten(s, t)) {
                continue;
            } else if (sync == 2 && s->gpu_dirty && s->wserial && surf_order_enabled() &&
                       !surface_exact_color_alias(s, t, cube)) {
                /* perf10: a partial overlap whose guest bytes raced its own
                 * GPU work. Defer the verdict: if an exact color alias of
                 * this texture was written after it (write order, as xemu
                 * evicts an older overlapping surface when a newer one is
                 * bound), the exact surface owns every texel and the older
                 * record cannot matter. Halo 2 reuses the same memory for
                 * its glow/bloom chain (0x82B2B000 128x128 over the previous
                 * frame's 0x82B31800 160x120; 0x82C1B000 640x480 over
                 * 0x82C66000 320x240), which rejected those passes every
                 * frame (alias:sync_failed, stage read as 0). */
                if (s->wserial > newest_sync) { newest_sync = s->wserial; sync_bad = i; }
                continue;
            } else if (exact != s && s->gpu_dirty && newer_exact_alias(s, t, cube)) {
                if (s->wserial > newest_other) { newest_other = s->wserial; other_bad = i; }
                continue;
            } else if (exact != s && pull_small_overlap(s, start, end)) {
                continue;
            } else {
                why = 2; bad = s_nsurf > i ? i : -1; goto reject;
            }
        }
        /* DXT/P8 cannot be an RT. A leftover gpu_dirty surface over this
         * memory is stale texture-cache reuse, not a live color target. */
        if (exact != s && s->gpu_dirty && texture_is_non_rt_format(t->color)) {
            retire_stale_non_rt_overlap(s);
            continue;
        }
        if (exact != s && s->gpu_dirty && newer_exact_alias(s, t, cube)) {
            if (s->wserial > newest_other) { newest_other = s->wserial; other_bad = i; }
            continue;
        }
        if (exact != s && s->gpu_dirty && pull_small_overlap(s, start, end))
            continue;
        if (s->gpu_dirty)
            ++dirty_overlap;
        if (exact != s && s->gpu_dirty) {
            if (surf_order_enabled()) {
                uint64_t w = s->wserial ? s->wserial : UINT64_MAX;
                if (w > newest_other) newest_other = w;
                other_bad = i;
            } else
            { why = 3; bad = s_nsurf > i ? i : -1; goto reject; }
        }
    }
    if (!touched) {
        clear_of[slot].va = t->offset;
        clear_of[slot].span = layout->span;
        clear_of[slot].mapped = xbox_GetMappedSize();
        clear_of[slot].rev = s_surf_rev;
        return 0;
    }
    if (newest_sync) {
        /* Depth formats keep the old verdict: a color record at a shadow
         * map's address is not its depth, so it must not win by order. */
        if (!exact || t->color == 0x2E || exact->wserial <= newest_sync)
            { why = 2; bad = sync_bad; goto reject; }
        s_order_wins++;
        s_sync_order_wins++;
    }
    if (newest_other) {
        if (!exact || newest_other == UINT64_MAX || exact->wserial <= newest_other)
            { why = 3; bad = other_bad; goto reject; }
        s_order_wins++;
    }
    /* dirty_overlap includes the exact match. The exact surface being
     * GPU-dirty is why we want to sample it (the GPU copy is current).
     * Only a dirty *other* overlapping surface is "beside" it. Counting
     * the exact surface itself as a blocker dropped ~69k lighting draws
     * per window (black council / Outskirts regions) after texture-rejected
     * batches stopped falling back to the CPU. */
    {
        int dirty_beside = dirty_overlap - (exact && exact->gpu_dirty ? 1 : 0);
        if (exact && (overlaps == 1 || !dirty_beside || newest_other)) {
            if (s_tex_strict_bounds) {
                GpuTextureLayout base;
                uint32_t remaining;
                uint64_t id = xbox_GuestBoundsIdentity(t->offset, &remaining);
                if (!gpu_texture_layout(t, 1, 0, &base) || !id || base.span > remaining)
                    { why = 5; bad = s_nsurf > i ? i : -1; goto reject; }
            }
            if (exact->msaa_dirty) {
                s_st.msaa_resolve_samples++;
#ifdef RECOMP_DEBUG_TOOLS
                debug_note("msaa_resolve", exact == s_cur ? "bound" : "unbound",
                           exact->va, exact->w, exact->h, exact->bpp,
                           exact->msaa_count);
#endif
                surf_resolve(exact);
            }
            *view = exact == s_cur ? snapshot_bound_surface(exact) : exact->srv;
            if (!*view)
                { why = 6; bad = s_nsurf > i ? i : -1; goto reject; }
            s_st.rtt++;
            return 1;
        }
        if (dirty_beside)
            { why = 4; bad = s_nsurf > i ? i : -1; goto reject; }
    }
    return 0;
reject:
    s_arej[why]++;
#ifdef RECOMP_DEBUG_TOOLS
    {
        static const char *const arej_name[7] = {
            "allocation_gone", "alias_uncertain", "sync_failed", "dirty_non_exact",
            "dirty_beside_exact", "strict_bounds", "no_view"
        };
        const char *nm = (why >= 0 && why < 7) ? arej_name[why] : "alias";
        debug_note_set_block(bad >= 0 && bad < s_nsurf ? &s_surf[bad] : NULL);
        debug_note("alias", nm, t->offset, t->width, t->height, t->color, (uint32_t)why);
    }
#endif
    {
        static unsigned detailed;
        if (detailed < 40) {
            const Surf *o = bad >= 0 && bad < s_nsurf ? &s_surf[bad] : NULL;
            ++detailed;
            fprintf(stderr, "[ALIAS] why=%d tex %08X %ux%u pitch %u fmt %02X cube %d levels %u"
                            " | surf %08X %ux%u pitch %u bpp %u dirty %d uncertain %d cur %d\n",
                    why, t->offset, t->width, t->height, t->pitch, t->color, cube, t->levels,
                    o ? o->va : 0, o ? o->w : 0, o ? o->h : 0, o ? o->pitch : 0, o ? o->bpp : 0,
                    o ? o->gpu_dirty : -1, o ? o->alias_uncertain : -1, o ? o == s_cur : -1);
        }
    }
    if (rejected < 32) {
        ++rejected;
        fprintf(stderr, "[GPU-D3D11] color texture alias at %08X is conflicting,"
                        " ambiguous or unsafe; draw rejected%s\n", t->offset,
                rejected == 32 ? " (further reports suppressed)" : "");
    }
    return -1;
}

/* A previously uploaded view of this descriptor, ignoring guest-identity
 * checks. Used when a color-alias or copy reject would otherwise drop a
 * whole character mesh. Never returns an unsupported placeholder. */
static VkImageView tex_stale_view(const Nv2aTexture *t, int cube,
                                               unsigned levels, unsigned *mip_levels)
{
    Tex *best;
    int i;
    unsigned pal = 0;
    if (!t || !t->width || !t->height)
        return NULL;
    if (t->color == 0x0B)
        pal = nv2a_p8_palette_entries(t->palette_entries);
    best = tex_descriptor_find(t, cube, pal, levels ? levels : 1, NULL);
    if (best && (!best->srv || best->unsupported))
        best = NULL;
    if (!best) {
        /* Same address and size, any palette or mip count. Pick the last
         * used view so a mid-frame identity reject can still draw the mesh. */
        for (i = 0; i < s_ntex; ++i) {
            Tex *e = &s_tex[i];
            if (!e->srv || e->unsupported)
                continue;
            if (e->offset != t->offset || e->w != t->width || e->h != t->height ||
                e->color != t->color || e->cube != (uint8_t)cube)
                continue;
            if (t->pitch && e->pitch && e->pitch != t->pitch)
                continue;
            if (!best || e->last_use >= best->last_use)
                best = e;
        }
    }
    if (!best)
        return NULL;
    best->last_use = s_gen;
    if (mip_levels)
        *mip_levels = tex_levels_out(best);
    s_st.tex_stale_fallback++;
    return best->srv;
}

static const char *s_tex_fail;
static int s_texture_soft_reject;

/* ---- crisp text
 *
 * Halo 2 draws all its text from one glyph cache, a 256x256 LIN_A4R4G4B4 texture
 * the game fills with each font's small glyph bitmaps (made for 480p). Drawn at
 * 1080p they were enlarged with bilinear filtering: blurry letters with the
 * glyphs' stair steps under the blur. Whenever the game changes the cache, this
 * builds a 4x copy: alpha enlarged with a smooth (Catmull-Rom) filter, then its
 * edges steepened around half coverage, which is how distance-field text keeps
 * curves clean and sharp at any size; colour enlarged bilinearly. It is drawn in
 * place of the cache (lod_extra 2, like a texture-pack replacement), with mips.
 * RECOMP_GPU_SHARP_TEXT=0 turns it off. */
static int sharp_text_mode(void)              /* 0 off, 1 edge model (glyph_cache_build), 2 the first version */
{
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("RECOMP_GPU_SHARP_TEXT");
        mode = !e || !e[0] ? 1 : e[0] == '0' ? 0 : e[0] == '2' ? 2 : 1;
    }
    return mode;
}
static int sharp_text_enabled(void) { return sharp_text_mode() != 0; }

/* Cubic B-spline: smooths across the glyphs' one-texel stair steps (an interpolating
 * filter would keep them), so the steepened edge follows the letter's curve. */
static float bspline(float p0, float p1, float p2, float p3, float t)
{
    float t2 = t * t, t3 = t2 * t;
    return (p0 * (1 - t) * (1 - t) * (1 - t) + p1 * (3 * t3 - 6 * t2 + 4) +
            p2 * (-3 * t3 + 3 * t2 + 3 * t + 1) + p3 * t3) / 6.0f;
}

static int sharp_text_build(const uint8_t *src, uint32_t pitch, VkrImage **otex,
                            VkImageView *osrv, unsigned *olevels)
{
    enum { N = 256, S = 4, M = N * S };
    const float steep = 4.5f;                   /* edge width about a quarter of a source texel */
    float *a, *r, *g, *b;
    uint8_t *out;
    VkrImage *tex = NULL;
    VkImageView srv = VK_NULL_HANDLE;
    int x, y, i, j;
    if (pitch < N * 2)
        return 0;
    a = (float *)malloc(sizeof(float) * N * N * 4);
    out = (uint8_t *)malloc((size_t)M * M * 4);
    if (!a || !out) {
        free(a); free(out);
        return 0;
    }
    r = a + N * N; g = r + N * N; b = g + N * N;
    for (y = 0; y < N; y++)
        for (x = 0; x < N; x++) {
            const uint8_t *p = src + (size_t)y * pitch + (size_t)x * 2;
            unsigned v = p[0] | p[1] << 8;
            a[y * N + x] = (float)(v >> 12) / 15.0f;
            r[y * N + x] = (float)((v >> 8) & 15) / 15.0f;
            g[y * N + x] = (float)((v >> 4) & 15) / 15.0f;
            b[y * N + x] = (float)(v & 15) / 15.0f;
        }
    for (y = 0; y < M; y++) {
        float sy = (y + 0.5f) / S - 0.5f;
        int y0 = (int)floorf(sy);
        float ty = sy - y0;
        int ys[4];
        for (j = 0; j < 4; j++) {
            int v = y0 - 1 + j;
            ys[j] = v < 0 ? 0 : v >= N ? N - 1 : v;
        }
        for (x = 0; x < M; x++) {
            float sx = (x + 0.5f) / S - 0.5f;
            int x0 = (int)floorf(sx);
            float tx = sx - x0, col[4], al, cr, cg, cb;
            int xs[4], xa, xb, ya, yb;
            uint8_t *o = out + ((size_t)y * M + x) * 4;
            for (i = 0; i < 4; i++) {
                int v = x0 - 1 + i;
                xs[i] = v < 0 ? 0 : v >= N ? N - 1 : v;
            }
            for (j = 0; j < 4; j++)
                col[j] = bspline(a[ys[j] * N + xs[0]], a[ys[j] * N + xs[1]], a[ys[j] * N + xs[2]],
                                 a[ys[j] * N + xs[3]], tx);
            al = bspline(col[0], col[1], col[2], col[3], ty);
            al = (al - 0.5f) * steep + 0.5f;
            al = al < 0.0f ? 0.0f : al > 1.0f ? 1.0f : al;
            xa = xs[1]; xb = xs[2]; ya = ys[1]; yb = ys[2];
#define BIL(c) ((c[ya * N + xa] * (1 - tx) + c[ya * N + xb] * tx) * (1 - ty) + \
                (c[yb * N + xa] * (1 - tx) + c[yb * N + xb] * tx) * ty)
            cr = BIL(r); cg = BIL(g); cb = BIL(b);
#undef BIL
            o[0] = (uint8_t)(cr * 255.0f + 0.5f);
            o[1] = (uint8_t)(cg * 255.0f + 0.5f);
            o[2] = (uint8_t)(cb * 255.0f + 0.5f);
            o[3] = (uint8_t)(al * 255.0f + 0.5f);
        }
    }
    free(a);
    /* the full mip chain (1024 down to 1: 11 levels), generated from level 0 */
    tex = vkr_image_create(M, M, 11, 1, VK_FORMAT_R8G8B8A8_UNORM, VKR_IMG_SAMPLED | VKR_IMG_COLOR, 1);
    if (!tex) {
        free(out);
        return 0;
    }
    vkr_image_upload(tex, 0, 0, 0, 0, M, M, out, M * 4);
    free(out);
    srv = tex->view;
    if (!srv) {
        vkr_image_release(tex);
        return 0;
    }
    vkr_image_gen_mips(tex);
    {
        static unsigned builds;
        if (++builds <= 3 || builds % 100 == 0)
            fprintf(stderr, "[GPU-D3D11] crisp text: glyph cache rebuilt at 1024x1024 (%u times)\n", builds);
    }
    *otex = tex;
    *osrv = srv;
    *olevels = 11;                              /* 1024 down to 1 */
    return 1;
}

/* ---- the glyph cache at 4x, letter edges redrawn (issue #17)
 *
 * The game's glyph bitmaps are 4-bit coverage made for 480p. sharp_text_build enlarged the whole cache and
 * steepened alpha by a fixed factor around half coverage: an edge whose coverage rose slowly stayed soft, one that
 * rose fast went hard, and thin strokes lost weight, so text read soft and pale at 2x and above. This keeps one
 * 1024x1024 copy for the life of the device and, when the game adds letters, redraws only the region that changed
 * (the game clears a one-texel border round every letter it places, so a region is whole letters):
 *  - coverage and its gradient come from a cubic B-spline of the 4-bit alpha (smooths the bitmaps' stair steps);
 *  - where the region holds a real edge (empty and solid texels both within reach) the edge is put where the
 *    smoothed coverage crosses one half and drawn with a one-texel anti-aliased ramp whatever its slope:
 *    the distance to the edge is (coverage - 1/2) / |gradient|, the way distance-field text is drawn;
 *  - elsewhere (thin strokes that never reach full coverage, soft icon glows) coverage is kept as it is;
 *  - colour (white for text, the button icons' own colours) is enlarged bilinearly.
 * Mips are regenerated after each update (1x and 2x sample the smaller levels). */
static VkrImage *s_gc_tex;
static VkImageView s_gc_srv;
static VkDevice s_gc_dev;
static uint8_t *s_gc_rgba;                      /* 1024x1024 RGBA, what s_gc_tex holds */
static uint16_t s_gc_prev[256 * 256];           /* the cache as last drawn */
static int s_gc_have;

static void glyph_cache_reset(void)
{
    if (s_gc_tex) vkr_image_release(s_gc_tex);     /* its view goes with it */
    s_gc_srv = VK_NULL_HANDLE;
    s_gc_tex = NULL;
    s_gc_dev = VK_NULL_HANDLE;
    s_gc_have = 0;
}

/* B-spline weights and their derivatives for fraction t */
static void bspline_w(float t, float w[4], float d[4])
{
    float t2 = t * t, t3 = t2 * t, u = 1 - t;
    w[0] = u * u * u / 6.0f;
    w[1] = (3 * t3 - 6 * t2 + 4) / 6.0f;
    w[2] = (-3 * t3 + 3 * t2 + 3 * t + 1) / 6.0f;
    w[3] = t3 / 6.0f;
    d[0] = -u * u / 2.0f;
    d[1] = (9 * t2 - 12 * t) / 6.0f;
    d[2] = (-9 * t2 + 6 * t + 3) / 6.0f;
    d[3] = t2 / 2.0f;
}

static void glyph_cache_draw(const uint16_t *c, int x0, int y0, int x1, int y1)  /* source texels [x0,x1) [y0,y1) */
{
    enum { N = 256, S = 4, M = N * S };
    int x, y, i, j;
    for (y = y0 * S; y < y1 * S; y++) {
        float sy = (y + 0.5f) / S - 0.5f, wy[4], dy[4], ty;
        int iy = (int)floorf(sy), ys[4];
        ty = sy - iy;
        bspline_w(ty, wy, dy);
        for (j = 0; j < 4; j++) {
            int v = iy - 1 + j;
            ys[j] = v < 0 ? 0 : v >= N ? N - 1 : v;
        }
        for (x = x0 * S; x < x1 * S; x++) {
            float sx = (x + 0.5f) / S - 0.5f, wx[4], dx[4], tx, a = 0, ax = 0, ay = 0, lo = 1, hi = 0, al;
            float cr, cg, cb;
            int ix = (int)floorf(sx), xs[4], xa, xb, ya, yb;
            uint8_t *o = s_gc_rgba + ((size_t)y * M + x) * 4;
            tx = sx - ix;
            bspline_w(tx, wx, dx);
            for (i = 0; i < 4; i++) {
                int v = ix - 1 + i;
                xs[i] = v < 0 ? 0 : v >= N ? N - 1 : v;
            }
            for (j = 0; j < 4; j++)
                for (i = 0; i < 4; i++) {
                    float v = (float)(c[ys[j] * N + xs[i]] >> 12) / 15.0f;
                    a += wx[i] * wy[j] * v;
                    ax += dx[i] * wy[j] * v;
                    ay += wx[i] * dy[j] * v;
                    if (v < lo) lo = v;
                    if (v > hi) hi = v;
                }
            if (lo <= 2.0f / 15.0f && hi >= 13.0f / 15.0f) {
                /* an edge: distance to the half-coverage line in output texels, a one-texel ramp */
                float g = sqrtf(ax * ax + ay * ay);
                al = g > 1e-4f ? 0.5f + (a - 0.5f) / g * (float)S : (a >= 0.5f ? 1.0f : 0.0f);
            } else {
                al = a;
            }
            al = al < 0.0f ? 0.0f : al > 1.0f ? 1.0f : al;
            xa = xs[1]; xb = xs[2]; ya = ys[1]; yb = ys[2];
#define GC_CH(v, sh) ((float)(((v) >> (sh)) & 15) / 15.0f)
#define GC_BIL(sh) ((GC_CH(c[ya * N + xa], sh) * (1 - tx) + GC_CH(c[ya * N + xb], sh) * tx) * (1 - ty) + \
                    (GC_CH(c[yb * N + xa], sh) * (1 - tx) + GC_CH(c[yb * N + xb], sh) * tx) * ty)
            cr = GC_BIL(8); cg = GC_BIL(4); cb = GC_BIL(0);
#undef GC_BIL
#undef GC_CH
            o[0] = (uint8_t)(cr * 255.0f + 0.5f);
            o[1] = (uint8_t)(cg * 255.0f + 0.5f);
            o[2] = (uint8_t)(cb * 255.0f + 0.5f);
            o[3] = (uint8_t)(al * 255.0f + 0.5f);
        }
    }
}

static int glyph_cache_build(const uint8_t *src, uint32_t pitch, VkrImage **otex,
                             VkImageView *osrv, unsigned *olevels)
{
    enum { N = 256, S = 4, M = N * S, MARGIN = 3 };
    static uint16_t cur[N * N];
    int x, y, x0 = N, y0 = N, x1 = -1, y1 = -1;
    if (pitch < N * 2)
        return 0;
    if (s_gc_dev != s_dev)
        glyph_cache_reset();
    if (!s_gc_rgba && !(s_gc_rgba = (uint8_t *)calloc((size_t)M * M, 4)))
        return 0;
    if (!s_gc_tex) {
        /* 1024x1024 with the full mip chain (11 levels) */
        s_gc_tex = vkr_image_create(M, M, 11, 1, VK_FORMAT_R8G8B8A8_UNORM, VKR_IMG_SAMPLED | VKR_IMG_COLOR, 1);
        if (!s_gc_tex)
            return 0;
        s_gc_srv = s_gc_tex->view;
        if (!s_gc_srv) {
            glyph_cache_reset();
            return 0;
        }
        s_gc_dev = s_dev;
        s_gc_have = 0;
    }
    for (y = 0; y < N; y++)
        memcpy(cur + y * N, src + (size_t)y * pitch, N * 2);
    if (!s_gc_have) {
        x0 = y0 = 0;
        x1 = y1 = N;
    } else {
        for (y = 0; y < N; y++) {
            const uint16_t *a = cur + y * N, *b = s_gc_prev + y * N;
            if (!memcmp(a, b, N * 2))
                continue;
            for (x = 0; x < N; x++)
                if (a[x] != b[x]) {
                    if (x < x0) x0 = x;
                    if (x + 1 > x1) x1 = x + 1;
                }
            if (y < y0) y0 = y;
            if (y + 1 > y1) y1 = y + 1;
        }
        if (x1 > x0) {                       /* the filter reaches two texels: neighbours of a change change too */
            x0 = x0 > MARGIN ? x0 - MARGIN : 0;
            y0 = y0 > MARGIN ? y0 - MARGIN : 0;
            x1 = x1 + MARGIN < N ? x1 + MARGIN : N;
            y1 = y1 + MARGIN < N ? y1 + MARGIN : N;
        }
    }
    if (x1 > x0 && y1 > y0) {
        uint32_t bx = (uint32_t)(x0 * S), by = (uint32_t)(y0 * S);
        uint32_t bw = (uint32_t)((x1 - x0) * S), bh = (uint32_t)((y1 - y0) * S);
        glyph_cache_draw(cur, x0, y0, x1, y1);
        vkr_image_upload(s_gc_tex, 0, 0, bx, by, bw, bh, s_gc_rgba + ((size_t)by * M + bx) * 4, M * 4);
        vkr_image_gen_mips(s_gc_tex);
        memcpy(s_gc_prev, cur, sizeof cur);
        s_gc_have = 1;
        {
            static unsigned builds;
            if (++builds <= 3 || builds % 200 == 0)
                fprintf(stderr, "[GPU-D3D11] crisp text: glyph cache region %dx%d redrawn at 4x (%u times)\n",
                        x1 - x0, y1 - y0, builds);
        }
    }
    vkr_image_ref(s_gc_tex);                /* the caller's reference (release_tex drops it) */
    *otex = s_gc_tex;
    *osrv = s_gc_srv;
    *olevels = 11;
    return 1;
}

/* The view a stage samples, and the size its texel-space coordinates are
 * divided by (*tw, *th). */
/* A cached texture whose hi-res replacement was still loading (tex_pack.c): asked again on each
 * use until it is there, then swapped in, the game's own texture kept for alpha-kill stages. */
static void tex_pack_retry(Tex *e)
{
    VkrImage *ptex;
    VkImageView psrv;
    unsigned plevels, pextra;
    int found;
    if (!e->pack_pending || e->hires)
        return;
    if (!texpack_enabled()) {
        e->pack_pending = 0;
        return;
    }
    found = vkr_texpack_lookup(e->pack_hash, e->w, e->h, e->cube, &ptex, &plevels, &pextra);
    if (found == 2)
        return;
    e->pack_pending = 0;
    if (found != 1 || !ptex)
        return;
    psrv = ptex->view;
    e->orig_tex = e->tex;
    e->orig_srv = e->srv;
    e->orig_levels = e->uploaded_levels ? e->uploaded_levels : 1;
    e->tex = ptex;
    e->pack_tex = ptex;
    e->srv = psrv;
    e->hires = 1;
    e->lod_extra = (uint8_t)pextra;
    e->view_levels = plevels;
    s_st.tex_hires++;
}

/* The pack is over its memory limit, or was read anew (vk_tex_pack.c trim, texpack_enabled): the cached textures not
 * drawn for `frames` go back to the game's own, and ask for the replacement again when they are drawn. */
void tex_pack_let_go(unsigned frames)
{
    int i;
    for (i = 0; i < s_ntex; i++) {
        Tex *e = &s_tex[i];
        if (!e->hires || !e->pack_tex || e->pack_tex != e->tex || !e->orig_tex || s_gen - e->last_use < frames)
            continue;
        vkr_image_release(e->tex);
        e->tex = e->orig_tex;
        e->srv = e->orig_srv;
        e->orig_tex = NULL;
        e->orig_srv = VK_NULL_HANDLE;
        e->pack_tex = NULL;
        e->hires = e->lod_extra = 0;
        e->pack_pending = 1;
    }
}

/* 1 when get_texture() returned a depth view of a GPU depth surface for a depth-format stage: the draw
 * samples it with the stage's shadow compare (rc_hlsl.c tex_depth). */
static int s_tex_depth_view;

