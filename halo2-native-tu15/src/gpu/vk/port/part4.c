/* 3D textures (volume_tex.h): a handful in the whole game, so a list of their own. Their bytes are read again once a
 * frame, and the picture made again when they changed (another map's textures at the same address). */
typedef struct {
    uint32_t offset, w, h, d, color, gen;
    uint64_t hash;
    VkrImage *tex;
    VkImageView srv;
} VolumeTex;
static VolumeTex s_vol[8];
static int s_nvol;

static VkrQuery *s_q_active;     /* pixels are being counted (part5.c) */

static VkImageView volume_texture(const Nv2aTexture *t, uint32_t format)
{
    uint32_t d = (uint32_t)gpu_volume_depth(format);
    unsigned bpp = gpu_volume_bpp(t->color), i;
    size_t texels = (size_t)t->width * t->height * d;
    GuestSpanIdentity id = {0};
    VolumeTex *v = NULL;
    uint64_t hash;
    if (!bpp || !d || !t->width || !t->height || (t->width & (t->width - 1)) || (t->height & (t->height - 1)) ||
        t->width > 512 || t->height * d > 4096)
        return NULL;
    for (i = 0; i < (unsigned)s_nvol; i++)
        if (s_vol[i].offset == t->offset && s_vol[i].w == t->width && s_vol[i].h == t->height && s_vol[i].d == d &&
            s_vol[i].color == t->color)
            v = &s_vol[i];
    if (v && v->gen == s_gen)
        return v->srv;
    if (!ensure_tex_probe(texels * bpp) ||
        checked_guest_copy(t->offset, texels * bpp, s_tex_probe, s_tex_strict_bounds, &id, GUEST_READ_TEXELS) != GUEST_COPY_OK)
        return v ? v->srv : NULL;
    hash = hash_bytes(s_tex_probe, texels * bpp);
    if (v && v->hash == hash) {
        v->gen = s_gen;
        return v->srv;
    }
    if (!v) {                                   /* a free place, or the one unused for longest */
        if (s_nvol < 8) v = &s_vol[s_nvol++];
        else for (v = &s_vol[0], i = 1; i < 8; i++) if (s_vol[i].gen < v->gen) v = &s_vol[i];
    }
    if (v->tex) vkr_image_release(v->tex);
    memset(v, 0, sizeof *v);
    v->offset = t->offset; v->w = t->width; v->h = t->height; v->d = d; v->color = t->color;
    v->hash = hash; v->gen = s_gen;
    {
        uint8_t *px = (uint8_t *)malloc(texels * 4);
        if (px) {
            gpu_volume_decode(t->color, t->width, t->height, d, s_tex_probe, px);
            v->tex = vkr_image_create(t->width, t->height * d, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, VKR_IMG_SAMPLED, 1);
            if (v->tex) {
                vkr_image_upload(v->tex, 0, 0, 0, 0, t->width, t->height * d, px, t->width * 4);
                v->srv = v->tex->view;
            }
            free(px);
        }
    }
    fprintf(stderr, "[GPU-VK] 3D texture %08X %ux%ux%u format %02X: %s\n", t->offset, t->width, t->height, d, t->color,
            v->srv ? "ready" : "failed");
    return v->srv;
}

extern volatile LONG g_h2_glyph_writes;      /* h2_buttons.c */

