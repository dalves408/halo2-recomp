/* server_stubs.c - what the Linux dedicated server keeps of the player-facing files (settings.c, overlay.c,
 * h2_mouse.c, the D3D11 back end): the names the game's hooks and our own files call, with a server's answers --
 * no overlay, no mouse, the default view. */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "h2_layout.h"

/* settings.c */
int g_h2_in_live;
float g_h2_wide_fov = 1.0f;
float g_h2_ws_aspect_mul = 4.0f / 3.0f;

/* the install folder: the program's folder (GetModuleFileNameA answers from H2_DIR when it is set, compat/win_shim.c) */
void halo2_install_root(char *buf, size_t n)
{
    char *sl;
    if (!buf || !n) return;
    buf[0] = 0;
    if (!GetModuleFileNameA(NULL, buf, (DWORD)n)) return;
    if ((sl = strrchr(buf, '\\')) != NULL) *sl = 0;
}
__attribute__((weak)) void halo2_cutscene_view(float amount) { (void)amount; }   /* the Android app has its own */

/* overlay.c */
__attribute__((weak)) int halo2_overlay_active(void) { return 0; }   /* the app: app_menu.c */
void halo2_overlay_notice(const char *text, int ms) { (void)ms; if (text) fprintf(stderr, "[NOTICE] %s\n", text); }

/* the D3D11 back end */
#ifndef H2_VULKAN
void halo2_gpu_set_blur_near(float units) { (void)units; }
#endif
/* the Vulkan renderer has no zoomed-blur switch yet (Windows #28 fix): weak so a later port wins */
__attribute__((weak)) void halo2_gpu_set_blur_zoomed(int zoomed) { (void)zoomed; }

/* h2_mouse.c; the Linux game's linux_mouse.c has its own */
__attribute__((weak)) void h2_mouse_live_menu(int live) { (void)live; }
/* h2_keys.c (the games' keyboard): the control hook in the generated code, and the keyboard prompts' keys */
__attribute__((weak)) void h2_keys_controls(uint32_t ctl, uint32_t pc) { (void)ctl; (void)pc; }
__attribute__((weak)) void h2_keys_actions(uint32_t actions, uint32_t mask) { (void)actions; (void)mask; }
__attribute__((weak)) const char *h2_keys_prompt_key(int which) { (void)which; return NULL; }
__attribute__((weak)) long h2_keys_prompt_gen(void) { return 0; }
__attribute__((weak)) void h2_mouse_screen_opened(uint32_t id) { (void)id; }   /* h2_diag.c: the START menu (#36) */
#ifdef H2_APP
/* The app: h2_mouse.c's play mark without the mouse. The entry hook of sub_0018A300 (the look-stick turn) runs every
 * frame a player controls a unit; called from the control update (return address 0x189BF3) it counts one update.
 * The renderer (hud_in_play) moves the HUD to the screen's edges only while these keep coming, so menus, intros,
 * cutscenes and the pause menu stay centred. */
