/* h2_coop_net.c - the co-op auto resync's own link between the two PCs (dev builds, co-op on).
 *
 * When the joining PC's desync check fails, it asks the host for the host's latest checkpoint instead of leaving
 * (h2_coop.c, "Auto resync"). The game's own network has no message for 4 MB of game state, so this file keeps a
 * small side link next to it:
 *   - the joining PC sends a request (UDP, port RS_UDP_PORT) to the host: to data\coop_peer.txt's address when that
 *     file exists, else as a broadcast; it repeats every half second until the checkpoint arrives;
 *   - the host answers by opening a TCP connection back to the address the request came from (port RS_TCP_PORT) and
 *     sending a header and the checkpoint's bytes.
 * Both PCs run both halves (a listener on each port); which half acts depends on the role h2_coop.c gives.
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma comment(lib, "ws2_32.lib")

#define RS_UDP_PORT 2311
#define RS_TCP_PORT 2312
#define RS_MAGIC    0x53523248u   /* "H2RS" */
#define RS_MAGIC_HK 0x4B483248u   /* "H2HK": the host's physics memory after a revert (kind 2, seq = update tick) */

typedef struct { uint32_t magic, kind, seq, tick; } RsRequest;            /* kind 1: send me your checkpoint; 2: your physics copy */
typedef struct { uint32_t magic, seq, slot, size, sum; } RsHeader;

/* h2_coop.c */
void h2_rs_log(const char *fmt, ...);
int h2_rs_host_take(uint32_t seq, uint8_t **buf, uint32_t *size, uint32_t *slot);   /* host: a copy to send, or 0 */
void h2_rs_host_sent(uint32_t seq, int ok);
void h2_rs_client_got(uint8_t *buf, uint32_t size, uint32_t slot, uint32_t seq);    /* takes the buffer */
void h2_rs_data_path(char *out, size_t n, const char *name);
int h2_rs_host_take_hk(uint32_t tick, uint8_t **buf, uint32_t *size);
void h2_rs_client_got_hk(uint8_t *buf, uint32_t size, uint32_t tick);   /* takes the buffer */
int h2_rs_client_sums(uint32_t *t, uint32_t *oh, uint32_t *ah, int max);
int32_t h2_rs_host_check(const uint32_t *t, const uint32_t *oh, const uint32_t *ah, int n);
void h2_rs_client_dump_at(int32_t tick);
#define SC_N 16
typedef struct { uint32_t magic, kind, n, t[SC_N], oh[SC_N], ah[SC_N]; } RsSums;   /* kind 3: the joining PC's checksums */
typedef struct { uint32_t magic, kind, tick, pad; } RsDump;                         /* kind 4: write the rings at tick */

static volatile LONG s_started;
static volatile LONG s_req_seq;      /* client: the request to repeat (0 = none) */
static volatile LONG s_req_tick;
static uint32_t s_last_served;       /* host: the last request served (one answer per request) */
static volatile LONG s_hk_tick = -1; /* client: the physics copy to ask for (-1 = none) */
static uint32_t s_last_hk = 0xFFFFFFFFu;   /* host: the last physics copy sent */

