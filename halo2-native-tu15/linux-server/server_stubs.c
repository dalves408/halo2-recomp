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
void halo2_cutscene_view(float amount) { (void)amount; }

/* overlay.c */
int halo2_overlay_active(void) { return 0; }
void halo2_overlay_notice(const char *text, int ms) { (void)ms; if (text) fprintf(stderr, "[NOTICE] %s\n", text); }

/* the D3D11 back end */
void halo2_gpu_set_blur_near(float units) { (void)units; }
void halo2_gpu_set_blur_zoomed(int zoomed) { (void)zoomed; }

/* h2_mouse.c */
void h2_mouse_live_menu(int live) { (void)live; }
void sub_0018A300_enter(void) {}
