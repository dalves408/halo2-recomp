static DWORD WINAPI vsh_worker(LPVOID arg)
{
    (void)arg;
    for (;;) {
        LONG i, n = s_nvsh;
        int did = 0;
        for (i = 0; i < n; i++) {
            Vsh *v = &s_vsh[i];
            VkdShaderBlob *blob;
            char *err = NULL;
            DWORD started;
            if (v->state != 0)
                continue;
            started = s_shader_diag ? GetTickCount() : 0;
            shader_diagnostic("compile-start key=%016llX instructions=%u",
                              (unsigned long long)v->hash, v->n);
            /* HLSL to SPIR-V (glslang, vk_hlsl.cpp: thread-safe). Only the compile happens here: the
             * shader object is made on the NV2A thread (vsh_finish) and no GPU work is recorded here. */
            blob = vkd_hlsl_compile(v->src, v->len, "vsh", "vs_main", "vs_5_0", &err);
            if (!blob) {
                if (s_shader_diag)
                    shader_diagnostic("compile-failed key=%016llX elapsed=%lu ms",
                                      (unsigned long long)v->hash,
                                      (unsigned long)(DWORD)(GetTickCount() - started));
                if (InterlockedIncrement(&s_vsh_failures) <= 3)
                    fprintf(stderr, "[GPU-VK] vertex shader %ld failed: %s\n", (long)i,
                            err ? err : "?");
                free(err);
                InterlockedExchange(&v->state, -1);
            } else {
                if (s_shader_diag)
                    shader_diagnostic("compile-finished key=%016llX elapsed=%lu ms",
                                      (unsigned long long)v->hash,
                                      (unsigned long)(DWORD)(GetTickCount() - started));
                free(err);
                /* Kept in data\shader-cache, so the next start finds it ready (get_vsh). */
                gpu_pscache_store(v->src, v->len, "vsh", "vs_main", "vs_5_0", VSH_COMPILE_FLAGS,
                                  blob, BLOB_SIZE(blob));
                v->blob = blob;
                InterlockedIncrement(&s_vsh_compiles);
                InterlockedExchange(&v->state, 1);
            }
            did = 1;
        }
        if (!did)
            WaitForSingleObject(s_vsh_wake, INFINITE);
    }
}

static uint64_t prog_hash(const uint32_t (*p)[4], uint32_t n)
{
    uint64_t h = 1469598103934665603ull;
    uint32_t i, j;
    for (i = 0; i < n; i++)
        for (j = 0; j < 4; j++)
            h = (h ^ p[i][j]) * 1099511628211ull;
    return h ^ n;
}

/* On the NV2A thread: the compiled shader to a vertex shader and its float
 * input layout. */
static void vsh_finish(Vsh *v)
{
    static const uint8_t no_conv[16];
    uint32_t k;
    int ok;

    v->vs = shader_from_blob(v->blob, BLOB_SIZE(v->blob));
    ok = v->vs != NULL;
    if (ok) {
        v->vs->has_ckey = v->has_ckey;
        memcpy(v->vs->ckey, v->ckey, sizeof v->ckey);
    }
    if (!ok)
        fprintf(stderr, "[GPU-VK] creating vertex-program shader failed\n");
    if (ok && v->nin && !memcmp(v->conv, no_conv, sizeof no_conv)) {
        /* ATTR0..nin-1 as float4s in one stream (the shader's inputs are matched by semantic) */
        RLayout *il = &v->il_obj;
        ok = v->nin <= 16;
        memset(il, 0, sizeof *il);
        for (k = 0; ok && k < v->nin; k++) {
            char name[16];
            snprintf(name, sizeof name, "ATTR%u", k);
            layout_el(il, name, VK_FORMAT_R32G32B32A32_SFLOAT, 0, 16 * k);
        }
        if (ok)
            v->il = il;
        else
            fprintf(stderr, "[GPU-VK] creating vertex-program input layout failed\n");
    }
    free(v->blob);
    v->blob = NULL;
    free(v->src);
    v->src = NULL;
    v->state = ok ? 2 : -1;
    /* (the D3D11 renderer kept the bytecode for input layouts and the readback; Vulkan layouts match the
     * shader's inputs by name, so nothing is retained) */
    shader_diagnostic("prepare-%s key=%016llX float layout=%s",
                      ok ? "ready" : "failed", (unsigned long long)v->hash,
                      v->il ? "made" : "none");
}

static void vsh_conv_key(const Nv2aXVsBatch *b, uint8_t conv[16])
{
    uint32_t k;
    memset(conv, 0, 16);
    if (!b->nstreams)
        return;
    for (k = 0; k < b->ninputs && k < 16; k++) {
        uint8_t c = b->in[k].conv;
        switch (c >> 4) {
        case NV2A_XVS_COLOR: case NV2A_XVS_UBYTE: case NV2A_XVS_SHORT: case NV2A_XVS_CMP:
        case NV2A_XVS_SHORT_NORM:
            conv[k] = c;
            break;
        default:
            break;
        }
    }
}

/* Water in widescreen. Halo 2 draws open water as one camera-aligned grid (8064 or 8568 indices; position =
 * vertex * c[170] + c[171], placed by c[50..52] at the camera along its heading -- local x is ahead, y sideways),
 * laid out for the game's 4:3 view. With the wider 3D view (g_h2_wide_fov, settings.c) the grid ended before
 * the screen's sides toward the horizon, and the flat base colour drawn under it showed as curved grey-blue
 * bands at both edges. The grid's sideways scale is widened by the same factor (0 = unchanged; it rides in
 * the unused wideinfo.w so the constant cache sees it). RECOMP_H2_WATER_WIDEN=<factor> overrides it (1 = off).
 * Rivers and streams use the same kind of program on their own mesh (Delta Halo's river: 4908 indices). Scaling
 * that shifted the whole river sideways, so it showed as a raised sheet of water across the cliffs (GitHub issue
 * #20). c[170] does not tell them apart (1, 1, 1 for both), so only the grid's own sizes are widened; each water
 * draw's shape is logged once ([WATER] draw) for other levels. */
extern float g_h2_wide_fov;
extern volatile float g_h2_fov_widen;   /* h2_interp.c: the field of view setting's widening (1 = none) */
static float water_widen(const Vsh *v, uint32_t nindices, const float (*k)[4])
{
    static float forced = -1.0f;
    float f;
    if (forced < 0.0f) {
        const char *e = getenv("RECOMP_H2_WATER_WIDEN");
        forced = e && *e ? (float)atof(e) : 0.0f;
    }
    if (!v->water)
        return 0.0f;
    {
        static uint64_t seen[32];
        static int nseen;
        uint64_t key = v->hash ^ ((uint64_t)nindices << 40);
        int i;
        for (i = 0; i < nseen && seen[i] != key; i++) {}
        if (i == nseen && nseen < 32) {
            seen[nseen++] = key;
            fprintf(stderr, "[WATER] draw program %016llX indices %u c170 %g %g %g c171 %g %g %g%c",
                    (unsigned long long)v->hash, (unsigned)nindices, k[170][0], k[170][1], k[170][2],
                    k[171][0], k[171][1], k[171][2], 10);
        }
    }
    if (nindices != 8064 && nindices != 8568)
        return 0.0f;                            /* not the camera grid (a river or stream mesh) */
    f = forced > 0.0f ? forced : g_h2_wide_fov * (g_h2_fov_widen > 1.0f ? g_h2_fov_widen : 1.0f);
    return f > 1.0001f ? f : 0.0f;
}

/* HUD at the screen's edges (GitHub issue #11; a setting in 1.1.8, always on in widescreen since 2026-12-07). In
 * widescreen the 2D layer is squeezed into the middle 4:3 (vsh_hlsl.c's geometry shader). During play, a HUD draw whose program takes
 * its screen position straight from input 0 (Halo 2's HUD pieces and text) is placed by the draw as a whole: from
 * its vertices' x range on the game's 640-wide screen, a piece in the left third keeps its squeezed shape but moves
 * out to the screen's left edge, one in the right third to the right edge, the rest stay centred. A whole draw moves
 * together, so a panel and a line of text never come apart. Menus, the pause menu and cutscenes are not play
 * (hud_in_play below), so they keep the centred layout; markers, zoom overlays and the objective box keep
 * their own handling (WIDE_*). The side rides in wideinfo.y: 1 centred, 2 left, 3 right. */
static volatile LONG s_motion_blur;
void halo2_gpu_set_motion_blur(int on) { InterlockedExchange(&s_motion_blur, on != 0); }
/* nearer than this many world units stays sharp (h2_interp.c blur_near_update: the vehicle in third person) */
static volatile float s_blur_near = 0.25f;
void halo2_gpu_set_blur_near(float units) { s_blur_near = units > 0.25f && units < 64.0f ? units : 0.25f; }
extern unsigned halo2_play_updates(void);   /* h2_mouse.c: control updates so far */

/* In play for the HUD, decided once a frame: the control update ran within the last 300 ms of frame time, where
 * a frame counts for at most 50 ms. Near checkpoints and loading zones the game stalls and then draws frames
 * without a control update; by the clock they came out of play and the whole HUD flashed to the centre (GitHub
 * issue #11). A menu or cutscene, drawn at the usual rate, still counts after about 300 ms. */
static int hud_in_play(void)
{
    static uint32_t gen;
    static unsigned updates;
    static DWORD last;
    static unsigned idle_ms = 1000;
    static int play;
    if (gen != s_gen) {
        unsigned u = halo2_play_updates();
        DWORD now = GetTickCount(), dt = last ? now - last : 0;
        gen = s_gen;
        last = now;
        if (u != updates)
            idle_ms = 0;
        else if (idle_ms < 1000)
            idle_ms += dt < 50 ? dt : 50;
        updates = u;
        play = idle_ms < 300;
    }
    return play;
}

/* the x (axis 0) or y (axis 1) range of a pass-through 2D draw on the game's 640x480 screen; 0 when it can't be read */
static int hud_axis_range(const Nv2aXVsBatch *b, const Vsh *v, int axis, float *plo, float *phi)
{
    float lo = 1e30f, hi = -1e30f;
    uint32_t i, comps;
    const float *kx = NULL, *kw = NULL;
    if (!b->nverts || b->nverts > 4096 || !(v->hud_pass || v->hud_kx))
        return 0;
    if (!v->hud_pass) {
        if (!b->consts || (axis && !v->hud_ky))
            return 0;
        kx = b->consts[axis ? v->hud_ky : v->hud_kx];
        kw = b->consts[v->hud_kw];
    }
    for (i = 0; i < b->nverts; i++) {
        float in[3] = { 0.0f, 0.0f, 0.0f }, x;
        if (b->inputs) {
            memcpy(in, b->inputs + (size_t)i * b->ninputs * 4, sizeof in);
        } else if (b->nstreams && (b->in[0].conv >> 4) == NV2A_XVS_FLOAT && (b->in[0].conv & 15) >= 2) {
            const Nv2aXVsStream *sm = &b->streams[b->in[0].stream];
            size_t at = (size_t)i * sm->stride + b->in[0].offset;
            comps = (b->in[0].conv & 15) < 3 ? (b->in[0].conv & 15) : 3;
            if (at + 4u * comps > sm->bytes)
                break;
            memcpy(in, (const uint8_t *)sm->data + at, 4u * comps);
        } else {
            return 0;
        }
        if (kx) {                           /* clip x / clip w through the viewport epilogue */
            float cx = kx[0] * in[0] + kx[1] * in[1] + kx[2] * in[2] + kx[3];
            float cw = kw[0] * in[0] + kw[1] * in[1] + kw[2] * in[2] + kw[3];
            if (!(cw > 1e-6f || cw < -1e-6f))
                continue;
            x = cx / cw * b->consts[10][axis] + b->consts[11][axis];
        } else {
            x = in[axis];
        }
        if (x < lo) lo = x;
        if (x > hi) hi = x;
    }
    *plo = lo;
    *phi = hi;
    return hi >= lo;
}
static int hud_x_range(const Nv2aXVsBatch *b, const Vsh *v, float *plo, float *phi)
{
    return hud_axis_range(b, v, 0, plo, phi);
}

/* a HUD piece, not a full-screen pass (a fade, the fog quad) */
static int hud_draw_narrow(const Nv2aXVsBatch *b, const Vsh *v)
{
    float lo, hi;
    return hud_x_range(b, v, &lo, &hi) && hi - lo <= 640.0f * 0.6f;
}

/* Two rules keep text whole (GitHub issue #16, 1.1.8 split the pause menu's and the pickup messages' text):
 *   - a menu over play: once a full-width 2D draw comes after HUD pieces were moved this frame (the pause menu's and
 *     the quit prompt's dimmed backdrop), nothing more moves this frame -- the game counts the pause menu as play;
 *   - a run: a draw that starts where the previous one ended (or overlaps it) goes to the same side, so a line of
 *     text drawn in several batches, and the icon after it, stay together. */
static uint32_t s_hud_gen;
static int s_hud_menu, s_hud_moved;
/* a 3D draw on the screen after HUD pieces were moved: the game drew the whole scene again in the same frame (it
 * does while loading, "Loading... done"), so its HUD starts over -- not a menu over the first one */
