/* h2_maps.h: the maps a server plays and a player lacks (h2_maps.c). */
#ifndef H2_MAPS_H
#define H2_MAPS_H
#include <stddef.h>
#include <stdint.h>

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
/* The map vote (user, 2026-12-24): between two matches a server offers up to three playlist entries and plays the one with
 * the most votes. One vote per machine; it can be changed until the time is up. */
#define H2_VOTE_MAX 3
typedef struct {
    uint32_t id;                        /* a new one for every vote */
    int n, secs, mine;                  /* choices, seconds left, this game's choice (-1: none) */
    int total;                          /* the seconds it had at first */
    int votes[H2_VOTE_MAX];
    int lacks[H2_VOTE_MAX];             /* this game doesn't have the map */
    char type[H2_VOTE_MAX][48], map[H2_VOTE_MAX][48], leaf[H2_VOTE_MAX][48];    /* leaf: the map's file name */
} H2Vote;
/* the player's game: 1 while a vote runs in its lobby */
int  h2_vote_get(H2Vote *v);
void h2_vote_cast(int choice);
/* the game's own lobby picture of choice i, H2_PIC_W x H2_PIC_H pixels of blue, green, red, alpha; 0: none (a map this game
 * doesn't have) */
#define H2_PIC_W 220
#define H2_PIC_H 207
int  h2_vote_picture(int i, uint8_t *bgra);
/* the same as a card's background: it fades into the panel's dark blue towards the bottom, where the text lies; without a
 * picture, a plain one. lit: the card that is selected (the others are a little darker) */
void h2_vote_card(int i, int lit, uint8_t *bgra);
/* the server: open one; send it (about twice a second); how many machines can vote and have; the result (-1: nobody
 * voted; a tie is drawn with rnd), which also tells the players (winner < 0 there: the vote is off) */
void h2_vote_open(int n, char type[][48], char map[][48], char leaf[][48]);
void h2_vote_send(int secs);
int  h2_vote_count(int *machines);
int  h2_vote_result(unsigned rnd, int votes[H2_VOTE_MAX]);
void h2_vote_tell(int winner);
/* the server: the map that is set up is not on every machine: a game that lacks it tells its player how to add it */
void h2_maps_need(const char *map, const char *leaf);
/* the server: the playlist's maps, "leaf\0name\0" pairs (for players who lack them) */
void h2_maps_playlist(const char *pairs, int bytes);
#endif
