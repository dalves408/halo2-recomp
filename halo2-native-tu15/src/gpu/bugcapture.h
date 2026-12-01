/* bugcapture.h -- the Delete-key bug capture of a player test build (bugcapture.c; CMake -DH2_BUGCAPTURE=ON). */
#ifndef H2_BUGCAPTURE_H
#define H2_BUGCAPTURE_H
#ifdef H2_BUGCAPTURE

#include <stdio.h>
#include <stdint.h>

/* Once a flip, on the GPU thread (d3d11_backend.c): Delete starts a capture; its steps run over the
 * following frames. */
void h2cap_frame(void);
/* A BGRA picture as a JPEG, box-scaled down to at most max_w across. 1 when written. */
int  h2cap_write_jpg(const char *path, const uint8_t *bgra, uint32_t w, uint32_t h, uint32_t pitch,
                     uint32_t max_w);

/* d3d11_backend.c: log the next two frames' draws and save each render pass as a JPEG in dump_dir. */
void halo2_rtlog_arm(const char *dump_dir);
/* d3d11_backend.c: per-frame draw and texture counts in the log ([CAPF], [CAPTEX]) while on. */
void halo2_capstats(int on);
/* d3d11_backend.c: the adapter, driver, video memory and texture cache, for info.txt. */
void h2cap_gpu_info(FILE *f);

#endif
#endif
