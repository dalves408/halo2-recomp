/* D3D11 presentation for the framebuffer window (see gpu_present.c). */
#ifndef XBOX_GPU_PRESENT_H
#define XBOX_GPU_PRESENT_H
#if defined(_WIN32)
#include <windows.h>
#include <stdint.h>

int  gpu_present_enabled(void);                 /* RECOMP_D3D_PRESENT=1 */
int  gpu_present_init(HWND hwnd, uint32_t width, uint32_t height);
/* width*height B8G8R8A8; allow_shared must be 0 for a CPU-composited overlay
 * or a pinned framebuffer. Returns 1 only when the present waited for vsync. */
int  gpu_present_frame(const uint32_t *pixels, int allow_shared, uint64_t frame_id);
enum GpuPresentRoute {
    GPU_PRESENT_NO_INPUT,
    GPU_PRESENT_CPU_UPLOAD,
    GPU_PRESENT_SHARED_REJECTED
};
enum GpuPresentStage {
    GPU_PRESENT_NO_SURFACE,
    GPU_PRESENT_RESIZE_FAILED,
    GPU_PRESENT_TARGET_FAILED,
    GPU_PRESENT_CALLED,
    GPU_PRESENT_INCOMPATIBLE
};
typedef struct GpuPresentTrace {
    enum GpuPresentRoute route;
    enum GpuPresentStage stage;
    HRESULT result;
    HRESULT shared_release;
} GpuPresentTrace;
/* Diagnostic variant: shared input is rejected, never substituted with a
 * CPU frame. Any acquired shared mutex is returned before it reports that. */
int  gpu_present_frame_capture(const uint32_t *pixels, int allow_shared,
                               uint64_t frame_id, GpuPresentTrace *trace);
/* One keyed-mutex texture may be submitted at a time. The producer owns key
 * 0, copies the finished frame and releases key 1 before submitting. The
 * presenter acquires key 1 and releases key 0 after using or discarding it. */
int  gpu_present_shared_ready(uint32_t width, uint32_t height);
/* Current 4:3 picture rectangle inside the framebuffer window. */
int  gpu_present_output_size(uint32_t *width, uint32_t *height);
/* The shape the picture is shown at (width / height): 4:3 by default; a
 * title rendering widescreen sets 16:9 or 16:10. */
void  gpu_present_set_picture_aspect(float aspect);
/* Zoom the picture vertically by z (1 = none), centred: a letterboxed 4:3 cutscene shown at the
 * widescreen shape fills the width with its bars outside the window (Halo 2 settings.c). */
void  gpu_present_set_vzoom(float z);
/* Show only the middle 1/z of the picture's width (1 = all), at that narrower shape with bars at the sides. */
void  gpu_present_set_hcrop(float z);
/* A picture in place of the black bars: asked for before each frame, for a w x h window with the game's picture at
 * px, py, pw x ph. RGBA8, w * 4 bytes a row; NULL for black. *version changes with the picture. */
typedef const uint8_t *(*GpuPresentBorder)(uint32_t w, uint32_t h, int px, int py, int pw, int ph, uint32_t *version);
void  gpu_present_set_border(GpuPresentBorder fn);
float gpu_present_picture_aspect(void);
uint64_t xbox_FramebufferWindowNextFrameId(void);
int  gpu_present_submit_shared(HANDLE handle, uint32_t width, uint32_t height,
                               uint64_t frame_id);
int  gpu_present_active(void);
void gpu_present_shutdown(void);
/* Live VSync for the Halo 2 1.5 settings menu. No effect until the next Present. */
void gpu_present_set_vsync(int enabled);
int  gpu_present_get_vsync(void);

/* Capture of what went on screen (a player test build's bug capture): the next `frames` presents, the back
 * buffer scaled down to at most max_w across, each with how it was made. Read back two presents later, so
 * the capture does not stall the presenter. */
enum { GPU_CAP_NEW_GPU_FRAME, GPU_CAP_REPEAT_GPU_FRAME, GPU_CAP_CPU_FRAME };
void gpu_present_capture_start(int frames, uint32_t max_w);
int  gpu_present_capture_count(void);           /* frames stored so far; -1 when none was started */
int  gpu_present_capture_frame(int i, const uint8_t **bgra, uint32_t *w, uint32_t *h, int *route,
                               uint64_t *frame_id, double *ms, uint32_t *src_w, uint32_t *src_h);
void gpu_present_capture_free(void);
/* History: keep the last `frames` of every `every`-th present (scaled to max_w), in a ring, for a bug capture to
 * save what was on screen BEFORE the key was pressed. Freeze it while saving it (no frame is added or freed),
 * thaw it after. Frames come back oldest first. */
void gpu_present_history_start(int frames, int every, uint32_t max_w);
void gpu_present_history_freeze(int frozen);
int  gpu_present_history_count(void);
int  gpu_present_history_frame(int i, const uint8_t **bgra, uint32_t *w, uint32_t *h, int *route,
                               uint64_t *frame_id, double *ms);
#endif
#endif
