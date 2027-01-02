/* nvnet_link.h -- Ethernet frames over UDP between hosts (nvnet_link.c). */
#ifndef NVNET_LINK_H
#define NVNET_LINK_H

#include <stdint.h>

#define NVLINK_MAX_FRAME 1600

/* Bind the UDP port and find where to send; mac is this console's, to drop
 * our own frames when they come back. 0 on success. */
int  nvlink_open(const uint8_t mac[6]);
/* Which copy of the game on this PC: 0 = the first (UDP port 30740, or RECOMP_NET_PORT), k = port + k, the first
 * free one when another copy (a server and a game on one PC) holds the port. Probed once; nvlink_open binds it. */
int  nvlink_instance(void);
/* One frame, Ethernet header first, no FCS. */
void nvlink_send(const uint8_t *frame, int len);
/* Wait up to timeout_ms for one frame; its length, or 0. */
int  nvlink_recv(uint8_t *frame, int max, int timeout_ms);
/* The RECOMP_NET_XEMU peer: did the frame nvlink_recv just returned come
 * from it, and send one frame to it alone (untagged). */
int  nvlink_last_from_xemu(void);
void nvlink_send_xemu(const uint8_t *frame, int len);

/* XLink Kai (DDS, nvnet_link.c): its state, and the arena (UTF-8, may be ""). */
enum { NVLINK_KAI_OFF, NVLINK_KAI_WAITING, NVLINK_KAI_CONNECTED };
int  nvlink_kai_status(char *arena, int n);
/* The setting changed while running: connect / disconnect (off at start stays off). */
void nvlink_kai_enable(int on);
/* A game with someone over XLink Kai: a frame from a Kai player addressed to this console (not a
 * broadcast) in the last `ms` while Kai is on and connected -- a System Link lobby or match joined through Kai. */
int  nvlink_kai_playing(unsigned ms);
int  nvlink_sent_recent(unsigned ms);
int  nvlink_say_to(const char *text, const uint8_t (*macs)[6], int n);   /* the same, only to these machines */
int  nvlink_say(const char *text);   /* a server's message to every machine it plays with: how many it went to */
void nvlink_set_say_handler(void (*cb)(const char *text));   /* a game: show a server's message (any thread) */   /* the game sent a System Link frame within ms (a lobby, browser or game) */
/* Maps between a server and its players (h2_maps.c): datagrams of up to 1300 bytes to one machine. The handler (network
 * thread) gets those of a server that pings us (from_server) or, on a server, of a machine it plays with. */
typedef struct { uint32_t ip; uint16_t port; } NvlinkAddr;     /* network byte order */
void nvlink_set_map_handler(void (*cb)(const uint8_t *msg, int n, const NvlinkAddr *from, int from_server));
int  nvlink_players(NvlinkAddr *out, int max);
int  nvlink_map_send(const NvlinkAddr *to, const void *msg, int n);
void nvlink_own_mac(uint8_t mac[6]);     /* this machine's Ethernet address in the game */
/* At exit: tell XLink Kai we left. */
/* The machines heard so far, for a console: one line each (address, frames, last heard); returns how many. */
int  nvlink_peers(char *out, int n);
void nvlink_close(void);
/* More peers (host[:port],...), besides RECOMP_NET_PEERS: the Android app's "Server address"; NULL or "" = none.
 * Taken at the next rescan (the next frame sent). */
void nvlink_set_extra_peers(const char *peers);
void nvlink_set_public_peers(const char *peers);   /* the game's public servers; NULL: none */
/* Ping (a server's statistics page): nvlink_ping_enable(1) pings each machine played with every 2 s; every build
 * answers. nvlink_peer_ping: 1 + last/smoothed round trip (ms) + pings lost (%) for a machine (MAC) answered lately. */
void nvlink_ping_enable(int on);
int  nvlink_mac_ago(const uint8_t mac[6]);     /* ms since that machine was last heard; -1: never */
int  nvlink_peer_ping(const uint8_t mac[6], int *last_ms, int *avg_ms, int *loss_pct);

#endif