#include "gen/recomp_types.h"
#include <math.h>
static volatile LONG s_play_updates, s_play_tick, s_play_flip;
/* the renderer's presented-frame count (vk_backend.c); 0 where there is none (the server) */
__attribute__((weak)) uint32_t halo2_gpu_flip_count(void) { return 0; }
/* the Android touch controls' look finger (android/app_touch.c): degrees to turn; none in other builds */
__attribute__((weak)) int app_touch_take_look(float *dx, float *dy) { *dx = *dy = 0; return 0; }
/* gyro aiming (src/h2_gyro.c, issue #56) */
__attribute__((weak)) int h2_gyro_take(int use, int zoomed, float *dx, float *dy) { (void)use; (void)zoomed; *dx = *dy = 0; return 0; }
__attribute__((weak)) int h2_mouse_live_rules(void);
__attribute__((weak)) int halo2_overlay_active(void);
static float stub_getf(uint32_t va) { uint32_t u = MEM32(va); float f; memcpy(&f, &u, 4); return f; }
static void stub_putf(uint32_t va, float f) { uint32_t u; memcpy(&u, &f, 4); MEM32(va) = u; }
/* through a scope the turn is divided by how much narrower the view is, as h2_mouse.c zoom_scale (issue #23) */
static float touch_zoom_scale(void)
{
    static float unzoomed;
    uint32_t look = MEM32(0x4F9B54u);
    float v = stub_getf(0x48BA34u + 0x28u), r;
    if (look < 0x10000u || !(v > 0.02f && v < 3.0f)) return 1.0f;
    if ((int16_t)MEM16(look + 0x14u + 0x2Eu) == -1) { unzoomed = v; return 1.0f; }
    if (!(unzoomed > 0.02f) || v >= unzoomed) return 1.0f;
    r = tanf(v * 0.5f) / tanf(unzoomed * 0.5f);
    return r < 0.02f ? 0.02f : r;
}
void sub_0018A300_enter(void)
{
    float dx, dy, gx, gy, k;
    int touch, gyro, zoomed;
    if (MEM32(g_esp) != 0x00189BF3u)
        return;
    InterlockedExchange(&s_play_tick, (LONG)GetTickCount());
    InterlockedExchange(&s_play_flip, (LONG)halo2_gpu_flip_count());
    InterlockedIncrement(&s_play_updates);
    /* the first local player turned by a touch drag, as PC mouse aim (h2_mouse.c): added to the look-stick turn's
     * yaw and pitch deltas (radians on the stack; Halo's yaw grows to the left, its pitch upwards) */
    if (g_eax != 0)
        return;
    touch = app_touch_take_look(&dx, &dy);
    {   /* and by the tilt of the pad or the handheld; not behind a menu or the pause, nor in Xbox Live */
        uint32_t look = MEM32(0x4F9B54u), gt = MEM32(0x51DF54u);
        int paused = gt >= 0x10000u && gt < 0x84000000u && MEM8(gt + 1) != 0;
        zoomed = look >= 0x10000u && (int16_t)MEM16(look + 0x14u + 0x2Eu) != -1;
        gyro = h2_gyro_take(!paused && !(h2_mouse_live_rules && h2_mouse_live_rules()) &&
                            !(halo2_overlay_active && halo2_overlay_active()), zoomed, &gx, &gy);
    }
    if (!touch && !gyro)
        return;
    if (!touch) dx = dy = 0;
    if (gyro) { dx += gx; dy += gy; }
    k = 3.14159265f / 180.0f * touch_zoom_scale();
    stub_putf(g_esp + 4, stub_getf(g_esp + 4) - dx * k);
    stub_putf(g_esp + 8, stub_getf(g_esp + 8) + dy * k);
}
unsigned halo2_play_updates(void) { return (unsigned)s_play_updates; }
/* Out of play only once the game has gone on without a control update: 300 ms and 3 presented frames. A slow frame
 * or a stall (first load, shader builds, a weak tablet) presents nothing, so it no longer counts as a menu: the
 * touch controls flipped between the play and menu layouts in play, and the HUD jumped (the user's tablet,
 * 2026-12-15). Where frames are not counted (the server) the 300 ms alone decide, as before. */
int halo2_in_play(void)
{
    uint32_t flips;
    if (!s_play_updates) return 0;
    if (GetTickCount() - (DWORD)s_play_tick < 300) return 1;
    flips = halo2_gpu_flip_count();
    return flips && flips - (uint32_t)s_play_flip < 3;
}
#else
void sub_0018A300_enter(void) {}
#endif

#if !defined(H2_APP) || defined(H2_ANDROID)   /* no mouse (h2_aim_assist.c); the Linux game has linux_mouse.c */
int h2_mouse_aiming(void) { return 0; }
#endif

/* h2_buttons.c (button prompts) and h2_draw_distance.c: the server draws no text and keeps the map's own model
 * distances, so the hooks in the generated code and h2_interp.c have nothing to do here (the games build the real files) */
#if !defined(H2_APP)                           /* the Android app builds h2_buttons.c too (issue #53) */
void h2_btn_char(uint32_t ch, uint32_t font) { (void)ch; (void)font; }
void h2_btn_glyph(uint32_t buf, uint32_t hdr) { (void)buf; (void)hdr; }
void h2_glyph_written(void) { }
#endif
#if !defined(H2_APP) || defined(H2_ANDROID)   /* the Android builds don't build h2_draw_distance.c */
void h2_draw_distance_frame(void) {}
#endif

/* h2_audio.c: the sound class volume hook (apply-gen-patches.py 56) adds g_h2_class_db[class]; 0 dB here (weak: the game's h2_audio.c wins) */
__attribute__((weak)) uint8_t g_h2_snd_cls;
__attribute__((weak)) float g_h2_class_db[64];
