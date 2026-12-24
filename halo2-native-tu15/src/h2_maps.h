/* h2_maps.h: the maps a server plays and a player lacks (h2_maps.c). */
#ifndef H2_MAPS_H
#define H2_MAPS_H
#include <stddef.h>

void h2_maps_start(void);               /* at start, before the packages are signed (h2_content.c) */
void h2_maps_frame(void);               /* game thread, about once a second */

/* The question for the player, for the menu's yes/no box: 0 none, else its kind. title and msg are in the menu's
 * language. Answer it with h2_maps_answer; each is asked once per server and start. It goes away (0) when the lobby
 * ends unanswered (the match starts): the box closes then. */
enum { H2_MAPS_ASK_NONE, H2_MAPS_ASK_DOWNLOAD, H2_MAPS_ASK_DISC };
int  h2_maps_ask(char *title, size_t tn, char *msg, size_t mn);
void h2_maps_answer(int kind, int yes);
/* A line for the screen (a download's progress, done, failed): 1 and the text when it changed since *seq. */
int  h2_maps_note(int *seq, char *out, size_t n);

/* the server: the community packages it offers, for its web page */
int  h2_maps_offered(void);
int  h2_maps_describe(int i, char *title, size_t tn, char *author, size_t an, char *maps, size_t mn, unsigned *mb, unsigned *sent);
/* the server: a player has just installed one: its maps, " leaf leaf " (0: nothing new) */
int  h2_maps_installed(char *leafs, size_t n);
/* the server: the playlist's maps, "leaf\0name\0" pairs (for players who lack them) */
void h2_maps_playlist(const char *pairs, int bytes);
#endif
