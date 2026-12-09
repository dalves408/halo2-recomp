/* ESC quit prompt and F1 settings overlay (Halo 2 Native 1.5). */
#ifndef HALO2_OVERLAY_H
#define HALO2_OVERLAY_H

void halo2_overlay_start(void);
int  halo2_overlay_active(void);
/* a one-line notice at the top of the picture for ms milliseconds (any thread) */
void halo2_overlay_notice(const char *text, int ms);

#endif