static int s_hud_new_scene;
static float s_hud_prev_lo, s_hud_prev_hi, s_hud_prev_side;
static float s_hud_prev_x0;              /* the view of the piece before (split screen) */
static int s_hud_prev_letter;            /* the piece before was a letter (under 20 across) */
static float s_hud_prev_top, s_hud_prev_bot;  /* its rows (equal: not known) */
static int s_hud_rule;                   /* render log: which rule placed the last piece */
static float s_hud_box[8][5];            /* split screen: this view's last boxes (pieces over 20 across): lo, hi, side, top, bottom */
static int s_hud_nbox;
/* the whole screen: a centred panel drawn this frame (a training / pickup message's background, 120+ across the
 * middle): lo, hi, top, bottom; its corners and its text stay centred with it (1.2.0 co-op captures on 04a,
 * 2026-12-09: "Your energy shields are down" text and corners went to the left and right edges, the bar stayed) */
static float s_hud_panel[4];
static int s_hud_panel_on;
static uint32_t s_hud_box_gen;
/* the columns of the 640-wide screen this draw's view covers: the whole screen, or a split-screen player's part
 * (2026-12-07: four players each get a quarter; the HUD goes to the edges of that quarter, not of the screen) */
static float s_view_x0 = 0.0f, s_view_x1 = 640.0f;
static float s_view_y0 = 0.0f, s_view_y1 = 480.0f;   /* and its rows of the 480 (2026-12-07: HUD to the top and bottom too) */
/* a four-player quarter: h2_interp.c (quarter_window_centre) moves its window, which the HUD is laid out in, to the
 * quarter's middle: 268 x 200 in 320 x 240, so 26 in at the sides and 20 at the top and bottom */
static int view_is_quarter(void)
{
    return s_view_x1 - s_view_x0 == 320.0f && s_view_y1 - s_view_y0 == 240.0f;
}
/* how far in from each edge of the view (left, right, top, bottom; of 640 / 480) Halo lays the HUD out: its window.
 * The safe area (48, 36: 7.5%) on a side that is the screen's edge, 4 at a divider; a quarter's centred window */
static void view_insets(float in[4])
{
    if (view_is_quarter()) {
        in[0] = in[1] = 26.0f;
        in[2] = in[3] = 20.0f;
        return;
    }
    in[0] = s_view_x0 <= 0.5f ? 48.0f : 4.0f;
    in[1] = s_view_x1 >= 639.5f ? 48.0f : 4.0f;
    in[2] = s_view_y0 <= 0.5f ? 36.0f : 4.0f;
    in[3] = s_view_y1 >= 479.5f ? 36.0f : 4.0f;
}
/* the point a view's 2D layer is squeezed about: the middle of the view's part of the title-safe area (45 to 595, 7%
 * in from each side; the four-player crosshairs are centred at 182.5 and 457.5, 2026-12-07 render log). Halo 2 lays out a split-screen player's HUD there and moves that view's 3D aim point there too
 * (2026-12-07 frame dumps on Origin: four-player HUDs centred 22-24 pixels in from the quarter's middle, the first-person
 * gun 23 pixels in), so squeezing about it keeps the crosshair on the aim. 320 for the whole screen, as before. */
static float s_view_mid = 320.0f;

/* the view a draw belongs to: the surface clip, narrowed by an inclusive window clip (split-screen views draw into
 * their part of the frame that way). Only parts narrower than the screen count; the whole screen otherwise. */
static void view_columns(const Nv2aSurface *s)
{
    float x0 = 0.0f, x1 = 640.0f;
    if (s && s_cur && s_cur->w == 640 && s->width && s->clip_x + s->width <= 640 && s->width < 600) {
        x0 = (float)s->clip_x;
        x1 = (float)(s->clip_x + s->width);
    }
    if (s && s_cur && s_cur->w == 640 && s->window_clip_enabled && s->window_clip.axes == 3 && !s->window_clip.exclusive) {
        uint32_t h = s->window_clip.horizontal[0];
        float a = (float)(h & 0xFFFu), b = (float)(((h >> 16) & 0xFFFu) + 1);
        if (b > a + 16.0f && b <= 640.0f && b - a < 600.0f && b - a < x1 - x0) { x0 = a; x1 = b; }
    }
    {
        float y0 = 0.0f, y1 = 480.0f;
        if (s && s_cur && s_cur->h == 480 && s->height && s->clip_y + s->height <= 480 && s->height < 450) {
            y0 = (float)s->clip_y;
            y1 = (float)(s->clip_y + s->height);
        }
        if (s && s_cur && s_cur->h == 480 && s->window_clip_enabled && s->window_clip.axes == 3 && !s->window_clip.exclusive) {
            uint32_t h = s->window_clip.vertical[0];
            float a = (float)(h & 0xFFFu), b = (float)(((h >> 16) & 0xFFFu) + 1);
            if (b > a + 16.0f && b <= 480.0f && b - a < 450.0f && b - a < y1 - y0) { y0 = a; y1 = b; }
        }
        if (y0 != s_view_y0 || y1 != s_view_y1) {
            static int said_y;
            if (said_y < 8) {
                said_y++;
                fprintf(stderr, "[GPU-VK] widescreen: view rows %.0f-%.0f (the HUD goes to their top and bottom)\n", y0, y1);
            }
            s_view_y0 = y0;
            s_view_y1 = y1;
        }
    }
    if (x0 != s_view_x0 || x1 != s_view_x1) {
        static int said;
        if (said < 8 && (x1 - x0 < 600.0f || s_view_x1 - s_view_x0 < 600.0f)) {
            said++;
            fprintf(stderr, "[GPU-VK] widescreen: view columns %.0f-%.0f (split screen: the 2D layer squeezes in that part)\n", x0, x1);
        }
        s_view_x0 = x0;
        s_view_x1 = x1;
        s_view_mid = ((x0 > 45.0f ? x0 : 45.0f) + (x1 < 595.0f ? x1 : 595.0f)) * 0.5f;
    }
    if (view_is_quarter())
        s_view_mid = (s_view_x0 + s_view_x1) * 0.5f;   /* h2_interp.c centres a quarter's window */
}

static float hud_anchor_pick(const Nv2aXVsBatch *b, const Vsh *v);
/* the render log (data\rtlog.trigger) gets every HUD piece's anchor: its view, its extent, the side it went to */
static float hud_anchor(const Nv2aXVsBatch *b, const Vsh *v)
{
    float r;
    s_hud_rule = 0;
    r = hud_anchor_pick(b, v);
    if (rtlog_on()) {
        float lo = -1.0f, hi = -1.0f, top = -1.0f, bot = -1.0f;
        hud_x_range(b, v, &lo, &hi);
        hud_axis_range(b, v, 1, &top, &bot);
        fprintf(stderr, "[RTLOG] g%u hud view %.0f-%.0f x %.1f-%.1f y %.0f-%.0f side %.0f menu %d moved %d rule %d aim %.1f\n", s_gen,
                s_view_x0, s_view_x1, lo, hi, top, bot, r, s_hud_menu, s_hud_moved, s_hud_rule, s_view_mid);
    }
    return r;
}
static float hud_anchor_pick(const Nv2aXVsBatch *b, const Vsh *v)
{
    float lo, hi, side;
    if (s_hud_gen != s_gen) {           /* a new frame */
        s_hud_gen = s_gen;
        s_hud_menu = s_hud_moved = 0;
        s_hud_prev_side = 0.0f;
        s_hud_panel_on = 0;
    }
    if (s_hud_new_scene) {
        s_hud_new_scene = 0;
        s_hud_menu = s_hud_moved = 0;
        s_hud_prev_side = 0.0f;
        s_hud_panel_on = 0;
    }
    /* always, in widescreen (the user, 2026-12-07: "dont make it a setting. if its wide screen then it will be on the
     * edges"; the "HUD at screen edges" option of 1.1.8 is gone): the whole screen's HUD and each split-screen
     * player's, to their own edges */
    if (!hud_in_play())
        return 1.0f;
    if (!hud_x_range(b, v, &lo, &hi))
        return 1.0f;
    if (s_view_x0 != s_hud_prev_x0 || s_hud_box_gen != s_gen) {  /* another split-screen player's view: a run never carries over */
        s_hud_prev_x0 = s_view_x0;
        s_hud_box_gen = s_gen;
        s_hud_prev_side = 0.0f;
        s_hud_nbox = 0;
    }
    if (hi - lo > (s_view_x1 - s_view_x0) * 0.6f) {   /* a wide piece (a bar, a fade, a menu's backdrop): stays centred */
        /* a menu over a moved HUD: the rest of the frame stays centred. Not for a split-screen player's own view (its
         * hit flash fills its quarter after its HUD; the pause menu is drawn over the whole screen) */
        /* GitHub issue #32 (Fray482's Scarab, 2026-12-16): only a backdrop over nearly the whole screen counts. A big
         * glow close to the camera (wider than 60%, drawn between HUD pieces) set this and the rest of the HUD went
         * back to its 4:3 place in those frames only: the weapon panel jumped back and forth. */
        float mtop = 0.0f, mbot = 0.0f;
        if (s_hud_moved && s_view_x1 - s_view_x0 >= 600.0f && hi - lo >= (s_view_x1 - s_view_x0) * 0.9f &&
            hud_axis_range(b, v, 1, &mtop, &mbot) && mbot - mtop >= (s_view_y1 - s_view_y0) * 0.9f)
            s_hud_menu = 1;
        s_hud_prev_side = 0.0f;
        return 1.0f;
    }
    if (s_hud_menu)
        return 1.0f;
    if (s_view_x1 - s_view_x0 < 600.0f) {
        /* a split-screen player's view (2026-12-07 render log, four players): Halo packs the quarter's top row tight
         * (the grenade counts run on into the ammo box), so the screen-wide rule below (thirds, and a run of pieces
         * under 24 apart keeps one side) put the ammo box out to the left edge with the grenades in some views and
         * not in others. Here: a piece goes to the side of the view's aim point (s_view_mid) it sits on; one centred
         * on the aim point (the crosshair, any weapon's) stays; a run of letters (pieces under 20 across, under 12
         * apart) keeps the side its first letter got, and a first letter within 40 of the aim point stays centred
         * (a message in the middle of the view). */
        /* (no fabsf: math.h is not included here, and an undeclared fabsf returned garbage -- every letter stayed
         * centred in auto149) */
        float mid = (lo + hi) * 0.5f, d = mid - s_view_mid, ad = d < 0.0f ? -d : d;
        int letter = hi - lo <= 20.0f, k, inbox = -1, rows;
        float top = 0.0f, bot = 0.0f;
        rows = hud_axis_range(b, v, 1, &top, &bot);
        if (letter && rows)             /* a count inside a box drawn before it (the ammo count, a grenade count) */
            for (k = s_hud_nbox - 1; k >= 0 && k >= s_hud_nbox - 8; k--) {
                const float *x = s_hud_box[k & 7];
                if (x[3] < x[4] && lo >= x[0] - 2.0f && hi <= x[1] + 2.0f && top >= x[3] - 2.0f && bot <= x[4] + 2.0f) { inbox = k & 7; break; }
            }
        if (letter && s_hud_prev_side > 0.0f && s_hud_prev_letter && lo >= s_hud_prev_lo - 4.0f && lo <= s_hud_prev_hi + 12.0f)
            side = s_hud_prev_side, s_hud_rule = 11;
        else if (s_hud_prev_side > 0.0f && lo - s_hud_prev_lo <= 2.0f && s_hud_prev_lo - lo <= 2.0f &&
                 hi - s_hud_prev_hi <= 2.0f && s_hud_prev_hi - hi <= 2.0f)
            side = s_hud_prev_side, s_hud_rule = 17;   /* the same piece again (its shadow, 1 pixel off) */
        else if (inbox >= 0)
            side = s_hud_box[inbox][2], s_hud_rule = 15;
        else if (!letter && rows && s_hud_prev_side > 0.0f && s_hud_prev_letter && s_hud_prev_top < s_hud_prev_bot &&
                 lo >= s_hud_prev_hi - 4.0f && lo <= s_hud_prev_hi + 12.0f &&
                 (bot < s_hud_prev_bot ? bot : s_hud_prev_bot) - (top > s_hud_prev_top ? top : s_hud_prev_top) >
                 0.5f * (s_hud_prev_bot - s_hud_prev_top))
            side = s_hud_prev_side, s_hud_rule = 16;   /* a message's picture right after its text, on its row ("Hold Y to dual-wield") */
        else if (lo < s_view_mid && hi > s_view_mid && ad <= 3.0f)
            side = 1.0f, s_hud_rule = 12;
        else if (letter && ad < 40.0f)
            side = 1.0f, s_hud_rule = 13;
        else
            side = d < 0.0f ? 2.0f : 3.0f, s_hud_rule = 14;
        if (!letter) {
            s_hud_box[s_hud_nbox & 7][0] = lo;
            s_hud_box[s_hud_nbox & 7][1] = hi;
            s_hud_box[s_hud_nbox & 7][2] = side;
            s_hud_box[s_hud_nbox & 7][3] = rows ? top : 0.0f;
            s_hud_box[s_hud_nbox & 7][4] = rows ? bot : 0.0f;
            s_hud_nbox++;
        }
        s_hud_prev_lo = lo;
        s_hud_prev_hi = hi;
        s_hud_prev_side = side;
        s_hud_prev_letter = letter;
        s_hud_prev_top = rows ? top : 0.0f;
        s_hud_prev_bot = rows ? bot : 0.0f;
        if (side != 1.0f)
            s_hud_moved = 1;
        return side;
    }
    if ((lo + hi) * 0.5f < s_view_x0 + (s_view_x1 - s_view_x0) / 3.0f)          /* thirds of its own view */
        side = 2.0f;
    else if ((lo + hi) * 0.5f > s_view_x0 + (s_view_x1 - s_view_x0) * 2.0f / 3.0f)
        side = 3.0f;
    else
        side = 1.0f;
    if (s_hud_prev_side > 0.0f && lo >= s_hud_prev_lo - 8.0f && lo <= s_hud_prev_hi + 24.0f)
        side = s_hud_prev_side;         /* the same run as the draw before */
    {
        float top = 0.0f, bot = 0.0f;
        int rows = hud_axis_range(b, v, 1, &top, &bot);
        float mid = (s_view_x0 + s_view_x1) * 0.5f;
        if (rows && top < bot && hi - lo >= 120.0f && lo < mid - 40.0f && hi > mid + 40.0f) {
            /* a centred panel: it and what is drawn on it or round its border stay centred */
            if (!s_hud_panel_on || lo < s_hud_panel[0] || hi > s_hud_panel[1] || top < s_hud_panel[2] || bot > s_hud_panel[3]) {
                s_hud_panel[0] = s_hud_panel_on && s_hud_panel[0] < lo ? s_hud_panel[0] : lo;
                s_hud_panel[1] = s_hud_panel_on && s_hud_panel[1] > hi ? s_hud_panel[1] : hi;
                s_hud_panel[2] = s_hud_panel_on && s_hud_panel[2] < top ? s_hud_panel[2] : top;
                s_hud_panel[3] = s_hud_panel_on && s_hud_panel[3] > bot ? s_hud_panel[3] : bot;
            }
            s_hud_panel_on = 1;
            side = 1.0f, s_hud_rule = 18;
        } else if (s_hud_panel_on && rows && lo >= s_hud_panel[0] - 14.0f && hi <= s_hud_panel[1] + 14.0f &&
                   top >= s_hud_panel[2] - 14.0f && bot <= s_hud_panel[3] + 14.0f)
            side = 1.0f, s_hud_rule = 19;   /* on the panel or on its border: its corners, its text */
    }
    s_hud_prev_lo = lo;
    s_hud_prev_hi = hi;
    s_hud_prev_side = side;
    if (side != 1.0f)
        s_hud_moved = 1;
    return side;
}

