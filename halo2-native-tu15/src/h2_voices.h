/* h2_voices.h: voice packs. Voices\\<Language>\\ in the install folder holds the 16 campaign files of a disc with that
 * language's voices (issue #14: only the campaign maps differ between the discs; every multiplayer map is the same).
 * With the Language setting on a language that has a pack, the game reads those files instead of its own.
 * A game set up from another region's disc (issue #63) has no English campaign files of its own until the USA/Europe disc
 * adds them (halo2_voices): it then plays with a pack it has, whatever the language. */
#ifndef H2_VOICES_H
#define H2_VOICES_H
#include <stddef.h>

#define H2_VOICES_DIR "Voices"
/* the folder's name for a language index (h2_lang.h: en ja de fr es it ko zh) */
const char *h2_voices_name(int lang);
/* 1 when <root>/Voices/<name> holds every file (English: game_files/maps, the game's own); root NULL or "": the working folder. out (may be NULL): the folder */
int h2_voices_installed(const char *root, int lang, char *out, size_t n);
/* the Language setting's default: English, or the first pack's language when the game has no English campaign files */
int h2_voices_default(const char *root);
int h2_voices_default_ini(const char *ini);     /* the same, from <root>/data/settings.ini's path */
/* at start, before the settings are read: another language's files a player put into game_files become a voice pack
 * (h2_tidy.h). Once per start; h2_voices_moved: what it did, for the player: the pack's language or -1, *english: 1 when the
 * game has English campaign files */
void h2_voices_tidy(void);
int h2_voices_moved(int *english);
/* at start, before the game opens a file: use the language's pack when there is one. 1 when it is used */
int h2_voices_boot(int lang);
/* the language the game was started with has its pack in use */
int h2_voices_active(void);
#endif
