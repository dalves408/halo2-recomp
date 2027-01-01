/* Where finished frames go in the Vulkan build: the Android window (swapchain) in the app, PNG files
 * when headless (H2_FRAME_DIR). vk_present.c. */
#ifndef VK_OUTPUT_H
#define VK_OUTPUT_H
#include <stdint.h>
#include "vk_core.h"
#ifdef __cplusplus
extern "C" {
#endif
/* the app's window (Android: ANativeWindow*), NULL when it goes away; any thread */
void vkr_output_set_window(void *native_window);
void vkr_output_set_hcrop(float z);   /* online: only the middle 1/z of the width (16:9 at most) */
/* the size frames should be (the window's), 0 when there is no preference */
int vkr_output_size(uint32_t *width, uint32_t *height);
/* 1 when a frame can be taken now without waiting */
int vkr_output_ready(void);
/* presents rows 0..h-1 / columns 0..w-1 of img (colour, any size; scaled to the output). The image is
 * read by GPU work recorded here, so the caller may reuse it in later batches. */
int vkr_output_frame(VkrImage *img, uint32_t w, uint32_t h, uint64_t frame_id);
/* a screenshot: the next frame's pixels (4 bytes each, no gaps, B,G,R,A order when bgra) go to done(), which frees
 * them; on the render thread. Any thread may ask. */
void vkr_output_shot(void (*done)(uint8_t *px, uint32_t w, uint32_t h, int bgra));
#ifdef __cplusplus
}
#endif
#endif