/* Motion blur (settings.c motion_blur, GitHub issue #12): a camera blur on the 3D view, drawn once a frame just
 * before the HUD so the HUD stays sharp. Every frame the first w-buffered world draw on the 640x480 screen gives
 * the camera: c[0..3] take a world point to clip space and c[10]/c[11] are the viewport scale and offset of the
 * program's own screen-space epilogue (Halo 2's world programs). At the first HUD draw (a 2D draw whose program
 * passes its position through) each pixel's world point comes back from its depth (w-buffer: w = d / depth.y +
 * depth.x) through the inverse of the camera's x, y, w rows; last frame's camera puts it where it was, and the
 * screen is sampled 8 times along that line (half the movement, at most 24 of the game's pixels). Pixels nearer
 * than a quarter of a world unit (the first-person weapon) are left sharp, and taps landing on them are not taken;
 * the alpha channel is kept as it was. When the first-person weapon is drawn the blur comes just before it
 * instead (see motion_blur_hook), so its see-through parts stay sharp too. */
static const char s_blur_hlsl[] =
"cbuffer B : register(b2) { float4 inv0, inv1, inv2, kw, vp, p0, p1, p3, vpp, dz, opt; };\n"
"Texture2D<float4> col : register(t0);\n"
"Texture2D<float> dep : register(t1);\n"
"SamplerState lin : register(s0);\n"
"float4 vs_main(uint id : SV_VertexID) : SV_Position {\n"
"  float2 p = float2((id << 1) & 2, id & 2);\n"
"  return float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
"}\n"
"float4 ps_main(float4 pos : SV_Position) : SV_Target {\n"
"  uint W, H; col.GetDimensions(W, H);\n"
"  int2 ip = int2(pos.xy);\n"
"  float4 c0 = col.Load(int3(ip, 0));\n"
"  float d = dep.Load(int3(ip, 0));\n"
"  float w = opt.w > 0.5 ? 0.0009765625 / max(d, 1e-30) : d / dz.y + dz.x;\n"
"  if (!(w > opt.z)) return c0;\n"
"  float2 L = pos.xy * dz.zw;\n"
"  float3 b = float3((L.x - vp.z) / vp.x * w - kw.x, (L.y - vp.w) / vp.y * w - kw.y, w - kw.z);\n"
"  float3 wp = float3(dot(inv0.xyz, b), dot(inv1.xyz, b), dot(inv2.xyz, b));\n"
"  float qx = dot(p0.xyz, wp) + p0.w, qy = dot(p1.xyz, wp) + p1.w, qw = dot(p3.xyz, wp) + p3.w;\n"
"  if (!(qw > 1e-4)) return c0;\n"
"  float2 Lp = float2(qx / qw * vpp.x + vpp.z, qy / qw * vpp.y + vpp.w);\n"
"  float2 v = (L - Lp) * opt.x;\n"
"  float n = length(v);\n"
"  if (!(n > 0.25)) return c0;\n"
"  if (n > opt.y) v *= opt.y / n;\n"
"  float2 step = v / dz.zw / float2(W, H);\n"
"  float2 uv = (pos.xy) / float2(W, H);\n"
"  float3 acc = 0;\n"
"  [unroll] for (int i = 0; i < 8; i++) {\n"
"    float2 t = uv + step * ((i + 0.5) / 8.0 - 0.5);\n"
"    float dt = dep.Load(int3(clamp(int2(t * float2(W, H)), int2(0, 0), int2(W - 1, H - 1)), 0));\n"
"    float wt = opt.w > 0.5 ? 0.0009765625 / max(dt, 1e-30) : dt / dz.y + dz.x;\n"
"    acc += (wt > opt.z) ? col.SampleLevel(lin, t, 0).rgb : c0.rgb;\n"
"  }\n"
"  return float4(acc / 8.0, c0.a);\n"
"}\n";

typedef struct { float inv0[4], inv1[4], inv2[4], kw[4], vp[4], p0[4], p1[4], p3[4], vpp[4], dz[4], opt[4]; } BlurConsts;
static VkrShader *s_blur_vs;
static VkrShader *s_blur_ps;
static RCBuf *s_blur_cb;
static VkSampler s_blur_samp;
static RBlend s_blur_blend_obj;
static RDepth s_blur_ds_obj;
static RBlend *s_blur_blend;
static RDepth *s_blur_ds;
static VkrImage *s_blur_copy;
static VkImageView s_blur_copy_srv;
static UINT s_blur_w, s_blur_h;
static VkFormat s_blur_fmt;
static int s_blur_failed;
static struct { float m[4][4], vs[4], dz[2]; uint32_t gen; int ok; } s_cam, s_cam_prev;
static uint32_t s_blur_gen;

static int blur_resources(void)
{
    VkSamplerCreateInfo sd = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    RBlend *bl = &s_blur_blend_obj;
    RDepth *dd = &s_blur_ds_obj;
    if (s_blur_ps && s_blur_ds) return 1;
    if (s_blur_failed) return 0;
    s_blur_failed = 1;
    if (!s_blur_vs)
        s_blur_vs = build_shader(s_blur_hlsl, "motion blur", "vs_main", "vs_5_0");
    if (!s_blur_vs)
        return 0;
    s_blur_ps = build_shader(s_blur_hlsl, "motion blur", "ps_main", "ps_5_0");
    if (!s_blur_ps)
        return 0;
    if (!s_blur_cb)
        s_blur_cb = rcb_create(sizeof(BlurConsts));
    /* linear, clamped, every level */
    sd.magFilter = sd.minFilter = VK_FILTER_LINEAR;
    sd.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sd.addressModeU = sd.addressModeV = sd.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sd.maxLod = VK_LOD_CLAMP_NONE;
    s_blur_samp = vkr_sampler(&sd);
    /* blending off (ONE, ZERO, ADD), all channels written */
    memset(bl, 0, sizeof *bl);
    bl->a.blendEnable = VK_FALSE;
    bl->a.srcColorBlendFactor = bl->a.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    bl->a.dstColorBlendFactor = bl->a.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    bl->a.colorBlendOp = bl->a.alphaBlendOp = VK_BLEND_OP_ADD;
    bl->a.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                           VK_COLOR_COMPONENT_A_BIT;
    /* no depth test or write (D3D: DepthEnable FALSE, func ALWAYS) */
    memset(dd, 0, sizeof *dd);
    dd->op = VK_COMPARE_OP_ALWAYS;
    if (!s_blur_cb || !s_blur_samp)
        return 0;
    s_blur_blend = bl;
    s_blur_ds = dd;
    s_blur_failed = 0;
    fprintf(stderr, "[GPU-VK] motion blur ready%c", 10);
    return 1;
}

/* the camera of this frame, from the first world draw on the 640x480 screen (see above) */
static void blur_note_camera(const Nv2aXVsBatch *b, const Vsh *v)
{
    const Nv2aRenderState *rs = b->xb.state;
    float zi[4], dc[4];
    int i, j;
    if (s_cam.gen == s_gen || !v->world_vp || !b->consts || !rs || !s_cur || s_cur->w != 640 || s_cur->h != 480 ||
        !rs->depth_test_enable)
        return;
    zclip_info(zi);
    if (!(zi[3] > 0.5f))
        return;                          /* not w-buffered */
    depth_consts(rs, dc);
    if (s_cam.ok)
        s_cam_prev = s_cam;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            s_cam.m[i][j] = b->consts[i][j];
    s_cam.vs[0] = b->consts[10][0]; s_cam.vs[1] = b->consts[10][1];
    s_cam.vs[2] = b->consts[11][0]; s_cam.vs[3] = b->consts[11][1];
    s_cam.dz[0] = dc[0]; s_cam.dz[1] = dc[1];
    s_cam.gen = s_gen;
    s_cam.ok = s_cam.vs[0] != 0.0f && s_cam.vs[1] != 0.0f && dc[1] != 0.0f;
}

