/* nvnet_link.h -- Ethernet frames over UDP between hosts (nvnet_link.c). */
#ifndef NVNET_LINK_H
#define NVNET_LINK_H

#include <stdint.h>

#define NVLINK_MAX_FRAME 1600

/* Bind the UDP port and find where to send; mac is this console's, to drop
 * our own frames when they come back. 0 on success. */
int  nvlink_open(const uint8_t mac[6]);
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
/* At exit: tell XLink Kai we left. */
/* The machines heard so far, for a console: one line each (address, frames, last heard); returns how many. */
int  nvlink_peers(char *out, int n);
void nvlink_close(void);

#endif
