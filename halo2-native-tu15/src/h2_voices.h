/* h2_voices.h: voice packs. Voices\\<Language>\\ in the install folder holds the 16 campaign files of a disc with that
 * language's voices (issue #14: only the campaign maps differ between the discs; every multiplayer map is the same).
 * With the Language setting on a language that has a pack, the game reads those files instead of its own. */
#ifndef H2_VOICES_H
#define H2_VOICES_H
#include <stddef.h>

#define H2_VOICES_DIR "Voices"
/* the folder's name for a language index (h2_lang.h: en ja de fr es it ko zh) */
const char *h2_voices_name(int lang);
/* 1 when <root>/Voices/<name> holds every file; root NULL or "": the working folder. out (may be NULL): the folder */
int h2_voices_installed(const char *root, int lang, char *out, size_t n);
/* at start, before the game opens a file: use the language's pack when there is one. 1 when it is used */
int h2_voices_boot(int lang);
/* the language the game was started with has its pack in use */
int h2_voices_active(void);
#endif