/* the camera's place in the world: where its x, y and w rows are all 0 */
static int blur_cam_centre(const float m[4][4], float out[3])
{
    float a[3][3], b[3], det;
    int i;
    for (i = 0; i < 3; i++) {
        int r = i == 2 ? 3 : i;
        a[i][0] = m[r][0]; a[i][1] = m[r][1]; a[i][2] = m[r][2]; b[i] = -m[r][3];
    }
    det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
          a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    if (!(det > 1e-12f || det < -1e-12f))
        return 0;
    out[0] = (b[0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (b[1] * a[2][2] - a[1][2] * b[2]) +
              a[0][2] * (b[1] * a[2][1] - a[1][1] * b[2])) / det;
    out[1] = (a[0][0] * (b[1] * a[2][2] - a[1][2] * b[2]) - b[0] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
              a[0][2] * (a[1][0] * b[2] - b[1] * a[2][0])) / det;
    out[2] = (a[0][0] * (a[1][1] * b[2] - b[1] * a[2][1]) - a[0][1] * (a[1][0] * b[2] - b[1] * a[2][0]) +
              b[0] * (a[1][0] * a[2][1] - a[1][1] * a[2][0])) / det;
    return fabsf(out[0]) < 1e30f && fabsf(out[1]) < 1e30f && fabsf(out[2]) < 1e30f;   /* NaN fails too */
}

/* at the first HUD draw of a frame: blur what the 3D view drew (see above) */
static void blur_apply(void)
{
    VkrImage *td;
    BlurConsts c;
    VkImageView srv[2];
    float a[3][3], det;
    int counting;
    if (!s_cam.ok || !s_cam_prev.ok || s_cam.gen != s_gen || s_blur_gen == s_gen || !s_cur || !s_cur->tex ||
        !s_cur->rtv || s_cur->msaa_count > 1 || !s_cur_depth || !blur_resources())
        return;
    s_blur_gen = s_gen;
    /* the inverse of the camera's x, y and w rows */
    a[0][0] = s_cam.m[0][0]; a[0][1] = s_cam.m[0][1]; a[0][2] = s_cam.m[0][2];
    a[1][0] = s_cam.m[1][0]; a[1][1] = s_cam.m[1][1]; a[1][2] = s_cam.m[1][2];
    a[2][0] = s_cam.m[3][0]; a[2][1] = s_cam.m[3][1]; a[2][2] = s_cam.m[3][2];
    det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1]) - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0]) +
          a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    if (!(det > 1e-12f || det < -1e-12f))
        return;
    memset(&c, 0, sizeof c);
    c.inv0[0] = (a[1][1] * a[2][2] - a[1][2] * a[2][1]) / det;
    c.inv0[1] = (a[0][2] * a[2][1] - a[0][1] * a[2][2]) / det;
    c.inv0[2] = (a[0][1] * a[1][2] - a[0][2] * a[1][1]) / det;
    c.inv1[0] = (a[1][2] * a[2][0] - a[1][0] * a[2][2]) / det;
    c.inv1[1] = (a[0][0] * a[2][2] - a[0][2] * a[2][0]) / det;
    c.inv1[2] = (a[0][2] * a[1][0] - a[0][0] * a[1][2]) / det;
    c.inv2[0] = (a[1][0] * a[2][1] - a[1][1] * a[2][0]) / det;
    c.inv2[1] = (a[0][1] * a[2][0] - a[0][0] * a[2][1]) / det;
    c.inv2[2] = (a[0][0] * a[1][1] - a[0][1] * a[1][0]) / det;
    c.kw[0] = s_cam.m[0][3]; c.kw[1] = s_cam.m[1][3]; c.kw[2] = s_cam.m[3][3];
    memcpy(c.vp, s_cam.vs, sizeof c.vp);
    memcpy(c.p0, s_cam_prev.m[0], sizeof c.p0);
    memcpy(c.p1, s_cam_prev.m[1], sizeof c.p1);
    memcpy(c.p3, s_cam_prev.m[3], sizeof c.p3);
    memcpy(c.vpp, s_cam_prev.vs, sizeof c.vpp);
    /* On foot (first person, cutscenes: s_blur_near at its least) the blur follows the camera's turn only, not its
     * travel. The blur takes every point as standing still, so travel smeared what moves along with the camera:
     * 2026-12-09 1.2.0 capture, Quarantine Zone, riding a moving platform: the ally Elite on it blurred. The previous
     * camera is moved to this camera's place: P + (prev centre - this centre) through the previous rows. A vehicle
     * keeps the travel (its speed blur; the vehicle itself is kept sharp by the near distance). */
    if (s_blur_near < 0.3f) {
        float cc[3], cp[3];
        if (blur_cam_centre((const float (*)[4])s_cam.m, cc) && blur_cam_centre((const float (*)[4])s_cam_prev.m, cp)) {
            float d[3];
            d[0] = cp[0] - cc[0]; d[1] = cp[1] - cc[1]; d[2] = cp[2] - cc[2];
            c.p0[3] += c.p0[0] * d[0] + c.p0[1] * d[1] + c.p0[2] * d[2];
            c.p1[3] += c.p1[0] * d[0] + c.p1[1] * d[1] + c.p1[2] * d[2];
            c.p3[3] += c.p3[0] * d[0] + c.p3[1] * d[1] + c.p3[2] * d[2];
        }
    }
    c.dz[0] = s_cam.dz[0]; c.dz[1] = s_cam.dz[1];
    c.dz[2] = (float)s_cur->w / (float)(s_cur->pw ? s_cur->pw : s_cur->w);
    c.dz[3] = (float)s_cur->h / (float)(s_cur->ph ? s_cur->ph : s_cur->h);
    c.opt[0] = 0.5f; c.opt[1] = 24.0f;
    c.opt[3] = vkr_rz() ? 1.0f : 0.0f;   /* reversed depth (VKR_RZ): w is 0.0009765625 over the texel */
    /* nearer than a quarter of a world unit stays sharp: the w row is about 16384 per unit in Halo 2, and the
     * first-person weapon is drawn with its w row scaled down (about 0.15), so it lands far nearer than any wall */
    c.opt[2] = s_blur_near * sqrtf(s_cam.m[3][0] * s_cam.m[3][0] + s_cam.m[3][1] * s_cam.m[3][1] + s_cam.m[3][2] * s_cam.m[3][2]);
    /* a copy of the picture so far, to sample while drawing over it */
    td = s_cur->tex;
    if (!s_blur_copy || td->w != s_blur_w || td->h != s_blur_h || td->format != s_blur_fmt) {
        if (s_blur_copy) vkr_image_release(s_blur_copy);
        s_blur_copy = NULL; s_blur_copy_srv = VK_NULL_HANDLE;
        s_blur_copy = vkr_image_create(td->w, td->h, 1, 1, td->format, VKR_IMG_SAMPLED, 1);
        if (!s_blur_copy)
            return;
        s_blur_copy_srv = s_blur_copy->view;
        s_blur_w = td->w; s_blur_h = td->h; s_blur_fmt = td->format;
    }
    srv[1] = depth_view(s_cur_depth);
    if (!srv[1])
        return;
    vkr_image_copy(s_blur_copy, 0, 0, 0, 0, td, 0, 0, 0, 0, td->w, td->h);
    srv[0] = s_blur_copy_srv;
    rcb_update(s_blur_cb, &c, sizeof c);
    rs_targets(s_cur->tex, s_cur->rtv, NULL, VK_NULL_HANDLE);
    rs_viewport(0.0f, 0.0f, (float)td->w, (float)td->h, 0.0f, 1.0f);
    rs_layout(NULL);
    rs_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    rs_vs(s_blur_vs);
    rs_gs(NULL);
    rs_ps(s_blur_ps);
    rs_cb(VKD_STAGE_PS, 2, s_blur_cb);
    rs_srv(VKD_STAGE_PS, 0, srv[0]);
    rs_srv(VKD_STAGE_PS, 1, srv[1]);
    rs_sampler(VKD_STAGE_PS, 0, s_blur_samp);
    rs_raster(s_rs);
    rs_scissor(0, 0, (int32_t)td->w, (int32_t)td->h);
    rs_blend(s_blur_blend, NULL);
    rs_depth(s_blur_ds, 0);
    counting = query_suspend_clear();
    rs_draw(3, 0);
    query_resume_clear(counting);
    rs_srv(VKD_STAGE_PS, 0, VK_NULL_HANDLE);
    rs_srv(VKD_STAGE_PS, 1, VK_NULL_HANDLE);
    /* everything the game's next draw needs is bound again */
    s_fragment.valid = 0;
    s_fragment.srv_valid = 0;
    s_fragment.scissor_valid = 0;
    s_pipe.valid = 0;
    restore_targets();
}

/* before a draw is prepared: note the camera; at the first HUD draw, blur */
static void motion_blur_hook(const Nv2aXVsBatch *b, const Vsh *v)
{
    const Nv2aRenderState *rs = b->xb.state;
    if (!s_motion_blur || !rs)
        return;
    blur_note_camera(b, v);
    /* the first-person weapon: blur first, so all of it draws sharp afterwards. Its see-through parts (the
     * Needler's crystals, the Energy Sword's blade) write no depth, so a blur after them smeared them with
     * the wall behind (GitHub issue #15). Its draws carry the camera's w row scaled down (about 0.15). */
    if (v->world_vp && b->consts && s_cam.ok && s_cam.gen == s_gen && s_blur_gen != s_gen && s_cur &&
        s_cur->w == 640 && s_cur->h == 480 && rs->depth_test_enable) {
        const float *k = b->consts[3], *m = s_cam.m[3];
        float n = k[0] * k[0] + k[1] * k[1] + k[2] * k[2], c = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
        if (n > 0.0f && n < 0.25f * c) {         /* under half the length */
            static LONG once;
            if (!InterlockedExchange(&once, 1))
                fprintf(stderr, "[GPU-VK] motion blur: drawn before the first-person view (w row x%.2f)%c",
                        sqrtf(n / c), 10);
            blur_apply();
            return;
        }
    }
    if ((v->hud_pass || v->hud_kx) && s_cur && s_cur->w == 640 && s_cur->h == 480 && s_blur_gen != s_gen &&
        (!rs->depth_test_enable || (rs->depth_func == 0x207 && !rs->depth_write)) && hud_draw_narrow(b, v))
        blur_apply();
}

/* The ready shader for a batch's program and input formats, or NULL while it
 * compiles (the executor then transforms the batch on the CPU). */
static Vsh *get_vsh(const Nv2aXVsBatch *b)
{
    static char src[96 * 1024];
    static uint16_t near_[1024];        /* where the program of this hash was found last, + 1: hundreds are listed */
    uint8_t conv[16];
    static uint64_t h_was;
    static uint32_t rev_was, n_was;
    uint32_t rev = b->program_rev;
    uint64_t h = h_was;
    uint64_t c[2];
    uint16_t *slot;
    LONG i, n = s_nvsh, last;
    Vsh *v;

    if (!rev || rev != rev_was || n_was != b->ninstr) {        /* the program changed since the last draw */
        h = h_was = prog_hash(b->program, b->ninstr);
        rev_was = rev;
        n_was = b->ninstr;
    }
    vsh_conv_key(b, conv);
    memcpy(c, conv, sizeof c);
    c[0] = (h ^ c[0] ^ c[1] * 3u) * 0xFF51AFD7ED558CCDull;
    slot = &near_[c[0] >> 54];
    last = (LONG)*slot - 1;
    for (i = -1; i < n; i++) {
        LONG j = i < 0 ? last : i;
        if (j < 0 || (i >= 0 && i == last))
            continue;
        v = &s_vsh[j];
        if (v->hash != h || v->n != b->ninstr || memcmp(v->conv, conv, sizeof conv)
            || (!(rev && v->rev == rev) && memcmp(v->words, b->program, b->ninstr * sizeof v->words[0])))
            continue;
        v->rev = rev;
        *slot = (uint16_t)(j + 1);
        if (v->state == 1)
            vsh_finish(v);
        if (v->state == 0)
            vsh_note_pending(v);
        return v->state == 2 ? v : NULL;
    }
    if (n == MAX_VSH || b->ninstr > VSH_MAX_INSTR) {
        shader_diagnostic("vertex program rejected: cache limit or instruction count");
        return NULL;
    }
    if (!s_vsh && !(s_vsh = (Vsh *)calloc(MAX_VSH, sizeof *s_vsh))) {
        shader_diagnostic("vertex program cache allocation failed");
        return NULL;
    }
    if (!s_vsh_thread) {
        if (scale_test_failure("vsh-event")) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            s_vsh_wake = NULL;
        } else {
            s_vsh_wake = CreateEventA(NULL, FALSE, FALSE, NULL);
        }
        if (!s_vsh_wake) {
            shader_diagnostic("vertex worker event creation failed: Windows error %lu",
                              (unsigned long)GetLastError());
            return NULL;
        }
        s_vsh_thread = CreateThread(NULL, 0, vsh_worker, NULL, 0, NULL);
        if (!s_vsh_thread) {
            DWORD error = GetLastError();
            CloseHandle(s_vsh_wake);
            s_vsh_wake = NULL;
            shader_diagnostic("vertex worker thread creation failed: Windows error %lu",
                              (unsigned long)error);
            return NULL;
        }
    }
    v = &s_vsh[n];
    memset(v, 0, sizeof *v);
    v->hash = h;
    v->n = b->ninstr;
    v->mask = b->input_mask;
    v->nin = b->ninputs;
    v->queued_tick = s_shader_diag ? GetTickCount() : 0;
    memcpy(v->conv, conv, sizeof conv);
    memcpy(v->words, b->program, b->ninstr * sizeof v->words[0]);
    v->len = gpu_vsh_hlsl(b->program, b->ninstr, b->input_mask, conv, s_vsh_flags,
                          src, sizeof src);
    if (!v->len || !(v->src = (char *)malloc(v->len + 1))) {
        v->state = -1;
        shader_diagnostic("vertex program translation or source allocation failed key=%016llX",
                          (unsigned long long)v->hash);
    } else {
        memcpy(v->src, src, v->len + 1);
        /* Halo 2's open-water grid (water_widen): position only (one input), vertex * c[170] + c[171]
         * placed by c[50..52], and the water shader's own constants c[21] and c[25]. Ordinary objects share
         * the c[170]/c[171] decode and c[50..52] placement but have more inputs; Outskirts' and Delta Halo's
         * water programs both match. */
        v->water = v->nin == 1 && strstr(src, "float4 b = K[170].xyzz;") && strstr(src, "K[171]")
                   && strstr(src, "K[50]") && strstr(src, "K[52]") && strstr(src, "K[21]") && strstr(src, "K[25]");
        if (v->water)
            fprintf(stderr, "[WATER] grid program %016llX%c", (unsigned long long)v->hash, 10);
        if (v->water) {   /* even screen lookups (gpu_vsh_water_even, GitHub issue #32) */
            size_t nl2;
            char *ns = gpu_vsh_water_even(v->src, v->len, &nl2);
            if (ns) {
                free(v->src);
                v->src = ns;
                v->len = nl2;
            }
        }
        {   /* loose debris: the flashlight added (flash_debris.h); and the programs of the light passes */
            size_t nl2;
            char *ns = gpu_vsh_debris_light(v->src, v->len, &nl2);
            if (ns) {
                free(v->src);
                v->src = ns;
                v->len = nl2;
                v->debris = 1;
            }
            v->lightpass = strstr(src, "K[31]") && strstr(src, "K[33]") && strstr(src, "K[34]") && strstr(src, "K[35]");
        }
        v->world_vp = strstr(src, "float4 b = K[0];") && strstr(src, "float4 b = K[3];") && strstr(src, "K[10]")
                      && strstr(src, "K[11]");
        {   /* "OP.x = c[n] . input 0" and "OP.w = c[m] . input 0" (the HUD's number and text programs) */
            static const char pre[] = "    float4 a = I.i0;\n    float4 b = K[";
            static const char dot[] = ").xxxx;\n";
            const char *p = src;
            v->hud_kx = v->hud_kw = v->hud_ky = 0;
            while ((p = strstr(p, pre)) != NULL) {
                unsigned k = 0;
                const char *q = p + sizeof pre - 1, *e;
                while (*q >= '0' && *q <= '9') k = k * 10 + (unsigned)(*q++ - '0');
                e = strstr(q, "PRECISE float4 m = (a.x * b.x + a.y * b.y + a.z * b.z + b.w)");
                if (*q == ']' && e && e - q < 40 && k < 192 && strstr(e, dot) && strstr(e, dot) - e < 80) {
                    const char *o = strstr(e, dot) + sizeof dot - 1;
                    if (!strncmp(o, "    OP.x = (m).x;", 17)) v->hud_kx = (uint8_t)k;
                    if (!strncmp(o, "    OP.w = (m).w;", 17)) v->hud_kw = (uint8_t)k;
                    if (!strncmp(o, "    OP.y = (m).y;", 17)) v->hud_ky = (uint8_t)k;
                }
                p = q;
            }
            if (!v->hud_kx || !v->hud_kw || !strstr(src, "K[10]") || !strstr(src, "K[11]"))
                v->hud_kx = v->hud_kw = v->hud_ky = 0;
        }
        v->hud_pass = strstr(src, "  { /* 0 */\n    float4 a = I.i0;\n    PRECISE float4 m = a;\n    OP.xyzw = (m).xyzw;\n")
                      != NULL;
        {   /* debug: RECOMP_DEBUG_VSH_SRC=<dir> writes each translated program */
            const char *dd = getenv("RECOMP_DEBUG_VSH_SRC");
            if (dd && *dd) {
                char p[512];
                FILE *df;
                snprintf(p, sizeof p, "%s\\vsh_%016llX.hlsl", dd, (unsigned long long)v->hash);
                if ((df = fopen(p, "wb")) != NULL) {
                    uint32_t wi;
                    fprintf(df, "// %u instructions, input mask %08X\n// words:", v->n, v->mask);
                    for (wi = 0; wi < v->n; ++wi)
                        fprintf(df, "%s %08X %08X %08X %08X", wi % 2 ? "" : "\n//",
                                v->words[wi][0], v->words[wi][1], v->words[wi][2], v->words[wi][3]);
                    fprintf(df, "\n%s", v->src);
                    fclose(df);
                }
            }
        }
        shader_diagnostic("queued key=%016llX instructions=%u",
                          (unsigned long long)v->hash, v->n);
        {   /* Compiled on an earlier start: ready for this very draw. Without it the
             * batch goes to the CPU while the worker compiles, and the CPU path
             * leaves skinned models out, so a model appeared a part at a time (the
             * Master Chief on the profile screen, 2026-12-08). */
            void *bytes = NULL;
            size_t size = 0;
            VkdShaderBlob *cached = NULL;
            int hit = gpu_pscache_load(v->src, v->len, "vsh", "vs_main", "vs_5_0", VSH_COMPILE_FLAGS, &bytes, &size);
            v->has_ckey = gpu_pscache_last_key(v->ckey);
            if (hit) {
                const VkdShaderBlob *cb = (const VkdShaderBlob *)bytes;
                /* a SPIR-V blob whole (an entry of another kind or cut short is compiled again) */
                if (size >= sizeof *cb && cb->magic == VKD_SHADER_MAGIC && BLOB_SIZE(cb) <= size &&
                    (cached = (VkdShaderBlob *)malloc(size)) != NULL) {
                    memcpy(cached, bytes, size);
                    v->blob = cached;
                    v->state = 1;
                    if (InterlockedIncrement(&s_vsh_disk_hits) == 1)
                        fprintf(stderr, "[GPU-VK] vertex shaders compiled on an earlier start load from data\\shader-cache\n");
                }
                free(bytes);
            }
        }
    }
    InterlockedExchange(&s_nvsh, n + 1);
    if (v->state == 1) {
        vsh_finish(v);
        return v->state == 2 ? v : NULL;
    }
    if (!SetEvent(s_vsh_wake)) {
        shader_diagnostic("vertex worker wake failed: Windows error %lu",
                          (unsigned long)GetLastError());
        InterlockedCompareExchange(&v->state, -1, 0);
    }
    if (s_vsh_sync) {
        /* RECOMP_GPU_VSH_SYNC=1 (tests): wait for the compile rather than
         * handing this batch to the CPU. */
        while (v->state == 0) {
            vsh_note_pending(v);
            Sleep(1);
        }
        if (v->state == 1)
            vsh_finish(v);
        return v->state == 2 ? v : NULL;
    }
    return NULL;
}