static uint32_t rs_sum(const uint8_t *p, uint32_t n)
{
    uint32_t h = 2166136261u, i;
    for (i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

static int send_all(SOCKET s, const void *p, int n)
{
    const char *c = (const char *)p;
    while (n > 0) {
        int k = send(s, c, n > 65536 ? 65536 : n, 0);
        if (k <= 0) return 0;
        c += k; n -= k;
    }
    return 1;
}
static int recv_all(SOCKET s, void *p, int n)
{
    char *c = (char *)p;
    while (n > 0) {
        int k = recv(s, c, n > 65536 ? 65536 : n, 0);
        if (k <= 0) return 0;
        c += k; n -= k;
    }
    return 1;
}

/* the host's half: wait for requests, answer each once */
static DWORD WINAPI udp_thread(LPVOID p)
{
    SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in a;
    BOOL yes = TRUE;
    (void)p;
    if (u == INVALID_SOCKET) { h2_rs_log("[COOP] resync: no UDP socket (%d)\n", WSAGetLastError()); return 0; }
    setsockopt(u, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons(RS_UDP_PORT); a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(u, (struct sockaddr *)&a, sizeof a)) {
        h2_rs_log("[COOP] resync: UDP port %d busy (%d), this PC can't answer requests\n", RS_UDP_PORT, WSAGetLastError());
        closesocket(u); return 0;
    }
    for (;;) {
        RsRequest r;
        struct sockaddr_in from;
        int fl = sizeof from, n;
        uint8_t *buf = NULL;
        uint32_t size = 0, slot = 0;
        union { RsRequest r; RsSums s; RsDump d; } m;
        n = recvfrom(u, (char *)&m, sizeof m, 0, (struct sockaddr *)&from, &fl);
        if (n == (int)sizeof(RsSums) && m.s.magic == RS_MAGIC && m.s.kind == 3) {
            int32_t at = h2_rs_host_check(m.s.t, m.s.oh, m.s.ah, m.s.n > SC_N ? SC_N : (int)m.s.n);
            if (at >= 0) {
                RsDump d;
                d.magic = RS_MAGIC; d.kind = 4; d.tick = (uint32_t)at; d.pad = 0;
                from.sin_port = htons(RS_UDP_PORT);
                sendto(u, (const char *)&d, sizeof d, 0, (struct sockaddr *)&from, sizeof from);
                sendto(u, (const char *)&d, sizeof d, 0, (struct sockaddr *)&from, sizeof from);
            }
            continue;
        }
        if (n == (int)sizeof(RsDump) && m.d.magic == RS_MAGIC && m.d.kind == 4) { h2_rs_client_dump_at((int32_t)m.d.tick); continue; }
        if (n != (int)sizeof r || m.r.magic != RS_MAGIC) continue;
        r = m.r;
        if (r.kind == 2) {
            SOCKET t;
            struct sockaddr_in to = from;
            RsHeader h;
            int ok = 0;
            char ip[32];
            DWORD t0 = GetTickCount();
            if (r.tick == s_last_hk || !h2_rs_host_take_hk(r.tick, &buf, &size)) continue;
            s_last_hk = r.tick;
            t = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
            to.sin_port = htons(RS_TCP_PORT);
            h.magic = RS_MAGIC_HK; h.seq = r.tick; h.slot = 0; h.size = size; h.sum = rs_sum(buf, size);
            if (t != INVALID_SOCKET && !connect(t, (struct sockaddr *)&to, sizeof to))
                ok = send_all(t, &h, sizeof h) && send_all(t, buf, (int)size);
            if (t != INVALID_SOCKET) { shutdown(t, SD_SEND); closesocket(t); }
            if (!ok) s_last_hk = 0xFFFFFFFFu;   /* the next request tries again */
            h2_rs_log("[COOP] physics copy: %s %u bytes to %s for update %u in %lu ms\n", ok ? "sent" : "FAILED to send",
                      size, ip, r.tick, (unsigned long)(GetTickCount() - t0));
            free(buf);
            continue;
        }
        if (r.kind != 1) continue;
        if (r.seq == s_last_served) continue;
        if (!h2_rs_host_take(r.seq, &buf, &size, &slot)) continue;   /* not the host, busy, or no checkpoint yet */
        s_last_served = r.seq;
        {
            SOCKET t = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            struct sockaddr_in to = from;
            RsHeader h;
            int ok = 0;
            char ip[32];
            DWORD t0 = GetTickCount();
            inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
            to.sin_port = htons(RS_TCP_PORT);
            h.magic = RS_MAGIC; h.seq = r.seq; h.slot = slot; h.size = size; h.sum = rs_sum(buf, size);
            if (t != INVALID_SOCKET && !connect(t, (struct sockaddr *)&to, sizeof to))
                ok = send_all(t, &h, sizeof h) && send_all(t, buf, (int)size);
            if (t != INVALID_SOCKET) { shutdown(t, SD_SEND); closesocket(t); }
            h2_rs_log("[COOP] resync: %s checkpoint slot %u (%u bytes) to %s for request %u in %lu ms\n",
                      ok ? "sent" : "FAILED to send", slot, size, ip, r.seq, (unsigned long)(GetTickCount() - t0));
            free(buf);
            h2_rs_host_sent(r.seq, ok);
        }
    }
}

/* the joining PC's half: take the host's checkpoint */
static DWORD WINAPI tcp_thread(LPVOID p)
{
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in a;
    BOOL yes = TRUE;
    (void)p;
    if (l == INVALID_SOCKET) return 0;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons(RS_TCP_PORT); a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 2)) {
        h2_rs_log("[COOP] resync: TCP port %d busy (%d), this PC can't take a checkpoint\n", RS_TCP_PORT, WSAGetLastError());
        closesocket(l); return 0;
    }
    for (;;) {
        SOCKET c = accept(l, NULL, NULL);
        RsHeader h;
        uint8_t *buf;
        if (c == INVALID_SOCKET) { Sleep(100); continue; }
        if (!recv_all(c, &h, sizeof h) || (h.magic != RS_MAGIC && h.magic != RS_MAGIC_HK) || h.size == 0
            || h.size > (16u << 20)) {
            closesocket(c); continue;
        }
        if (h.magic == RS_MAGIC_HK) {
            buf = (uint8_t *)malloc(h.size);
            if (buf && recv_all(c, buf, (int)h.size) && rs_sum(buf, h.size) == h.sum) {
                if (InterlockedCompareExchange(&s_hk_tick, -1, (LONG)h.seq) == (LONG)h.seq) {
                    h2_rs_client_got_hk(buf, h.size, h.seq);
                    buf = NULL;
                }
            } else h2_rs_log("[COOP] physics copy: arrived broken (update %u)\n", h.seq);
            free(buf);
            closesocket(c);
            continue;
        }
        buf = (uint8_t *)malloc(h.size);
        if (buf && recv_all(c, buf, (int)h.size) && rs_sum(buf, h.size) == h.sum) {
            if (InterlockedCompareExchange(&s_req_seq, 0, (LONG)h.seq) == (LONG)h.seq) {
                h2_rs_client_got(buf, h.size, h.slot, h.seq);
                buf = NULL;
            } else h2_rs_log("[COOP] resync: dropped a checkpoint for request %u (not waiting for it)\n", h.seq);
        } else h2_rs_log("[COOP] resync: a checkpoint arrived broken (request %u)\n", h.seq);
        free(buf);
        closesocket(c);
    }
}

