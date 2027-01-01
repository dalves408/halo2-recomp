/*
 * Where finished frames go in the Vulkan build (vk_output.h).
 *
 *  - In the Android app: a swapchain on the app's window (vkr_output_set_window), the frame scaled to
 *    fit with black bars, FIFO (vsync).
 *  - Headless (no window): every Nth frame saved as a PNG, read back without stalling the GPU.
 *      H2_FRAME_DIR=<dir>     where frames go (none: frames are dropped)
 *      H2_FRAME_EVERY=<n>     every nth frame (default 30, about one a second)
 *
 * Everything here runs on the render thread except vkr_output_set_window (the app's thread).
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/stat.h>
#include <time.h>
#ifdef __ANDROID__
#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <android/native_window.h>
#include <dlfcn.h>
#endif
#include "vk_core.h"
#include "vk_cmdq.h"
#include "vk_output.h"
#include "vk_overlay.h"

#define OUT_LOG(...) fprintf(stderr, "[VK-OUT] " __VA_ARGS__)

#ifndef __ANDROID__
/* the Linux desktop game (linux-game/app_linux.c): SDL_Vulkan_CreateSurface and the window's size in pixels.
 * Weak, so the server (no window) links without them. */
__attribute__((weak)) int vkr_desktop_create_surface(void *instance, void *win, void *surface_out)
{
    (void)instance; (void)win; (void)surface_out;
    return 0;
}
__attribute__((weak)) void vkr_desktop_window_size(void *win, int *w, int *h) { (void)win; *w = *h = 0; }
#endif

static uint64_t s_frames;

/* ======================================================================== */
/* the window                                                               */
/* ======================================================================== */
/* Android's window queue has 64 places at most. It was 8: a phone whose driver makes more images than asked for
 * (a Helio G100 at 120 Hz: 11, #62) crashed when it handed out the ninth, whose handle was never read. */
#define MAX_SC 64
static pthread_mutex_t s_win_lock = PTHREAD_MUTEX_INITIALIZER;
static void *s_win_new;             /* set by the app */
static int s_win_changed;
static void *s_win;                 /* the one the surface is on */
static VkSurfaceKHR s_surface;
static VkSwapchainKHR s_sc;
static VkFormat s_sc_format;
static VkExtent2D s_sc_extent;
static VkImage s_sc_img[MAX_SC];
static uint32_t s_sc_n;
static VkSemaphore s_acquired[MAX_SC], s_rendered[MAX_SC];
static uint32_t s_sem_i;
static int s_sc_broken;
/* The player's resolution changed in the menu (app_menu.c): the window's picture follows it, or a sharper picture was
 * squeezed through the old window until the next start. The automatic resolution's own steps leave it alone. */
static volatile float s_sc_scale;
void vkr_output_set_scale(float scale)
{
    if (scale == s_sc_scale) return;
    s_sc_scale = scale;
    s_sc_broken = 1;
}

void vkr_output_set_window(void *native_window)
{
    pthread_mutex_lock(&s_win_lock);
    s_win_new = native_window;
    s_win_changed = 1;
    pthread_mutex_unlock(&s_win_lock);
}

static void destroy_swapchain(void)
{
    uint32_t i;
    if (!s_sc) return;
    vkr_wait_idle();
    for (i = 0; i < MAX_SC; i++) {
        if (s_acquired[i]) vkDestroySemaphore(vkr.dev, s_acquired[i], NULL);
        if (s_rendered[i]) vkDestroySemaphore(vkr.dev, s_rendered[i], NULL);
        s_acquired[i] = s_rendered[i] = VK_NULL_HANDLE;
    }
    vkDestroySwapchainKHR(vkr.dev, s_sc, NULL);
    s_sc = VK_NULL_HANDLE;
    s_sc_n = 0;
}

static void destroy_surface(void)
{
    destroy_swapchain();
    if (s_surface) vkDestroySurfaceKHR(vkr.inst, s_surface, NULL);
    s_surface = VK_NULL_HANDLE;
    s_win = NULL;
}

static int create_surface(void *win)
{
#ifdef __ANDROID__
    VkAndroidSurfaceCreateInfoKHR ci = { VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR };
    ci.window = (ANativeWindow *)win;
    if (vkCreateAndroidSurfaceKHR(vkr.inst, &ci, NULL, &s_surface) != VK_SUCCESS) {
        OUT_LOG("cannot create the window surface\n");
        s_surface = VK_NULL_HANDLE;
        return 0;
    }
    s_win = win;
    {   /* VKR_FRAME_RATE (default 120, 0 = leave it to the system): the refresh rate asked of the display. At 60 Hz a
         * frame just past the game's 33.3 ms waits to 50 ms; a faster panel shows it at the next 8.3 ms step. The
         * Moto G sat at 60 Hz of its 60-120 (2026-12-11). */
        const char *e = getenv("VKR_FRAME_RATE");
        float hz = e ? (float)atof(e) : 120.0f;
        if (hz > 0.0f) {
            /* looked up: it lives in libnativewindow, which the build does not link */
            typedef int32_t (*SetRate)(ANativeWindow *, float, int8_t);
            void *lib = dlopen("libnativewindow.so", RTLD_NOW);
            SetRate set = lib ? (SetRate)dlsym(lib, "ANativeWindow_setFrameRate") : NULL;
            if (!set && (lib = dlopen("libandroid.so", RTLD_NOW)) != NULL)
                set = (SetRate)dlsym(lib, "ANativeWindow_setFrameRate");
            int r = set ? set((ANativeWindow *)win, hz, 0 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT */) : -1;
            OUT_LOG("asked the display for %.0f Hz (%d)\n", hz, r);
        }
    }
    return 1;
#else
    /* the Linux desktop game: SDL makes the X11 or Wayland surface (app_linux.c) */
    if (!vkr_desktop_create_surface((void *)vkr.inst, win, (void *)&s_surface) || !s_surface) {
        OUT_LOG("cannot create the window surface\n");
        s_surface = VK_NULL_HANDLE;
        return 0;
    }
    s_win = win;
    return 1;
#endif
}

/* VSync (the Linux game's setting; Android always waits): off shows a frame as soon as it is done, by the mailbox
 * mode (no tearing), else the immediate one. A driver with neither keeps waiting. */
static volatile int s_vsync = 1, s_vsync_changed;
void vkr_set_vsync(int on)
{
    on = on != 0;
    if (on != s_vsync) { s_vsync = on; s_vsync_changed = 1; }
}