/* gpu_vsh_gs_hlsl (vsh_hlsl.c) in GLSL: the same widescreen squeeze and HUD anchoring, w-buffer triangle setup and
 * two-sided lighting; keep the two the same. Locations are vk_hlsl.cpp's fixed semantic table (COLOR0 0, COLOR1 1,
 * FOG0 2, FOG1 3, TEXCOORD0-3 4-7, TRIA0-TRIC0 12-14, BCOLOR0-1 15-16, VKDCLIP0 17, VKDPOS0 20: the position, read
 * from there and not gl_in[], see GPU_VSH_POS_VARYING); the V block is the geometry
 * stage's b1 (VKD_BIND_STAGE * VKD_STAGE_GS + VKD_BIND_B + 1 = 49). */
static const char s_vsh_gs_glsl[] =
    "#version 450\n"
    "layout(triangles) in;\n"
    "layout(triangle_strip, max_vertices = 3) out;\n"
    "layout(set = 0, binding = 49, std140) uniform V { vec4 K[192]; vec4 vsinfo; vec4 foginfo; vec4 zinfo;\n"
    "  vec4 wideinfo; vec4 viewinfo; vec4 splitinfo; vec4 splitinfo2; vec4 splitinfo3; };\n"
    "layout(location = 0) in vec4 i_d0[]; layout(location = 1) in vec4 i_d1[];\n"
    "layout(location = 2) in float i_fog[]; layout(location = 3) in float i_fogp[];\n"
    "layout(location = 4) in vec4 i_tc0[]; layout(location = 5) in vec4 i_tc1[];\n"
    "layout(location = 6) in vec4 i_tc2[]; layout(location = 7) in vec4 i_tc3[];\n"
    "layout(location = 12) in vec4 i_tA[]; layout(location = 13) in vec4 i_tB[]; layout(location = 14) in vec4 i_tC[];\n"
    "layout(location = 15) in vec4 i_b0[]; layout(location = 16) in vec4 i_b1[]; layout(location = 17) in vec4 i_clip[];\n"
    "layout(location = 20) in vec4 i_pos[];\n"
    "layout(location = 0) noperspective out vec4 o_d0; layout(location = 1) noperspective out vec4 o_d1;\n"
    "layout(location = 2) noperspective out float o_fog; layout(location = 3) out float o_fogp;\n"
    "layout(location = 4) out vec4 o_tc0; layout(location = 5) out vec4 o_tc1;\n"
    "layout(location = 6) out vec4 o_tc2; layout(location = 7) out vec4 o_tc3;\n"
    "layout(location = 12) flat out vec4 o_tA; layout(location = 13) flat out vec4 o_tB; layout(location = 14) flat out vec4 o_tC;\n"
    "layout(location = 15) out vec4 o_b0; layout(location = 16) out vec4 o_b1; layout(location = 17) out vec4 o_clip;\n"
    "bool bad(vec4 v) { return any(isinf(v)) || any(isnan(v)); }\n"
    "void main() {\n"
    "  vec4 p[3], d0[3], d1[3], tA[3], tB[3], tC[3];\n"
    "  for (int i = 0; i < 3; i++) {\n"
    "    p[i] = i_pos[i]; d0[i] = i_d0[i]; d1[i] = i_d1[i]; tA[i] = i_tA[i]; tB[i] = i_tB[i]; tC[i] = i_tC[i];\n"
    "    if (bad(p[i]) || bad(i_clip[i])) return;\n"
    "  }\n"
    "  float w0 = p[0].w;\n"
    "  if (wideinfo.x < 0.999 && wideinfo.z > 1.5 && wideinfo.z < 2.5) {\n"
    "    for (int j = 0; j < 3; j++) p[j].x = splitinfo.x * p[j].w + (p[j].x - splitinfo.x * p[j].w) * wideinfo.x;\n"
    "  } else if (wideinfo.x < 0.999 && wideinfo.z < 2.5 && wideinfo.y > 0.5 && w0 > 0.0 &&\n"
    "      abs(p[1].w - w0) <= 1e-4 * w0 && abs(p[2].w - w0) <= 1e-4 * w0) {\n"
    "    float lo = min(p[0].x, min(p[1].x, p[2].x)) / w0;\n"
    "    float hi = max(p[0].x, max(p[1].x, p[2].x)) / w0;\n"
    "    if (hi - lo < 1.9 * splitinfo.y) {\n"
    /* a marker: about the middle of the triangle's longest edge (in the 640x480 screen's pixels), the quad's diagonal,
     * which both its triangles share; the middle of each triangle's own width split a rotated quad (a glow) in two */
    "      vec2 ma = p[0].xy / w0, mb = p[1].xy / w0, md = p[2].xy / w0, mk = vec2(1.3333333, 1.0);\n"
    "      float lab = dot((ma - mb) * mk, (ma - mb) * mk), lbd = dot((mb - md) * mk, (mb - md) * mk), lda = dot((md - ma) * mk, (md - ma) * mk);\n"
    "      float mx = (lab >= lbd && lab >= lda) ? ma.x + mb.x : (lbd >= lda ? mb.x + md.x : md.x + ma.x);\n"
    "      float c = wideinfo.z > 0.5 ? mx * 0.5 * w0 : splitinfo.x * w0;\n"
    "      float e = wideinfo.y > 2.5 ? 1.0 : (wideinfo.y > 1.5 ? -1.0 : 0.0);\n"
    "      float a = e * (1.0 - wideinfo.x) * splitinfo.y * w0;\n"
    "      if (e != 0.0 && wideinfo.z < 0.5) {\n"
    "        float ins = e < 0.0 ? splitinfo3.x : splitinfo3.y;\n"
    "        c = (splitinfo.z + e * splitinfo.y) * w0;\n"
    "        a = e * (ins * wideinfo.x - 10.5) / 320.0 * w0;\n"
    "        float ylo = min(p[0].y, min(p[1].y, p[2].y)) / w0;\n"
    "        float yhi = max(p[0].y, max(p[1].y, p[2].y)) / w0;\n"
    "        float up = (ylo + yhi) * 0.5 > splitinfo2.x ? 1.0 : -1.0;\n"
    "        float insy = up > 0.0 ? splitinfo3.z : splitinfo3.w;\n"
    "        float ay = up * (insy - 13.0) / 240.0 * w0;\n"
    "        for (int j2 = 0; j2 < 3; j2++) p[j2].y += ay;\n"
    "      }\n"
    "      for (int j = 0; j < 3; j++) p[j].x = c + (p[j].x - c) * wideinfo.x + a;\n"
    "    }\n"
    "  }\n"
    "  if (zinfo.w > 0.5 && viewinfo.w > 0.5) {\n"
    "    vec4 c[3];\n"
    "    for (int j = 0; j < 3; j++) {\n"
    "      float iw = p[j].w != 0.0 ? 1.0 / p[j].w : 0.0;\n"
    "      vec2 n = p[j].xy * iw;\n"
    "      c[j] = vec4((n.x * 0.5 + 0.5) * viewinfo.x, (0.5 - n.y * 0.5) * viewinfo.y, p[j].w, 0.0);\n"
    "    }\n"
    "    c[0].w = zinfo.z > 0.5 ? zinfo.x : -1.0;\n"
    "    c[1].w = zinfo.z > 0.5 ? zinfo.y : viewinfo.z;\n"
    "    c[2].w = 1.0;\n"
    "    for (int k2 = 0; k2 < 3; k2++) { tA[k2] = c[0]; tB[k2] = c[1]; tC[k2] = c[2]; }\n"
    "  }\n"
    "  uint vf = uint(viewinfo.w);\n"
    "  if ((vf & 2u) != 0u) {\n"
    "    float det = determinant(mat3(p[0].xyw, p[1].xyw, p[2].xyw));\n"
    "    bool front = (vf & 4u) != 0u ? det > 0.0 : det < 0.0;\n"
    "    if (!front) for (int k3 = 0; k3 < 3; k3++) { d0[k3] = i_b0[k3]; d1[k3] = i_b1[k3]; }\n"
    "  }\n"
    "  for (int i = 0; i < 3; i++) {\n"
    "    gl_Position = p[i]; o_d0 = d0[i]; o_d1 = d1[i]; o_fog = i_fog[i]; o_fogp = i_fogp[i];\n"
    "    o_tc0 = i_tc0[i]; o_tc1 = i_tc1[i]; o_tc2 = i_tc2[i]; o_tc3 = i_tc3[i];\n"
    "    o_tA = tA[i]; o_tB = tB[i]; o_tC = tC[i]; o_b0 = i_b0[i]; o_b1 = i_b1[i]; o_clip = i_clip[i];\n"
    "    EmitVertex();\n"
    "  }\n"
    "  EndPrimitive();\n"
    "}\n";