/* the joining PC's requests, every half second while one is open */
static DWORD WINAPI req_thread(LPVOID p)
{
    SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    BOOL yes = TRUE;
    (void)p;
    setsockopt(u, SOL_SOCKET, SO_BROADCAST, (const char *)&yes, sizeof yes);
    for (;;) {
        LONG seq = s_req_seq, hk = s_hk_tick;
        if (hk >= 0) {   /* the physics copy: to the peer file's address and as a broadcast, like the checkpoint */
            struct sockaddr_in to;
            RsRequest r;
            char path[MAX_PATH], ip[64] = "";
            FILE *f;
            memset(&to, 0, sizeof to);
            to.sin_family = AF_INET; to.sin_port = htons(RS_UDP_PORT); to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
            r.magic = RS_MAGIC; r.kind = 2; r.seq = (uint32_t)hk; r.tick = (uint32_t)hk;
            sendto(u, (const char *)&r, sizeof r, 0, (struct sockaddr *)&to, sizeof to);
            h2_rs_data_path(path, sizeof path, "coop_peer.txt");
            if ((f = fopen(path, "r")) != NULL) {
                if (fscanf(f, "%63s", ip) == 1 && inet_pton(AF_INET, ip, &to.sin_addr) == 1)
                    sendto(u, (const char *)&r, sizeof r, 0, (struct sockaddr *)&to, sizeof to);
                fclose(f);
            }
        }
        if (seq) {
            struct sockaddr_in to;
            RsRequest r;
            char path[MAX_PATH], ip[64] = "";
            FILE *f;
            memset(&to, 0, sizeof to);
            to.sin_family = AF_INET; to.sin_port = htons(RS_UDP_PORT); to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
            h2_rs_data_path(path, sizeof path, "coop_peer.txt");
            if ((f = fopen(path, "r")) != NULL) {
                if (fscanf(f, "%63s", ip) == 1) inet_pton(AF_INET, ip, &to.sin_addr);
                fclose(f);
            }
            r.magic = RS_MAGIC; r.kind = 1; r.seq = (uint32_t)seq; r.tick = (uint32_t)s_req_tick;
            sendto(u, (const char *)&r, sizeof r, 0, (struct sockaddr *)&to, sizeof to);
            if (to.sin_addr.s_addr != htonl(INADDR_BROADCAST)) {
                /* also as a broadcast: 2026-12-05 coop_peer.txt still named the last host (Origin) when hpvictus
                 * hosted, the request went nowhere and the joining PC left. The host answers whichever arrives. */
                to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
                sendto(u, (const char *)&r, sizeof r, 0, (struct sockaddr *)&to, sizeof to);
            }
        }
        {   /* the live state check: this PC's latest checksums to the host (only the joining PC has any) */
            static DWORD last;
            RsSums sm;
            if (GetTickCount() - last >= 500) {
                last = GetTickCount();
                memset(&sm, 0, sizeof sm);
                sm.magic = RS_MAGIC; sm.kind = 3;
                sm.n = (uint32_t)h2_rs_client_sums(sm.t, sm.oh, sm.ah, SC_N);
                if (sm.n) {
                    struct sockaddr_in to;
                    char path[MAX_PATH], ip[64] = "";
                    FILE *f;
                    memset(&to, 0, sizeof to);
                    to.sin_family = AF_INET; to.sin_port = htons(RS_UDP_PORT); to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
                    h2_rs_data_path(path, sizeof path, "coop_peer.txt");
                    if ((f = fopen(path, "r")) != NULL) {
                        if (fscanf(f, "%63s", ip) == 1 && inet_pton(AF_INET, ip, &to.sin_addr) == 1)
                            sendto(u, (const char *)&sm, sizeof sm, 0, (struct sockaddr *)&to, sizeof to);
                        fclose(f);
                        to.sin_addr.s_addr = htonl(INADDR_BROADCAST);
                    }
                    sendto(u, (const char *)&sm, sizeof sm, 0, (struct sockaddr *)&to, sizeof to);
                }
            }
        }
        Sleep(s_hk_tick >= 0 ? 100 : 500);
    }
}

void rs_net_start(void)
{
    WSADATA w;
    if (InterlockedExchange(&s_started, 1)) return;
    WSAStartup(MAKEWORD(2, 2), &w);
    CloseHandle(CreateThread(NULL, 0, udp_thread, NULL, 0, NULL));
    CloseHandle(CreateThread(NULL, 0, tcp_thread, NULL, 0, NULL));
    CloseHandle(CreateThread(NULL, 0, req_thread, NULL, 0, NULL));
}
void rs_net_request(uint32_t seq, uint32_t tick) { s_req_tick = (LONG)tick; InterlockedExchange(&s_req_seq, (LONG)seq); }
void rs_net_cancel(void) { InterlockedExchange(&s_req_seq, 0); }
void rs_net_request_hk(uint32_t tick) { InterlockedExchange(&s_hk_tick, (LONG)tick); }
void rs_net_cancel_hk(void) { InterlockedExchange(&s_hk_tick, -1); }
