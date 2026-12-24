/* voices.h: config.exe's "Voice packs" panel (GAMEPLAY tab, under Language): runs halo2_voices.exe on the player's own
 * Halo 2 disc of another region (src/h2_voices.h). */
#ifndef H2_CFG_VOICES_H
#define H2_CFG_VOICES_H
#include <windows.h>
#define WM_APP_VOICES (WM_APP + 22)     /* the job moved on */

void vj_init(HWND owner, const char *root);
int  vj_running(void);
int  vj_failed(void);
int  vj_permille(void);                 /* -1 when no job runs */
void vj_text(char *out, size_t n);      /* its line; else which packs are installed */
void vj_click(HWND owner);              /* ADD FROM DISC... or STOP */
void vj_cancel(void);
/* on WM_APP_VOICES: asks which language a disc speaks when it is not a known one; returns the language index of a pack
 * just installed (the caller switches the Language row to it), else -1 */
int  vj_moved(HWND owner);
#endif