static int s_need_gs = 1;       /* this draw needs the geometry shader (submit_vertex_draw) */
static VkrShader *vsh_filter_gs(void)
{
    static VkrShader *gs;
    static int tried;

    /* Debug: RECOMP_GPU_GS_FILTER=0 disables the non-finite triangle filter;
     * RECOMP_GPU_GS_FILTER_OFF_FILE=<path> disables it while that file exists
     * (polled every 2048 draws) so it can be toggled live. */
    static int mode = -1;
    static const char *off_file;
    static unsigned poll;
    static int file_off;
    if (mode < 0) {
        const char *e = getenv("RECOMP_GPU_GS_FILTER");
        mode = !(e && e[0] == '0');
        off_file = getenv("RECOMP_GPU_GS_FILTER_OFF_FILE");
    }
    if (!mode)
        return NULL;
    if (off_file && (poll++ & 2047u) == 0) {
        int now = GetFileAttributesA(off_file) != INVALID_FILE_ATTRIBUTES;
        if (now != file_off)
            fprintf(stderr, "[GSFILTER] %s\n", now ? "off" : "on");
        file_off = now;
    }
    if (file_off)
        return NULL;
    if (tried)
        return gs;
    tried = 1;
    /* The vertex program's VSOut carries SV_ClipDistance0, which the geometry shader takes in and passes on.
     * glslang crashes on SV_ClipDistance as a geometry-shader input, so this works only with clip distances
     * emulated (vk_hlsl.cpp emulate_clip: SV_ClipDistance0 becomes the ordinary varying VKDCLIP0 in every
     * stage, which vk_core always turns on): the filter's isfinite test of it and the pass-through keep
     * working on that varying. */
    if (vkr.has_clip) {
        /* VK-TODO: native clip distances would need the GS to take SV_ClipDistance in another way
         * (glslang crash); until then the filter (widescreen squeeze, HUD anchoring, w-buffer triangle
         * setup, two-sided lighting) is off on such a device. */
        fprintf(stderr, "[GPU-VK] vertex filter shader off: native clip distances (glslang GS input)\n");
        return NULL;
    }
    if (!vkr.has_geom) {
        /* VK-TODO: no geometry shaders on this device (Mali, many mobile GPUs): the non-finite triangle
         * filter, the widescreen 2D squeeze / HUD anchoring, the w-buffer triangle setup (tA/tB/tC) and
         * two-sided lighting (oB0/oB1) all live in gpu_vsh_gs_hlsl and are lost; they need a VS-side or
         * compute replacement. */
        fprintf(stderr, "[GPU-VK] vertex filter shader off: the device has no geometry shaders\n");
        return NULL;
    }
    /* GLSL by default: the Adreno 6xx Vulkan 1.1 driver links a geometry shader only when it reads the position
     * from the gl_in[] block, which HLSL's SV_Position input never gives ("Failed to link shaders" on every
     * pipeline with it; moto g 5G 2023, 2026-12-10). VKR_GS_HLSL=1: the HLSL one (test). */
    if (!(getenv("VKR_GS_HLSL") && getenv("VKR_GS_HLSL")[0] == '1')) {
        {   /* VKR_GS_SPV=<file> (test): that SPIR-V instead, with this one's bindings */
            const char *f = getenv("VKR_GS_SPV");
            FILE *fp = f ? fopen(f, "rb") : NULL;
            VkdShaderBlob *b = NULL;
            if (fp && compile(s_vsh_gs_glsl, strlen(s_vsh_gs_glsl), "vsh_gs_glsl", "main", "gs_5_0", &b)) {
                long sz;
                VkdShaderBlob *nb;
                fseek(fp, 0, SEEK_END); sz = ftell(fp); fseek(fp, 0, SEEK_SET);
                nb = (VkdShaderBlob *)malloc(sizeof *nb + (size_t)sz);
                if (nb) {
                    *nb = *b;
                    nb->nwords = (uint32_t)(sz / 4);
                    if (fread(nb->words, 1, (size_t)sz, fp) == (size_t)sz) gs = shader_from_blob(nb, BLOB_SIZE(nb));
                    fprintf(stderr, "[GPU-VK] VKR_GS_SPV: %s -> %s\n", f, gs ? "ok" : "failed");
                    free(nb);
                }
                free(b);
                fclose(fp);
                return gs;
            }
            if (fp) fclose(fp);
        }
        gs = build_shader(s_vsh_gs_glsl, "vsh_gs_glsl", "main", "gs_5_0");
        if (!gs) fprintf(stderr, "[GPU-VK] creating vertex filter shader (GLSL) failed\n");
        return gs;
    }
    gs = build_shader(gpu_vsh_gs_hlsl, "vsh_gs", "gs_main", "gs_5_0");
    if (!gs)
        fprintf(stderr, "[GPU-VK] creating vertex filter shader failed\n");
    return gs;
}

/* fetch_attr's integer conversions as a table: x/1023 at x + 1024 for x in
 * -1024..1023, z/511 at z + 2560 for z in -512..511, c/255 at c + 3072. */
static VkBufferView vfetch_table(void)
{
    static VkBufferView srv;
    static VkrBuffer *buf;
    static int tried;
    static float t[3328];
    int i;

    if (tried)
        return srv;
    tried = 1;
    for (i = -1024; i < 1024; i++)
        t[i + 1024] = (float)i / 1023.0f;
    for (i = -512; i < 512; i++)
        t[i + 2560] = (float)i / 511.0f;
    for (i = 0; i < 256; i++)
        t[i + 3072] = (float)i / 255.0f;
    /* a device-local buffer, filled once (the copy is recorded in the current batch) */
    buf = vkr_buffer_create(sizeof t, 0);
    if (!buf) {
        fprintf(stderr, "[GPU-VK] creating vertex conversion table failed\n");
        return VK_NULL_HANDLE;
    }
    vkr_buffer_update(buf, 0, t, sizeof t);
    /* Buffer<float> cvT: R32 float texels 0..3327 (the view lives as long as the buffer: for good) */
    srv = rs_texel_view(buf->buf, VK_FORMAT_R32_SFLOAT, 0, sizeof t);
    if (!srv) {
        fprintf(stderr, "[GPU-VK] creating vertex conversion view failed\n");
        vkr_buffer_release(buf);
        buf = NULL;
    }
    return srv;
}

static VkFormat vfetch_format(uint8_t conv)
{
    uint32_t s = conv & 15u;
    switch (conv >> 4) {
    case NV2A_XVS_FLOAT:
        return s == 1 ? VK_FORMAT_R32_SFLOAT : s == 2 ? VK_FORMAT_R32G32_SFLOAT
             : s == 3 ? VK_FORMAT_R32G32B32_SFLOAT : VK_FORMAT_R32G32B32A32_SFLOAT;
    case NV2A_XVS_CONST: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case NV2A_XVS_COLOR: return VK_FORMAT_R8G8B8A8_UINT;
    case NV2A_XVS_UBYTE:
        return s == 1 ? VK_FORMAT_R8_UINT : s == 2 ? VK_FORMAT_R8G8_UINT : VK_FORMAT_R8G8B8A8_UINT;
    case NV2A_XVS_SHORT: case NV2A_XVS_SHORT_NORM:
        return s == 1 ? VK_FORMAT_R16_SINT : s == 2 ? VK_FORMAT_R16G16_SINT
                                                    : VK_FORMAT_R16G16B16A16_SINT;
    case NV2A_XVS_CMP:   return VK_FORMAT_R32_UINT;
    default:             return VK_FORMAT_UNDEFINED;
    }
}

/* The raw streams' layout: ATTRk from stream in[k].stream at in[k].offset in the title's own format (a
 * component the format lacks reads 0, 0, 0, 1 as in D3D); the shader's inputs are matched by name. */
static RLayout *vfetch_layout(Vsh *v, const Nv2aXVsBatch *b)
{
    RLayout el;
    uint64_t key = 1469598103934665603ull;
    uint32_t k, i;
    RawIl *e;

    if (!v->nin || v->nin > 16)
        return NULL;
    memset(&el, 0, sizeof el);
    for (k = 0; k < v->nin; k++) {
        const Nv2aXVsInput *in = &b->in[k];
        VkFormat f = vfetch_format(in->conv);
        static const char *const names[16] = { "ATTR0", "ATTR1", "ATTR2", "ATTR3", "ATTR4", "ATTR5", "ATTR6", "ATTR7",
                                               "ATTR8", "ATTR9", "ATTR10", "ATTR11", "ATTR12", "ATTR13", "ATTR14",
                                               "ATTR15" };
        if (f == VK_FORMAT_UNDEFINED)
            return NULL;
        layout_el(&el, names[k], f, in->stream, in->offset);
        key = (key ^ ((uint64_t)f | (uint64_t)in->stream << 8
                      | (uint64_t)in->offset << 16)) * 1099511628211ull;
    }
    for (i = 0; i < VSH_RAW_IL; i++) {
        e = &v->raw[i];
        if (e->valid && e->key == key && e->il.n == el.n && !memcmp(e->il.el, el.el, v->nin * sizeof el.el[0]))
            return &e->il;
    }
    /* (a layout is plain data here: the one replaced needs no release; the pipeline cache keys on its contents) */
    e = &v->raw[v->raw_next++ % VSH_RAW_IL];
    e->key = key;
    e->il = el;
    e->valid = 1;
    return &e->il;
}

static int d3d_vsh_raw_ok(void)
{
    return 1;
}

/* Indices: in the batch's transient ring (vk_core; the D3D11 renderer kept a second dynamic ring, mapped
 * as the vertex ring was). Returns the byte offset in *buf, or ~0u. */
static UINT index_push(const uint32_t *data, UINT count, VkBuffer *buf)
{
    VkDeviceSize off;
    UINT bytes = count * 4u;
    void *p;

    if (!bytes)
        return ~0u;
    p = vkr_ring_alloc(bytes, 16, buf, &off);
    if (!p) {
        fprintf(stderr, "[GPU-VK] index ring allocation failed (%u bytes)\n", bytes);
        return ~0u;
    }
    memcpy(p, data, bytes);
    return (UINT)off;
}

/* A vertex-program draw's streams and its indices in one allocation of the
 * ring (it is an index buffer too): one Map/Unmap a draw instead of two, which
 * the driver charges for on slow CPUs (D3D11; in Vulkan the ring is always
 * mapped, so this only saves an allocation). RECOMP_GPU_GEOM_ONE_MAP=0 places
 * the streams and the indices separately as before. Returns the indices' byte
 * offset in *buf, or ~0u; the streams' offsets and strides go to offs/strides. */
static int geom_one_map(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPU_GEOM_ONE_MAP");
        on = !(e && e[0] == '0');
    }
    return on;
}

static UINT geom_push(const Nv2aXVsBatch *b, VkBuffer *buf, UINT *offs, UINT *strides)
{
    VkDeviceSize at;
    uint8_t *m;
    UINT pos[NV2A_XVS_MAX_STREAMS], total = 0, base, k, ipos, ibytes = b->nindices * 4u;

    for (k = 0; k < b->nstreams; k++) {
        total = (total + 15u) & ~15u;
        pos[k] = total;
        total += b->streams[k].bytes;
    }
    total = (total + 15u) & ~15u;
    ipos = total;
    total += ibytes;
    if (!ibytes)
        return ~0u;
    m = (uint8_t *)vkr_ring_alloc(total, 16, buf, &at);
    if (!m) {
        fprintf(stderr, "[GPU-VK] mapping vertex streams and indices failed (%u bytes)\n", total);
        return ~0u;
    }
    base = (UINT)at;
    for (k = 0; k < b->nstreams; k++) {
        memcpy(m + pos[k], b->streams[k].data, b->streams[k].bytes);
        strides[k] = b->streams[k].stride;
        offs[k] = base + pos[k];
    }
    memcpy(m + ipos, b->indices, ibytes);
    return base + ipos;
}

/* Several streams into the ring at once, 16-byte aligned each. */
static int vertex_streams_push(const Nv2aXVsBatch *b, VkBuffer *buf, UINT *offs, UINT *strides)
{
    VkDeviceSize at;
    uint8_t *m;
    UINT pos[NV2A_XVS_MAX_STREAMS], total = 0, base, k;

    for (k = 0; k < b->nstreams; k++) {
        total = (total + 15u) & ~15u;
        pos[k] = total;
        total += b->streams[k].bytes;
    }
    if (!total)
        total = 16;                      /* (empty streams: still a buffer to bind) */
    m = (uint8_t *)vkr_ring_alloc(total, 16, buf, &at);
    if (!m) {
        fprintf(stderr, "[GPU-VK] mapping vertex streams failed (%u bytes)\n", total);
        return 0;
    }
    base = (UINT)at;
    for (k = 0; k < b->nstreams; k++) {
        memcpy(m + pos[k], b->streams[k].data, b->streams[k].bytes);
        strides[k] = b->streams[k].stride;
        offs[k] = base + pos[k];
    }
    return 1;
}