static VkPresentModeKHR present_mode(void)
{
    VkPresentModeKHR m[16];
    uint32_t i, n = 16;
    int mailbox = 0, immediate = 0;
    if (s_vsync) return VK_PRESENT_MODE_FIFO_KHR;
    vkGetPhysicalDeviceSurfacePresentModesKHR(vkr.phys, s_surface, &n, m);
    for (i = 0; i < n; i++) {
        if (m[i] == VK_PRESENT_MODE_MAILBOX_KHR) mailbox = 1;
        if (m[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) immediate = 1;
    }
    return mailbox ? VK_PRESENT_MODE_MAILBOX_KHR : immediate ? VK_PRESENT_MODE_IMMEDIATE_KHR
                                                             : VK_PRESENT_MODE_FIFO_KHR;
}

static int create_swapchain(void)
{
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR fmts[32];
    uint32_t nf = 32, i, n;
    VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    VkBool32 ok = VK_FALSE;
    VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };

    vkGetPhysicalDeviceSurfaceSupportKHR(vkr.phys, vkr.qfam, s_surface, &ok);
    if (!ok) { OUT_LOG("the graphics queue cannot present to this window\n"); return 0; }
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vkr.phys, s_surface, &caps);
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        OUT_LOG("the window's images cannot be copied into\n");
        return 0;
    }
    vkGetPhysicalDeviceSurfaceFormatsKHR(vkr.phys, s_surface, &nf, fmts);
    s_sc_format = nf ? fmts[0].format : VK_FORMAT_R8G8B8A8_UNORM;
    for (i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM || fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) {
            s_sc_format = fmts[i].format;
            ci.imageColorSpace = fmts[i].colorSpace;
            break;
        }
    if (i == nf && nf) ci.imageColorSpace = fmts[0].colorSpace;
    s_sc_extent = caps.currentExtent;
    if (s_sc_extent.width == 0xFFFFFFFFu) {
#ifdef __ANDROID__
        s_sc_extent.width = (uint32_t)ANativeWindow_getWidth((ANativeWindow *)s_win);
        s_sc_extent.height = (uint32_t)ANativeWindow_getHeight((ANativeWindow *)s_win);
#else
        int dw = 0, dh = 0;
        vkr_desktop_window_size(s_win, &dw, &dh);   /* Wayland leaves the size to the app */
        s_sc_extent.width = dw > 0 ? (uint32_t)dw : 1280;
        s_sc_extent.height = dh > 0 ? (uint32_t)dh : 720;
        if (s_sc_extent.width < caps.minImageExtent.width) s_sc_extent.width = caps.minImageExtent.width;
        if (s_sc_extent.height < caps.minImageExtent.height) s_sc_extent.height = caps.minImageExtent.height;
        if (caps.maxImageExtent.width && s_sc_extent.width > caps.maxImageExtent.width) s_sc_extent.width = caps.maxImageExtent.width;
        if (caps.maxImageExtent.height && s_sc_extent.height > caps.maxImageExtent.height) s_sc_extent.height = caps.maxImageExtent.height;
#endif
    }
    if (!s_sc_extent.width || !s_sc_extent.height) return 0;   /* minimised */
#ifdef __ANDROID__
    {   /* VKR_SC_HEIGHT (default 480 x RECOMP_GPU_SCALE; 0 = the window's own size): the swapchain at the game's
         * height, the window's shape. The display hardware scales it to the window, so the frame is copied as it
         * is instead of drawn up to the screen size first (that pass was 13-24% of the GPU's frame on the
         * Adreno 619 and Mali-G57, 2026-12-11). The scale is read with its fraction: cut to whole numbers, a
         * 1080p screen's 2.25x was shown through a 960-line window (until 2026-12-26). */
        const char *e = getenv("VKR_SC_HEIGHT"), *sc = getenv("RECOMP_GPU_SCALE");
        long want = e ? strtol(e, NULL, 10) : 0;
        double k = s_sc_scale > 0.0f ? s_sc_scale : sc ? atof(sc) : 1.0;
        if (!e) want = (long)(480.0 * (k > 1.0 ? k : 1.0) + 0.5);
        if (want > 0 && (uint32_t)want < s_sc_extent.height) {
            uint32_t w = (uint32_t)(((uint64_t)s_sc_extent.width * (uint64_t)want + s_sc_extent.height / 2) /
                                    s_sc_extent.height);
            uint32_t h = (uint32_t)want;
            if (w < caps.minImageExtent.width) w = caps.minImageExtent.width;
            if (h < caps.minImageExtent.height) h = caps.minImageExtent.height;
            if (w && h) { s_sc_extent.width = w; s_sc_extent.height = h; }
        }
    }
#endif
    ci.surface = s_surface;
    ci.minImageCount = caps.minImageCount + 1 < 3 ? 3 : caps.minImageCount + 1;
    if (caps.maxImageCount && ci.minImageCount > caps.maxImageCount) ci.minImageCount = caps.maxImageCount;
    ci.imageFormat = s_sc_format;
    ci.imageExtent = s_sc_extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    /* identity: the compositor rotates if the panel's natural orientation differs */
    ci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                          ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    ci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                            ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    ci.presentMode = present_mode();
    ci.clipped = VK_TRUE;
    if (vkCreateSwapchainKHR(vkr.dev, &ci, NULL, &s_sc) != VK_SUCCESS) {
        OUT_LOG("cannot create the swapchain\n");
        s_sc = VK_NULL_HANDLE;
        return 0;
    }
    n = MAX_SC;
    if (vkGetSwapchainImagesKHR(vkr.dev, s_sc, &n, s_sc_img) != VK_SUCCESS || !n) {
        OUT_LOG("cannot read the swapchain's images (%u)\n", n);
        vkDestroySwapchainKHR(vkr.dev, s_sc, NULL);
        s_sc = VK_NULL_HANDLE;
        return 0;
    }
    s_sc_n = n;
    for (i = 0; i < MAX_SC; i++) {
        vkCreateSemaphore(vkr.dev, &sci, NULL, &s_acquired[i]);
        vkCreateSemaphore(vkr.dev, &sci, NULL, &s_rendered[i]);
    }
    OUT_LOG("window %ux%u, %u images (asked %u, screen %u-%u), format %d, VSync %s\n", s_sc_extent.width, s_sc_extent.height,
            s_sc_n, ci.minImageCount, caps.minImageCount, caps.maxImageCount, (int)s_sc_format, ci.presentMode == VK_PRESENT_MODE_FIFO_KHR ? (s_vsync ? "on" : "on (no other mode here)")
                              : ci.presentMode == VK_PRESENT_MODE_MAILBOX_KHR ? "off (mailbox)" : "off (immediate)");
    return 1;
}

/* the window as the app last set it; 1 when there is a swapchain to present to */
static int window_ready(void)
{
    void *w;
    int changed;
    if (!vkr.has_window) return 0;
    pthread_mutex_lock(&s_win_lock);
    w = s_win_new;
    changed = s_win_changed;
    s_win_changed = 0;
    pthread_mutex_unlock(&s_win_lock);
    if (changed && w != s_win) destroy_surface();
    if (!w) return 0;
    if (!s_surface && !create_surface(w)) return 0;
    if (s_vsync_changed) { s_vsync_changed = 0; s_sc_broken = 1; }
    if (s_sc_broken) { destroy_swapchain(); s_sc_broken = 0; }
    if (!s_sc && !create_swapchain()) return 0;
    return 1;
}

/* the app's pictures over the frame (vk_overlay.h) */
__attribute__((weak)) int vkr_desktop_overlay(uint32_t sw, uint32_t sh, VkrOverlay *o, int max)
{
    (void)sw; (void)sh; (void)o; (void)max;
    return 0;
}
static VkrImage *s_ov_img[VKR_OVERLAY_MAX];