static VkImageView get_texture(const Nv2aTexture *t, int cube, unsigned stage,
                                             float *tw, float *th, unsigned *mip_levels)
{
    Tex *e = NULL;
    VkImageView alias = NULL;
    Nv2aTexture normalized;
    const GpuTextureLayout *lay;
    GpuTextureLayout base;
    uint64_t h, palette_hash = 0;
    size_t source_bytes, palette_bytes, snapshot_bytes;
    uint8_t *snapshot;
    GuestSpanIdentity source_identity = {0}, palette_identity = {0};
    GuestCopyResult copy_result;
    unsigned palette_entries = 0, invalid_index;
    unsigned perf_probes = 0;
    const char *path = NULL;
    TextureUploadResult upload_result;
    uint64_t perf_start = 0;
    int perf = g_bruteforce_perf_counters_enabled;
    int rewritten, approximate, same_lifetime;
    int alias_result, faces = cube ? 6 : 1;

    s_texture_hard_reject = 0;
    s_texture_soft_reject = 0;
    s_tex_fail = NULL;
    s_tex_lod_extra = 0;
    s_tex_wide_kind = 0;
    s_tex_last = NULL;
    s_tex_depth_view = 0;
    *mip_levels = 1;
    if (!t || !t->width || !t->height || t->width > 4096 || t->height > 4096) {
        s_texture_soft_reject = 1;
        s_tex_fail = "size";
        s_st.tex_soft++;
        return NULL;
    }
    if (t->pitch && (d3d8_format_is_swizzled(t->color)
                     || d3d8_format_dxt_block_bytes(t->color))) {
        normalized = *t;
        normalized.pitch = 0;
        t = &normalized;
        s_st.tex_pitch++;
    }
    *tw = (float)t->width;
    *th = (float)t->height;
    if (s_depth_texture && t->color == 0x2E) {
        uint32_t levels = (nv2a_backend_reg(0x1B04 + stage * 0x40) >> 16) & 0xF;
        if (s_tex_mips && (levels > 1 || mip_filter_requested(t->filter)))
            mip_fallback(levels > 1 ? "multi-level depth alias unsupported; texture rejected"
                                    : "depth alias is level 0 only", t, stage);
        return get_depth_texture(t, cube, levels);
    }
    /* A shadow map: Halo 2's dynamic lights (the flickering lights of the Outskirts rooms) draw depth from
     * the light into a depth-only surface, sample it as LIN_D24 (0x2E) with a shadow compare, and write the
     * result into the frame's alpha, which the light pass is scaled by. Its depth surface is a GPU depth
     * buffer here: sampled through its depth view (at any resolution scale, 0-1 coordinates), compared in
     * the shader. As a colour texture the stage was rejected, everything in the light's reach came out in
     * shadow and only surfaces the shadow passes skip were lit (GitHub issue #13; in xemu the whole doorway
     * lights up). RECOMP_GPU_SHADOW_MAP=0 turns it off (test). */
    if (!s_depth_texture && t->color == 0x2E && !cube && depth_argb_alias_on()) {
        static int on = -1;
        int i;
        if (on < 0) {
            const char *e = getenv("RECOMP_GPU_SHADOW_MAP");
            on = !(e && e[0] == '0');
        }
        static unsigned poll;
        static int off_state;
        static unsigned why_lines;
        int found = 0;
        for (i = 0; on && !toggle_off("shadowmap_off", &poll, &off_state) && i < s_ndepth; i++)
            if (s_depth[i].tex && s_depth[i].va == t->offset) {
                VkImageView v;
                found = 1;
                if (!depth_still_current(&s_depth[i])) {
                    if (why_lines++ < 20) {
                        int k;
                        fprintf(stderr, "[SHADOWMAP] g%u %08X %ux%u: depth not current (bound g%u, zserial %llu)",
                                s_gen, t->offset, t->width, t->height, s_depth[i].bound_gen,
                                (unsigned long long)s_depth[i].zserial);
                        for (k = 0; k < s_nsurf; k++)
                            if (s_surf[k].tex && s_surf[k].va == t->offset)
                                fprintf(stderr, "; colour %ux%u wserial %llu", s_surf[k].w, s_surf[k].h,
                                        (unsigned long long)s_surf[k].wserial);
                        fprintf(stderr, "%c", 10);
                    }
                    break;
                }
                v = get_depth_texture(t, 0, 1);
                if (!v && why_lines++ < 20)
                    fprintf(stderr, "[SHADOWMAP] g%u %08X %ux%u: depth view refused (surface %ux%u pitch %u"
                                    " format %u type %u, logical %ux%u/%ux%u, initialized %u)%c", s_gen, t->offset,
                            t->width, t->height, s_depth[i].w, s_depth[i].h, s_depth[i].pitch, s_depth[i].format,
                            s_depth[i].surface_type, s_depth[i].logical_w[0], s_depth[i].logical_h[0],
                            s_depth[i].logical_w[1], s_depth[i].logical_h[1], s_depth[i].initialized, 10);
                if (v) {
                    static int noted;
                    uint32_t pw, ph;
                    /* The map fills only the top-left of a bigger buffer (a smaller map drawn into the
                     * buffer of a bigger one, depth_texture_is_last_use): texel coordinates scale to it. */
                    if (gpu_scale_surface_size_for(gpu_scale_value(), t->width, t->height, 1, 1, &pw, &ph) &&
                        pw <= s_depth[i].w && ph <= s_depth[i].h) {
                        *tw = (float)t->width * (float)s_depth[i].w / (float)pw;
                        *th = (float)t->height * (float)s_depth[i].h / (float)ph;
                        if (pw < s_depth[i].w || ph < s_depth[i].h) {
                            static int noted_part;
                            if (!noted_part++)
                                fprintf(stderr, "[GPU-D3D11] shadow map %08X %ux%u uses %ux%u of its depth buffer"
                                                " %ux%u\n", t->offset, t->width, t->height, pw, ph,
                                        s_depth[i].w, s_depth[i].h);
                        }
                    }
                    if (!noted++)
                        fprintf(stderr, "[GPU-D3D11] shadow map %08X %ux%u sampled through its depth view"
                                        " (surface %ux%u, compare %u)\n", t->offset, t->width, t->height,
                                s_depth[i].w, s_depth[i].h, nv2a_backend_reg(0x1E6C) & 7);
                    s_tex_depth_view = 1;
                    return v;
                }
                break;
            }
        if (on && !found && why_lines++ < 20)
            fprintf(stderr, "[SHADOWMAP] g%u %08X %ux%u: no GPU depth surface at that address (%d tracked)%c", s_gen,
                    t->offset, t->width, t->height, s_ndepth, 10);
    }
    if (s_stencil_alias && t->color == 0x41) {
        int ambiguous;
        Depth *overlap = overlapping_depth(t, cube, &ambiguous);
        uint32_t format = nv2a_backend_reg(0x1B04 + stage * 0x40);
        uint32_t levels = (format >> 16) & 0xF;
        if (overlap) {
            if (s_tex_mips && (levels > 1 || mip_filter_requested(t->filter)))
                mip_fallback(levels > 1 ? "multi-level stencil alias unsupported; texture rejected"
                                        : "stencil alias is level 0 only", t, stage);
            return get_packed_depth_texture(t, cube || (format & 4) != 0, levels, 0);
        }
    }
    if (depth_argb_alias_on() && (t->color == 0x12 || t->color == 0x06) && !cube) {
        /* A 32-bit colour texture over a tracked depth surface: the depth
         * word as the guest would read it, not stale guest memory. */
        int ambiguous, i;
        Depth *overlap = overlapping_depth(t, cube, &ambiguous);
        for (i = 0; overlap && i < s_ndepth; i++)
            if (s_depth[i].tex && s_depth[i].va == t->offset) {
                VkImageView v;
                int still = depth_still_current(&s_depth[i]);
#ifdef H2_BUGCAPTURE
                {   /* capture build test: data\\zalias_force.txt (live) samples the GPU depth even when a colour
                     * write to the same memory looked newer; the reasons, the first 12 times (issue #13 sun steps) */
                    static unsigned zpoll, zwhy;
                    static int zforce;
                    if ((zpoll++ & 255u) == 0) {
                        int now = GetFileAttributesA("data\\zalias_force.txt") != INVALID_FILE_ATTRIBUTES;
                        if (now != zforce)
                            fprintf(stderr, "[CAPTURE] depth-as-colour always from the GPU depth: %s\n", now ? "on" : "off");
                        zforce = now;
                    }
                    if (!still && zwhy++ < 12) {
                        int k;
                        fprintf(stderr, "[ZALIAS] g%u %08X fmt %02X: depth bound g%u zserial %llu", s_gen, t->offset,
                                t->color, s_depth[i].bound_gen, (unsigned long long)s_depth[i].zserial);
                        for (k = 0; k < s_nsurf; k++)
                            if (s_surf[k].tex && s_surf[k].va == s_depth[i].va)
                                fprintf(stderr, "; colour %ux%u wserial %llu write g%u", s_surf[k].w, s_surf[k].h,
                                        (unsigned long long)s_surf[k].wserial, s_surf[k].write_gen);
                        fprintf(stderr, "\n");
                    }
                    if (zforce)
                        still = 1;
                }
#endif
                if (!still) {
                    static int noted_stale;
#ifdef H2_BUGCAPTURE
                    if (s_capstats)
                        s_cf.zstale++;
#endif
                    if (!noted_stale++)
                        fprintf(stderr, "[GPU-D3D11] colour texture over depth %08X: memory"
                                        " reused as colour, guest texture sampled\n",
                                t->offset);
                    break;
                }
                v = get_packed_depth_texture(t, 0, 1, 1);
                static int noted;
#ifdef H2_BUGCAPTURE
                if (s_capstats && v)
                    s_cf.zok++;
#endif
                if (v) {
                    if (!noted++)
                        fprintf(stderr, "[GPU-D3D11] depth %08X sampled as colour format"
                                        " 0x%02X: packed depth view\n", t->offset, t->color);
                    return v;
                }
                break;
            }
    }
    if (depth_views_enabled()) {
        int ambiguous;
        if (overlapping_depth(t, cube, &ambiguous)) {
            static int warned_overlap;
            s_st.depth_rejected++;
            s_texture_soft_reject = 1;
            s_tex_fail = "depth_rejected";
            s_st.tex_soft++;
            if (!warned_overlap++)
                fprintf(stderr, "[GPU-D3D11] texture overlaps GPU-owned depth with"
                                " an unsupported format or address; texture rejected\n");
            return NULL;
        }
    }
    if (!(lay = tex_layout_of(t, faces, s_tex_mips))) {
        fprintf(stderr, "[GPU-D3D11] invalid texture span or layout for format 0x%02X, %ux%u"
                        " faces=%d levels=%u\n", t->color, t->width, t->height, faces, t->levels);
        s_texture_soft_reject = 1;
        s_tex_fail = "invalid_layout";
        s_st.tex_soft++;
        return NULL;
    }
    alias_result = color_texture_alias(t, cube, lay, &alias);
    if (rtlog_on())
        fprintf(stderr, "[RTLOG] g%u tex %08X %ux%u pitch %u fmt %02X span %zu -> %s (target %08X)\n",
                s_gen, t->offset, t->width, t->height, t->pitch, t->color, (size_t)lay->span,
                alias_result < 0 ? "REJECT" : alias_result > 0 ? "rtt" : "guest",
                s_cur ? s_cur->va : 0);
    if (alias_result < 0) {
        VkImageView stale = tex_stale_view(t, cube, lay->levels, mip_levels);
        if (stale) {
            s_tex_fail = "alias_stale_cache";
#ifdef RECOMP_DEBUG_TOOLS
            debug_note("stale_cache", "alias", t->offset, t->width, t->height, t->color, 0);
#endif
            return stale;
        }
        /* Keep the draw: this stage samples nothing rather than dropping
         * the whole mesh (missing heads, bodies, or first-person arms). */
        s_texture_soft_reject = 1;
        s_tex_fail = "alias_soft";
        s_st.tex_soft++;
        return NULL;
    }
    if (alias_result > 0) {
        if (s_tex_mips && (t->levels > 1 || mip_filter_requested(t->filter)))
            mip_fallback("render-target alias is level 0 only", t, stage);
        return alias;
    }
    /* Unsupported-format entries depend on metadata and allocation identity,
     * not the inaccessible bytes. Preserve the existing no-read fallback. */
    if (t->color != 0x0B) {
        Tex *cached = tex_descriptor_find(t, cube, 0, lay->levels, NULL);
        if (cached && cached->unsupported) {
            uint32_t remaining;
            GuestSpanIdentity current = {0};
            current.layout = xbox_MemoryLayoutGeneration();
            current.allocation = guest_allocation_identity(t->offset, &remaining);
            if (s_tex_strict_bounds)
                current.bounds = xbox_GuestBoundsIdentity(t->offset, &remaining);
            if ((!s_tex_strict_bounds || (current.bounds && lay->span <= remaining)) &&
                same_guest_identity(&cached->source_identity, &current)) {
                cached->last_use = s_gen;
                s_st.tex_unsupported_hits++;
                s_texture_soft_reject = 1;
                s_tex_fail = "unsupported";
                s_st.tex_soft++;
                if (perf)
                    bruteforce_perf_record_texture_unsupported_hit();
                return NULL;
            }
        }
        LONG epoch = s_tex_epoch;
        tex_trace_tick();
        if (s_tt_on == 1) {
            if (!cached) s_tt[11]++;
            else if (cached->snapshot_bytes != lay->span) s_tt[12]++;
            else if (t->color == 0x1D && t->width == 256 && t->height == 256 && !cube) s_tt[13]++;
        }
        /* Halo 2's glyph cache (LIN_A4R4G4B4 256x256) takes no shortcut: the game writes a letter into it
         * right before drawing that letter, so it is compared in full at every use. Settled, a new letter was
         * missed by the sampled compare until the next full one 16-31 frames later, and checked once a frame,
         * a letter written between two text draws waited for the next frame: letters popped in (issue #18). */
        if (cached && !cached->unsupported && cached->snapshot_bytes == lay->span &&
            !(t->color == 0x1D && t->width == 256 && t->height == 256 && !cube) &&
            (tex_verified(cached, t->offset, lay->span, 0, 0) ||
             (tex_verify_settled(cached, t->offset, lay->span) &&
              tex_mark_verified(cached, epoch)))) {
            cached->last_use = s_gen;
            tex_pack_retry(cached);
            *mip_levels = tex_levels_out(cached);
            s_st.texture_physical_hits++;
            return cached->srv;
        }
        /* The glyph cache: still compared in full, but in place (no copy first) and only at its first use in a frame and
         * after the game wrote a letter (g_h2_glyph_writes moves before and after each one, and the letter's own draw
         * comes after both). Each letter drawn did a copy and a compare of its 128 KB: 6% of the drawing thread. */
        if (cached && !cached->unsupported && cached->snapshot && cached->snapshot_bytes == lay->span &&
            t->color == 0x1D && t->width == 256 && t->height == 256 && !cube) {
            static const Tex *glyph_was;
            static LONG glyph_writes;
            LONG writes;
            MemoryBarrier();
            writes = g_h2_glyph_writes;
            MemoryBarrier();
            if ((glyph_was == cached && glyph_writes == writes && tex_verified(cached, t->offset, lay->span, 0, 0)) ||
                (guest_physical_bytes_match(t->offset, cached->snapshot, lay->span, &cached->source_identity) &&
                 tex_mark_verified(cached, epoch))) {
                glyph_was = cached;
                glyph_writes = writes;
                cached->last_use = s_gen;
                tex_pack_retry(cached);
                *mip_levels = tex_levels_out(cached);
                s_st.texture_physical_hits++;
                return cached->srv;
            }
        }
    }
    if (s_tex_mips) {
        if (lay->storage != GPU_TEXTURE_LINEAR && t->levels > lay->levels)
            mip_fallback("declared levels exceed the 1x1 chain; capped", t, stage);
        if (lay->storage == GPU_TEXTURE_LINEAR && mip_filter_requested(t->filter))
            mip_fallback("linear texture has no mip chain; sampling level 0", t, stage);
        else if (lay->levels == 1 && mip_filter_requested(t->filter))
            mip_fallback("no additional mip levels declared; sampling level 0", t, stage);
    }
    if (t->color == 0x0B) {
        palette_entries = nv2a_p8_palette_entries(t->palette_entries);
        if (!palette_entries) {
            fprintf(stderr, "[GPU-D3D11] invalid P8 palette length %u at stage %u\n",
                    t->palette_entries, stage);
            s_texture_soft_reject = 1;
            s_tex_fail = "palette_len";
            s_st.tex_soft++;
            return NULL;
        }
    }
    palette_bytes = (size_t)palette_entries * 4;
    if (palette_bytes && s_tex_physical_read && !s_tex_strict_bounds &&
        palette_bytes <= SIZE_MAX - lay->span) {
        Tex *cached = tex_descriptor_find(t, cube, palette_entries, lay->levels, NULL);
        LONG epoch = s_tex_epoch;
        if (cached && !cached->unsupported && cached->snapshot &&
            cached->snapshot_bytes == lay->span + palette_bytes &&
            (tex_verified(cached, t->offset, lay->span, t->palette, palette_bytes) ||
             /* texels: the settled check (2026-11-26; the full compare of P8 textures was ~4.6% of the
              * GPU-command thread in the Cairo intro); the palette (at most 1 KB) is compared in full. */
             (tex_verify_settled(cached, t->offset, lay->span) &&
              guest_physical_bytes_match(t->palette, cached->snapshot + lay->span, palette_bytes,
                                         &cached->palette_identity) &&
              tex_mark_verified(cached, epoch))) &&
            guest_identity_still_valid(t->offset, lay->span, GUEST_BOUNDS_IGNORE,
                                       &cached->source_identity)) {
            cached->last_use = s_gen;
            tex_pack_retry(cached);
            *mip_levels = tex_levels_out(cached);
            s_st.texture_physical_hits++;
            return cached->srv;
        }
    }
    if (palette_bytes > SIZE_MAX - lay->span || !ensure_tex_probe(lay->span + palette_bytes)) {
        fprintf(stderr, "[GPU-D3D11] cannot allocate checked texture snapshot\n");
        return NULL;
    }
    copy_result = checked_guest_copy(t->offset, lay->span, s_tex_probe,
                                     s_tex_strict_bounds, &source_identity, GUEST_READ_TEXELS);
    if (copy_result != GUEST_COPY_OK && s_tex_mips && lay->levels > 1 &&
        gpu_texture_layout(t, faces, 0, &base) &&
        (!cube || base.face_stride == lay->face_stride) &&
        checked_guest_copy(t->offset, base.span, s_tex_probe, s_tex_strict_bounds,
                           &source_identity, GUEST_READ_TEXELS) == GUEST_COPY_OK) {
        mip_fallback("mip chain is unreadable or shorter than its tracked allocation;"
                     " falling back to level 0", t, stage);
        lay = &base;
        copy_result = GUEST_COPY_OK;
    }
    if (copy_result != GUEST_COPY_OK) {
        if (s_tex_mips)
            mip_fallback("texture span is unreadable or shorter than its tracked allocation;"
                         " texture rejected", t, stage);
        report_texture_copy_failure(copy_result, t->offset, lay->span, 0, t->color == 0x0B);
        {
            VkImageView stale = tex_stale_view(t, cube, lay->levels, mip_levels);
            if (stale) {
                s_tex_fail = "copy_stale_cache";
#ifdef RECOMP_DEBUG_TOOLS
                debug_note("stale_cache", "copy", t->offset, t->width, t->height, t->color, 0);
#endif
                return stale;
            }
        }
        s_texture_soft_reject = 1;
        s_tex_fail = "copy_soft";
        s_st.tex_soft++;
        return NULL;
    }
    source_bytes = lay->span;
    if (palette_bytes) {
        copy_result = checked_guest_copy(t->palette, palette_bytes, s_tex_probe + source_bytes,
                                         s_tex_strict_bounds, &palette_identity, GUEST_READ_PALETTE);
        if (copy_result != GUEST_COPY_OK) {
            report_texture_copy_failure(copy_result, t->palette, palette_bytes, 1, 1);
            {
                VkImageView stale = tex_stale_view(t, cube, lay->levels, mip_levels);
                if (stale) {
                    s_tex_fail = "palette_stale_cache";
#ifdef RECOMP_DEBUG_TOOLS
                    debug_note("stale_cache", "palette", t->offset, t->width, t->height, t->color, 0);
#endif
                    return stale;
                }
            }
            s_texture_soft_reject = 1;
            s_tex_fail = "palette_copy";
            s_st.tex_soft++;
            return NULL;
        }
    }
    if (!guest_identity_still_valid(t->offset, source_bytes, s_tex_strict_bounds,
                                    &source_identity) ||
        (palette_bytes && !guest_identity_still_valid(t->palette, palette_bytes,
                                                       s_tex_strict_bounds,
                                                       &palette_identity))) {
        report_texture_copy_failure(GUEST_COPY_CHANGED, t->offset, source_bytes, 0,
                                    t->color == 0x0B);
        {
            VkImageView stale = tex_stale_view(t, cube, lay->levels, mip_levels);
            if (stale) {
                s_tex_fail = "identity_stale_cache";
#ifdef RECOMP_DEBUG_TOOLS
                debug_note("stale_cache", "identity", t->offset, t->width, t->height, t->color, 0);
#endif
                return stale;
            }
        }
        s_texture_soft_reject = 1;
        s_tex_fail = "identity_soft";
        s_st.tex_soft++;
        return NULL;
    }
    if (palette_bytes > SIZE_MAX - source_bytes)
        return NULL;
    snapshot_bytes = source_bytes + palette_bytes;
    approximate = s_tex_approx && !(s_tex_mips && lay->storage != GPU_TEXTURE_LINEAR &&
                                   lay->declared_levels > 1);
    if (s_tex_approx && !approximate) {
        static int reported;
        if (!reported++)
            fprintf(stderr, "[GPU-MIPS] mipped textures use exact snapshots even when"
                            " the approximate cache is enabled\n");
    }
    if (perf)
        perf_start = bruteforce_perf_clock();
    e = tex_descriptor_find(t, cube, palette_entries, lay->levels,
                            perf ? &perf_probes : NULL);
    if (perf)
        bruteforce_perf_record_texture_lookup(perf_probes, e != NULL,
                                              bruteforce_perf_clock() - perf_start);
    same_lifetime = e &&
        e->source_identity.layout == source_identity.layout &&
        e->source_identity.allocation == source_identity.allocation &&
        e->source_identity.bounds == source_identity.bounds &&
        e->palette_identity.layout == palette_identity.layout &&
        e->palette_identity.allocation == palette_identity.allocation &&
        e->palette_identity.bounds == palette_identity.bounds;
    if (e && e->source_identity.layout == source_identity.layout &&
        e->source_identity.allocation && !source_identity.allocation &&
        !source_identity.bounds) {
        report_texture_copy_failure(GUEST_COPY_CHANGED, t->offset, source_bytes, 0,
                                    t->color == 0x0B);
        {
            VkImageView stale = tex_stale_view(t, cube, lay->levels, mip_levels);
            if (stale) {
                s_tex_fail = "alloc_stale_cache";
#ifdef RECOMP_DEBUG_TOOLS
                debug_note("stale_cache", "alloc", t->offset, t->width, t->height, t->color, 0);
#endif
                return stale;
            }
        }
        s_texture_soft_reject = 1;
        s_tex_fail = "alloc_soft";
        s_st.tex_soft++;
        return NULL;
    }
    if (e && palette_bytes && e->palette_identity.layout == palette_identity.layout &&
        e->palette_identity.allocation && !palette_identity.allocation &&
        !palette_identity.bounds) {
        report_texture_copy_failure(GUEST_COPY_CHANGED, t->palette, palette_bytes, 1, 1);
        return NULL;
    }
    if (same_lifetime && e->unsupported) {
        e->last_use = s_gen;
        s_st.tex_unsupported_hits++;
        if (perf)
            bruteforce_perf_record_texture_unsupported_hit();
        return NULL;
    }
    if (approximate && palette_bytes) {
        s_st.tex_approx_hash_bytes += palette_bytes;
        palette_hash = hash_bytes(s_tex_probe + source_bytes, palette_bytes);
    }
    if (!approximate) {
        if (same_lifetime && e->snapshot && e->snapshot_bytes == snapshot_bytes) {
            size_t compared_palette_bytes = 0;
            int source_equal, palette_equal;
            if (perf)
                perf_start = bruteforce_perf_clock();
            source_equal = !memcmp(e->snapshot, s_tex_probe, source_bytes);
            palette_equal = !palette_bytes;
            if (source_equal && palette_bytes) {
                compared_palette_bytes = palette_bytes;
                palette_equal = !memcmp(e->snapshot + source_bytes,
                                        s_tex_probe + source_bytes, palette_bytes);
            }
            if (perf)
                bruteforce_perf_record_texture_exact(
                    source_bytes, compared_palette_bytes, source_equal && palette_equal,
                    bruteforce_perf_clock() - perf_start);
            if (source_equal && palette_equal) {
                e->last_use = s_gen;
                *mip_levels = tex_levels_out(e);
                return e->srv;
            }
        }
    } else {
        if (same_lifetime && e->gen == s_gen && e->palette_hash == palette_hash) {
            e->last_use = s_gen;
            *mip_levels = tex_levels_out(e);
            return e->srv;
        }
        if (same_lifetime && e->palette_hash == palette_hash && e->stable >= 30
                && ((s_gen + (e->offset >> 12)) & 31) != 0
                && tex_sparse(s_tex_probe, source_bytes) == e->sparse) {
            e->gen = s_gen;
            e->last_use = s_gen;
            *mip_levels = tex_levels_out(e);
            return e->srv;
        }
        h = tex_hash(s_tex_probe, t->color, source_bytes);
        if (same_lifetime && e->hash == h && h && e->palette_hash == palette_hash) {
            if (e->stable < 0xFFFFFFFFu)
                e->stable++;
            if (e->stable == 30)
                e->sparse = tex_sparse(s_tex_probe, source_bytes);
            e->gen = s_gen;
            e->last_use = s_gen;
            *mip_levels = tex_levels_out(e);
            return e->srv;
        }
    }
    snapshot = (uint8_t *)malloc(snapshot_bytes);
    if (!snapshot) {
        fprintf(stderr, "[GPU-D3D11] cannot allocate %zu-byte texture snapshot\n", snapshot_bytes);
        fflush(stderr);
        abort();
    }
    if (perf)
        perf_start = bruteforce_perf_clock();
    memcpy(snapshot, s_tex_probe, snapshot_bytes);
    tex_hash_log(t, cube, lay, snapshot);
    if (perf)
        bruteforce_perf_record_texture_snapshot(snapshot_bytes,
                                                bruteforce_perf_clock() - perf_start);
    if (palette_bytes && !gpu_texture_p8_indices_valid(lay, snapshot, source_bytes,
                                                        palette_entries, &invalid_index)) {
        if (invalid_index < 256)
            fprintf(stderr, "[GPU-D3D11] P8 index %u exceeds %u-entry palette at stage %u;"
                            " hardware behavior is not established\n",
                    invalid_index, palette_entries, stage);
        else
            fprintf(stderr, "[GPU-D3D11] invalid P8 texture dimensions or layout at stage %u\n",
                    stage);
        free(snapshot);
        fflush(stderr);
        abort();
    }
    if (approximate) {
        s_st.tex_approx_hash_bytes += source_bytes;
        h = hash_bytes(snapshot, source_bytes) ^ ((uint64_t)t->color << 56);
        if (palette_bytes) {
            s_st.tex_approx_hash_bytes += palette_bytes;
            palette_hash = hash_bytes(snapshot + source_bytes, palette_bytes);
        }
    } else {
        h = 0;
    }
    rewritten = e != NULL;
    if (perf && rewritten)
        bruteforce_perf_record_texture_rewrite();
    e = tex_slot(e);
    memset(e, 0, sizeof *e);
    set_tex_key(e, t, cube, palette_entries, lay->levels);
    e->source_identity = source_identity;
    e->palette_identity = palette_identity;
    {
        /* Test: RECOMP_GPU_TEXUP_LOG=1 times decode + upload and counts uploads whose exact
         * content (format, size, bytes) was uploaded before in this session. */
        static int uplog = -1;
        static uint64_t *seen;
        static double up_ms, rep_ms;
        static unsigned ups, reps, gen0;
        LARGE_INTEGER q0, q1, qf;
        uint64_t key = 0;
        if (uplog < 0) {
            uplog = getenv("RECOMP_GPU_TEXUP_LOG") && getenv("RECOMP_GPU_TEXUP_LOG")[0] == '1';
            if (uplog && !(seen = (uint64_t *)calloc(1u << 18, sizeof *seen)))
                uplog = 0;
        }
        if (uplog) {
            key = hash_bytes(snapshot, snapshot_bytes) ^ ((uint64_t)t->color << 56) ^
                  ((uint64_t)t->width << 40) ^ ((uint64_t)t->height << 28) ^ (uint64_t)cube;
            if (!key) key = 1;
            QueryPerformanceCounter(&q0);
        }
        {
            uint64_t ckey = 0;
            if (park_enabled()) {
                ckey = hash_bytes(snapshot, snapshot_bytes) ^ ((uint64_t)t->color << 56) ^
                       ((uint64_t)t->width << 40) ^ ((uint64_t)t->height << 28) ^ ((uint64_t)t->pitch << 8) ^
                       ((uint64_t)lay->levels << 4) ^ ((uint64_t)palette_entries << 20) ^ (uint64_t)cube;
                if (!ckey)
                    ckey = 1;
            }
            Tex *same = NULL;
            int si;
            /* the same content live at another address (the game streamed it in again
             * before its old copy went): share that entry's own GPU texture */
            for (si = 0; ckey && si < s_ntex && !same; si++)
                if (s_tex[si].content_key == ckey && &s_tex[si] != e &&
                    (s_tex[si].orig_tex ? s_tex[si].orig_srv != NULL : s_tex[si].srv != NULL))
                    same = &s_tex[si];
            if (same) {
                e->tex = same->orig_tex ? same->orig_tex : same->tex;
                e->srv = same->orig_tex ? same->orig_srv : same->srv;
                vkr_image_ref(e->tex);  /* the view lives with the image: one reference covers both */
                upload_result = TEX_UPLOAD_OK;
                path = "shared";
                s_park_hits++;
            } else if (ckey && park_take(ckey, &e->tex, &e->srv)) {
                upload_result = TEX_UPLOAD_OK;
                path = "parked";
            } else
                upload_result = upload(e, t, cube, lay, snapshot,
                                       palette_bytes ? snapshot + source_bytes : NULL,
                                       palette_entries, &path);
            if (upload_result == TEX_UPLOAD_OK) {
                e->content_key = ckey;
                e->content_bytes = snapshot_bytes;
            }
        }
        if (uplog) {
            uint32_t slot = (uint32_t)(key >> 20) & ((1u << 18) - 1);
            double ms;
            int repeat = 0;
            QueryPerformanceCounter(&q1);
            QueryPerformanceFrequency(&qf);
            ms = (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
            while (seen[slot] && seen[slot] != key)
                slot = (slot + 1) & ((1u << 18) - 1);
            repeat = seen[slot] == key;
            seen[slot] = key;
            ups++;
            up_ms += ms;
            if (repeat) { reps++; rep_ms += ms; }
            if (s_gen - gen0 >= 600u) {
                fprintf(stderr, "[TEXUP] last %u frames: %u uploads %.1f ms, %u of them repeats of earlier content %.1f ms;"
                                " parked %u, taken back %u, %d parked now (%.0f MB)\n",
                        s_gen - gen0, ups, up_ms, reps, rep_ms, s_park_puts, s_park_hits, s_npark,
                        s_park_bytes / 1048576.0);
                s_park_puts = s_park_hits = 0;
                ups = reps = 0;
                up_ms = rep_ms = 0;
                gen0 = s_gen;
            }
        }
    }
    if (upload_result != TEX_UPLOAD_OK) {
        free(snapshot);
        if (upload_result == TEX_UPLOAD_UNSUPPORTED) {
            e->unsupported = 1;
            s_st.tex_unsupported++;
#ifdef RECOMP_DEBUG_TOOLS
            debug_note("unsupported_tex", "upload", t->offset, t->width, t->height,
                       t->color, 0);
#endif
        } else {
            discard_tex(e);
            if (s_tex_log)
                fprintf(stderr, "[GPU-TEX] discarded failed upload (%d cache entries)\n", s_ntex);
        }
        return NULL;
    }
    e->palette_hash = palette_hash;
    e->hash = h; e->gen = s_gen;
#ifdef H2_BUGCAPTURE
    if (s_capstats)
        s_cf.uploads++;
#endif
    if (lay->subresource[0][0].size && lay->subresource[0][0].size <= (256u << 10))
        e->wide_kind = wide_kind_of(hash_bytes(snapshot + lay->subresource[0][0].offset,
                                               lay->subresource[0][0].size));
    s_tex_wide_kind = e->wide_kind;
    if (t->color == 0x1D && t->width == 256 && t->height == 256 && cube == 0 &&
        lay->subresource[0][0].size >= 256u * 512u && sharp_text_enabled()) {
        /* Halo 2's glyph cache (LIN_A4R4G4B4 256x256): a crisp 4x copy (sharp_text_build) */
        const GpuTextureSubresource *s0 = &lay->subresource[0][0];
        VkrImage *ftex;
        VkImageView fsrv;
        unsigned flevels;
        if (sharp_text_mode() == 2 ? sharp_text_build(snapshot + s0->offset, s0->size / 256u, &ftex, &fsrv, &flevels)
                                   : glyph_cache_build(snapshot + s0->offset, s0->size / 256u, &ftex, &fsrv, &flevels)) {
            e->orig_tex = e->tex;
            e->orig_srv = e->srv;
            e->orig_levels = e->uploaded_levels ? e->uploaded_levels : 1;
            e->tex = ftex;
            e->srv = fsrv;
            e->hires = 1;
            e->lod_extra = 2;
            e->view_levels = flevels;
            s_st.tex_hires++;
        }
    }
    if (!e->hires && !cube && ((t->width == 256 && t->height == 256 && lay->subresource[0][0].size == 65536u) ||
                               (t->height == 71 && (t->width == 87 || t->width == 84) &&
                                lay->subresource[0][0].size == 27264u))) {
        /* a controller picture: drawn in the button prompts' style (btn_layout_build, part3.c) */
        uint64_t bh = hash_bytes(snapshot + lay->subresource[0][0].offset, lay->subresource[0][0].size);
        int profile = bh == BTN_PROFILE_HASH ? 1 : bh == BTN_LAYOUT_HASH ? 0 : bh == BTN_SIGNIN_S_HASH ? 2
                    : bh == BTN_SIGNIN_DUKE_HASH ? 3 : -1;
        static const char *const kind_name[4] = { "Button Layout", "Edit Profile", "join (Controller S)", "join (Duke)" };
        if (profile >= 0) {
            int st = btn_style_now();
            VkrImage *btex;
            VkImageView bsrv;
            unsigned blevels;
            e->btn_layout = (uint8_t)(st + 1);
            e->btn_profile = (uint8_t)profile;
            if (st && h2_btn_ready && !h2_btn_ready(st, profile)) {
                e->btn_profile |= 0x80;     /* still being drawn: the game's picture till btn_layout_check swaps it */
                s_btn_pending = 1;
                if (h2_btn_prepare)
                    h2_btn_prepare(st);
            } else if (st && btn_layout_build(st, profile, &btex, &bsrv, &blevels)) {
                e->orig_tex = e->tex;
                e->orig_srv = e->srv;
                e->orig_levels = e->uploaded_levels ? e->uploaded_levels : 1;
                e->tex = btex;
                e->srv = bsrv;
                e->hires = 1;
                e->lod_extra = 2;
                e->view_levels = blevels;
                s_st.tex_hires++;
                fprintf(stderr, "[BUTTONS] %s picture drawn in style %d\n", kind_name[profile], st);
            }
        }
    }
    /* G8B8 (water dudv maps) never takes a pack replacement: its bytes are signed offsets, which the upscaler
     * treated as colour, and the replacement would not be stored offset-binary (issue #13). */
    if (texpack_enabled() && lay->subresource[0][0].size && !e->hires && t->color != 0x28 && t->color != 0x17) {
        const GpuTextureSubresource *s0 = &lay->subresource[0][0];
        VkrImage *ptex;
        VkImageView psrv;
        unsigned plevels, pextra;
        uint64_t phash = hash_bytes(snapshot + s0->offset, s0->size);
        int found = vkr_texpack_lookup(phash, t->width, t->height, cube, &ptex, &plevels, &pextra);
        psrv = found == 1 && ptex ? ptex->view : NULL;
        e->pack_pending = found == 2;
        e->pack_hash = phash;
        if (found == 1) {
            if (getenv("RECOMP_TEX_PACK_LOG"))      /* which pack file (named by this hash) a guest texture became */
                fprintf(stderr, "[TEXPACK] hit tex %08X %ux%u hash %016llx\n", t->offset, t->width, t->height,
                        (unsigned long long)phash);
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
    }
    if (approximate)
        free(snapshot);
    else
        retain_tex_snapshot(e, snapshot, snapshot_bytes);
    if (s_tex_log)
        fprintf(stderr, "[GPU-TEX] %s %s va=0x%08X format=0x%02X %ux%u pitch=%u"
                        " faces=%d levels=%u uploaded=%u palette=0x%08X\n",
                rewritten ? "changed" : "new", path, t->offset, t->color, t->width,
                t->height, t->pitch, faces, t->levels, lay->levels, t->palette);
    s_tex_last = e;
    *mip_levels = e->hires ? tex_levels_out(e) : lay->levels;
    return e->srv;
}

/* ---- state objects --------------------------------------------------------- */

static VkBlendFactor map_blend(uint32_t f)
{
    switch (f) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 0x300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    /* D3D's BLEND_FACTOR: the constant's colour for colour, its alpha for alpha, as Vulkan's CONSTANT_COLOR */
    case 0x8001: case 0x8003: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

static VkBlendFactor alpha_only(VkBlendFactor b)
{
    switch (b) {
    case VK_BLEND_FACTOR_SRC_COLOR: return VK_BLEND_FACTOR_SRC_ALPHA;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case VK_BLEND_FACTOR_DST_COLOR: return VK_BLEND_FACTOR_DST_ALPHA;
    case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    default: return b;
    }
}

static VkBlendOp map_blend_op(uint32_t e)
{
    switch (e) {
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp map_cmp(uint32_t f)
{
    switch (f) {
    case 0x200: return VK_COMPARE_OP_NEVER;
    case 0x201: return VK_COMPARE_OP_LESS;
    case 0x202: return VK_COMPARE_OP_EQUAL;
    case 0x203: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 0x204: return VK_COMPARE_OP_GREATER;
    case 0x205: return VK_COMPARE_OP_NOT_EQUAL;
    case 0x206: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static VkStencilOp map_sop(uint32_t o)
{
    switch (o) {
    case 0: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

static int depth_state_can_write(const Nv2aRenderState *rs)
{
    VkCompareOp depth = rs->depth_test_enable ? map_cmp(rs->depth_func)
                                              : VK_COMPARE_OP_ALWAYS;
    VkCompareOp stencil = rs->stencil_enable ? map_cmp(rs->stencil_func)
                                             : VK_COMPARE_OP_ALWAYS;

    if (rs->depth_write && stencil != VK_COMPARE_OP_NEVER &&
        depth != VK_COMPARE_OP_NEVER)
        return 1;
    if (!rs->stencil_enable || !(rs->stencil_write_mask & 0xFF))
        return 0;
    if (stencil != VK_COMPARE_OP_ALWAYS &&
        map_sop(rs->stencil_fail) != VK_STENCIL_OP_KEEP)
        return 1;
    if (stencil == VK_COMPARE_OP_NEVER)
        return 0;
    if (depth != VK_COMPARE_OP_ALWAYS &&
        map_sop(rs->stencil_zfail) != VK_STENCIL_OP_KEEP)
        return 1;
    return depth != VK_COMPARE_OP_NEVER &&
           map_sop(rs->stencil_zpass) != VK_STENCIL_OP_KEEP;
}

static void depth_written(Depth *depth)
{
    depth->gpu_dirty = 1;
    if (++depth->revision == 0)
        depth->packed_valid = 0;
}

/* While the player is invisible Halo 2 works out the patchy fog early and keeps its amount in the depth buffer's
 * spare byte: a draw to the depth buffer's address as a colour target that writes blue only (the stencil byte of
 * Z24S8). The depth stays what it is; get_packed_depth_texture hands that byte to the fog's draw (issue #102: read
 * as "memory reused as colour", the fog was gone for as long as the camouflage lasted). */
static void note_stencil_byte(const Nv2aRenderState *rs)
{
    int i;
    if (!rs || !s_cur || s_cur->bpp != 4 || rs->color_mask != 0x00000001u)
        return;
    for (i = 0; i < s_ndepth; i++)
        if (s_depth[i].tex && s_depth[i].va == s_cur->va) {
            s_depth[i].sbyte_serial = s_cur->wserial;
            s_depth[i].sbyte_gen = s_gen;
            if (++s_depth[i].revision == 0)
                s_depth[i].packed_valid = 0;
        }
}

#define MAX_STATE 256
/* The state lives in the cache entry itself (static storage), so a cached state keeps its address:
 * "same pointer" still means "same state" for s_fragment's bind cache. */
typedef struct { uint32_t key[5]; RBlend bs; } BlendEntry;
typedef struct { uint32_t key[10]; RDepth ds; } DsEntry;
typedef struct { VkSamplerCreateInfo key; float border[4]; VkSampler ss; } SampEntry;
static BlendEntry s_blend[MAX_STATE];
static int s_nblend;
static DsEntry s_ds[MAX_STATE];
static int s_nds;
#define MAX_SAMP 4096
static SampEntry s_samp[MAX_SAMP];
static int s_nsamp;

static RBlend *get_blend(const Nv2aRenderState *rs)
{
    uint32_t key[5] = { rs->blend_enable, rs->blend_src, rs->blend_dst, rs->blend_eq,
                        rs->color_mask };
    VkPipelineColorBlendAttachmentState *t;
    VkColorComponentFlags mask = 0;
    int i;

    if (scale_test_failure("blend-state"))
        return NULL;
    for (i = 0; i < s_nblend; i++)
        if (!memcmp(s_blend[i].key, key, sizeof key))
            return &s_blend[i].bs;
    if (s_nblend == MAX_STATE) {
        fprintf(stderr, "[GPU-D3D11] blend-state cache is full; draw rejected\n");
        return NULL;
    }
    t = &s_blend[s_nblend].bs.a;
    memset(t, 0, sizeof *t);
    t->blendEnable = rs->blend_enable ? VK_TRUE : VK_FALSE;
    t->srcColorBlendFactor = map_blend(rs->blend_src);
    t->dstColorBlendFactor = map_blend(rs->blend_dst);
    t->colorBlendOp = map_blend_op(rs->blend_eq);
    t->srcAlphaBlendFactor = alpha_only(t->srcColorBlendFactor);
    t->dstAlphaBlendFactor = alpha_only(t->dstColorBlendFactor);
    t->alphaBlendOp = t->colorBlendOp;
    if (rs->color_mask & 0x00010000u) mask |= VK_COLOR_COMPONENT_R_BIT;
    if (rs->color_mask & 0x00000100u) mask |= VK_COLOR_COMPONENT_G_BIT;
    if (rs->color_mask & 0x00000001u) mask |= VK_COLOR_COMPONENT_B_BIT;
    if (rs->color_mask & 0x01000000u) mask |= VK_COLOR_COMPONENT_A_BIT;
    t->colorWriteMask = mask;
    memcpy(s_blend[s_nblend].key, key, sizeof key);
    return &s_blend[s_nblend++].bs;
}

static RBlend *get_required_blend(const Nv2aRenderState *rs)
{
    RBlend *state = get_blend(rs);
    if (!state) {
        fprintf(stderr, "[GPU-D3D11] cannot create blend state; refusing to"
                        " draw with a default blend or color mask, stopping\n");
        fflush(stderr);
        abort();
    }
    return state;
}

static RDepth *get_ds(const Nv2aRenderState *rs, int has_depth)
{
    uint32_t key[10] = { has_depth && rs->depth_test_enable, rs->depth_func,
                         has_depth && rs->depth_write, has_depth && rs->stencil_enable,
                         rs->stencil_func, rs->stencil_func_mask, rs->stencil_write_mask,
                         rs->stencil_fail, rs->stencil_zfail, rs->stencil_zpass };
    RDepth *dd;
    int i;

    if (scale_test_failure("depth-state"))
        return NULL;
    for (i = 0; i < s_nds; i++)
        if (!memcmp(s_ds[i].key, key, sizeof key))
            return &s_ds[i].ds;
    if (s_nds == MAX_STATE) {
        fprintf(stderr, "[GPU-D3D11] depth-stencil state cache is full; draw rejected\n");
        return NULL;
    }
    dd = &s_ds[s_nds].ds;
    memset(dd, 0, sizeof *dd);
    /* D3D's DepthEnable gates both the test and the write, as Vulkan's depthTestEnable does */
    dd->test = key[0] || key[2] ? 1 : 0;
    dd->op = (uint8_t)(key[0] ? map_cmp(rs->depth_func) : VK_COMPARE_OP_ALWAYS);
    dd->write = key[2] ? 1 : 0;
    dd->stencil = key[3] ? 1 : 0;
    dd->front.compareMask = rs->stencil_func_mask & 0xFFu;
    dd->front.writeMask = rs->stencil_write_mask & 0xFFu;
    dd->front.compareOp = map_cmp(rs->stencil_func);
    dd->front.failOp = map_sop(rs->stencil_fail);
    dd->front.depthFailOp = map_sop(rs->stencil_zfail);
    dd->front.passOp = map_sop(rs->stencil_zpass);
    dd->back = dd->front;
    memcpy(s_ds[s_nds].key, key, sizeof key);
    return &s_ds[s_nds++].ds;
}

static RDepth *get_required_ds(const Nv2aRenderState *rs, int has_depth)
{
    RDepth *state = get_ds(rs, has_depth);
    if (!state) {
        fprintf(stderr, "[GPU-D3D11] cannot create depth-stencil state; refusing to"
                        " draw with untracked default depth writes, stopping\n");
        fflush(stderr);
        abort();
    }
    return state;
}

static VkSampler get_sampler(uint32_t addr_u, uint32_t addr_v, uint32_t filter,
                                       uint32_t control0, unsigned levels,
                                       uint32_t border_src, uint32_t border)
{
    VkSamplerCreateInfo sd;
    unsigned warnings;
    int i, custom = 0;
    float bcol[4] = { 0, 0, 0, 0 };

    if (scale_test_failure("sampler-state"))
        return VK_NULL_HANDLE;
    warnings = vkr_texture_sampler_info(&sd, addr_u, addr_v, filter, control0,
                                        levels, s_tex_mips, s_tex_aniso);
    /* perf11: NV2A BORDER (4) with the border source set to colour reads
     * SET_TEXTURE_BORDER_COLOR outside the image. Mapping it to CLAMP smeared
     * the edge texels of projected light/shadow textures across everything
     * outside the projection: the hard lines that move as the player walks.
     * Without the colour source NV2A clamps, as before. */
    if (border_src && (addr_u == 4 || addr_v == 4)) {
        uint32_t ba = (border >> 24) & 0xFF, br = (border >> 16) & 0xFF;
        uint32_t bg = (border >> 8) & 0xFF, bb = border & 0xFF;
        if (addr_u == 4) sd.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        if (addr_v == 4) sd.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        /* The exact SET_TEXTURE_BORDER_COLOR where the GPU has VK_EXT_custom_border_color. Without it, core
         * Vulkan's nearest over all four channels. Halo 2's object shadows border their texture with 00FFFFFF
         * (white, alpha 0): picked by alpha alone that was transparent black, and the floor round every player
         * went dark out to the edges of the shadow's triangles (the shadow reads colour, not alpha). */
        if (vkr.has_custom_border) {
            bcol[0] = br / 255.0f; bcol[1] = bg / 255.0f; bcol[2] = bb / 255.0f; bcol[3] = ba / 255.0f;
            custom = 1;
        } else {
            unsigned rgb = br + bg + bb;
            unsigned d_tb = rgb + ba;                           /* transparent black */
            unsigned d_ob = rgb + (255u - ba);                  /* opaque black */
            unsigned d_ow = (3u * 255u - rgb) + (255u - ba);    /* opaque white */
            if (d_tb <= d_ob && d_tb <= d_ow)
                sd.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
            else if (d_ow < d_ob)
                sd.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
            else
                sd.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        }
    }
    if (warnings) {
        static unsigned reports;
        if (reports++ < 16) {
            fprintf(stderr, "[GPU-MIPS] sampler filter 0x%08X:", filter);
            if (warnings & GPU_SAMPLER_UNKNOWN_MIN)
                fprintf(stderr, " unknown minification filter, using point;");
            if (warnings & GPU_SAMPLER_UNKNOWN_MAG)
                fprintf(stderr, " unknown magnification filter, using point;");
            if (warnings & GPU_SAMPLER_CONVOLUTION)
                fprintf(stderr, " convolution approximated by linear filtering;");
            if (warnings & GPU_SAMPLER_BIAS_CLAMPED)
                fprintf(stderr, " LOD bias clamped to the D3D11 limit;");
            if (warnings & GPU_SAMPLER_LOD_RANGE)
                fprintf(stderr, " inverted LOD clamps collapsed to the maximum;");
            fprintf(stderr, "%s\n", reports == 16 ? " further reports suppressed" : "");
        }
    }
    for (i = 0; i < s_nsamp; i++)
        if (!memcmp(&s_samp[i].key, &sd, sizeof sd) && !memcmp(s_samp[i].border, bcol, sizeof bcol))
            return s_samp[i].ss;
    if (s_nsamp == (s_tex_mips ? MAX_SAMP : MAX_STATE)) {
        static int reported;
        if (!reported++)
            fprintf(stderr, "[GPU-D3D11] sampler cache is full; cannot create sampler\n");
        return VK_NULL_HANDLE;
    }
    s_samp[s_nsamp].ss = custom ? vkr_sampler_border(&sd, bcol)   /* vk_core falls back to a dummy sampler on failure */
                                : vkr_sampler(&sd);
    memcpy(s_samp[s_nsamp].border, bcol, sizeof bcol);
    if (!s_samp[s_nsamp].ss)
        return VK_NULL_HANDLE;
    s_samp[s_nsamp].key = sd;
    if (sd.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
        sd.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) {
        static unsigned border_reports;
        if (border_reports++ < 8)
            fprintf(stderr, "[GPU-D3D11] border sampler: address %u/%u colour 0x%08X\n",
                    addr_u, addr_v, border);
    }
    return s_samp[s_nsamp++].ss;
}

static VkSampler get_required_sampler(uint32_t addr_u, uint32_t addr_v,
                                                uint32_t filter, uint32_t control0,
                                                unsigned levels,
                                                uint32_t border_src, uint32_t border)
{
    VkSampler state = get_sampler(addr_u, addr_v, filter, control0, levels,
                                            border_src, border);
    if (!state) {
        fprintf(stderr, "[GPU-D3D11] cannot create sampler state; refusing to"
                        " draw with a missing sampler, stopping\n");
        fflush(stderr);
        abort();
    }
    return state;
}

/* The zeta format's largest value (SURFACE_FORMAT bits 4-7: 1 Z16, 2
 * Z24S8). The CPU path compares the title's screen z with the raw clear
 * value in this range and ignores SET_CLIP_MIN/MAX, so depth is z / zmax. */
static float zeta_max(void)
{
    return ((nv2a_backend_reg(0x0208) >> 4) & 0xF) == 1 ? 65535.0f : 16777215.0f;
}

static unsigned s_rz_psdepth;   /* reversed depth: z-buffered draws that wrote depth in the pixel shader */

static void depth_consts(const Nv2aRenderState *rs, float out[4])
{
    (void)rs;
    out[0] = 0.0f;
    out[1] = 1.0f / zeta_max();
    out[2] = vkr_rz() ? 2.0f : 0.0f;   /* no vertex clamp: D3D clamps per pixel to 0..1; 2: reversed depth (VKR_RZ) */
    out[3] = 0.0f;
}

static void blend_factor(const Nv2aRenderState *rs, float bf[4])
{
#ifdef H2_BUGCAPTURE
    /* the capture's [CAPF] line: the first four constant-colour blends of each frame (atmospheric fog/haze) */
    if (s_capstats && rs->blend_enable && (rs->blend_src >= 0x8001 || rs->blend_dst >= 0x8001)) {
        if (s_cf.nconst < 4)
            s_cf.bcol[s_cf.nconst] = rs->blend_color;
        s_cf.nconst++;
    }
#endif
    bf[0] = ((rs->blend_color >> 16) & 0xFF) / 255.0f;
    bf[1] = ((rs->blend_color >> 8) & 0xFF) / 255.0f;
    bf[2] = (rs->blend_color & 0xFF) / 255.0f;
    bf[3] = ((rs->blend_color >> 24) & 0xFF) / 255.0f;
    if (rs->blend_src == 0x8003 || rs->blend_src == 0x8004 ||
        rs->blend_dst == 0x8003 || rs->blend_dst == 0x8004)
        bf[0] = bf[1] = bf[2] = bf[3];
}

static void set_alpha_test(const Nv2aRenderState *rs, float out[4])
{
    out[0] = out[1] = out[2] = out[3] = 0.0f;
    if (rs->alpha_test_enable) {
        out[0] = (float)(rs->alpha_func >= 0x200 && rs->alpha_func <= 0x207
                         ? rs->alpha_func - 0x200 : 7);
        out[1] = (float)(rs->alpha_ref & 0xFF);
        out[2] = 1.0f;
    }
}

/* ---- vertex ring ----------------------------------------------------------- */

/* The PC renderer kept one dynamic vertex buffer mapped NO_OVERWRITE (DISCARD when full). Here every
 * push takes transient memory of the batch being recorded (vk_core's ring: written by the CPU now, read
 * by the GPU in this batch), so there is no buffer to grow or discard. The buffer can differ from one
 * push to the next: bind the returned buffer + offset (rs_vb / rs_ib) on every draw. Vertex-program
 * draws still put their indices beside their vertices in one allocation (geom_push). */
#define RING_FAIL (~(VkDeviceSize)0)

/* `bytes` of `data` in the ring at a multiple of `align`: the offset in *buf, or RING_FAIL */
static VkDeviceSize ring_push(const void *data, UINT bytes, UINT align, VkBuffer *buf)
{
    VkDeviceSize off, a = 4;
    void *p;

    if (!bytes)
        return RING_FAIL;
    /* vk_core aligns to powers of two (16 at least); the vertex offset is bound in bytes, so the old
     * multiple-of-stride placement is not needed: the next power of two covers `align` */
    while (a < align)
        a <<= 1;
    p = vkr_ring_alloc(bytes, a, buf, &off);
    if (!p) {
        static unsigned reports;
        if (reports++ < 8)
            fprintf(stderr, "[GPU-VK] vertex ring allocation of %u bytes failed\n", bytes);
        return RING_FAIL;
    }
    memcpy(p, data, bytes);
    return off;
}

static void unpack_argb(uint32_t c, float o[4])
{
    o[0] = ((c >> 16) & 0xFF) / 255.0f;
    o[1] = ((c >> 8) & 0xFF) / 255.0f;
    o[2] = (c & 0xFF) / 255.0f;
    o[3] = ((c >> 24) & 0xFF) / 255.0f;
}

static const char s_clear_hlsl[] =
"cbuffer C : register(b2) { float4 color; float4 depth; };\n"
"float4 vs_main(uint id : SV_VertexID) : SV_Position {\n"
"  float2 p = float2((id << 1) & 2, id & 2);\n"
"  return float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, depth.x, 1.0);\n"
"}\n"
"float4 ps_main() : SV_Target { return color; }\n";

typedef struct {
    float color[4], depth[4];
} ClearConsts;

static VkrShader *s_clear_vs;
static VkrShader *s_clear_ps;
static RCBuf *s_clear_cb;
static RBlend s_clear_blend_obj[16];
static RBlend *s_clear_blend[16];
static RDepth s_clear_ds_obj[4];
static RDepth *s_clear_ds[4];

static void clear_error(const char *operation)
{
    fprintf(stderr, "[GPU-D3D11] %s failed; cannot safely clear the surface\n", operation);
    fflush(stderr);
    abort();
}

static void clear_resources(void)
{
    if (s_clear_vs)
        return;
    s_clear_vs = build_shader(s_clear_hlsl, "clear", "vs_main", "vs_5_0");
    s_clear_ps = build_shader(s_clear_hlsl, "clear", "ps_main", "ps_5_0");
    if (!s_clear_vs || !s_clear_ps)
        clear_error("compile rectangular clear shaders");
    s_clear_cb = rcb_create(sizeof(ClearConsts));
    if (!s_clear_cb)
        clear_error("create clear constants");
}

static RBlend *clear_blend(unsigned mask)
{
    VkPipelineColorBlendAttachmentState *target;

    if (s_clear_blend[mask])
        return s_clear_blend[mask];
    target = &s_clear_blend_obj[mask].a;
    memset(target, 0, sizeof *target);
    target->blendEnable = VK_FALSE;
    target->srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    target->dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
    target->colorBlendOp = VK_BLEND_OP_ADD;
    target->srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    target->dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    target->alphaBlendOp = VK_BLEND_OP_ADD;
    /* the clear flags' colour bits 4-7 are R, G, B, A in D3D's and Vulkan's write-mask order */
    target->colorWriteMask = (VkColorComponentFlags)(mask & 0xF);
    s_clear_blend[mask] = &s_clear_blend_obj[mask];
    return s_clear_blend[mask];
}

static RDepth *clear_depth_stencil(unsigned flags)
{
    RDepth *dd;

    if (s_clear_ds[flags])
        return s_clear_ds[flags];
    dd = &s_clear_ds_obj[flags];
    memset(dd, 0, sizeof *dd);
    dd->test = (flags & 1) != 0;
    dd->write = (flags & 1) != 0;
    dd->op = VK_COMPARE_OP_ALWAYS;
    dd->stencil = (flags & 2) != 0;
    dd->front.compareMask = dd->front.writeMask = 0xFF;
    dd->front.failOp = VK_STENCIL_OP_KEEP;
    dd->front.depthFailOp = VK_STENCIL_OP_KEEP;
    dd->front.passOp = VK_STENCIL_OP_REPLACE;
    dd->front.compareOp = VK_COMPARE_OP_ALWAYS;
    dd->back = dd->front;
    s_clear_ds[flags] = dd;
    return s_clear_ds[flags];
}

/* A clear the target clear cannot do (part of the colour channels, or part of a target, or a target
 * of another size than the pass): a full-screen triangle inside the scissor rectangle. */
static void clear_draw(const VkRect2D *rect, uint32_t flags, uint32_t argb,
                       uint32_t zstencil, float z)
{
    ClearConsts c;
    RBlend *blend;
    RDepth *ds;
    int counting;

    s_snap_draw = NULL;     /* a clear is not a draw that read the snapshot */
    clear_resources();
    blend = clear_blend((flags >> 4) & 0xF);
    ds = clear_depth_stencil(flags & 3);
    memset(&c, 0, sizeof c);
    unpack_argb(argb, c.color);
    c.depth[0] = z;
    rcb_update(s_clear_cb, &c, sizeof c);

    rs_layout(NULL);
    rs_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    rs_vs(s_clear_vs);
    rs_cb(VKD_STAGE_VS, 2, s_clear_cb);
    rs_gs(NULL);
    s_fragment.valid = 0;
    s_pipe.valid = 0;
    rs_ps(s_clear_ps);
    rs_cb(VKD_STAGE_PS, 2, s_clear_cb);
    rs_raster(s_rs);
    rs_scissor(rect->offset.x, rect->offset.y, rect->offset.x + (int32_t)rect->extent.width,
               rect->offset.y + (int32_t)rect->extent.height);
    s_fragment.scissor_valid = 0;
    rs_blend(blend, NULL);
    rs_depth(ds, zstencil & 0xFF);
    counting = query_suspend_clear();
    rs_draw(3, 0);
    query_resume_clear(counting);
}

/* The size a clear of the bound targets reaches: vk_core's pass covers the smallest bound target. */
static void clear_pass_size(VkrImage *color, VkrImage *depth, uint32_t *w, uint32_t *h)
{
    *w = *h = 0;
    if (color) { *w = color->w; *h = color->h; }
    if (depth) {
        if (!*w || depth->w < *w) *w = depth->w;
        if (!*h || depth->h < *h) *h = depth->h;
    }
}

/* ---- the back end ---------------------------------------------------------- */

static void d3d_clear(const Nv2aSurface *s, const Nv2aRenderState *rs, uint32_t flags,
                      uint32_t argb, uint32_t zstencil)
{
    uint32_t depth_flags = flags & 3;
    uint32_t color_flags = flags & 0xF0;
    VkRect2D rect;
    int32_t rl, rt, rr, rb;
    VkrImage *bound_color, *bound_depth;
    uint32_t pass_w, pass_h;
    float c[4], z;
    int full_color, full_depth;

    if (!begin(s, rs, flags))
        return;
    surface_clear_rect(s, s_cur, &rect);
    rl = rect.offset.x;
    rt = rect.offset.y;
    rr = rect.offset.x + (int32_t)rect.extent.width;
    rb = rect.offset.y + (int32_t)rect.extent.height;
    s_st.clears++;
    if (rtlog_on())
        fprintf(stderr, "[RTLOG] g%u clear %08X flags %X argb %08X zstencil %08X (zmax %.0f) rect %d,%d-%d,%d of %ux%u\n", s_gen,
                s_cur->va, flags, argb, zstencil, zeta_max(), (int)rl, (int)rt, (int)rr, (int)rb, s_cur->pw, s_cur->ph);
    if (rl >= rr || rt >= rb)
        return;
    full_color = rl == 0 && rt == 0 &&
                 (uint32_t)rr == s_cur->pw && (uint32_t)rb == s_cur->ph;
    full_depth = s_cur_depth && rl == 0 && rt == 0 &&
                 (uint32_t)rr == s_cur_depth->w &&
                 (uint32_t)rb == s_cur_depth->h;
    z = zeta_max() == 65535.0f ? (zstencil & 0xFFFFu) / 65535.0f
                               : (zstencil >> 8) / 16777215.0f;
    z = vkr_depth_enc(z);
    /* the images bind_targets bound (the MSAA twins while they are being drawn) */
    bound_color = (s_cur->msaa_rtv && s_cur->msaa_dirty) ? s_cur->msaa_tex : s_cur->tex;
    bound_depth = !s_cur_depth ? NULL
                : (s_cur->msaa_rtv && s_cur->msaa_dirty && s_cur_depth->msaa_dsv)
                ? s_cur_depth->msaa_tex : s_cur_depth->tex;
    clear_pass_size(bound_color, bound_depth, &pass_w, &pass_h);
    /* D3D cleared the whole view. A clear of the bound targets (folded into the pass's load op when
     * nothing was drawn yet: cheap on tiled GPUs) reaches the pass's area, the smallest bound target;
     * a target larger than that is cleared as an image. */
    if ((flags & 0xF0) == 0xF0 && full_color) {
        unpack_argb(argb, c);
        if (bound_color && bound_color->w <= pass_w && bound_color->h <= pass_h)
            vkr_clear_targets(1u, c, 0, 0.0f, 0, NULL);
        else if (bound_color)
            vkr_image_clear_color(bound_color, c);
        flags &= ~0xF0u;
    }
    if ((flags & 3) && full_depth) {
        VkImageAspectFlags f = ((flags & 1) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                               ((flags & 2) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (bound_depth && bound_depth->w <= pass_w && bound_depth->h <= pass_h)
            vkr_clear_targets(0, NULL, f, z, zstencil & 0xFF, NULL);
        else if (bound_depth)
            vkr_image_clear_depth(bound_depth, f & bound_depth->aspect, z, zstencil & 0xFF);
        s_cur_depth->initialized |= flags & 3;
        flags &= ~3u;
    }
    if (!s_cur_depth) {
        if ((flags & 3) && rs && rs->zeta_va)
            fprintf(stderr, "[GPU-D3D11] cannot clear unavailable depth surface %08X\n",
                    rs->zeta_va);
        flags &= ~3u;
    }
    if (flags & 0xF3)
        clear_draw(&rect, flags, argb, zstencil, z);
    if (s_cur_depth && (depth_flags & 2))
        s_cur_depth->sbyte_serial = 0;
    if (s_cur_depth && depth_flags)
        depth_written(s_cur_depth);
    if (color_flags) {
        if (color_flags == 0xF0 && full_color) {
            s_cur->alias_uncertain = 0;
            s_cur->wserial = ++s_wserial; s_cur->write_gen = s_gen; note_depth_use();
            if (!mirror_full_color_clear(s_cur, argb)) {
                s_cur->gpu_dirty = 1; s_cur->wserial = ++s_wserial; s_cur->write_gen = s_gen; note_depth_use();
                s_cur->guest_exact = 0;
                s_cur->alias_uncertain = 1;
            }
        } else {
            s_cur->gpu_dirty = 1; s_cur->wserial = ++s_wserial; s_cur->write_gen = s_gen; note_depth_use();
            s_cur->guest_exact = 0;
        }
    }
}

/* The vertex shader's depth-range clip (zinfo in GpuVshConsts): SET_CLIP_MIN/MAX
 * applied when SET_ZMIN_MAX_CONTROL's ZCLAMP_EN field is CULL (bits 4-7 zero),
 * in screen w when SET_CONTROL0 bit 16 (Z_PERSPECTIVE_ENABLE, the w-buffer) is
 * set and in screen z otherwise -- the unit the title depth-tests in, as on the
 * NV2A and in xemu. Halo 2's cinematic depth of field draws its far scene with
 * min = the focal depth and its near layer (80C3F000) with max = the focal
 * depth; without the clip the near layer also held the whole room, which hid
 * the far scene's marines and drone. CLAMP mode leaves geometry as before.
 * RECOMP_GPU_ZCLIP=0 turns it off. */
/* 3D draws without the geometry shader: the w-buffer from the pixel's own w (the vertex program passes the clip range,
 * vsh_hlsl.c) and two-sided lighting from the rasterizer's facing (rc_hlsl.c, key.wbuffer bits 1-2). Qualcomm (Adreno
 * 619, 2026-12-10): a 3D draw through the geometry shader comes out with 8x8-pixel holes and stretched triangles, so
 * there only the 2D layer's squeeze uses it. VKR_PS_WBUF=1 / 0 forces it on / off (test). */
static int ps_only(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("VKR_PS_WBUF");
        /* Qualcomm: GS 3D draws leave holes; ARM Mali: a GS radar quad hangs the GPU (2.3 s stalls, 2026-12-11) */
        on = e ? e[0] == '1' : (vkr.props.vendorID == 0x5143 || vkr.props.vendorID == 0x13B5);
        if (on) fprintf(stderr, "[GPU-VK] w-buffer and two-sided lighting in the pixel shader (no geometry shader)\n");
    }
    return on;
}

/* VKR_WBUF_VS=1 (off by default since 2026-12-12; test): a w-buffered draw takes the depth the vertex program already gives each corner (the w-buffer
 * value, interpolated across the triangle by the rasterizer) instead of the pixel shader writing the pixel's exact
 * w. A shader depth write turns off early depth rejection on tiled mobile GPUs, so every hidden pixel is shaded.
 * The clip range is the vertex program's clip distances either way. Mali-G57 (2026-12-11): the 2.3 s GPU stalls
 * (54-69 a match) went to 0 with it, median frame 64 -> 51 ms. */
static int wbuf_vs(void)
{
    static int on = -1;
    if (on < 0) {
        /* Off: the rasterizer blends the corners' w-buffer values straight across the screen, while w is not
         * linear there, so a big triangle near the camera (the ground at the player's feet in campaign, onn
         * 2026-12-12) came out too deep and was drawn over. No stalls on the onn without it now.
         * On for old Qualcomm drivers, where the shader's depth breaks the whole picture (vkr_old_adreno). */
        const char *e = getenv("VKR_WBUF_VS");
        on = e && (e[0] == '0' || e[0] == '1') ? e[0] == '1' : vkr_old_adreno();
        if (on) fprintf(stderr, "[GPU-VK] w-buffer depth from the vertices (no shader depth write)\n");
    }
    return on;
}

static void zclip_info(float out[4])
{
    static int zclip_on = -1, wbuf_on = -1;
    out[0] = out[1] = out[2] = out[3] = 0.0f;
    if (zclip_on < 0) {
        const char *e = getenv("RECOMP_GPU_ZCLIP");
        zclip_on = !(e && e[0] == '0');
        e = getenv("RECOMP_GPU_WBUFFER");
        wbuf_on = !(e && e[0] == '0');
    }
    /* SET_CONTROL0 Z_PERSPECTIVE_ENABLE: the w-buffer stores w (which the
     * title scales to depth units) instead of z, as xemu does; titles that
     * read depth back as a colour texture (Halo 2's patchy fog) expect it.
     * RECOMP_GPU_WBUFFER=0 keeps z. */
    static unsigned wpoll;
    static int woff;
    if (wbuf_on && !toggle_off("wbuffer_off", &wpoll, &woff) &&
        (nv2a_backend_reg(0x0290) & (1u << 16)))
        out[3] = 1.0f;
    if (zclip_on && ((nv2a_backend_reg(0x1D78) >> 4) & 0xF) == 0) {
        uint32_t umin = nv2a_backend_reg(0x0394), umax = nv2a_backend_reg(0x0398);
        float fmin, fmax;
        memcpy(&fmin, &umin, sizeof fmin);
        memcpy(&fmax, &umax, sizeof fmax);
        if (fmax > fmin) {
            out[0] = fmin;
            out[1] = fmax;
            out[2] = 1.0f;
        }
    }
}

static int set_window_clip(const Nv2aSurface *s)
{
    static struct {
        uint32_t rect[NV2A_WINDOW_CLIP_COUNT][4];
        uint32_t info[4];
    } last;
    static int have_last;
    struct {
        uint32_t rect[NV2A_WINDOW_CLIP_COUNT][4];
        uint32_t info[4];
    } c;
    unsigned i;

    memset(&c, 0, sizeof c);
    if (s->window_clip_enabled && s->window_clip.axes == 3) {
        uint32_t sx = s->aa_sx > 1 ? 2 : 1, sy = s->aa_sy > 1 ? 2 : 1;
        c.info[0] = s->window_clip.uniform ? 1 : NV2A_WINDOW_CLIP_COUNT;
        c.info[1] = s->window_clip.exclusive;
        for (i = 0; i < c.info[0]; i++) {
            uint32_t h = s->window_clip.horizontal[i];
            uint32_t v = s->window_clip.vertical[i];
            uint32_t x0 = (h & 0xFFFu) * sx;
            uint32_t x1 = (((h >> 16) & 0xFFFu) + 1) * sx;
            uint32_t y0 = (v & 0xFFFu) * sy;
            uint32_t y1 = (((v >> 16) & 0xFFFu) + 1) * sy;
            c.rect[i][0] = (uint32_t)scale_edge(x0, s_cur->w, s_cur->pw);
            c.rect[i][1] = (uint32_t)scale_edge(x1, s_cur->w, s_cur->pw) - 1;
            c.rect[i][2] = (uint32_t)scale_edge(y0, s_cur->h, s_cur->ph);
            c.rect[i][3] = (uint32_t)scale_edge(y1, s_cur->h, s_cur->ph) - 1;
        }
    }
    {
        static unsigned spoll;
        static int soff;
        uint32_t holes = gpu_stipple_holes();
        if (!toggle_off("stipple_off", &spoll, &soff)) c.info[1] |= holes << 16;
    }
    if (!have_last || memcmp(&last, &c, sizeof c)) {
        rcb_update(s_window_cb, &c, sizeof c);
        memcpy(&last, &c, sizeof c);
        have_last = 1;
    }
    if (!bind_cache_on() || !s_fragment.valid || s_fragment.window_cb != s_window_cb) {
        rs_cb(VKD_STAGE_PS, 1, s_window_cb);
        s_fragment.window_cb = s_window_cb;
    }
    return 1;
}

static void d3d_draw_impl(const Nv2aSurface *s, const Nv2aBatch *b);
int h2_server_headless(void);   /* h2_server.c: the dedicated server draws nothing */
static int s_headless = -1;
static void d3d_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    if (s_headless < 0) s_headless = h2_server_headless();
    if (s_headless) return;
    RPZ_BEGIN(rpz_t);
    d3d_draw_impl(s, b);
    RPZ_END(RPZ_DRAW, rpz_t);
}
static void d3d_draw_impl(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *rs;
    BaseConsts c;
    UINT stride = sizeof(Nv2aVertex);
    VkDeviceSize offs;
    VkBuffer vb = VK_NULL_HANDLE;
    VkImageView srv = NULL;
    VkSampler ss = NULL;
    RDepth *ds;
    float bf[4], tw = 1.0f, th = 1.0f;
    unsigned mip_levels = 1;

    if (!b || !b->count || !b->state || !begin(s, b->state, 0) ||
        !sync_drawn_surface(s_cur) || !set_window_clip(s))
        return;
    rs = b->state;
    if (b->texture) {
        if (s_depth_texture && b->texture->color == 0x2E) {
            uint32_t mode = nv2a_backend_reg(0x1E70) & 0x1F;
            int cube = (nv2a_backend_reg(0x1B04) & 4) != 0;
            if (cube || mode != 1) {
                reject_depth_mode(mode, cube, 1);
                return;
            }
        }
        srv = get_texture(b->texture, 0, 0, &tw, &th, &mip_levels);
        if (!srv && required_depth_alias(b->texture, 0))
            return;
        if (srv)
            ss = get_required_sampler(b->texture->addr_u, b->texture->addr_v,
                                      b->texture->filter,
                                      tex_lod_control(nv2a_backend_reg(0x1B0C), s_tex_lod_extra),
                                      mip_levels, b->texture->border_src,
                                      b->texture->border);
    }
    memset(&c, 0, sizeof c);
    c.surf[0] = (float)s_cur->w; c.surf[1] = (float)s_cur->h;
    c.surf[2] = 1.0f / s_cur->w; c.surf[3] = 1.0f / s_cur->h;
    if (srv) {
        c.tex[0] = 1.0f / tw;
        c.tex[1] = 1.0f / th;
        c.tex[2] = 1.0f;
        if (b->texture->color == 0x2E && s_depth_texture)
            c.tex[3] = (float)((nv2a_backend_reg(0x1E6C) & 7) + 1);
    }
    set_alpha_test(rs, c.alpha);
    depth_consts(rs, c.depth);
    rcb_update(s_base_cb, &c, sizeof c);
    offs = ring_push(b->vertices, b->count * stride, stride, &vb);
    if (offs == RING_FAIL)
        return;
    ds = get_required_ds(rs, s_cur_depth != NULL);
    blend_factor(rs, bf);
    rs_layout(s_base_layout);
    rs_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    rs_vb(0, vb, offs, stride);
    rs_vs(s_base_vs);
    rs_cb(VKD_STAGE_VS, 0, s_base_cb);
    rs_gs(NULL);
    s_fragment.valid = 0;
    s_pipe.valid = 0;
    rs_ps(s_base_ps);
    rs_cb(VKD_STAGE_PS, 0, s_base_cb);
    rs_srv(VKD_STAGE_PS, 0, srv);
    rs_sampler(VKD_STAGE_PS, 0, ss);
    rs_raster(s_rs);
    rs_blend(get_required_blend(rs), bf);
    rs_depth(ds, rs->stencil_ref & 0xFF);
    rs_draw(b->count, 0);
    s_cur->gpu_dirty = 1; s_cur->wserial = ++s_wserial; s_cur->write_gen = s_gen; note_depth_use();
    note_stencil_byte(rs);
    s_cur->guest_exact = 0;
    if (s_cur_depth && depth_state_can_write(rs))
        depth_written(s_cur_depth);
    s_st.draws++;
    s_st.tris += b->count / 3;
}

/* Without programmed combiners the CPU path draws stage 0 times diffuse; a
 * one-stage combiner computing T0 * D0 (or D0 alone) is the same thing. */
static void simple_combiner(const Nv2aXBatch *b, Nv2aCombiner *rc)
{
    memset(rc, 0, sizeof *rc);
    rc->control = 1;
    rc->stage_program = b->tex_valid[0] ? 1 : 0;
    /* A = T0 (reg 8) or 1 (reg 0 inverted), B = D0 (reg 4); out to R12
     * (spare0), which the final combiner absent reads as the result. */
    rc->color_icw[0] = (b->tex_valid[0] ? 0x08u : 0x20u) << 24 | 0x04u << 16;
    rc->alpha_icw[0] = (b->tex_valid[0] ? 0x18u : 0x30u) << 24 | 0x14u << 16;
    rc->color_ocw[0] = 0x0Cu << 4;
    rc->alpha_ocw[0] = 0x0Cu << 4;
}

/* The rasteriser state for a batch: no culling, unless the batch asks the
 * back end to cull as the CPU path would (draw_vsh with RECOMP_CULL_FACE).
 * NULL when both faces are culled. The executor's surface space has y
 * down, where D3D judges winding too; a positive area is clockwise. */
static int s_rs_bias_active;    /* batch_rs chose a decal-biased state */
static int s_prep_vsh;          /* xdraw_prepare is for a GPU vertex-program draw */

/* The title's polygon offset (NV097_SET_POLY_OFFSET_FILL_ENABLE 0x0384, SET_POLYGON_OFFSET_SCALE_FACTOR 0x0A78,
 * _BIAS 0x0A7C) as a D3D depth bias. Halo 2 draws its dynamic lights' shadow maps with it, so the surfaces that
 * cast a shadow do not shadow themselves (the idea; Halo 2's shadow passes turned out not to set it). Units are depth-buffer steps
 * (D24: 1/2^24, as D3D counts them); the slope factor is per guest pixel, so it grows with the resolution scale.
 * Only for vertex-program draws whose depth the rasteriser writes (a w-buffered draw writes SV_Depth, which the
 * bias does not reach). Off unless RECOMP_GPU_POLY_OFFSET=1 (test): the shadow passes did not turn the offset on
 * after all (no [POFF] line in testing), and decals that may use it are unchecked. */
#define POFF_CACHE 16
static struct { int cull, units; float slope; RRaster rs; } s_poff[POFF_CACHE];
static int s_npoff;

/* cull: 0 none, else 1 + (back << 1 | ccw) */
static const RRaster *poff_rs(int cull, int units, float slope)
{
    RRaster *rd;
    int i;
    for (i = 0; i < s_npoff; i++)
        if (s_poff[i].cull == cull && s_poff[i].units == units && s_poff[i].slope == slope)
            return &s_poff[i].rs;
    if (s_npoff == POFF_CACHE) {
        /* the entries are reused in place: nothing may skip binding one because its address matches */
        s_fragment.valid = 0;
        s_npoff = 0;
    }
    rd = &s_poff[s_npoff].rs;
    memset(rd, 0, sizeof *rd);
    rd->cull = !cull ? VK_CULL_MODE_NONE : ((cull - 1) & 2) ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_BIT;
    rd->front_ccw = cull && ((cull - 1) & 1) ? 1 : 0;
    rd->depth_clip = 0;
    rd->scissor = 1;
    rd->bias = units != 0 || slope != 0.0f;
    rd->bias_const = (float)units;
    rd->bias_slope = slope;
    s_poff[s_npoff].cull = cull;
    s_poff[s_npoff].units = units;
    s_poff[s_npoff].slope = slope;
    return &s_poff[s_npoff++].rs;
}

static void zclip_info(float out[4]);

static const RRaster *batch_rs_poff(const Nv2aXBatch *b, const RRaster *plain)
{
    static int on = -1;
    static unsigned poll;
    static int off_state, noted;
    uint32_t vs, vb;
    float scale, bias, k, zi[4];
    int cull;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_POLY_OFFSET");
        on = e && e[0] == '1';              /* test only: off unless =1 (not seen in use; decals unchecked) */
    }
    if (!on || !plain || !s_prep_vsh || !(nv2a_backend_reg(0x0384) & 1) || !s_cur || !s_cur->w ||
        toggle_off("poff_off", &poll, &off_state))
        return plain;
    zclip_info(zi);
    if (zi[3] > 0.5f)                       /* w-buffered: SV_Depth */
        return plain;
    vs = nv2a_backend_reg(0x0A78);
    vb = nv2a_backend_reg(0x0A7C);
    memcpy(&scale, &vs, 4);
    memcpy(&bias, &vb, 4);
    if ((scale == 0.0f && bias == 0.0f) || !(scale > -1e30f && scale < 1e30f) || !(bias > -1e30f && bias < 1e30f))
        return plain;
    k = (float)s_cur->pw / (float)s_cur->w;
    if (noted++ < 4)
        fprintf(stderr, "[POFF] polygon offset scale %g bias %g on %08X %ux%u (render scale %.2f)\n", scale, bias,
                s_cur->va, s_cur->w, s_cur->h, k);
    cull = (!b->cull || !b->state->cull_enable) ? 0
         : 1 + ((b->state->cull_face != 0x404u ? 1 : 0) << 1 | (b->state->front_face == 0x901u ? 1 : 0));
    return poff_rs(cull, (int)(bias >= 0 ? bias + 0.5f : bias - 0.5f), scale * k);
}

static const RRaster *batch_rs(const Nv2aXBatch *b)
{
    const Nv2aRenderState *rs = b->state;
    static unsigned poll;
    static int bias_on = 1, file_init;
    static const char *bias_file;
    int bias = 0;
    if (!file_init) {
        bias_file = getenv("RECOMP_GPU_DECAL_BIAS_FILE");
        file_init = 1;
    }
    if (s_rs_bias) {
        if (bias_file && (poll++ & 1023u) == 0) {
            int now = GetFileAttributesA(bias_file) != INVALID_FILE_ATTRIBUTES;
            if (now != bias_on)
                fprintf(stderr, "[DECALBIAS] %s\n", now ? "on" : "off");
            bias_on = now;
        }
        static unsigned bpoll;
        static int boff;
        bias = bias_on && !toggle_off("bias_off", &bpoll, &boff) && rs->depth_test_enable && rs->depth_func == 0x203 &&
               !rs->depth_write && rs->blend_enable;
    }
    s_rs_bias_active = bias;
    /* Depth-only vertex-program draws (the dynamic lights' shadow maps) cull as the title asks. Halo 2 culls
     * front faces there; drawn unculled, the floor under a light came into its map at the near plane (depth
     * about 0) and lay as fixed dark diamonds on the lit floor (GitHub issue #15). The vertex-program path
     * gives a strip's triangles one winding, so its faces cull right. RECOMP_GPU_SHADOW_CULL=0: off (test). */
    static int shadow_cull = -1;
    if (shadow_cull < 0) {
        const char *e = getenv("RECOMP_GPU_SHADOW_CULL");
        shadow_cull = !(e && e[0] == '0');
    }
    /* Every vertex-program draw culls as the title asks (GitHub issue #26, Windows 7de4855). Drawn with both faces,
     * the back of Cairo Station's window-wall panels painted the window grey and wrote depth there, so the sky drawn
     * last never showed, and the floor grate's undersides filled its gaps. cull_off (toggle dir): both faces again. */
    static unsigned cpoll;
    static int coff;
    int vsh_cull = s_prep_vsh && !toggle_off("cull_off", &cpoll, &coff);
    if (!(b->cull || vsh_cull || (shadow_cull && s_prep_vsh && rs->color_mask == 0 && rs->depth_write)) ||
        !rs->cull_enable)
        return bias ? s_rs_bias : s_rs;
    if (rs->cull_face == 0x408u)
        return NULL;
    return (bias ? s_rs_cull_bias : s_rs_cull)[rs->cull_face != 0x404u][rs->front_face == 0x901u];
}

static GpuRcConsts s_xlast;         /* the last batch's constants, for vsh_readback */
static int s_xlast_valid;

static void bind_fragment_pipeline(VkrShader *ps, const RRaster *raster,
                                   RBlend *blend, RDepth *depth,
                                   UINT stencil, const float factor[4],
                                   VkSampler const samplers[4])
{
    if (!s_fragment.valid) {
        s_fragment.srv_valid = 0;
        s_fragment.scissor_valid = 0;
    }
    if (!s_fragment.valid || s_fragment.ps != ps)
        rs_ps(ps);
    if (!s_fragment.valid)
        rs_cb(VKD_STAGE_PS, 0, s_xcb);
    if (!s_fragment.valid || memcmp(s_fragment.samplers, samplers, sizeof s_fragment.samplers)) {
        unsigned i;
        for (i = 0; i < 4; i++)
            rs_sampler(VKD_STAGE_PS, i, samplers[i]);
    }
    if (!s_fragment.valid || s_fragment.raster != raster)
        rs_raster(raster);
    if (!s_fragment.valid || s_fragment.blend != blend ||
        memcmp(s_fragment.factor, factor, sizeof s_fragment.factor))
        rs_blend(blend, factor);
    if (!s_fragment.valid || s_fragment.depth != depth || s_fragment.stencil != stencil)
        rs_depth(depth, stencil);

    s_fragment.ps = ps;
    s_fragment.raster = raster;
    s_fragment.blend = blend;
    s_fragment.depth = depth;
    s_fragment.stencil = stencil;
    memcpy(s_fragment.samplers, samplers, sizeof s_fragment.samplers);
    memcpy(s_fragment.factor, factor, sizeof s_fragment.factor);
    s_fragment.valid = 1;
}

/* Everything a transformed batch needs but its vertices: targets, combiner
 * shader, textures, samplers and output-merger state. 1 ready, 0 failed, -1
 * nothing to draw (both faces culled). */
static int xdraw_prepare_impl(const Nv2aSurface *s, const Nv2aXBatch *b);
static int xdraw_prepare(const Nv2aSurface *s, const Nv2aXBatch *b)
{
    RPZ_BEGIN(rpz_t);
    int r = xdraw_prepare_impl(s, b);
    RPZ_END(RPZ_DRAW_PIXEL, rpz_t);
#ifdef RECOMP_DEBUG_TOOLS
    if (r > 0)
        dl_outcome("drawn", NULL);
    else if (r < 0)
        dl_outcome("culled", "both faces culled");
    else
        dl_outcome("declined", "prepare failed");
#endif
    return r;
}
static int xdraw_prepare_impl(const Nv2aSurface *s, const Nv2aXBatch *b)
{
    s_draw_wide_kind = WIDE_NONE;
    const Nv2aRenderState *rs;
    const Nv2aCombiner *rc;
    Nv2aCombiner simple;
    GpuRcKey key;
    GpuRcConsts c;
    VkrShader *ps;
    const RRaster *rst;
    RDepth *ds;
    VkImageView srv[4] = { NULL, NULL, NULL, NULL };
    VkSampler ss[4] = { NULL, NULL, NULL, NULL };
    float bf[4];
    int st;

    s_xprep_texrej = 0;
    s_snap_draw = NULL;
    if (!b || !b->state || !s || !s->color_va) {
        s_xrej[0]++;
#ifdef RECOMP_DEBUG_TOOLS
        debug_note("declined", "no_color_surface", s ? s->color_va : 0, 0, 0, 0, 0);
#endif
        return 0;
    }
    RPZ_BEGIN(rpz_u0);
    int began = begin(s, b->state, 0);
    RPZ_END(RPZ_USER0, rpz_u0);
    if (!began) {
        s_xrej[1]++;
#ifdef RECOMP_DEBUG_TOOLS
        debug_note("declined", "begin_failed", s->color_va, 0, 0, 0, 1);
#endif
        return 0;
    }
    RPZ_BEGIN(rpz_u1);
    int synced = sync_drawn_surface(s_cur) && set_window_clip(s);
    RPZ_END(RPZ_USER1, rpz_u1);
    if (!synced) {
        s_xrej[2]++;
#ifdef RECOMP_DEBUG_TOOLS
        debug_note("declined", "guest_sync_clip", s->color_va, 0, 0, 0, 2);
#endif
        return 0;
    }
    rs = b->state;
    rst = batch_rs(b);
    if (!rst)
        return -1;
    rst = batch_rs_poff(b, rst);
    rc = b->rc;
    if (!rc) {
        simple_combiner(b, &simple);
        rc = &simple;
    }
    memset(&key, 0, sizeof key);
    memcpy(key.color_icw, rc->color_icw, sizeof key.color_icw);
    memcpy(key.alpha_icw, rc->alpha_icw, sizeof key.alpha_icw);
    memcpy(key.color_ocw, rc->color_ocw, sizeof key.color_ocw);
    memcpy(key.alpha_ocw, rc->alpha_ocw, sizeof key.alpha_ocw);
    key.final0 = rc->final0;
    key.final1 = rc->final1;
    key.control = rc->control;
    key.stage_program = rc->stage_program;
    key.clip_plane_mode = b->clip_plane_mode;
    for (st = 0; st < 4; st++)
        if (nv2a_backend_reg(0x1B0C + st * 0x40) & (1u << 2))
            key.alpha_kill |= 1u << st;
    if (s_prep_vsh) {
        float zi[4];
        zclip_info(zi);
        key.wbuffer = zi[3] > 0.5f;
        if (ps_only() && rs && rst && nv2a_backend_reg(0x17C4)) {
            static int twoside = -1;
            if (twoside < 0) { const char *e = getenv("RECOMP_GPU_TWOSIDE"); twoside = !(e && e[0] == '0'); }
            /* bit 1: back faces take the back colours; bit 2: the NV2A's front is the rasterizer's back (its
             * FRONT_FACE winding is not the pipeline's) */
            if (twoside) key.wbuffer |= 2u | (((rs->front_face == 0x901u) != (rst->front_ccw != 0)) ? 4u : 0u);
        }
        if (ps_only() && (wbuf_vs() || vkr_ab_wbuf_vs()))     /* the w-buffer depth from the vertices: no shader depth write */
            key.wbuffer &= ~1u;
    }
    if (vkr_rz()) {
        /* reversed depth: depth textures decode it (bit 16); a w-buffered draw's depth comes from the vertices
         * (vsh_hlsl.c), a z-buffered one that tests or writes depth encodes it in the pixel shader (bit 3) */
        key.wbuffer |= 0x10000u;
        if (s_prep_vsh) {
            /* while pixels are counted: the shader's depth where the driver counts wrong without (vkr_rz) */
            if ((key.wbuffer & 1u) && !vkr_ab_rz_ps() && !(s_q_active && vkr_rz_query_ps())) key.wbuffer &= ~1u;
            else if (s_cur_depth && rs && (rs->depth_test_enable || rs->depth_write)) {
                key.wbuffer |= 8u;
                if (++s_rz_psdepth == 1 || s_rz_psdepth == 1000 || s_rz_psdepth == 100000)
                    fprintf(stderr, "[GPU-VK] reversed depth: %u z-buffered draws wrote depth in the pixel shader (g%u)\n",
                            s_rz_psdepth, s_gen);
            }
        }
    }
    memset(&c, 0, sizeof c);
    {
        /* Bump-env / dot-product stages (modes 6-18) read the dot mapping,
         * the input stage, the bump matrices and the eye vector. Only keyed
         * when used so ordinary shaders keep their cache entries. */
        int dep = 0;
        for (st = 0; st < 4; st++)
            if (((rc->stage_program >> (st * 5)) & 0x1F) >= 6)
                dep = 1;
        if (dep) {
            key.dot_mapping = nv2a_backend_reg(0x1E74) & 0xFFF;
            key.other_input = nv2a_backend_reg(0x1E78) & 0x00FF0000u;
            for (st = 0; st < 4; st++) {
                uint32_t r[6];
                int j;
                for (j = 0; j < 4; j++)
                    r[j] = nv2a_backend_reg(0x1B28 + st * 0x40 + j * 4);   /* SET_BUMP_ENV_MAT 00 01 10 11 */
                /* SET_BUMP_ENV_SCALE / _OFFSET. These were read 0x10 too far on (0x1B38.. and 0x1B48/4C): the
                 * matrix was this stage's scale and offset and the next stage's texture address and format, so
                 * every bump-env surface sampled its texture wrong -- Warlock's puddles drew as a white sheet
                 * (GitHub issue #4, 2026-11-28). */
                r[4] = nv2a_backend_reg(0x1B38 + st * 0x40);
                r[5] = nv2a_backend_reg(0x1B3C + st * 0x40);
                memcpy(c.bumpmat[st], r, 16);
                memcpy(&c.bumplum[st][0], &r[4], 4);
                memcpy(&c.bumplum[st][1], &r[5], 4);
                {   /* the bump-env input stage's texture is G8B8, decoded offset-binary (texture_decode.c) */
                    int in = st <= 1 ? 0 : st == 2 ? (int)((key.other_input >> 16) & 0xF)
                                                   : (int)((key.other_input >> 20) & 0xF);
                    uint32_t fmt;
                    if (in >= st) in = st - 1;
                    fmt = in >= 0 ? b->tex[in].color : 0;
                    c.bumplum[st][2] = st > 0 && (fmt == 0x28 || fmt == 0x17) ? 1.0f : 0.0f;
                }
            }
            {
                uint32_t e[3] = { nv2a_backend_reg(0x181C), nv2a_backend_reg(0x1820),
                                  nv2a_backend_reg(0x1824) };
                memcpy(c.eyevec, e, sizeof e);
            }
            s_st.texmode_dep++;
#ifdef RECOMP_DEBUG_TOOLS
            {   /* debug builds: data\psdebug.txt (a number, read once a second) makes bump-env shaders show
                 * one input alone (rc_hlsl.c) -- to see which texture a surface's colour comes from */
                static DWORD next;
                static uint32_t show;
                DWORD now = GetTickCount();
                if (now >= next) {
                    FILE *f = fopen("data\\psdebug.txt", "rb");
                    next = now + 1000;
                    show = 0;
                    if (f) { int v = 0; if (fscanf(f, "%d", &v) == 1 && v > 0 && v < 9) show = (uint32_t)v; fclose(f); }
                }
                key.debug_show = show;
            }
#endif
        }
    }
    if (rtlog_on())   /* render log: the draw's combiner, matching RECOMP_DEBUG_RC_DUMP's rc_<n>_<control>_<final0>_<final1> */
        fprintf(stderr, "[RTLOG] g%u combiner control %08X final %08X %08X stages %05X dotmap %03X other %08X"
                        " bumpmat1 %g %g %g %g\n",
                s_gen, key.control, key.final0, key.final1, key.stage_program, key.dot_mapping, key.other_input,
                c.bumpmat[1][0], c.bumpmat[1][1], c.bumpmat[1][2], c.bumpmat[1][3]);
    if (rtlog_on())   /* the combiner constants (ARGB) as this draw has them */
        fprintf(stderr, "[RTLOG] g%u factors c0 %08X %08X %08X %08X %08X %08X %08X %08X"
                        " c1 %08X %08X %08X %08X %08X %08X %08X %08X fc %08X %08X\n", s_gen,
                rc->factor0[0], rc->factor0[1], rc->factor0[2], rc->factor0[3],
                rc->factor0[4], rc->factor0[5], rc->factor0[6], rc->factor0[7],
                rc->factor1[0], rc->factor1[1], rc->factor1[2], rc->factor1[3],
                rc->factor1[4], rc->factor1[5], rc->factor1[6], rc->factor1[7], rc->final_c0, rc->final_c1);
    if (rtlog_on())   /* each stage's SET_TEXTURE_CONTROL0 / FORMAT / OFFSET / FILTER as the title set them */
        fprintf(stderr, "[RTLOG] g%u texregs ctl0 %08X %08X %08X %08X fmt %08X %08X %08X %08X"
                        " off %08X %08X %08X %08X filt %08X %08X %08X %08X\n", s_gen,
                nv2a_backend_reg(0x1B0C), nv2a_backend_reg(0x1B4C), nv2a_backend_reg(0x1B8C), nv2a_backend_reg(0x1BCC),
                nv2a_backend_reg(0x1B04), nv2a_backend_reg(0x1B44), nv2a_backend_reg(0x1B84), nv2a_backend_reg(0x1BC4),
                nv2a_backend_reg(0x1B00), nv2a_backend_reg(0x1B40), nv2a_backend_reg(0x1B80), nv2a_backend_reg(0x1BC0),
                nv2a_backend_reg(0x1B14), nv2a_backend_reg(0x1B54), nv2a_backend_reg(0x1B94), nv2a_backend_reg(0x1BD4));
    uint64_t texture_started = g_bruteforce_perf_counters_enabled ? bruteforce_perf_clock() : 0;
    RPZ_BEGIN(rpz_tex);
    for (st = 0; st < 4; st++) {
        uint32_t mode = (rc->stage_program >> (st * 5)) & 0x1F;
        /* Modes that sample this stage's texture: 2D/3D-projective, cube,
         * bump-env, DOT_ST, the dot-reflect / dot-STR cube lookups and the
         * dependent AR/GB reads (xemu psh.c). */
        int samples = (mode >= 1 && mode <= 3) || mode == 6 || mode == 7 || mode == 9 ||
                      mode == 11 || mode == 12 || mode == 14 || mode == 15 ||
                      mode == 16 || mode == 18;
        int cube_mode = mode == 3 || mode == 11 || mode == 12 || mode == 14 || mode == 18;
        int cube = b->tex_cube[st] && cube_mode;
        float tw = 1.0f, th = 1.0f;
        unsigned mip_levels = 1;
        if (s_depth_texture && b->tex_valid[st] && b->tex[st].color == 0x2E &&
            mode != 0 && (b->tex_cube[st] || (mode != 1 && mode != 2))) {
            reject_depth_mode(mode, b->tex_cube[st], 0);
            return 0;
        }
        if (!b->tex_valid[st] || !samples)
            continue;
        if (mode == 2 && !b->tex_cube[st] && gpu_volume_depth(nv2a_backend_reg(0x1B04 + st * 0x40)) &&
            (srv[st] = volume_texture(&b->tex[st], nv2a_backend_reg(0x1B04 + st * 0x40))) != NULL) {
            /* a 3D texture (volume_tex.h, issue #52): the lights' falloff, the energy shields' noise */
            key.tex_valid[st] = 1;
            key.tex_normalized[st] = 1;
            key.tex_cube[st] = GPU_TEX_VOLUME;
            ss[st] = get_required_sampler(3, 3, 0x01010000u, tex_lod_control(0x40000000u, 0), 1, 0, 0);
            c.texinfo[st][2] = (float)gpu_volume_depth(nv2a_backend_reg(0x1B04 + st * 0x40));
            c.texinfo[st][3] = gpu_volume_wrap(nv2a_backend_reg(0x1B08 + st * 0x40));
            continue;
        }
        /* A cube map on a stage whose mode reads a 2D texture (2D, projective, bump-env, DOT_ST, the AR/GB
         * reads) has nothing to sample, as in xemu, where the cube is bound to the cube target and the 2D
         * sampler finds none: the stage reads 0. Read as a 2D texture it gave face 0 -- on Warlock the puddle
         * shader's stage 1 is a sky cube in bump-env mode, and the water drew as a white sky reflection where
         * the game has it dark (GitHub issue #4, 2026-11-28). */
        if (b->tex_cube[st] && !cube_mode)
            continue;
        srv[st] = get_texture(&b->tex[st], cube, st, &tw, &th, &mip_levels);
        if (srv[st] && s_tex_wide_kind > s_draw_wide_kind)
            s_draw_wide_kind = s_tex_wide_kind;
        /* Alpha kill (SET_TEXTURE_CONTROL0 bit 2) tests for alpha exactly 0,
         * which a hi-res replacement does not keep: the stage samples the
         * game's own texture instead (Halo 2's water masks). */
        if (srv[st] && (nv2a_backend_reg(0x1B0C + st * 0x40) & (1u << 2)) && s_tex_last &&
            s_tex_last->hires && s_tex_last->orig_srv) {
            srv[st] = s_tex_last->orig_srv;
            mip_levels = s_tex_last->orig_levels;
            s_tex_lod_extra = 0;
        }
        if (rtlog_on() && srv[st] && s_tex_last)    /* which texture the stage really samples (issue #13) */
            fprintf(stderr, "[RTLOG] g%u stage %u tex %08X %ux%u hires %u pending %u alphakill %u original %d"
                            " pack %016llx levels %u\n", s_gen, st, s_tex_last->offset, s_tex_last->w, s_tex_last->h,
                    s_tex_last->hires, s_tex_last->pack_pending,
                    (nv2a_backend_reg(0x1B0C + st * 0x40) >> 2) & 1u,
                    s_tex_last->hires ? srv[st] == s_tex_last->orig_srv : 1,
                    (unsigned long long)s_tex_last->pack_hash, mip_levels);
#ifdef H2_BUGCAPTURE
        if (s_capstats && srv[st] && s_tex_last) {
            const Tex *e = s_tex_last;
            int akill = (nv2a_backend_reg(0x1B0C + st * 0x40) >> 2) & 1u, state = 0;
            s_cf.stages++;
            if (e->hires && srv[st] != e->orig_srv)
                state = 1, s_cf.hires++;
            else if (e->hires && akill)
                state = 4, s_cf.akill++;
            else if (e->pack_pending)
                state = 3, s_cf.pending++;
            else if (e->pack_hash && texpack_known(e->pack_hash, e->w, e->h))
                state = 2, s_cf.orig++;
            if (state && e->pack_hash) {           /* alpha-kill stages tracked apart: the same texture is both */
                static const char *const nm[] = { "", "hires", "original", "loading", "alphakill" };
                uint64_t key = e->pack_hash ^ ((uint64_t)akill << 63);
                unsigned slot = (unsigned)(key ^ (key >> 29)) & (CAPTEX_N - 1), n;
                for (n = 0; n < CAPTEX_N && s_captex_key[slot] && s_captex_key[slot] != key; n++)
                    slot = (slot + 1) & (CAPTEX_N - 1);
                if (n < CAPTEX_N) {
                    if (s_captex_key[slot] && s_captex_state[slot] != state && s_captex_lines++ < 3000)
                        fprintf(stderr, "[CAPTEX] g%u %016llx %ux%u fmt %02X tex %08X stage %u %s -> %s\n", s_gen,
                                (unsigned long long)e->pack_hash, e->w, e->h, b->tex[st].color, e->offset, st,
                                nm[s_captex_state[slot]], nm[state]);
                    s_captex_key[slot] = key;
                    s_captex_state[slot] = (uint8_t)state;
                }
            }
        }
#endif
#ifdef RECOMP_DEBUG_TOOLS
        dl_stage(st, srv[st] != NULL, s_tex_fail);
#endif
        if (!srv[st]) {
            if (required_depth_alias(&b->tex[st], cube)) {
                s_xrej[3]++;
                s_xprep_texrej = 1;
#ifdef RECOMP_DEBUG_TOOLS
                debug_note("declined", "texture", b->tex[st].offset,
                           b->tex[st].width, b->tex[st].height, b->tex[st].color, 3);
#endif
                return 0;
            }
            /* Color-texture rejects stay soft: the stage samples the
             * transparent fallback instead of dropping the mesh. */
            s_texture_hard_reject = 0;
#ifdef RECOMP_DEBUG_TOOLS
            debug_note("soft", s_tex_fail ? s_tex_fail : "invalid",
                       b->tex[st].offset, b->tex[st].width, b->tex[st].height,
                       b->tex[st].color, 3);
#endif
            continue;
        }
        key.tex_valid[st] = 1;
        key.tex_normalized[st] = b->tex_normalized[st];
        key.tex_cube[st] = (uint8_t)cube;
        if ((s_depth_texture || s_tex_depth_view) && b->tex[st].color == 0x2E) {
            static unsigned lit_poll;
            static int lit_state;
            key.tex_depth[st] = 1;
            key.shadow_func = nv2a_backend_reg(0x1E6C) & 7;
            if (s_tex_depth_view && toggle_off("shadowmap_lit", &lit_poll, &lit_state))
                key.shadow_func = 7;                /* test: compare ALWAYS, everything lit */
            if (s_tex_depth_view) {                 /* tests: reference depth bias, reversed compare */
                static unsigned bp[4];
                static int bs[4];
                static const int flip[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };
                float bias = 0.0f;
                {   /* test: <toggle dir>/shadowmap_bias.txt holds a number (depth units), read about every 256 draws */
                    static const char *dir;
                    static int init;
                    static unsigned fpoll;
                    static float fbias;
                    if (!init) { dir = getenv("RECOMP_GPU_TOGGLE_DIR"); init = 1; }
                    if (dir && (fpoll++ & 255u) == 0) {
                        char path[512];
                        FILE *f;
                        float v = 0.0f;
                        snprintf(path, sizeof path, "%s/shadowmap_bias.txt", dir);
                        f = fopen(path, "r");
                        if (f) { if (fscanf(f, "%f", &v) != 1) v = 0.0f; fclose(f); }
                        if (v != fbias)
                            fprintf(stderr, "[SHADOWMAP] test bias %g%c", v, 10);
                        fbias = v;
                    }
                    bias = fbias;
                }
                /* A surface the light sees lies exactly at the depth the shadow map stored for it, and a strict
                 * compare (lit when the stored depth is beyond it) then found it in its own shadow: the doorway of
                 * the Outskirts' first room stayed dark when its light flashed, where xemu lights the frame, the
                 * door and the floor (GitHub issue #13). 256 depth steps (1.5e-5 of the range) toward "lit" was
                 * enough in testing (tested -256 to -4096, all alike; 0 dark). The test file overrides it. */
                if (bias == 0.0f) {
                    uint32_t f = key.shadow_func & 7;
                    bias = (f == 4 || f == 6) ? -256.0f : (f == 1 || f == 3) ? 256.0f : 0.0f;
                }
                if (toggle_off("shadowmap_bias1", &bp[0], &bs[0])) bias = -4096.0f;
                if (toggle_off("shadowmap_bias2", &bp[1], &bs[1])) bias = -65536.0f;
                if (toggle_off("shadowmap_bias3", &bp[2], &bs[2])) bias = -1048576.0f;
                c.texinfo[st][2] = bias;
                if (toggle_off("shadowmap_flip", &bp[3], &bs[3]))
                    key.shadow_func = (uint32_t)flip[key.shadow_func & 7];
            }
        }
        else if (b->tex[st].color == 0x2E && shadow_alias_lit()) {
            /* A/B (RECOMP_SHADOW_ALIAS=lit): without a GPU depth alias the
             * D24 shadow map samples its colour alias; compare ALWAYS = lit. */
            key.tex_depth[st] = 1;
            key.shadow_func = 7;
        }
        ss[st] = get_required_sampler(b->tex[st].addr_u, b->tex[st].addr_v,
                                      b->tex[st].filter,
                                      tex_lod_control(nv2a_backend_reg(0x1B0C + st * 0x40),
                                                      s_tex_lod_extra), mip_levels,
                                      b->tex[st].border_src, b->tex[st].border);
        c.texinfo[st][0] = 1.0f / tw;
        c.texinfo[st][1] = 1.0f / th;
    }
    if (texture_started)
        s_st.texture_prepare_ticks += bruteforce_perf_clock() - texture_started;
    RPZ_END(RPZ_DRAW_TEX, rpz_tex);
    RPZ_BEGIN(rpz_u3);
    gpu_rc_key_clean(&key);
    ps = get_rc_shader(&key);
    if (!ps) {
        s_xrej[4]++;
#ifdef RECOMP_DEBUG_TOOLS
        debug_note("declined", "combiner_shader", s_cur ? s_cur->va : 0, 0, 0, 0, 4);
#endif
        return 0;
    }
    ds = get_required_ds(rs, s_cur_depth != NULL);
    c.surf[0] = (float)s_cur->w; c.surf[1] = (float)s_cur->h;
    c.surf[2] = 1.0f / s_cur->w; c.surf[3] = 1.0f / s_cur->h;
    depth_consts(rs, c.depth);
    if (key.wbuffer && s_rs_bias_active) {   /* the raster bias does not reach SV_Depth */
        static float rel = -1.0f;            /* RECOMP_GPU_WBIAS_REL=<fraction of the depth> */
        if (rel < 0.0f) {
            const char *e = getenv("RECOMP_GPU_WBIAS_REL");
            rel = e && *e ? (float)atof(e) : 1.0f / 65536.0f;
        }
        c.depth[3] = rel;
    }
    set_alpha_test(rs, c.alpha);
    c.fogc[0] = b->fogc[0]; c.fogc[1] = b->fogc[1]; c.fogc[2] = b->fogc[2];
    for (st = 0; st < 8; st++) {
        unpack_argb(rc->factor0[st], c.c0[st]);
        unpack_argb(rc->factor1[st], c.c1[st]);
    }
    unpack_argb(rc->final_c0, c.fc0);
    unpack_argb(rc->final_c1, c.fc1);
    /* A bump-env stage whose G8B8 input could not be had reads 0, which offset-binary makes the largest shift
     * there is: read it as two's complement, where 0 is no shift (GitHub issue #64). */
    for (st = 1; st < 4; st++) {
        int in = st == 1 ? 0 : (int)((key.other_input >> (st == 2 ? 16 : 20)) & 0xF);
        if (in >= st) in = st - 1;
        if (!srv[in]) c.bumplum[st][2] = 0.0f;
    }
    if (!s_xlast_valid || memcmp(&s_xlast, &c, sizeof c)) {
        rcb_update(s_xcb, &c, sizeof c);
        s_xlast = c;
        s_xlast_valid = 1;
    }
    blend_factor(rs, bf);
    bind_fragment_pipeline(ps, rst, get_required_blend(rs), ds,
                           rs->stencil_ref & 0xFF, bf, ss);
    if (!bind_cache_on() || !s_fragment.srv_valid ||
        memcmp(s_fragment.srv, srv, sizeof s_fragment.srv)) {
        for (st = 0; st < 4; st++)
            rs_srv(VKD_STAGE_PS, (unsigned)st, srv[st]);
        memcpy(s_fragment.srv, srv, sizeof s_fragment.srv);
        s_fragment.srv_valid = 1;
    }
    RPZ_END(RPZ_USER3, rpz_u3);
    return 1;
}

static void d3d_xdraw_impl(const Nv2aSurface *s, const Nv2aXBatch *b);
static void d3d_xdraw(const Nv2aSurface *s, const Nv2aXBatch *b)
{
    if (s_headless < 0) s_headless = h2_server_headless();
    if (s_headless) return;
    RPZ_BEGIN(rpz_t);
    d3d_xdraw_impl(s, b);
    RPZ_END(RPZ_DRAW, rpz_t);
}
static void d3d_xdraw_impl(const Nv2aSurface *s, const Nv2aXBatch *b)
{
    UINT stride = sizeof(Nv2aXVertex);
    VkDeviceSize offs;
    VkBuffer vb = VK_NULL_HANDLE;

#ifdef RECOMP_DEBUG_TOOLS
    debug_note_set_draw(0, b ? b->count : 0, b);
    dl_begin('X', 0, b ? b->count : 0, s, b);
#endif
    if (!b || !b->count || xdraw_prepare(s, b) <= 0)
        return;
    offs = ring_push(b->vertices, b->count * stride, stride, &vb);
    if (offs == RING_FAIL)
        return;
    s_pipe.valid = 0;
    rs_layout(s_xlayout);
    rs_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    rs_vb(0, vb, offs, stride);
    rs_vs(s_xvs);
    rs_cb(VKD_STAGE_VS, 0, s_xcb);
    rs_gs(NULL);
    rs_draw(b->count, 0);
    s_cur->gpu_dirty = 1; s_cur->wserial = ++s_wserial; s_cur->write_gen = s_gen; note_depth_use();
    note_stencil_byte(b->state);
    s_cur->guest_exact = 0;
    if (s_cur_depth && depth_state_can_write(b->state))
        depth_written(s_cur_depth);
    s_st.draws++;
    s_st.xdraws++;
    s_st.tris += b->count / 3;
}

/* ---- vertex programs on the GPU (draw_vsh) ----------------------------------- */

#define MAX_VSH 2048
#define VSH_MAX_INSTR 136
#define VSH_RAW_IL 8
/* A raw-stream vertex layout: `il` is the layout itself (its elements are what a lookup compares),
 * valid once built. Its address is stable (inside the Vsh), so s_pipe's "same layout" check holds. */
typedef struct {
    uint64_t key;
    int valid;
    RLayout il;
} RawIl;
typedef struct {
    uint64_t hash;
    uint32_t n, mask, nin;
    uint8_t conv[16];                   /* the shader's conversions; 0 = floats */
    RawIl raw[VSH_RAW_IL];              /* layouts for raw streams */
    uint32_t raw_next;
    uint32_t words[VSH_MAX_INSTR][4];
    char *src;                          /* worker input */
    size_t len;
    VkdShaderBlob *blob;                /* worker output (SPIR-V blob, BLOB_SIZE bytes; free() it) */
    volatile LONG state;                /* 0 queued, 1 compiled, 2 ready, -1 failed */
    uint32_t rev;                       /* the program revision its words were last compared at */
    VkrShader *vs;
    RLayout il_obj;                     /* ATTR0..nin-1 as float4s in one stream */
    RLayout *il;                        /* &il_obj once built, NULL before */
    void *code;                         /* the compiled blob kept (VkdShaderBlob), 0 when not kept */
    size_t code_size;
    /* (the D3D build's stream-output twin `so`, for vsh_readback, is gone: no readback here) */
    DWORD queued_tick;
    volatile LONG slow_reported;
    uint8_t water;                      /* Halo 2's open-water grid (water_widen) */
    uint8_t debris, lightpass;          /* flash_debris.h */
    uint8_t hud_pass;                   /* position straight from input 0 (2D: HUD pieces, text; hud_anchor) */
    uint8_t world_vp;                   /* c[0..3] world -> clip and c[10]/c[11] viewport (motion blur's camera) */
    uint8_t hud_ky;                     /* and clip y = c[hud_ky] . input 0 (0: not found; split-screen HUD rows) */
    uint8_t hud_kx, hud_kw;             /* 2D through a matrix: clip x = c[hud_kx] . input 0, clip w = c[hud_kw] . input 0,
                                         * then the c[10]/c[11] epilogue (HUD numbers and text; 0: not this shape) */
    int has_ckey;               /* its shader cache entry (vk_core.c's pipeline list) */
    unsigned char ckey[32];
} Vsh;

static Vsh *s_vsh;
static volatile LONG s_nvsh, s_vsh_compiles, s_vsh_failures;
static HANDLE s_vsh_wake, s_vsh_thread;
static RCBuf *s_kcb;                    /* vertex-program constants (VS b1 in the D3D build) */
/* (the D3D build's separate index ring s_iring/_size/_pos is gone: indices go through ring_push /
 * vkr_ring_alloc like the vertices) */
static GpuVshConsts s_kshadow;
static int s_kvalid;
static Vsh *s_vlast;                    /* the last draw_vsh, for vsh_readback */
static int s_vlast_culled;
static UINT s_vlast_voff, s_vlast_stride, s_vlast_nverts, s_vlast_ns;
static UINT s_vlast_strides[NV2A_XVS_MAX_STREAMS], s_vlast_offs[NV2A_XVS_MAX_STREAMS];
static int s_vlast_raw;
static RLayout *s_vlast_il;
static uint32_t s_vsh_flags;            /* GPU_VSH_* for every shader */
static int s_vsh_sync;                  /* RECOMP_GPU_VSH_SYNC */
static volatile LONG s_vsh_disk_hits;   /* vertex shaders loaded from data\shader-cache */
static int s_shader_diag;
static volatile LONG s_shader_diag_reports;

static void shader_diagnostic(const char *format, ...)
{
    LONG count;
    char message[384];
    va_list args;

    if (!s_shader_diag)
        return;
    count = InterlockedCompareExchange(&s_shader_diag_reports, 0, 0);
    for (;;) {
        LONG previous;
        if (count >= 32)
            return;
        previous = InterlockedCompareExchange(&s_shader_diag_reports, count + 1, count);
        if (previous == count)
            break;
        count = previous;
    }
    va_start(args, format);
    vsnprintf(message, sizeof message, format, args);
    va_end(args);
    fprintf(stderr, "[GPU-SHADER] %s%s\n", message,
            count == 31 ? " (further shader diagnostics suppressed)" : "");
}

static void vsh_note_pending(Vsh *v)
{
    DWORD now;
    if (!s_shader_diag || v->state != 0)
        return;
    now = GetTickCount();
    if ((DWORD)(now - v->queued_tick) >= 2000 &&
        InterlockedCompareExchange(&v->slow_reported, 1, 0) == 0)
        shader_diagnostic("vertex program %016llX still queued or compiling after %lu ms",
                          (unsigned long long)v->hash,
                          (unsigned long)(DWORD)(now - v->queued_tick));
}

/* shader-cache key tag for vertex programs (the D3D build passed D3DCOMPILE_OPTIMIZATION_LEVEL3 |
 * D3DCOMPILE_IEEE_STRICTNESS here): SPIR-V blobs, kept apart from the D3D build's DXBC entries */
#define VSH_COMPILE_FLAGS 0x5603u   /* 0x5602: VKDPOS0 varying; 0x5603: tA/tB/tC clip range (2026-12-10) */