static int d3d_submit_vertex_draw(const Nv2aSurface *s, const Nv2aXVsBatch *b)
{
    Vsh *v;
    VkBuffer ib;
    UINT voff = 0, ioff, stride;
    RLayout *il;
    int r;

    /* (the D3D11 renderer noted the last draw here for vsh_readback, which the Vulkan back end does not have) */
    if (!b || !b->nindices || !ensure_device())
        return 0;
    if (!(v = get_vsh(b))) {
        s_st.vfall++;
#ifdef RECOMP_DEBUG_TOOLS
        dl_begin('F', 0, b->nindices, s, &b->xb);
        dl_outcome("cpu_fallback", "vertex program not translated");
#endif
        return 0;
    }
#ifdef RECOMP_DEBUG_TOOLS
    debug_note_set_draw(v->hash, b->nindices, &b->xb);
    dl_begin('V', v->hash, b->nindices, s, &b->xb);
#endif
    motion_blur_hook(b, v);   /* before anything of this draw is bound: the blur pass rebinds nothing itself */
    uint64_t prepare_started = g_bruteforce_perf_counters_enabled ? bruteforce_perf_clock() : 0;
    s_prep_vsh = 1;
    r = xdraw_prepare(s, &b->xb);
    s_prep_vsh = 0;
    if (prepare_started)
        s_st.vertex_prepare_ticks += bruteforce_perf_clock() - prepare_started;
    if (r < 0) {
        return 1;               /* both faces culled: nothing to draw */
    }
    if (r == 0) {
        static int cpu_fallback = -1;
        if (cpu_fallback < 0) {
            const char *e = getenv("RECOMP_GPU_TEXREJECT_CPU");
            cpu_fallback = e && e[0] == '1';
        }
        if (s_xprep_texrej && !cpu_fallback && !rpz_ab_off(8)) {
            s_texrej_skips++;
#ifdef RECOMP_DEBUG_TOOLS
            dl_outcome("skipped", "texture reject (depth alias)");
#endif
            return 1;           /* the CPU route would be rejected the same way */
        }
        return 0;
    }
    if (!s_kcb) {
        s_kcb = rcb_create((sizeof(GpuVshConsts) + 15) & ~15u);
        if (!s_kcb) {
            fprintf(stderr, "[GPU-VK] creating vertex-program constants failed\n");
            return 0;
        }
        s_pipe.valid = 0;
    }
    RPZ_BEGIN(rpz_vtx);
    {
        /* The constants: skipped when neither the constant file (by its
         * generation) nor the per-batch values changed. */
        static GpuVshConsts k;
        static uint32_t kgen;
        static int kgen_ok;
        float vsinfo[4], foginfo[4], zinfo[4], wideinfo[4], viewinfo[4];
        float flash[4][4];
        int flash_on;
        /* Widescreen: a draw into the 640x480 screen with depth testing off
         * may be the 2D layer, which the geometry shader squeezes into the
         * middle 4:3 (gpu_vsh_gs_hlsl). "Off" includes a test that always
         * passes and writes no depth: the motion tracker pastes its 64x64
         * radar picture that way, and was left at the 4:3 spot (to the left
         * of its frame) before. */
        float splitinfo[4], splitinfo2[4], splitinfo3[4];
        view_columns(s);
        splitinfo2[0] = 1.0f - (s_view_y0 + s_view_y1) / 480.0f;   /* the view's middle row (clip y, up) */
        splitinfo2[1] = splitinfo2[2] = splitinfo2[3] = 0.0f;
        view_insets(splitinfo3);   /* where Halo lays the HUD out in the view (vsh_hlsl.c moves it to the edges) */
        splitinfo[0] = s_view_mid / 320.0f - 1.0f;   /* the point the view's 2D layer squeezes about, its half width (clip space) */
        splitinfo[1] = (s_view_x1 - s_view_x0) / 640.0f;
        splitinfo[2] = (s_view_x0 + s_view_x1) / 640.0f - 1.0f;
        splitinfo[3] = 0.0f;
        wideinfo[0] = s_ui_squeeze;
        wideinfo[1] = s_ui_squeeze < 0.999f && s_cur && s_cur->w == 640 && s_cur->h == 480 &&
                      b->xb.state && (!b->xb.state->depth_test_enable ||
                                      (b->xb.state->depth_func == 0x207 && !b->xb.state->depth_write))
                      ? 1.0f : 0.0f;
        wideinfo[2] = s_ui_squeeze < 0.999f && s_cur && s_cur->w == 640 && s_cur->h == 480
                      ? (float)s_draw_wide_kind : 0.0f;
        if (s_hud_moved && s_hud_gen == s_gen && wideinfo[1] < 0.5f && s_cur && s_cur->w == 640 && s_cur->h == 480
                && b->xb.state && b->xb.state->depth_test_enable && b->xb.state->depth_write)
            s_hud_new_scene = 1;
        if (wideinfo[1] > 0.5f && wideinfo[2] < 0.5f)
            wideinfo[1] = hud_anchor(b, v);     /* 1 centred, 2 left edge, 3 right edge */
        else if (wideinfo[1] > 0.5f && rtlog_on())
            fprintf(stderr, "[RTLOG] g%u hud view %.0f-%.0f wide kind %.0f (squeezed about its own middle)\n", s_gen,
                    s_view_x0, s_view_x1, wideinfo[2]);
        wideinfo[3] = water_widen(v, b->nindices, (const float (*)[4])b->consts);
        if (v->lightpass)
            flash_note((const float (*)[4])b->consts, s_gen);
        else if (b->xb.rc)
            flash_add(b->xb.rc, s_gen);
        flash_on = v->debris && flash_debris((const float (*)[4])b->consts, s_gen, flash);
        if (flash_on) {                         /* below 0, a new number each time: the constants are sent again */
            static unsigned flash_n;
            wideinfo[3] = -1.0f - (float)(flash_n++ & 0xFFFF);
        }
        viewinfo[0] = s_cur ? (float)s_cur->pw : 0.0f;
        viewinfo[1] = s_cur ? (float)s_cur->ph : 0.0f;
        viewinfo[2] = zeta_max();
        viewinfo[3] = 1.0f;
        {   /* two-sided lighting (SET_TWO_SIDE_LIGHT_EN): the geometry shader gives back faces oB0/oB1
             * (vsh_hlsl.c). RECOMP_GPU_TWOSIDE=0 (dev builds) keeps oD0/oD1 on both sides, as before. */
            static int twoside = -1;
            if (twoside < 0) {
                const char *e = getenv("RECOMP_GPU_TWOSIDE");
                twoside = !(e && e[0] == '0');
            }
            if (twoside && nv2a_backend_reg(0x17C4) && b->xb.state)
                viewinfo[3] = 1.0f + 2.0f + (b->xb.state->front_face == 0x901u ? 4.0f : 0.0f);
        }
        vsinfo[0] = b->aa[0]; vsinfo[1] = b->aa[1];
        vsinfo[2] = b->xb.near_clip ? 1.0f : 0.0f; vsinfo[3] = b->xb.near_z;
        foginfo[0] = b->fog_enable ? 1.0f : 0.0f;
        foginfo[1] = (float)b->fog_mode;
        foginfo[2] = b->fog_param[0]; foginfo[3] = b->fog_param[1];
        zclip_info(zinfo);
        /* The geometry shader only for the draws that need it (Mali runs geometry shaders slowly: the menus' GPU
         * time halved without it): the 2D layer's widescreen squeeze, the w-buffer's triangle setup, two-sided
         * lighting. Other draws skip it, and with it its filter of triangles with a non-finite corner.
         * VKR_GS_ALWAYS=1: every draw through it, as the PC does. */
        {
            static int always = -1;
            if (always < 0) always = getenv("VKR_GS_ALWAYS") && getenv("VKR_GS_ALWAYS")[0] == '1';
            s_need_gs = always ||
                        (wideinfo[0] < 0.999f && (wideinfo[1] > 0.5f || (wideinfo[2] > 1.5f && wideinfo[2] < 2.5f))) ||
                        (!ps_only() && ((zinfo[3] > 0.5f && viewinfo[3] > 0.5f) || (((unsigned)viewinfo[3]) & 2u)));
        }
#ifdef H2_BUGCAPTURE
        if (s_capstats) {
            const Nv2aRenderState *fr = b->xb.state;
            const Nv2aCombiner *frc = b->xb.rc;
            uint32_t sig[8];
            unsigned st;
            capstats_draw((unsigned)b->nindices);
            sig[0] = (uint32_t)b->nindices;
            sig[1] = fr ? (fr->blend_enable | fr->blend_src << 1 | fr->blend_dst << 16) : 0;
            sig[2] = fr ? fr->color_mask : 0;
            sig[3] = fr ? (fr->depth_test_enable | fr->depth_func << 1 | fr->depth_write << 16) : 0;
            for (st = 0; st < 4; st++)
                sig[4 + st] = b->xb.tex_valid[st] ? b->xb.tex[st].offset : 0;
            s_fp_list = fp_mix(s_fp_list, sig, 16);
            s_fp_tex = fp_mix(s_fp_tex, sig + 4, 16);
            if (frc) {
                s_fp_col = fp_mix(s_fp_col, frc->factor0, sizeof frc->factor0);
                s_fp_col = fp_mix(s_fp_col, frc->factor1, sizeof frc->factor1);
                s_fp_col = fp_mix(s_fp_col, &frc->final_c0, 8);
            }
            if (fr)
                s_fp_col = fp_mix(s_fp_col, &fr->blend_color, 4);
            s_fp_col = fp_mix(s_fp_col, b->xb.fogc, sizeof b->xb.fogc);
            s_fp_vk = fp_mix(s_fp_vk, b->consts, 192 * 16);
            s_fp_vk2 = fp_mix(s_fp_vk2, b->consts, 96 * 16);
        }
#endif
        if (rtlog_on() && b->xb.state) {
            /* Render log: each vertex-program draw's depth, stencil and blend state and its textures. */
            const Nv2aRenderState *r = b->xb.state;
            unsigned st;
            uint32_t tx[4];
            for (st = 0; st < 4; st++)
                tx[st] = b->xb.tex_valid[st] ? b->xb.tex[st].offset : 0;
            fprintf(stderr, "[RTLOG] g%u draw tgt %08X idx %u ztest %u func %X zwrite %u zrange %g..%g"
                            " zinfo %g %g cull %g wbuf %g nearclip %g nearz %g stencil %u func %X ref %X"
                            " blend %u %X %X cmask %08X clipplanes %04X tex %08X %08X %08X %08X"
                            " atest %u %X %X poff %X %08X %08X\n",
                    s_gen, s_cur ? s_cur->va : 0, (unsigned)b->nindices, r->depth_test_enable,
                    r->depth_func, r->depth_write, r->depth_min, r->depth_max, zinfo[0], zinfo[1],
                    zinfo[2], zinfo[3], vsinfo[2], vsinfo[3], r->stencil_enable, r->stencil_func,
                    r->stencil_ref, r->blend_enable, r->blend_src, r->blend_dst, r->color_mask,
                    b->xb.clip_plane_mode,
                    tx[0], tx[1], tx[2], tx[3], r->alpha_test_enable, r->alpha_func, r->alpha_ref,
                    nv2a_backend_reg(0x0384) | nv2a_backend_reg(0x0380) << 1 | nv2a_backend_reg(0x037C) << 2,
                    nv2a_backend_reg(0x0A78), nv2a_backend_reg(0x0A7C));
            {   /* the program's constant inputs (no array: the SET_VERTEX_DATA* value), e.g. object lighting */
                uint32_t a, k = 0;
                fprintf(stderr, "[RTLOG] g%u face cull %u %X front %X twoside %X\n", s_gen, nv2a_backend_reg(0x0308),
                        nv2a_backend_reg(0x039C), nv2a_backend_reg(0x03A0), nv2a_backend_reg(0x17C4));
                for (a = 0; a < 16 && k < 16; a++) {
                    if (!(b->input_mask & (1u << a)))
                        continue;
                    if (b->nstreams && (b->in[k].conv >> 4) == NV2A_XVS_CONST) {
                        const float *cv = (const float *)b->streams[b->in[k].stream].data;
                        fprintf(stderr, "[RTLOG] g%u vin v%u %.4f %.4f %.4f %.4f\n", s_gen, a, cv[0], cv[1], cv[2], cv[3]);
                    }
                    k++;
                }
            }
#ifdef H2_BUGCAPTURE
            {   /* capture build: the draw's colour constants, and its 192 vertex constants appended to
                 * data\\rtk-g<frame>.bin (u32 draw number, u32 target, 192 x float4) for frame-to-frame diffs */
                static uint32_t kf_gen;
                static unsigned kf_n;
                static FILE *kf;
                const Nv2aCombiner *rc = b->xb.rc;
                if (kf_gen != s_gen) {
                    char kp[64];
                    if (kf) fclose(kf);
                    snprintf(kp, sizeof kp, "data\\rtk-g%u.bin", s_gen);
                    kf = fopen(kp, "wb");
                    kf_gen = s_gen;
                    kf_n = 0;
                }
                fprintf(stderr, "[RTLOG] g%u consts n%u f0 %08X %08X f1 %08X %08X fc %08X %08X fog %.4f %.4f %.4f"
                                " fp %g %g blendc %08X\n", s_gen, kf_n,
                        rc ? rc->factor0[0] : 0, rc ? rc->factor0[1] : 0, rc ? rc->factor1[0] : 0,
                        rc ? rc->factor1[1] : 0, rc ? rc->final_c0 : 0, rc ? rc->final_c1 : 0,
                        b->xb.fogc[0], b->xb.fogc[1], b->xb.fogc[2], b->fog_param[0], b->fog_param[1], r->blend_color);
                if (kf) {
                    uint32_t hdr[2];
                    hdr[0] = kf_n;
                    hdr[1] = s_cur ? s_cur->va : 0;
                    fwrite(hdr, 4, 2, kf);
                    fwrite(b->consts, 4, 192 * 4, kf);
                    fflush(kf);
                }
                kf_n++;
            }
#endif
            {   /* RECOMP_RTLOG_STEP=<n>: also save a full-size target before every n-th draw on it
                 * (what the frame looked like up to there; the label is the frame's draw number) */
                static int step = -1;
                static unsigned from;   /* RECOMP_RTLOG_STEP_FROM: start at this draw */
                static uint32_t step_gen;
                static unsigned drawn;
                static unsigned at_idx; /* RECOMP_RTLOG_STEP_AT=<index count>: start 2 draws before the
                                         * frame's first draw with that many indices (frames vary) */
                static unsigned base;
                if (step < 0) {
                    const char *e = getenv("RECOMP_RTLOG_STEP");
                    step = e ? atoi(e) : 0;
                    e = getenv("RECOMP_RTLOG_STEP_FROM");
                    base = from = e ? (unsigned)atoi(e) : 0;
                    e = getenv("RECOMP_RTLOG_STEP_AT");
                    at_idx = e ? (unsigned)atoi(e) : 0;
                }
                if (step_gen != s_gen) { step_gen = s_gen; drawn = 0; from = at_idx ? ~0u : base; }
                if (at_idx && from == ~0u && s_cur && s_cur->w >= 640 && b->nindices == at_idx)
                    from = drawn >= 2 ? drawn - 2 : 0;
                if (step > 0 && s_cur && s_cur->w >= 640) {
                    if (drawn >= from && (drawn - from) % (unsigned)step == 0) {
                        char why[16];
                        snprintf(why, sizeof why, "d%04u", drawn);
                        rtdump_surface(s_cur, why);
                    }
                    drawn++;
                }
            }
        }
#ifdef H2_BUGCAPTURE
        {   /* capture build test: while data\vconst_always.txt exists, the constants go up on every draw (a
             * change the constant-file generation missed would show as a brightness step; issue #13 sun glare) */
            static unsigned kpoll;
            static int kforce = -1;
            if ((kpoll++ & 1023u) == 0) {
                int now = GetFileAttributesA("data\\vconst_always.txt") != INVALID_FILE_ATTRIBUTES;
                if (now != kforce)
                    fprintf(stderr, "[CAPTURE] vertex constants on every draw: %s%c", now ? "on" : "off", 10);
                kforce = now;
            }
            if (kforce)
                kgen_ok = 0;
        }
#endif
        if (rtlog_on()) {   /* RECOMP_RTLOG_KDUMP=<index count>: that draw's vertex constants */
            static int kd = -1;
            if (kd < 0) { const char *e = getenv("RECOMP_RTLOG_KDUMP"); kd = e ? atoi(e) : 0; }
            if (kd > 0 && b->nindices == (uint32_t)kd) {
                int ki;
                for (ki = 0; ki < 192; ki++)
                    fprintf(stderr, "[RTLOG] g%u vconst %d %.6g %.6g %.6g %.6g\n", s_gen, ki,
                            b->consts[ki][0], b->consts[ki][1], b->consts[ki][2], b->consts[ki][3]);
            }
        }
        if (s_kvalid && kgen_ok && b->consts_gen == kgen
                && !memcmp(vsinfo, s_kshadow.vsinfo, sizeof vsinfo)
                && !memcmp(foginfo, s_kshadow.foginfo, sizeof foginfo)
                && !memcmp(zinfo, s_kshadow.zinfo, sizeof zinfo)
                && !memcmp(wideinfo, s_kshadow.wideinfo, sizeof wideinfo)
                && !memcmp(viewinfo, s_kshadow.viewinfo, sizeof viewinfo)
                && !memcmp(splitinfo, s_kshadow.splitinfo, sizeof splitinfo)
                && !memcmp(splitinfo2, s_kshadow.splitinfo2, sizeof splitinfo2)
                && !memcmp(splitinfo3, s_kshadow.splitinfo3, sizeof splitinfo3)) {
            s_st.kskip++;
        } else {
            memcpy(k.k, b->consts, sizeof k.k);
            if (flash_on)
                memcpy(k.k[188], flash, sizeof flash);
            if (wideinfo[3] > 0.0f)             /* the water grid's sideways scale (see water_widen) */
                k.k[170][1] *= wideinfo[3];
            memcpy(k.vsinfo, vsinfo, sizeof vsinfo);
            memcpy(k.foginfo, foginfo, sizeof foginfo);
            memcpy(k.zinfo, zinfo, sizeof zinfo);
            memcpy(k.wideinfo, wideinfo, sizeof wideinfo);
            memcpy(k.viewinfo, viewinfo, sizeof viewinfo);
            memcpy(k.splitinfo, splitinfo, sizeof splitinfo);
            memcpy(k.splitinfo2, splitinfo2, sizeof splitinfo2);
            memcpy(k.splitinfo3, splitinfo3, sizeof splitinfo3);
            if (!s_kvalid || memcmp(&k, &s_kshadow, sizeof k)) {
                rcb_update(s_kcb, &k, sizeof k);   /* goes up with the next draw that uses it */
                s_kshadow = k;
                s_kvalid = 1;
                s_st.kup++;
            }
            kgen = b->consts_gen;
            kgen_ok = 1;
        }
    }
    stride = 16u * v->nin;
    il = v->il;
    ioff = ~0u;
    ib = VK_NULL_HANDLE;
    if (b->nstreams && v->nin) {
        VkBuffer vb = VK_NULL_HANDLE;
        UINT offs[NV2A_XVS_MAX_STREAMS], strides[NV2A_XVS_MAX_STREAMS];
        static int conv_bound;
        static VkBufferView conv_table;
        UINT k;
        if (b->nstreams > NV2A_XVS_MAX_STREAMS || !(il = vfetch_layout(v, b)))
            return 0;
        if (geom_one_map()) {
            if ((ioff = geom_push(b, &vb, offs, strides)) == ~0u)
                return 0;
            ib = vb;
        } else if (!vertex_streams_push(b, &vb, offs, strides))
            return 0;
        if (!conv_bound) {
            conv_table = vfetch_table();
            if (!conv_table)
                return 0;
            conv_bound = 1;
        }
        /* the conversion table (t0 of the vertex stage, Buffer<float> cvT): D3D11 kept it bound once; here it is
         * set again with every raw draw, as nothing else must take that slot from it */
        rs_texel(VKD_STAGE_VS, 0, conv_table);
        for (k = 0; k < b->nstreams; k++)
            rs_vb(k, vb, offs[k], strides[k]);
        s_st.vraw++;
    } else {
        if (v->nin) {
            VkBuffer vb = VK_NULL_HANDLE;
            VkDeviceSize at;
            void *p = vkr_ring_alloc((VkDeviceSize)b->nverts * stride, 16, &vb, &at);
            if (!p) {
                fprintf(stderr, "[GPU-VK] vertex ring allocation failed\n");
                return 0;
            }
            memcpy(p, b->inputs, (size_t)b->nverts * stride);
            voff = (UINT)at;
            rs_vb(0, vb, voff, stride);
        }
    }
    if (ib == VK_NULL_HANDLE) {         /* indices in their own part of the ring */
        ioff = index_push(b->indices, b->nindices, &ib);
    }
    RPZ_END(RPZ_DRAW_VERTEX, rpz_vtx);
    if (ioff == ~0u)
        return 0;
    {
        VkrShader *gs = s_need_gs ? vsh_filter_gs() : NULL;
        static VkBuffer ib_bound;
        /* the index buffer is bound at 0 and the draw starts at ioff / 4, as in D3D11 (zeq_measure draws the
         * same range again) */
        if (!s_pipe.valid || ib_bound != ib) {
            rs_ib(ib, 0, VK_INDEX_TYPE_UINT32);
            ib_bound = ib;
        }
        if (!s_pipe.valid) {
            rs_topology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
            rs_cb(VKD_STAGE_VS, 0, s_xcb);
            rs_cb(VKD_STAGE_VS, 1, s_kcb);
            rs_cb(VKD_STAGE_GS, 1, s_kcb);     /* wideinfo */
        }
        if (!s_pipe.valid || s_pipe.il != il)
            rs_layout(il);
        if (!s_pipe.valid || s_pipe.vs != v->vs)
            rs_vs(v->vs);
        if (!s_pipe.valid || s_pipe.gs != gs)
            rs_gs(gs);
        s_pipe.il = il;
        s_pipe.vs = v->vs;
        s_pipe.gs = gs;
        s_pipe.valid = 1;
    }
    if (zeq_enabled() && s_probe_armed && s_gen >= s_probe_armed && s_cur_depth && b->xb.state && b->xb.state->depth_test_enable &&
        b->xb.state->depth_func == 0x202)
        zeq_measure(b->xb.state, b->nindices, ioff / 4u);
    if (s_probe_armed && s_gen >= s_probe_armed && getenv("RECOMP_DEBUG_PROBE_SRV"))
        probe_srv(s_dl_seq ? s_dl_seq - 1 : 0);
    if (s_probe_armed && s_gen >= s_probe_armed && getenv("RECOMP_DEBUG_PROBE_SAMPLES")) {
        /* debug: samples each draw in the probe window writes */
        VkrQuery *pq = vkr_query_create();
        uint64_t pv = 0;
        if (pq) {
            vkr_query_begin(pq);
            rs_draw_indexed(b->nindices, ioff / 4u, 0);
            vkr_query_end(pq);
            while (!vkr_query_result(pq, &pv, 0))
                ;
            vkr_query_release(pq);
            fprintf(stderr, "[PROBE] frame %u draw %u rt %08X: %llu samples" " (%u indices)\n",
                    s_gen, s_dl_seq ? s_dl_seq - 1 : 0, s_cur ? s_cur->va : 0,
                    (unsigned long long)pv, b->nindices);
        } else {
            rs_draw_indexed(b->nindices, ioff / 4u, 0);
        }
    } else
    rs_draw_indexed(b->nindices, ioff / 4u, 0);
    s_cur->gpu_dirty = 1; s_cur->wserial = ++s_wserial; s_cur->write_gen = s_gen; note_depth_use();
    note_stencil_byte(b->xb.state);
    s_cur->guest_exact = 0;
    if (s_cur_depth && depth_state_can_write(b->xb.state))
        depth_written(s_cur_depth);
    (void)voff;
    s_st.draws++;
    s_st.vdraws++;
    s_st.tris += b->nindices / 3;
    return 1;
}