static void overlay_draw(VkCommandBuffer c, VkImage dst)
{
    VkrOverlay ov[VKR_OVERLAY_MAX];
    int n, k, r;
    memset(ov, 0, sizeof ov);
    n = vkr_desktop_overlay(s_sc_extent.width, s_sc_extent.height, ov, VKR_OVERLAY_MAX);
    for (k = 0; k < VKR_OVERLAY_MAX; k++) {
        VkrOverlay *o = &ov[k];
        VkrImage *im = s_ov_img[k];
        if (k >= n || !o->px || !o->w || !o->h) {
            if (im) { vkr_image_release(im); s_ov_img[k] = NULL; }
            continue;
        }
        if (im && (im->w != o->w || im->h != o->h)) { vkr_image_release(im); im = s_ov_img[k] = NULL; }
        if (!im) {
            im = s_ov_img[k] = vkr_image_create(o->w, o->h, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, VKR_IMG_SAMPLED, 1);
            if (!im) continue;
            o->dirty = 1;
        }
        if (o->dirty) {
            vkr_image_upload(im, 0, 0, 0, 0, o->w, o->h, o->px, o->pitch);
            c = vkr_cmd();
        }
        {
            VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
            mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0,
                                 NULL, 0, NULL);
        }
        for (r = 0; r < (o->nrect ? o->nrect : 1); r++) {
            int32_t x0 = o->nrect ? o->rect[r][0] : 0, y0 = o->nrect ? o->rect[r][1] : 0;
            int32_t x1 = o->nrect ? o->rect[r][2] : (int32_t)o->w, y1 = o->nrect ? o->rect[r][3] : (int32_t)o->h;
            int32_t dx = o->x + x0, dy = o->y + y0;
            VkImageBlit b;
            /* inside the picture and the window */
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > (int32_t)o->w) x1 = (int32_t)o->w;
            if (y1 > (int32_t)o->h) y1 = (int32_t)o->h;
            if (dx < 0) { x0 -= dx; dx = 0; }
            if (dy < 0) { y0 -= dy; dy = 0; }
            if (dx + (x1 - x0) > (int32_t)s_sc_extent.width) x1 = x0 + (int32_t)s_sc_extent.width - dx;
            if (dy + (y1 - y0) > (int32_t)s_sc_extent.height) y1 = y0 + (int32_t)s_sc_extent.height - dy;
            if (x1 <= x0 || y1 <= y0) continue;
            memset(&b, 0, sizeof b);
            b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
            b.srcOffsets[0].x = x0; b.srcOffsets[0].y = y0;
            b.srcOffsets[1].x = x1; b.srcOffsets[1].y = y1; b.srcOffsets[1].z = 1;
            b.dstOffsets[0].x = dx; b.dstOffsets[0].y = dy;
            b.dstOffsets[1].x = dx + (x1 - x0); b.dstOffsets[1].y = dy + (y1 - y0); b.dstOffsets[1].z = 1;
            vkCmdBlitImage(c, im->img, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                           VK_FILTER_NEAREST);
        }
        im->busy = vkr_serial();
    }
}

/* The picture in the bars (src/h2_borders.c, issue #94); weak: the server has none. */
extern const uint8_t *h2_borders_pixels(uint32_t w, uint32_t h, int px, int py, int pw, int ph, uint32_t *version)
    __attribute__((weak));
static VkrImage *s_border;
static VkCommandBuffer border_draw(VkCommandBuffer c, VkImage dst, int32_t px, int32_t py, int32_t pw, int32_t ph)
{
    static uint32_t had;
    uint32_t version = 0, w = s_sc_extent.width, h = s_sc_extent.height;
    const uint8_t *p = h2_borders_pixels ? h2_borders_pixels(w, h, px, py, pw, ph, &version) : NULL;
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    VkImageBlit b[4];
    /* left, right, above, below the picture */
    const int32_t r[4][4] = { { 0, 0, px, (int32_t)h }, { px + pw, 0, (int32_t)w, (int32_t)h },
                              { px, 0, px + pw, py }, { px, py + ph, px + pw, (int32_t)h } };
    uint32_t n = 0;
    int i;
    if (s_border && (!p || s_border->w != w || s_border->h != h)) { vkr_image_release(s_border); s_border = NULL; }
    if (!p) return c;
    if (!s_border) {
        s_border = vkr_image_create(w, h, 1, 1, VK_FORMAT_R8G8B8A8_UNORM, VKR_IMG_SAMPLED, 1);
        if (!s_border) return c;
        had = version - 1;
    }
    if (had != version) {
        vkr_image_upload(s_border, 0, 0, 0, 0, w, h, p, w * 4);
        c = vkr_cmd();
        had = version;
    }
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    memset(b, 0, sizeof b);
    for (i = 0; i < 4; i++) {
        if (r[i][2] <= r[i][0] || r[i][3] <= r[i][1]) continue;
        b[n].srcSubresource.aspectMask = b[n].dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b[n].srcSubresource.layerCount = b[n].dstSubresource.layerCount = 1;
        b[n].srcOffsets[0].x = b[n].dstOffsets[0].x = r[i][0]; b[n].srcOffsets[0].y = b[n].dstOffsets[0].y = r[i][1];
        b[n].srcOffsets[1].x = b[n].dstOffsets[1].x = r[i][2]; b[n].srcOffsets[1].y = b[n].dstOffsets[1].y = r[i][3];
        b[n].srcOffsets[1].z = b[n].dstOffsets[1].z = 1;
        n++;
    }
    if (n) vkCmdBlitImage(c, s_border->img, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, b,
                          VK_FILTER_NEAREST);
    s_border->busy = vkr_serial();
    return c;
}

static void sc_barrier(VkCommandBuffer c, VkImage img, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL,
                         1, &b);
}

/* A cutscene's letterbox bars zoomed out of the window (the PC's gpu_present_set_vzoom, settings.c): the middle
 * 1/z of the frame's height fills the window's. */
static volatile float s_vzoom = 1.0f;
void vkr_output_set_vzoom(float z) { s_vzoom = z >= 1.0f && z <= 2.0f ? z : 1.0f; }
/* Online with consoles (Xbox Live, XLink Kai): a picture wider than 16:9 shows only its middle 16:9, with bars at the
 * sides, so nobody sees more than a widescreen Xbox does (issue #48): the middle 1/z of the frame's width. */
static volatile float s_hcrop = 1.0f;
void vkr_output_set_hcrop(float z) { s_hcrop = z >= 1.0f && z <= 2.0f ? z : 1.0f; }

#if defined(__ANDROID__) && defined(VK_GOOGLE_display_timing)
/* Even frame times. The game makes a frame every 16.7 or 33.3 ms, but each was shown at the first refresh after its
 * GPU work ended: on a 120 Hz screen one in four came a refresh early or late (Galaxy S23+, 2026-12-22), which looks
 * like stutter at a steady rate. So each frame names the refresh it is meant for: the last one's plus the game's
 * step, moved by a refresh only when the frame would miss it, or has long been waiting for it.
 * The refreshes come from the times earlier frames really were shown (vkGetPastPresentationTimingGOOGLE): the rate a
 * screen reports is its nominal one (Retroid Pocket 6, 2026-12-26: 16.67 and 8.33 ms reported, 16.73 and 8.37 real),
 * and frames counted by that slid past the refreshes, a frame shown twice every few seconds and up to a refresh of
 * delay. They are also handed to the game's vblank clock (kernel_bridge.c, "locked to the screen's refresh"), so the
 * game makes exactly one frame a refresh at 60 Hz, one in two at 120.
 * VKR_PACE=0 turns it off. Returns 0 when the frame is to be shown as soon as it can be. */
