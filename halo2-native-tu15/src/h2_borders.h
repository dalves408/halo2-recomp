/* Borders in place of the black bars (issue #94): h2_borders.c. */
#ifndef H2_BORDERS_H
#define H2_BORDERS_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* At the start: root is the install folder ("" or NULL: the current one). Makes <root>/borders with its README.txt. */
void h2_borders_boot(const char *root);
/* The Borders setting; turning it on reads the player's pictures again. Any thread. */
void h2_borders_set(int on);
/* The w x h window's border, RGBA8 rows of w * 4 bytes, for the game's picture at px, py, pw x ph in it (what lies
 * under the picture is black). NULL: off, or no bars. *version changes with the picture. The presenter's thread only;
 * the memory is this file's, valid until the next call. */
const uint8_t *h2_borders_pixels(uint32_t w, uint32_t h, int px, int py, int pw, int ph, uint32_t *version);
#ifdef __cplusplus
}
#endif
#endif