static int d3d_xdraw_vsh(const Nv2aSurface *s, const Nv2aXVsBatch *b)
{
    if (g_rpz_on > 0) {
        RPZ_BEGIN(rpz_t);
        int r = d3d_submit_vertex_draw(s, b);
        RPZ_END(RPZ_DRAW, rpz_t);
        return r;
    }
    if (!g_bruteforce_perf_counters_enabled)
        return d3d_submit_vertex_draw(s, b);
    uint64_t started = bruteforce_perf_clock();
    int result = d3d_submit_vertex_draw(s, b);
    s_st.vertex_draw_ticks += bruteforce_perf_clock() - started;
    return result;
}

/* RECOMP_GPU_VSH_VERIFY: the last draw_vsh batch's vertices through its
 * shader again, captured with stream output, mapped back to the executor's
 * terms (surface pixels and the title's z). Debug verification only: Vulkan
 * has no stream output here, so the Vulkan back end does not verify (the
 * executor treats 0 as "no readback"). */
static int d3d_vsh_readback(Nv2aXVsOut *out, uint32_t n)
{
    (void)out;
    (void)n;
    return 0;
}

/* ---- visibility tests -------------------------------------------------------- */

#define MAX_QUERIES 64
#define MAX_REPORTS 1024
static VkrQuery *s_q_pool[MAX_QUERIES];
static int s_q_free;                    /* pool entries not in use */
static VkrQuery *s_q_pending[MAX_QUERIES];
static double s_q_pending_divisor[MAX_QUERIES];
static int s_q_npending;
static VkrQuery *s_q_active;
static double s_q_active_divisor;
static uint64_t s_q_total;
static VkrQuery *s_event_pool[MAX_REPORTS];
static int s_event_free;