static int s_pace_on;           /* the driver tells when frames were shown */
static int s_pace_skip;         /* this many frames are not shown, to take a refresh of delay back at 60 Hz */
void xbox_DisplayVsyncNote(uint64_t now_ns) __attribute__((weak));
void xbox_DisplayFlipNote(uint64_t now_ns) __attribute__((weak));
static struct { double at, period; uint64_t newest; unsigned seen; } s_grid;    /* the screen's refreshes, ns */
static void grid_shown(uint64_t t, double nominal)
{
    double n, e;
    if (s_grid.period <= 0.0 || s_grid.period > nominal * 1.02 || s_grid.period < nominal * 0.98) {
        s_grid.period = nominal; s_grid.seen = 0;       /* the first, or another refresh rate */
    }
    if (t <= s_grid.newest && s_grid.seen) return;
    if (!s_grid.seen || t > s_grid.newest + 500000000ull) { /* the first, or after a pause: the rate is kept */
        s_grid.at = (double)t; s_grid.newest = t; s_grid.seen++;
        return;
    }
    n = floor(((double)t - s_grid.at) / s_grid.period + 0.5);
    if (n < 1.0) n = 1.0;
    e = (double)t - (s_grid.at + n * s_grid.period);
    if (fabs(e) > s_grid.period * 0.35) {               /* not where any refresh should be */
        s_grid.at = (double)t; s_grid.newest = t; s_grid.seen = 1;
        return;
    }
    s_grid.seen++;
    s_grid.period += e / n * (s_grid.seen < 60 ? 0.08 : 0.01);
    s_grid.at += n * s_grid.period + e * 0.2;
    s_grid.newest = t;
}
/* the refreshes up to now to the game's vblank clock, as a 60 Hz screen's: every second one of a 120 Hz screen */
static void grid_to_vblank(uint64_t now, uint64_t flip)
{
    static double noted;
    double m = floor(16683333.0 / s_grid.period + 0.5), p, last;
    int i;
    if (!xbox_DisplayVsyncNote || !xbox_DisplayFlipNote) return;
    if (m < 1.0) m = 1.0;
    p = m * s_grid.period;
    if (s_grid.seen < 120) { noted = 0; return; }
    if (noted <= 0.0 || (double)now - noted > 20.0 * p || (double)now < noted) noted = s_grid.at - p;
    else {      /* stay on the grid as it is corrected */
        double off = s_grid.at - noted, r = off - floor(off / s_grid.period + 0.5) * s_grid.period;
        noted += r;
    }
    for (i = 0; i < 20 && (last = noted + p) <= (double)now; i++) {
        noted = last;
        xbox_DisplayVsyncNote((uint64_t)noted);
    }
    xbox_DisplayFlipNote(flip);
}
static uint64_t pace(void)
{
    static int on = -1;
    static unsigned early, calm = 600, skipped, dropped;
    static uint32_t shown_id;
    static PFN_vkGetRefreshCycleDurationGOOGLE get;
    static PFN_vkGetPastPresentationTimingGOOGLE past;
    static uint64_t refresh;
    static double last;
    static unsigned frames;
    extern int g_halo2_single_vblank;
    struct timespec ts;
    uint64_t now, need;
    double want, first, p;
    unsigned k;
    if (on < 0) {
        const char *e = getenv("VKR_PACE");
        get = (PFN_vkGetRefreshCycleDurationGOOGLE)vkGetDeviceProcAddr(vkr.dev, "vkGetRefreshCycleDurationGOOGLE");
        past = (PFN_vkGetPastPresentationTimingGOOGLE)vkGetDeviceProcAddr(vkr.dev, "vkGetPastPresentationTimingGOOGLE");
        on = !(e && e[0] == '0') && get && past && vkr_has_ext(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
        OUT_LOG("even frame times %s\n", on ? "on" : "off");
        s_pace_on = on;
    }
    if (!on) return 0;
    if (!(frames++ % 60)) {     /* the refresh rate can change in play */
        VkRefreshCycleDurationGOOGLE d = { 0 };
        if (get(vkr.dev, s_sc, &d) == VK_SUCCESS && d.refreshDuration > 2000000u && d.refreshDuration < 40000000u) {
            if (!refresh || (d.refreshDuration > refresh ? d.refreshDuration - refresh : refresh - d.refreshDuration) > 200000u)
                OUT_LOG("screen refresh %.2f ms\n", d.refreshDuration / 1e6);
            refresh = d.refreshDuration;
        }
        if (frames % 3600 == 1 && s_grid.seen > 120) OUT_LOG("screen refresh really %.3f ms\n", s_grid.period / 1e6);
    }
    if (!refresh) return 0;
    {   /* when the last frames were shown */
        VkPastPresentationTimingGOOGLE t[16];
        uint32_t n = 16, i;
        VkResult r = past(vkr.dev, s_sc, &n, t);
        if (r == VK_SUCCESS || r == VK_INCOMPLETE)
            for (i = 0; i < n; i++)
                if (t[i].actualPresentTime) {
                    grid_shown(t[i].actualPresentTime, (double)refresh);
                    if (t[i].presentID > shown_id) {
                        if (shown_id && t[i].presentID - shown_id > 1 && t[i].presentID - shown_id < 8) dropped++;
                        shown_id = t[i].presentID;
                    }
                }
    }
    clock_gettime(CLOCK_MONOTONIC, &ts);
    now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    if (!s_grid.seen) return 0;
    if (s_grid.newest + 2000000000ull < now) { last = 0; return 0; }        /* no times: after a pause, or none here */
    p = s_grid.period;
    k = (unsigned)((g_halo2_single_vblank ? 16683333.0 : 33366667.0) / p + 0.5);
    if (k < 1) k = 1;
    {   /* a refresh the game's step is no multiple of (90, 144 Hz): held to two each, 60 frames a second became 45 */
        double step = g_halo2_single_vblank ? 16683333.0 : 33366667.0;
        if (fabs(k * p - step) > step * 0.1) { last = 0; return 0; }
    }
    {   /* The GPU has this long before its refresh, at least: the longest frame of late, and the compositor's own time,
         * for it takes a frame only when it is done 4 ms (120 Hz) or 7 ms (60 Hz) before the refresh. One done later
         * is not shown at all when the next is ready by then, and nothing says so but its missing number: with 3 ms
         * kept, up to 23 of 300 frames went that way in fights (Retroid Pocket 6, 2026-12-26). Each one seen adds a
         * millisecond, which goes again over the next minute. */
        static double peak, extra;
        double g = vkr_gpu_ms();
        if (!(g > 0.0 && g < 40.0)) g = 8.0;
        peak = g > peak ? g : peak - (peak - g) * 0.004;
        if (dropped) {
            extra += dropped;
            if (extra > 8.0) extra = 8.0;
            if (getenv("VKR_PACE_LOG")) OUT_LOG("pace: %u frame(s) not shown, %.1f ms kept more\n", dropped, extra);
            dropped = 0;
        } else if (extra > 0.0) extra -= 1.0 / 3600;
        need = (uint64_t)((peak + (p < 12e6 ? 5.0 : 8.0) + extra) * 1e6);
    }
    grid_to_vblank(now, now + need);
    first = s_grid.at + ceil(((double)(now + need) - s_grid.at) / p) * p;    /* the first refresh it can make */
    if (last > 0.0) last = s_grid.at + floor((last - s_grid.at) / p + 0.5) * p;
    want = last + k * p;
    {   /* VKR_PACE_LOG=1: once in 300 frames */
        static int lg = -1;
        if (lg < 0) lg = getenv("VKR_PACE_LOG") != NULL;
        if (lg && frames % 300 == 0)
            OUT_LOG("pace: step %u refresh %.3f ms seen %u, newest shown %.1f ms ago, want %.1f first %.1f need %.1f\n", k, p / 1e6,
                    s_grid.seen, ((double)now - (double)s_grid.newest) / 1e6, (want - (double)now) / 1e6,
                    (first - (double)now) / 1e6, need / 1e6);
    }
    {   /* VKR_PACE_LOG=1: each frame that missed its refresh, with the time since the frame before it */
        static int lg = -1;
        static uint64_t before;
        if (lg < 0) lg = getenv("VKR_PACE_LOG") != NULL;
        if (lg && last > 0.0 && want < first - p * 0.5)
            OUT_LOG("pace: late by %.1f ms, need %.1f, %.1f ms since the last frame\n", (first - want) / 1e6, need / 1e6,
                    ((double)now - (double)before) / 1e6);
        before = now;
    }
    if (skipped && last > 0.0 && want < first - p * 0.5 && frames - skipped < 1800 && calm < 7200)
        calm *= 2;                      /* late again soon after a frame was left out: the delay was needed */
    if (last <= 0.0 || want < first - p * 0.5 || want > first + 200e6) { want = first; early = 0; }
    /* waiting a refresh or more longer than it needs, for 45 frames in a row: a refresh sooner from here. At a frame a
     * refresh only a frame left out brings it forward, which shows: after 10 calm seconds, and later each time that
     * proves too soon (every 45 frames, 3% of a fight's frames were shown twice, Retroid Pocket 6, 2026-12-26). */
    if (want > first + p * (p < 12e6 ? 1.5 : 0.5)) {
        if (++early > (k > 1 || want > first + p * 1.5 ? 45u : calm)) {
            early = 0;
            if (k > 1) want -= p;
            else { s_pace_skip = 1; skipped = frames; if (getenv("VKR_PACE_LOG")) OUT_LOG("pace: a frame left out\n"); }
        }
    } else early = 0;
    last = want;
    return (uint64_t)(want - p * 0.5);  /* shown at the first refresh not before this */
}
#endif

static int present_window(VkrImage *img, uint32_t w, uint32_t h)
{
#if defined(__ANDROID__) && defined(VK_GOOGLE_display_timing)
    VkPresentTimesInfoGOOGLE pt = { VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE };
    VkPresentTimeGOOGLE when;
#endif
    uint32_t idx, i = s_sem_i;
    VkResult r;
    VkCommandBuffer c;
    VkClearColorValue black;
    VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageBlit b;
    VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    float sx, sy, s;
    int32_t ow, oh, ox, oy;
    static int32_t s_at[4];         /* where the last picture went */
    double t0;

#if defined(__ANDROID__) && defined(VK_GOOGLE_display_timing)
    if (s_pace_skip) { s_pace_skip = 0; return 1; }
#endif
    t0 = vkr_t0();
    r = vkAcquireNextImageKHR(vkr.dev, s_sc, UINT64_MAX, s_acquired[i], VK_NULL_HANDLE, &idx);
    vkr_t1(VKR_T_PRESENT, t0);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR) { s_sc_broken = 1; return 0; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return 0;
    vkr_end_pass();
    c = vkr_cmd();
    sc_barrier(c, s_sc_img[idx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&black, 0, sizeof black);
    black.float32[3] = 1.0f;
    vkCmdClearColorImage(c, s_sc_img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
    sc_barrier(c, s_sc_img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (!img) {                     /* vkr_output_idle: black with the app's pictures on it, and the border it had */
        if (s_at[2]) c = border_draw(c, s_sc_img[idx], s_at[0], s_at[1], s_at[2], s_at[3]);
        goto overlays;
    }
    /* fit, keeping the frame's shape (cropped across: the shape of its middle part) */
    sx = (float)s_sc_extent.width / ((float)w / s_hcrop);
    sy = (float)s_sc_extent.height / (float)h;
    s = sx < sy ? sx : sy;
    ow = (int32_t)((float)w / s_hcrop * s + 0.5f);
    oh = (int32_t)(h * s + 0.5f);
    ox = ((int32_t)s_sc_extent.width - ow) / 2;
    oy = ((int32_t)s_sc_extent.height - oh) / 2;
    {   /* the sizes, whenever they change: the same twice when nothing is scaled */
        static uint32_t lw, lh; static int32_t lo, lq;
        if (w != lw || h != lh || ow != lo || oh != lq) {
            OUT_LOG("picture %ux%u shown at %dx%d in the %ux%u window\n", w, h, ow, oh, s_sc_extent.width, s_sc_extent.height);
            lw = w; lh = h; lo = ow; lq = oh;
        }
    }
    s_at[0] = ox; s_at[1] = oy; s_at[2] = ow; s_at[3] = oh;
    c = border_draw(c, s_sc_img[idx], ox, oy, ow, oh);
    memset(&b, 0, sizeof b);
    b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
    b.srcOffsets[1].x = (int32_t)w; b.srcOffsets[1].y = (int32_t)h; b.srcOffsets[1].z = 1;
    {
        float z = s_vzoom, hz = s_hcrop;
        if (hz > 1.0f) {
            int32_t cut = (int32_t)((float)w * (1.0f - 1.0f / hz) * 0.5f + 0.5f);
            b.srcOffsets[0].x = cut;
            b.srcOffsets[1].x = (int32_t)w - cut;
        }
        if (z > 1.0f) {
            int32_t cut = (int32_t)((float)h * (1.0f - 1.0f / z) * 0.5f + 0.5f);
            b.srcOffsets[0].y = cut;
            b.srcOffsets[1].y = (int32_t)h - cut;
        }
    }
    b.dstOffsets[0].x = ox; b.dstOffsets[0].y = oy;
    b.dstOffsets[1].x = ox + ow; b.dstOffsets[1].y = oy + oh; b.dstOffsets[1].z = 1;
    {
        VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL,
                             0, NULL);
    }
    vkCmdBlitImage(c, img->img, VK_IMAGE_LAYOUT_GENERAL, s_sc_img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                   VK_FILTER_LINEAR);
    img->busy = vkr_serial();
    sc_barrier(c, s_sc_img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
overlays:
    overlay_draw(c, s_sc_img[idx]);
    c = vkr_cmd();
    sc_barrier(c, s_sc_img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    vkr_submit_ex(s_acquired[i], VK_PIPELINE_STAGE_TRANSFER_BIT, s_rendered[i]);
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &s_rendered[i];
    pi.swapchainCount = 1;
    pi.pSwapchains = &s_sc;
    pi.pImageIndices = &idx;
#if defined(__ANDROID__) && defined(VK_GOOGLE_display_timing)
    {   /* numbered, so a frame the compositor left out is known (pace) */
        static uint32_t id;
        if (!++id) id = 1;
        when.presentID = id;
    }
    when.desiredPresentTime = pace();
    if (s_pace_on) {            /* also with no time asked (0): the driver then still tells when it was shown */
        pt.swapchainCount = 1;
        pt.pTimes = &when;
        pi.pNext = &pt;
    }
#endif
    t0 = vkr_t0();
    r = vkQueuePresentKHR(vkr.queue, &pi);
    vkr_t1(VKR_T_PRESENT, t0);
    /* SUBOPTIMAL: on Android an unrotated swapchain on a rotated display; the compositor rotates it, so keep it */
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR) s_sc_broken = 1;
    s_sem_i = (s_sem_i + 1) % MAX_SC;
    return 1;
}

/* ======================================================================== */
/* PNG frames (headless)                                                    */
/* ======================================================================== */
static const char *s_dir;
static unsigned s_every = 30;
static int s_png_init;
typedef struct { VkrReadback rb; uint64_t frame; int pending; int bgra; } PngSlot;
static PngSlot s_png[2];

static uint32_t s_crc[256];
static uint32_t crc(uint32_t c, const uint8_t *p, size_t n)
{
    size_t i;
    if (!s_crc[1]) {
        uint32_t k, b, v;
        for (k = 0; k < 256; k++) { v = k; for (b = 0; b < 8; b++) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1; s_crc[k] = v; }
    }
    for (i = 0; i < n; i++) c = s_crc[(c ^ p[i]) & 255] ^ (c >> 8);
    return c;
}
static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void chunk(FILE *f, const char *type, const uint8_t *data, uint32_t n)
{
    uint8_t h[8];
    uint32_t c;
    be32(h, n);
    memcpy(h + 4, type, 4);
    fwrite(h, 1, 8, f);
    if (n) fwrite(data, 1, n, f);
    c = crc(0xFFFFFFFFu, (const uint8_t *)type, 4);
    c = crc(c, data, n) ^ 0xFFFFFFFFu;
    be32(h, c);
    fwrite(h, 1, 4, f);
}

/* an uncompressed PNG (stored deflate blocks: no zlib needed); bgra: byte order B,G,R,A else R,G,B,A */
static int write_png(const char *path, const uint8_t *px, uint32_t pitch, uint32_t w, uint32_t h, int bgra)
{
    static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    uint8_t ihdr[13];
    size_t raw_n = (size_t)(w * 3 + 1) * h, blocks = (raw_n + 65534) / 65535, z_n = 2 + raw_n + blocks * 5 + 4;
    uint8_t *raw = (uint8_t *)malloc(raw_n), *z = (uint8_t *)malloc(z_n), *o;
    uint32_t a = 1, b = 0, x, y;
    int ri = bgra ? 2 : 0, bi = bgra ? 0 : 2;
    size_t i, left;
    FILE *f;
    if (!raw || !z) { free(raw); free(z); return 0; }
    for (y = 0; y < h; y++) {
        uint8_t *r = raw + (size_t)y * (w * 3 + 1);
        const uint8_t *s = px + (size_t)y * pitch;
        r[0] = 0;
        for (x = 0; x < w; x++) { r[1 + x * 3] = s[x * 4 + ri]; r[2 + x * 3] = s[x * 4 + 1]; r[3 + x * 3] = s[x * 4 + bi]; }
    }
    o = z;
    *o++ = 0x78; *o++ = 0x01;
    for (i = 0, left = raw_n; left; ) {
        uint16_t n = (uint16_t)(left > 65535 ? 65535 : left);
        *o++ = left == n ? 1 : 0;
        *o++ = (uint8_t)n; *o++ = (uint8_t)(n >> 8);
        *o++ = (uint8_t)~n; *o++ = (uint8_t)(~n >> 8);
        memcpy(o, raw + i, n);
        o += n; i += n; left -= n;
    }
    for (i = 0; i < raw_n; i++) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
    be32(o, (b << 16) | a);
    o += 4;
    f = fopen(path, "wb");
    if (f) {
        be32(ihdr, w); be32(ihdr + 4, h);
        ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;
        fwrite(sig, 1, 8, f);
        chunk(f, "IHDR", ihdr, 13);
        chunk(f, "IDAT", z, (uint32_t)(o - z));
        chunk(f, "IEND", NULL, 0);
        fclose(f);
    }
    free(raw);
    free(z);
    return f != NULL;
}

static void png_drain(int wait)
{
    int i;
    for (i = 0; i < 2; i++) {
        PngSlot *p = &s_png[i];
        const uint8_t *px;
        char path[1024];
        if (!p->pending) continue;
        px = vkr_readback_map(&p->rb, !wait);
        if (!px) continue;
        snprintf(path, sizeof path, "%s/frame_%06llu.png", s_dir, (unsigned long long)p->frame);
        write_png(path, px, p->rb.pitch, p->rb.w, p->rb.h, p->bgra);
        p->pending = 0;
    }
}

static void png_frame(VkrImage *img, uint32_t w, uint32_t h)
{
    PngSlot *p;
    int i;
    if (!s_png_init) {
        s_png_init = 1;
        s_dir = getenv("H2_FRAME_DIR");
        if (s_dir && !*s_dir) s_dir = NULL;
        if (getenv("H2_FRAME_EVERY")) s_every = (unsigned)atoi(getenv("H2_FRAME_EVERY"));
        if (!s_every) s_every = 1;
        if (s_dir) {
            mkdir(s_dir, 0755);
            OUT_LOG("saving every %u%s frame to %s\n", s_every, s_every == 1 ? "st" : "th", s_dir);
        }
    }
    if (!s_dir) return;
    png_drain(0);
    if (s_frames % s_every) return;
    for (i = 0; i < 2 && s_png[i].pending; i++) {}
    if (i == 2) return;                             /* both still reading: skip this one */
    p = &s_png[i];
    if (vkr_format_bytes(img->format) != 4) return;
    if (!p->rb.buf || p->rb.size < (VkDeviceSize)w * h * 4) {
        vkr_readback_free(&p->rb);
        if (!vkr_readback_alloc(&p->rb, (VkDeviceSize)w * h * 4)) return;
    }
    vkr_readback_image(&p->rb, img, 0, 0, 0, 0, w, h);
    p->frame = s_frames;
    p->bgra = img->format == VK_FORMAT_B8G8R8A8_UNORM || img->format == VK_FORMAT_B8G8R8A8_SRGB;
    p->pending = 1;
}

/* the player's screenshot (vkr_output_shot): one at a time, read back without waiting for the GPU */
typedef void (*ShotDone)(uint8_t *px, uint32_t w, uint32_t h, int bgra);
static ShotDone s_shot_want, s_shot_to;
static PngSlot s_shot;

void vkr_output_shot(ShotDone done) { __atomic_store_n(&s_shot_want, done, __ATOMIC_RELEASE); }

static void shot_frame(VkrImage *img, uint32_t w, uint32_t h)
{
    if (s_shot.pending) {
        const uint8_t *px = vkr_readback_map(&s_shot.rb, 1);
        uint32_t rw = s_shot.rb.w, rh = s_shot.rb.h, y;
        uint8_t *copy;
        if (!px) return;
        copy = (uint8_t *)malloc((size_t)rw * rh * 4);
        for (y = 0; copy && y < rh; y++)
            memcpy(copy + (size_t)y * rw * 4, px + (size_t)y * s_shot.rb.pitch, (size_t)rw * 4);
        s_shot.pending = 0;
        vkr_readback_free(&s_shot.rb);
        if (copy) s_shot_to(copy, rw, rh, s_shot.bgra);
        return;
    }
    if (!__atomic_load_n(&s_shot_want, __ATOMIC_ACQUIRE)) return;
    s_shot_to = __atomic_exchange_n(&s_shot_want, NULL, __ATOMIC_ACQ_REL);
    if (!s_shot_to || vkr_format_bytes(img->format) != 4) return;
    if (!vkr_readback_alloc(&s_shot.rb, (VkDeviceSize)w * h * 4)) return;
    vkr_readback_image(&s_shot.rb, img, 0, 0, 0, 0, w, h);
    s_shot.bgra = img->format == VK_FORMAT_B8G8R8A8_UNORM || img->format == VK_FORMAT_B8G8R8A8_SRGB;
    s_shot.pending = 1;
}

/* ======================================================================== */
/* vk_output.h                                                              */
/* ======================================================================== */
/* The size the picture has in the window: all of it, or the largest of the picture's shape (gpu_present.c
 * picture_size). The whole window was given for any shape, so 16:9 chosen on a 16:10 screen, and 4:3 above 1x, came
 * out stretched over it (2026-12-30). A shape within 1% of the window's fills it. */
float gpu_scale_picture_aspect(void);           /* render_scale.c */
int vkr_output_size(uint32_t *width, uint32_t *height)
{
    if (s_sc && s_sc_extent.width) {
        float shape = gpu_scale_picture_aspect(), win = (float)s_sc_extent.width / (float)s_sc_extent.height;
        *width = s_sc_extent.width;
        *height = s_sc_extent.height;
        if (win > shape * 1.01f) *width = (uint32_t)((float)*height * shape + 0.5f);
        else if (win < shape * 0.99f) *height = (uint32_t)((float)*width / shape + 0.5f);
        return 1;
    }
    return 0;
}

int vkr_output_ready(void) { return 1; }

static uint64_t s_last_frame_ms;

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

#if defined(__linux__) && !defined(__ANDROID__)
/* The Linux game (the toolkit's GPU-command thread, after each pass): while the game is held (the first-start shader
 * build, android/app_menu.c app_menu_hold) or its menu is open, and the game has sent no frame for 100 ms, the window
 * gets black with the app's pictures (the "PREPARING SHADERS" panel) about 20 times a second: a held game presents
 * nothing, and the panel would freeze (2026-12-15). */
int halo2_overlay_active(void);
void xbox_render_idle_tick(void)
{
    static uint64_t last;
    uint64_t now;
    if (!halo2_overlay_active() || !window_ready()) return;
    now = now_ms();
    if (now - s_last_frame_ms < 100 || now - last < 50) return;
    last = now;
    present_window(NULL, 0, 0);
    if (vkr_recorded()) vkr_submit();
}
#endif

#ifdef H2_BUGCAPTURE
/* ======================================================================== */
/* the bug capture's pictures (linux-game bugcapture_linux.c, a test build)  */
/* ======================================================================== */
/* gpu_present.h's capture and history, as the Windows presenter keeps them: each wanted frame is blitted on the GPU to
 * at most max_w across (the source divided by a whole number, as the Windows box scale), read back without waiting,
 * and stored as BGRA when its batch is done. */
typedef struct { uint8_t *bgra; uint32_t w, h, src_w, src_h; int route; uint64_t frame_id; double ms; } CapFrame;
#define CAPV_SLOTS 6
typedef struct { VkrImage *small; VkrReadback rb; int pending, hist, cap; uint32_t w, h, src_w, src_h;
                 uint64_t frame_id; double ms; } CapSlot;
static CapSlot s_cs[CAPV_SLOTS];
static CapFrame *s_cap, *s_hist;
static volatile int s_cap_want, s_cap_stored = -1, s_hist_frozen;
static int s_cap_max, s_cap_taken, s_hist_n, s_hist_every = 4;
static uint32_t s_cap_max_w = 480, s_hist_max_w = 400;
static long long s_hist_pos;
static unsigned s_present_no;

static double cap_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

void gpu_present_capture_free(void);
void gpu_present_capture_start(int frames, uint32_t max_w)
{
    if (frames <= 0 || __atomic_load_n(&s_cap_want, __ATOMIC_ACQUIRE)) return;
    gpu_present_capture_free();
    if (!(s_cap = (CapFrame *)calloc((size_t)frames, sizeof *s_cap))) return;
    s_cap_max = frames;
    s_cap_taken = 0;
    s_cap_max_w = max_w ? max_w : 480;
    __atomic_store_n(&s_cap_stored, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_cap_want, 1, __ATOMIC_RELEASE);
}
int gpu_present_capture_count(void) { return __atomic_load_n(&s_cap_stored, __ATOMIC_ACQUIRE); }
int gpu_present_capture_frame(int i, const uint8_t **bgra, uint32_t *w, uint32_t *h, int *route,
                              uint64_t *frame_id, double *ms, uint32_t *src_w, uint32_t *src_h)
{
    if (!s_cap || i < 0 || i >= gpu_present_capture_count() || !s_cap[i].bgra) return 0;
    *bgra = s_cap[i].bgra; *w = s_cap[i].w; *h = s_cap[i].h; *route = s_cap[i].route;
    *frame_id = s_cap[i].frame_id; *ms = s_cap[i].ms; *src_w = s_cap[i].src_w; *src_h = s_cap[i].src_h;
    return 1;
}
void gpu_present_capture_free(void)
{
    int i;
    if (__atomic_load_n(&s_cap_want, __ATOMIC_ACQUIRE)) return;    /* still recording */
    if (s_cap) for (i = 0; i < s_cap_max; i++) free(s_cap[i].bgra);
    free(s_cap);
    s_cap = NULL;
    s_cap_max = 0;
    __atomic_store_n(&s_cap_stored, -1, __ATOMIC_RELEASE);
}
void gpu_present_history_start(int frames, int every, uint32_t max_w)
{
    if (frames <= 0 || s_hist) return;
    if (!(s_hist = (CapFrame *)calloc((size_t)frames, sizeof *s_hist))) return;
    s_hist_n = frames;
    s_hist_every = every > 0 ? every : 1;
    s_hist_max_w = max_w ? max_w : 400;
    s_hist_pos = 0;
}
void gpu_present_history_freeze(int frozen) { __atomic_store_n(&s_hist_frozen, frozen ? 1 : 0, __ATOMIC_RELEASE); }
int gpu_present_history_count(void) { return !s_hist ? 0 : (int)(s_hist_pos < s_hist_n ? s_hist_pos : s_hist_n); }
int gpu_present_history_frame(int i, const uint8_t **bgra, uint32_t *w, uint32_t *h, int *route,
                              uint64_t *frame_id, double *ms)
{
    int n = gpu_present_history_count();
    CapFrame *cf;
    if (i < 0 || i >= n) return 0;
    cf = &s_hist[(s_hist_pos - n + i) % s_hist_n];
    if (!cf->bgra) return 0;
    *bgra = cf->bgra; *w = cf->w; *h = cf->h; *route = cf->route; *frame_id = cf->frame_id; *ms = cf->ms;
    return 1;
}

static int cap_store(CapFrame *cf, const CapSlot *s, const uint8_t *px)
{
    uint32_t y;
    uint8_t *b = (uint8_t *)malloc((size_t)s->w * s->h * 4);
    if (!b) return 0;
    for (y = 0; y < s->h; y++) memcpy(b + (size_t)y * s->w * 4, px + (size_t)y * s->rb.pitch, (size_t)s->w * 4);
    cf->bgra = b; cf->w = s->w; cf->h = s->h; cf->src_w = s->src_w; cf->src_h = s->src_h;
    cf->route = 0; cf->frame_id = s->frame_id; cf->ms = s->ms;
    return 1;
}

/* the read-backs that are done: into the history ring and the capture */
static void cap_drain(void)
{
    int i;
    for (i = 0; i < CAPV_SLOTS; i++) {
        CapSlot *s = &s_cs[i];
        const uint8_t *px;
        if (!s->pending || !(px = vkr_readback_map(&s->rb, 1))) continue;
        if (s->hist && s_hist && !__atomic_load_n(&s_hist_frozen, __ATOMIC_ACQUIRE)) {
            CapFrame *cf = &s_hist[s_hist_pos % s_hist_n];
            free(cf->bgra);
            cf->bgra = NULL;
            if (cap_store(cf, s, px)) s_hist_pos++;
        }
        if (s->cap && s_cap) {
            int n = __atomic_load_n(&s_cap_stored, __ATOMIC_ACQUIRE);
            if (n >= 0 && n < s_cap_max && cap_store(&s_cap[n], s, px))
                __atomic_store_n(&s_cap_stored, n + 1, __ATOMIC_RELEASE);
        }
        s->pending = 0;
    }
}

static void cap_frame(VkrImage *img, uint32_t w, uint32_t h, uint64_t frame_id)
{
    int want_cap, want_hist, i;
    uint32_t max_w, f, dw, dh;
    CapSlot *s = NULL;
    cap_drain();
    s_present_no++;
    want_cap = __atomic_load_n(&s_cap_want, __ATOMIC_ACQUIRE) && s_cap && s_cap_taken < s_cap_max;
    want_hist = s_hist && !__atomic_load_n(&s_hist_frozen, __ATOMIC_ACQUIRE) && s_present_no % (unsigned)s_hist_every == 0;
    if (!want_cap && !want_hist) return;
    for (i = 0; i < CAPV_SLOTS && !s; i++) if (!s_cs[i].pending) s = &s_cs[i];
    if (!s) return;                                 /* all still reading: this one is skipped */
    max_w = want_cap ? s_cap_max_w : s_hist_max_w;
    if (want_cap && want_hist && s_hist_max_w > max_w) max_w = s_hist_max_w;
    f = (w + max_w - 1) / max_w;
    if (f < 1) f = 1;
    dw = w / f; dh = h / f;
    if (!dw || !dh) return;
    if (!s->small || s->small->w != dw || s->small->h != dh) {
        if (s->small) vkr_image_release(s->small);
        s->small = vkr_image_create(dw, dh, 1, 1, VK_FORMAT_B8G8R8A8_UNORM, VKR_IMG_COLOR | VKR_IMG_SAMPLED, 1);
        if (!s->small) return;
    }
    if (!s->rb.buf || s->rb.size < (VkDeviceSize)dw * dh * 4) {
        vkr_readback_free(&s->rb);
        if (!vkr_readback_alloc(&s->rb, (VkDeviceSize)dw * dh * 4)) return;
    }
    vkr_end_pass();
    vkr_image_blit(s->small, 0, 0, 0, (int32_t)dw, (int32_t)dh, img, 0, 0, 0, (int32_t)w, (int32_t)h, VK_FILTER_LINEAR);
    vkr_readback_image(&s->rb, s->small, 0, 0, 0, 0, dw, dh);
    s->w = dw; s->h = dh; s->src_w = w; s->src_h = h;
    s->frame_id = frame_id;
    s->ms = cap_ms();
    s->hist = want_hist;
    s->cap = want_cap;
    s->pending = 1;
    if (want_cap && ++s_cap_taken >= s_cap_max) __atomic_store_n(&s_cap_want, 0, __ATOMIC_RELEASE);
}

/* info.txt: the GPU, its driver and memory (the Windows build: d3d11_backend.c) */
void h2cap_gpu_info(FILE *f)
{
    uint32_t i, dv = vkr.props.driverVersion;
    VkDeviceSize dev = 0, host = 0;
    if (!f) return;
    fprintf(f, "gpu: %s (Vulkan %u.%u.%u, vendor 0x%04X device 0x%04X, driver 0x%08X", vkr.props.deviceName,
            VK_VERSION_MAJOR(vkr.props.apiVersion), VK_VERSION_MINOR(vkr.props.apiVersion),
            VK_VERSION_PATCH(vkr.props.apiVersion), vkr.props.vendorID, vkr.props.deviceID, dv);
    if (vkr.props.vendorID == 0x10DE)               /* NVIDIA's own packing */
        fprintf(f, " = %u.%u", (dv >> 22) & 0x3FF, (dv >> 14) & 0xFF);
    else
        fprintf(f, " = %u.%u.%u", VK_VERSION_MAJOR(dv), VK_VERSION_MINOR(dv), VK_VERSION_PATCH(dv));
    fprintf(f, ")\r\n");
    for (i = 0; i < vkr.mem.memoryHeapCount; i++) {
        if (vkr.mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) dev += vkr.mem.memoryHeaps[i].size;
        else host += vkr.mem.memoryHeaps[i].size;
    }
    fprintf(f, "video memory: %.2f GB device-local, %.2f GB host heaps, %u heaps; window %ux%u\r\n",
            dev / 1073741824.0, host / 1073741824.0, vkr.mem.memoryHeapCount, s_sc_extent.width, s_sc_extent.height);
}
#endif

int vkr_output_frame(VkrImage *img, uint32_t w, uint32_t h, uint64_t frame_id)
{
    if (!img || !w || !h) return 0;
    if (w > img->w) w = img->w;
    if (h > img->h) h = img->h;
    s_frames++;
    s_last_frame_ms = now_ms();
#ifdef H2_BUGCAPTURE
    cap_frame(img, w, h, frame_id);
#else
    (void)frame_id;
#endif
    shot_frame(img, w, h);
    if (window_ready()) {
        if (present_window(img, w, h)) return 1;
    }
    png_frame(img, w, h);
    return 1;
}
