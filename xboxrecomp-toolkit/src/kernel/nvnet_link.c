/*
 * nvnet_link.c -- the wire under the NIC model (nvnet.c): Ethernet frames
 * carried in UDP datagrams between hosts.
 *
 * System link is Xbox-to-Xbox Ethernet: the consoles find each other with
 * broadcast frames and then talk by MAC. Carrying each frame whole in one UDP
 * datagram makes every running instance on the LAN one Ethernet segment, with
 * no driver to install (raw Ethernet on Windows needs Npcap). Frames go to the
 * directed broadcast address of every IPv4 interface that is up, and to any
 * peers named in RECOMP_NET_PEERS (host[:port],...) -- broadcast does not
 * cross a VPN such as Tailscale, a peer list does.
 *
 * Tailscale is found by itself: only while this PC's Tailscale adapter is
 * connected (seen in the same adapter walk as the LAN broadcast), a
 * background thread asks Tailscale for the tailnet's peers every 15 s
 * (`tailscale status --json`) and every online peer's IPv4 address becomes a
 * destination too, so friends in one tailnet need no peer list. Without
 * Tailscale nothing is started and only the LAN is searched.
 * RECOMP_NET_TAILSCALE=0 turns it off. Addresses are never logged, only counts.
 * NetBird the same way (`netbird status --json`, 2026-12-10), RECOMP_NET_NETBIRD=0
 * turns it off.
 *
 * VPNs (2026-12-10). Two kinds:
 *   - virtual Ethernet (ZeroTier, Hamachi, Radmin VPN, SoftEther): an adapter with a
 *     subnet that carries broadcast; its directed broadcast is one more destination,
 *     like any LAN;
 *   - routed, WireGuard-based (Tailscale, NetBird, WireGuard itself): no broadcast.
 *     Their adapters get no broadcast; the peers come from the tool (above), from
 *     RECOMP_NET_PEERS, and from replying: a machine heard from an address that no
 *     broadcast of ours reaches is sent every frame directly while it is active
 *     (PEER_QUIET_MS), so a dedicated server in Docker (no VPN tool inside) answers a
 *     Tailscale player who found it.
 * Without the tool (2026-12-14):
 *   - Linux, Docker: the Tailscale service's own socket (/var/run/tailscale/tailscaled.sock, or
 *     RECOMP_NET_TAILSCALE_SOCKET) gives the same peer list (LocalAPI /localapi/v0/status), so a server in a
 *     container needs only that folder mounted from its host, not Tailscale inside it;
 *   - "I'm here" (HELLO_MAGIC + our MAC, every HELLO_MS) goes to every single machine we send to (the tools' peers,
 *     the peers setting, the remembered ones), so a machine that has no list (Android: one app cannot read another's)
 *     hears of us and answers us directly like any machine heard over a VPN;
 *   - RECOMP_NET_PEERS_FILE (the Android app sets it): the machines heard over a VPN are remembered there (the last
 *     SEEN_MAX) and searched from the start next time; nvlink_set_extra_peers: the app's "Server address" setting.
 * One path per machine for what we send it: a machine heard on two paths (the LAN and a VPN) keeps the first while
 * it stays fresh (LAN_FRESH_MS), a broadcast path before a routed one. What arrives is taken from both paths and a
 * copy already delivered is dropped by its content (frame_dup), so neither path's losses cut a player off.
 *
 * Datagram: "XBL1" then the frame (14-byte Ethernet header first, no FCS).
 * RECOMP_NET_PORT sets the UDP port (default 30740). The model filters by
 * MAC; this layer only drops what is not a frame and what this instance sent.
 *
 * xemu: its "udp" network backend carries the same frames bare, one per
 * datagram, between its bind address and one remote address. Its default
 * "nat" backend keeps system link inside the emulator, and "pcap" puts raw
 * Ethernet on a network card, which this layer does not read. With
 * RECOMP_NET_XEMU=<host>:<port> (xemu's bind address; xemu's remote address
 * is this PC's, port RECOMP_NET_PORT) frames also go there without the tag,
 * and untagged datagrams from exactly that address are taken as frames.
 *
 * XLink Kai: its DDS protocol (teamxlink.co.uk/wiki/DDS_Protocol; Dolphin's
 * XLINK_KAI_BBA.cpp is the working reference) carries the same frames to the
 * XLink Kai engine on this PC, which tunnels them to the other players in the
 * arena. Text messages on a second socket, to UDP port 34523:
 * "connect;<id>;<app>;<version>;0;" until "connected;" comes back (retried every
 * 3 s, so XLink Kai can be started after the game), then "e;e;" + frame both
 * ways, "keepalive;" answered, "disconnect;<id>;" at exit. Silence for 90 s
 * (the engine sends a keepalive every 30 s) means it went away: reconnect.
 * RECOMP_NET_KAI: unset or 1 = 127.0.0.1:34523, 0 = off, host:port = an engine
 * on another PC ("Allow Remote DDS Connections" there); nvlink_kai_enable()
 * turns it on and off while running. A player heard on the LAN path in the last
 * 5 s is not taken again from XLink Kai (friends on one LAN who also run XLink
 * Kai would otherwise get every frame twice). Only the state and the arena are
 * logged, never names or addresses.
 */
/* Windows, and Linux for the dedicated server (2026-12-08): BSD sockets, getifaddrs for the LAN broadcast,
 * `tailscale status --json` through popen. Other hosts get the stubs at the end. */
#if defined(_WIN32) || defined(__linux__)
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
typedef int nvl_socklen;
#else
#include "platform/win32_compat.h"
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#if !defined(__ANDROID__)
#include <sys/un.h>
#include <sys/time.h>
#define NVL_TS_SOCKET 1                         /* the Tailscale service's socket (Linux; Android apps cannot reach it) */
#include <linux/if_packet.h>
#include <linux/filter.h>
#include <pthread.h>
#include <sys/wait.h>
#include <fcntl.h>
#define NVL_RAW_LAN 1                           /* real consoles on the LAN: raw frames (nvlink consoles, below) */
#endif
typedef int SOCKET;
typedef socklen_t nvl_socklen;
#define INVALID_SOCKET (-1)
#define closesocket close
#define WSAGetLastError() errno
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvnet_link.h"

#define LINK_MAGIC "XBL1"
#define LINK_MAX_DEST 64
#define TS_MAX_PEERS 48

#define HELLO_MAGIC "XBLH"                     /* "I'm here": the magic + the sender's MAC, nothing else */
#define HELLO_MS 10000
/* Ping (2026-12-17): "XBLP" + the sender's MAC + 8 bytes (sequence, send tick) is echoed as "XBLQ" + the answerer's
 * MAC + the same 8 bytes. Every build with this code answers; only a server (nvlink_ping_enable) sends them, every
 * PING_MS to each machine it plays with. Old builds drop both (not LINK_MAGIC): they show no ping. */
#define PING_MAGIC "XBLP"
#define PONG_MAGIC "XBLQ"
#define PING_MS 2000
static volatile int s_ping_on;
/* Server messages (2026-12-20): "XBLS" + the sender's MAC + a 4-byte number + UTF-8 text, sent by a server
 * (nvlink_say) to every machine it pings, three times (UDP). A game shows it (nvlink_set_say_handler) only when it
 * comes from an address that pinged it in the last 30 s, once per number. Old builds drop it (not LINK_MAGIC).
 * Every server on the LAN pings the games it hears, so a game keeps all of them (2026-12-20: with one remembered,
 * the Pi's and Tower's pings took turns and every other message from the Pi was dropped). */
#define SAY_MAGIC "XBLS"
#define SAY_MAX 160
static void (*volatile s_say_cb)(const char *text);
#define SRV_MAX 8
static struct { uint32_t ip; unsigned short port; DWORD at; } s_srv[SRV_MAX];   /* recv thread only */
static void srv_pinged(const struct sockaddr_in *from)
{
    DWORD now = GetTickCount() | 1u;
    int i, old = 0;
    for (i = 0; i < SRV_MAX; i++) {
        if (s_srv[i].ip == from->sin_addr.s_addr && s_srv[i].port == from->sin_port) { s_srv[i].at = now; return; }
        if (s_srv[i].at < s_srv[old].at) old = i;
    }
    s_srv[old].ip = from->sin_addr.s_addr; s_srv[old].port = from->sin_port; s_srv[old].at = now;
}
static int srv_known(const struct sockaddr_in *from)
{
    DWORD now = GetTickCount();
    int i;
    for (i = 0; i < SRV_MAX; i++)
        if (s_srv[i].at && now - s_srv[i].at < 30000 && s_srv[i].ip == from->sin_addr.s_addr && s_srv[i].port == from->sin_port)
            return 1;
    return 0;
}
/* Maps (2026-12-23): "XBLM" datagrams between a server and the games it plays with, all of them h2_maps.c's: this layer
 * only checks where they come from. Taken from a server that pinged us, or (a server) from a machine we play with. */
#define MAP_MAGIC "XBLM"
static void (*volatile s_map_cb)(const uint8_t *msg, int n, const NvlinkAddr *from, int from_server);
#define SEEN_MAX 8

static SOCKET s_sock = INVALID_SOCKET;
static struct sockaddr_in s_dest[LINK_MAX_DEST];
static unsigned char s_dest_uni[LINK_MAX_DEST];   /* 1: one machine (not a broadcast): gets the hello */
static int s_ndest;
static int link_send(const char *buf, int n, const struct sockaddr_in *to);
#if defined(_WIN32)
#define SEND_NOW 0
#else
#define SEND_NOW MSG_DONTWAIT   /* a send must never make the game wait (see link_send) */
#endif
static CRITICAL_SECTION s_dest_lock;           /* s_dest while scan_dests rebuilds it (the hello reads it elsewhere) */
static volatile LONG s_dest_ready;
static char *volatile s_extra_peers;           /* nvlink_set_extra_peers (host[:port],...) */
static char *volatile s_public_peers;          /* nvlink_set_public_peers: the game's public servers (host[:port],...) */
/* their addresses once looked up: kept private (the user, 2026-12-16, against leaks and DDoS): never logged, listed
 * or remembered in the peers file; "public server" instead */
#define PUB_MAX 8
static volatile uint32_t s_pub_ip[PUB_MAX];
static volatile LONG s_pub_n;
static int is_public_ip(uint32_t ip)
{
    LONG i, n = s_pub_n;
    for (i = 0; i < n && i < PUB_MAX; i++)
        if (s_pub_ip[i] == ip) return 1;
    return 0;
}
/* Machines heard over a routed VPN, remembered in s_seen_path (RECOMP_NET_PEERS_FILE), newest first; under s_peer_lock */
static uint32_t s_seen_ip[SEEN_MAX];
static unsigned short s_seen_port[SEEN_MAX];
static int s_seen_n;
static char s_seen_path[1024];
static CRITICAL_SECTION s_peer_lock;           /* (defined with the machines heard, below) */
static volatile LONG s_peer_ready;
static uint8_t s_mac[6];
static unsigned short s_port = 30740;         /* the System Link port others send to (destinations) */
static int s_inst = -1;                        /* nvlink_instance: this copy binds s_port + s_inst */
static DWORD s_last_scan;
static struct sockaddr_in s_xemu;      /* RECOMP_NET_XEMU; sin_port 0: none */
static int s_last_xemu;                /* the last frame returned came from it */

/* XLink Kai (DDS). s_kai_state: NVLINK_KAI_OFF / _WAITING / _CONNECTED. */
#define KAI_DEFAULT_PORT 34523
#define KAI_RETRY_MS 3000
#define KAI_SILENT_MS 90000
#define LAN_FRESH_MS 5000
static SOCKET s_kai = INVALID_SOCKET;
static struct sockaddr_in s_kai_to;
static volatile LONG s_kai_want;       /* the setting: try to connect */
static volatile LONG s_kai_state;
static DWORD s_kai_sent_connect, s_kai_heard;
static volatile DWORD s_kai_play;       /* last frame a Kai player sent to this console (unicast) */
static char s_kai_id[32];
static char s_kai_arena[128];
static CRITICAL_SECTION s_kai_lock;    /* s_kai_arena */
/* Players heard on the LAN path lately (source MAC, tick). */
static struct { uint8_t mac[6]; DWORD at; } s_lan_seen[32];
/* The subnets our directed broadcasts reach (host byte order), from scan_dests: a machine heard from an address
 * outside all of them came over a routed VPN and is answered directly (nvlink_send). */
#define NET_MAX 24
typedef struct { uint32_t net, mask; } LinkNet;
static LinkNet s_lan_net[NET_MAX];
static int s_nnet;
static CRITICAL_SECTION s_net_lock;
static volatile LONG s_net_ready;
static int addr_on_lan(uint32_t addr_be)
{
    uint32_t ip = ntohl(addr_be);
    int i, on = 0;
    if ((ip >> 24) == 127) return 1;           /* another copy on this PC (loopback): as near as the LAN */
    if (!s_net_ready) return 0;
    EnterCriticalSection(&s_net_lock);
    for (i = 0; i < s_nnet; i++)
        if ((ip & s_lan_net[i].mask) == s_lan_net[i].net) { on = 1; break; }
    LeaveCriticalSection(&s_net_lock);
    return on;
}
/* VPN tools to ask for peers (s_ts_up bits) */
#define VPN_TAILSCALE 1
#define VPN_NETBIRD 2

/* Tailscale peers (network byte order), written by ts_thread, read by scan_dests. */
static CRITICAL_SECTION s_ts_lock;
static uint32_t s_ts_ip[TS_MAX_PEERS];
static int s_ts_n;
/* ts_thread exists only once a connected Tailscale adapter has been seen, and
 * asks Tailscale for peers only while one is up (s_ts_up, set by scan_dests,
 * which already walks the adapters every 10 s for the LAN broadcast). */
static volatile LONG s_ts_up;
static HANDLE s_ts_wake;
static int s_ts_allowed, s_nb_allowed;

/* Runs `"<exe>" status --json` with no window; returns its stdout (malloc'd) or NULL. */
#if !defined(_WIN32)
static char *ts_run(const char *exe)
{
    char cmd[MAX_PATH + 64];
    char *out = NULL;
    size_t len = 0, cap = 0;
    FILE *f;
    snprintf(cmd, sizeof cmd, "timeout 5 '%s' status --json 2>/dev/null", exe);   /* hung: timeout stops it */
    if ((f = popen(cmd, "r")) == NULL)
        return NULL;
    for (;;) {
        size_t got;
        if (len + 4097 > cap) {
            char *n;
            cap = (len + 4097) * 2;
            if (cap > 8u * 1024 * 1024) break;
            n = (char *)realloc(out, cap);
            if (!n) break;
            out = n;
        }
        got = fread(out + len, 1, 4096, f);
        if (got == 0) break;
        len += got;
    }
    pclose(f);
    if (out) out[len] = 0;
    return out;
}

/* `name` on PATH (executable): its path in out */
static int ts_find(const char *name, char *out, size_t n)
{
    const char *path = getenv("PATH");
    char dirs[4096], *d, *ctx = NULL;
    if (!path || !*path) path = "/usr/local/bin:/usr/bin:/bin:/usr/local/sbin:/usr/sbin:/sbin";
    snprintf(dirs, sizeof dirs, "%s", path);
    for (d = strtok_r(dirs, ":", &ctx); d; d = strtok_r(NULL, ":", &ctx)) {
        snprintf(out, n, "%s/%s", d, name);
        if (access(out, X_OK) == 0) return 1;
    }
    return 0;
}

#if defined(NVL_TS_SOCKET)
/* The Tailscale service's socket: RECOMP_NET_TAILSCALE_SOCKET, else where Linux installs put it (a container gets
 * it by mounting the host's /var/run/tailscale). NULL: none here. */
static const char *ts_sock_path(void)
{
    const char *e = getenv("RECOMP_NET_TAILSCALE_SOCKET");
    struct stat st;
    if (e && *e) return stat(e, &st) == 0 && S_ISSOCK(st.st_mode) ? e : NULL;
    if (stat("/var/run/tailscale/tailscaled.sock", &st) == 0 && S_ISSOCK(st.st_mode)) return "/var/run/tailscale/tailscaled.sock";
    if (stat("/run/tailscale/tailscaled.sock", &st) == 0 && S_ISSOCK(st.st_mode)) return "/run/tailscale/tailscaled.sock";
    return NULL;
}

/* GET /localapi/v0/status from the service (the JSON `tailscale status --json` prints): its body (malloc'd) or NULL.
 * HTTP/1.0, so the answer is one plain body and the service closes the connection after it. *err: why not. */
static char *ts_sock_status(const char *path, const char **err)
{
    static const char req[] = "GET /localapi/v0/status HTTP/1.0\r\nHost: local-tailscaled.sock\r\n"
                              "Sec-Tailscale: localapi\r\n\r\n";
    struct sockaddr_un sa;
    struct timeval tv = { 5, 0 };
    char *out = NULL, *body;
    size_t len = 0, cap = 0;
    int fd;
    *err = "cannot open it";
    if ((fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0) return NULL;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0 || send(fd, req, sizeof req - 1, MSG_NOSIGNAL) != (ssize_t)(sizeof req - 1)) {
        *err = errno == EACCES ? "no permission" : "cannot connect";
        close(fd);
        return NULL;
    }
    for (;;) {
        ssize_t got;
        if (len + 4097 > cap) {
            char *n;
            cap = (len + 4097) * 2;
            if (cap > 8u * 1024 * 1024) break;
            if (!(n = (char *)realloc(out, cap))) break;
            out = n;
        }
        got = recv(fd, out + len, 4096, 0);
        if (got <= 0) break;
        len += (size_t)got;
    }
    close(fd);
    if (!out) return NULL;
    out[len] = 0;
    *err = "unexpected answer";
    if (strncmp(out, "HTTP/1.", 7) != 0 || strncmp(out + 8, " 200", 4) != 0 || !(body = strstr(out, "\r\n\r\n"))) {
        if (!strncmp(out, "HTTP/1.", 7) && strstr(out, " 403 ")) *err = "refused (403)";
        free(out);
        return NULL;
    }
    body += 4;
    memmove(out, body, strlen(body) + 1);
    *err = NULL;
    return out;
}
#endif
#else
static char *ts_run(const char *exe)
{
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE rd = NULL, wr = NULL;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    char cmd[MAX_PATH + 32];
    char *out = NULL;
    size_t len = 0, cap = 0;
    DWORD start = GetTickCount();

    if (!CreatePipe(&rd, &wr, &sa, 0))
        return NULL;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = NULL;
    si.hStdInput = NULL;
    snprintf(cmd, sizeof cmd, "\"%s\" status --json", exe);
    if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        CloseHandle(rd); CloseHandle(wr);
        return NULL;
    }
    CloseHandle(wr);
    for (;;) {
        DWORD avail = 0, got = 0;
        if (!PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL))
            break;                                   /* the tool exited and the pipe is drained */
        if (avail == 0) {
            if (GetTickCount() - start > 5000) {     /* hung: stop the tool this thread started */
                TerminateProcess(pi.hProcess, 1);
                break;
            }
            Sleep(20);
            continue;
        }
        if (len + avail + 1 > cap) {
            char *n;
            cap = (len + avail + 1) * 2;
            if (cap > 8u * 1024 * 1024) break;
            n = (char *)realloc(out, cap);
            if (!n) break;
            out = n;
        }
        if (!ReadFile(rd, out + len, avail, &got, NULL) || got == 0)
            break;
        len += got;
    }
    if (out) out[len] = 0;
    WaitForSingleObject(pi.hProcess, 1000);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    CloseHandle(rd);
    return out;
}
#endif

/* The end of the JSON value starting at p (an object or array), honouring strings. */
static const char *json_skip(const char *p)
{
    int depth = 0, in_str = 0;
    for (; *p; p++) {
        if (in_str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') in_str = 0;
        } else if (*p == '"') in_str = 1;
        else if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') { if (--depth == 0) return p + 1; }
    }
    return p;
}

/* Finds "key" inside [p, end) and returns the first non-space character after its colon. */
static const char *json_field(const char *p, const char *end, const char *key)
{
    size_t kl = strlen(key);
    for (; p + kl + 2 < end; p++) {
        if (*p == '"' && memcmp(p + 1, key, kl) == 0 && p[kl + 1] == '"') {
            const char *q = p + kl + 2;
            while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
            if (q < end && *q == ':') {
                q++;
                while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
                return q;
            }
        }
    }
    return NULL;
}

/* The online peers' IPv4 addresses from `tailscale status --json`. */
static int ts_parse(const char *json, uint32_t *ip, int max)
{
    const char *end = json + strlen(json), *p = json_field(json, end, "Peer"), *peers_end;
    int n = 0;
    if (!p || *p != '{')
        return 0;                                    /* "Peer": null -- nobody else in the tailnet */
    peers_end = json_skip(p);
    p++;
    while (p < peers_end && n < max) {
        const char *obj, *obj_end, *v;
        while (p < peers_end && *p != '{') {         /* skip the node key and its colon */
            if (*p == '"') { p++; while (p < peers_end && *p != '"') { if (*p == '\\') p++; p++; } }
            p++;
        }
        if (p >= peers_end) break;
        obj = p;
        obj_end = json_skip(obj);
        v = json_field(obj, obj_end, "Online");
        if (v && strncmp(v, "true", 4) == 0) {
            v = json_field(obj, obj_end, "TailscaleIPs");
            if (v && *v == '[') {
                const char *arr_end = json_skip(v), *s = v;
                while ((s = memchr(s, '"', (size_t)(arr_end - s))) != NULL && s < arr_end) {
                    char addr[64];
                    const char *e = memchr(s + 1, '"', (size_t)(arr_end - s - 1));
                    struct in_addr a;
                    if (!e) break;
                    if ((size_t)(e - s - 1) < sizeof addr) {
                        memcpy(addr, s + 1, (size_t)(e - s - 1));
                        addr[e - s - 1] = 0;
                        if (inet_pton(AF_INET, addr, &a) == 1) { ip[n++] = a.s_addr; break; }
                    }
                    s = e + 1;
                }
            }
        }
        p = obj_end;
    }
    return n;
}

/* The peers' IPv4 addresses from `netbird status --json`: "peers": { ..., "details": [ { "netbirdIp": "100.x.y.z", ... } ] }.
 * Every listed peer, connected or idle: NetBird connects an idle peer when traffic goes to it. */
static int nb_parse(const char *json, uint32_t *ip, int max)
{
    const char *end = json + strlen(json), *p = json_field(json, end, "peers"), *pe, *d, *de;
    int n = 0;
    if (!p || *p != '{') return 0;
    pe = json_skip(p);
    d = json_field(p, pe, "details");
    if (!d || *d != '[') return 0;
    de = json_skip(d);
    d++;
    while (d < de && n < max) {
        const char *obj, *obj_end, *v;
        while (d < de && *d != '{') d++;
        if (d >= de) break;
        obj = d;
        obj_end = json_skip(obj);
        v = json_field(obj, obj_end, "netbirdIp");
        if (!v) v = json_field(obj, obj_end, "ip");
        if (v && *v == '"') {
            char addr[64];
            size_t k = 0;
            struct in_addr a;
            v++;
            while (v < obj_end && *v != '"' && *v != '/' && k < sizeof addr - 1) addr[k++] = *v++;
            addr[k] = 0;
            if (inet_pton(AF_INET, addr, &a) == 1) ip[n++] = a.s_addr;
        }
        d = obj_end;
    }
    return n;
}

/* A VPN tool's command-line program: its usual install folder, then PATH */
static int vpn_find_exe(const char *folder, const char *name, char *exe, size_t n)
{
#if !defined(_WIN32)
    (void)folder;
    return ts_find(name, exe, n);
#else
    char pf[MAX_PATH], file[64];
    DWORD got = GetEnvironmentVariableA("ProgramFiles", pf, sizeof pf);
    snprintf(file, sizeof file, "%s.exe", name);
    if (got && got < sizeof pf - 64) {
        snprintf(exe, n, "%s\\%s\\%s", pf, folder, file);
        if (GetFileAttributesA(exe) != INVALID_FILE_ATTRIBUTES) return 1;
    }
    return SearchPathA(NULL, file, NULL, (DWORD)n, exe, NULL) != 0;
#endif
}

static DWORD WINAPI ts_thread(LPVOID unused)
{
    int last_ts = -1, last_nb = -1, ts_missing = 0, nb_missing = 0;
    (void)unused;
    for (;;) {
        char exe[MAX_PATH];
        uint32_t ip[TS_MAX_PEERS];
        int n = 0, k, up = (int)s_ts_up;
        if (!(up & VPN_TAILSCALE) && last_ts > 0) fprintf(stderr, "  [NVNET] Tailscale: disconnected\n");
        if (!(up & VPN_TAILSCALE)) last_ts = -1;
        if (!(up & VPN_NETBIRD) && last_nb > 0) fprintf(stderr, "  [NVNET] NetBird: disconnected\n");
        if (!(up & VPN_NETBIRD)) last_nb = -1;
        if (!up) {                              /* no VPN connected: forget their peers and wait */
            EnterCriticalSection(&s_ts_lock);
            s_ts_n = 0;
            LeaveCriticalSection(&s_ts_lock);
            WaitForSingleObject(s_ts_wake, INFINITE);
            continue;
        }
        if ((up & VPN_TAILSCALE) && !ts_missing) {
            int have_exe = vpn_find_exe("Tailscale", "tailscale", exe, sizeof exe);
#if defined(NVL_TS_SOCKET)
            const char *sp = have_exe ? NULL : ts_sock_path();
#else
            const char *sp = NULL;
#endif
            if (have_exe) {
                char *json = ts_run(exe);
                k = 0;
                if (json) { k = ts_parse(json, ip + n, TS_MAX_PEERS - n); free(json); }
                n += k;
                if (k != last_ts) fprintf(stderr, "  [NVNET] Tailscale: %d online peer(s)\n", k);
                last_ts = k;
            } else if (sp) {                    /* no tool (a container): the host's Tailscale service, by its socket */
#if defined(NVL_TS_SOCKET)
                static const char *last_err;
                const char *err = NULL;
                char *json = ts_sock_status(sp, &err);
                k = 0;
                if (json) { k = ts_parse(json, ip + n, TS_MAX_PEERS - n); free(json); }
                n += k;
                if (err && err != last_err)
                    fprintf(stderr, "  [NVNET] Tailscale: the service's socket %s: %s; players who find us are answered\n", sp, err);
                else if (!err && (k != last_ts || last_err))
                    fprintf(stderr, "  [NVNET] Tailscale: %d online peer(s) (from the service's socket)\n", k);
                last_err = err;
                last_ts = k;
#endif
            } else {                            /* adapter without the command-line tool: players reach us, we answer */
                fprintf(stderr, "  [NVNET] Tailscale: adapter is up but its command-line tool was not found: players who "
                                "find this PC are answered; to find theirs, add them to [network] peers=\n");
                ts_missing = 1;
            }
        }
        if ((up & VPN_NETBIRD) && !nb_missing) {
            if (vpn_find_exe("NetBird", "netbird", exe, sizeof exe)) {
                char *json = ts_run(exe);
                k = 0;
                if (json) { k = nb_parse(json, ip + n, TS_MAX_PEERS - n); free(json); }
                n += k;
                if (k != last_nb) fprintf(stderr, "  [NVNET] NetBird: %d peer(s)\n", k);
                last_nb = k;
            } else {
                fprintf(stderr, "  [NVNET] NetBird: adapter is up but netbird was not found: players who find this PC "
                                "are answered; to find theirs, add them to [network] peers=\n");
                nb_missing = 1;
            }
        }
        EnterCriticalSection(&s_ts_lock);
        memcpy(s_ts_ip, ip, sizeof ip[0] * (size_t)n);
        s_ts_n = n;
        LeaveCriticalSection(&s_ts_lock);
        WaitForSingleObject(s_ts_wake, 15000);
    }
}

/* A routed VPN's adapter is connected (bits VPN_TAILSCALE / VPN_NETBIRD): start or wake the peer lookup. */
static void ts_seen(int up)
{
    LONG was;
    if (!s_nb_allowed) up &= ~VPN_NETBIRD;
    if (!s_ts_allowed) up &= ~VPN_TAILSCALE;
    was = InterlockedExchange(&s_ts_up, up);
    if (!up && !s_ts_wake)
        return;
    if (!s_ts_wake) {
        HANDLE t;
        s_ts_wake = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (!s_ts_wake) return;
        t = CreateThread(NULL, 0, ts_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    } else if (was != up)
        SetEvent(s_ts_wake);
}

static void add_dest_uni(uint32_t addr_be, unsigned short port, int uni)
{
    int i;
    for (i = 0; i < s_ndest; i++)
        if (s_dest[i].sin_addr.s_addr == addr_be && s_dest[i].sin_port == htons(port))
            return;
    if (s_ndest == LINK_MAX_DEST)
        return;
    memset(&s_dest[s_ndest], 0, sizeof s_dest[0]);
    s_dest[s_ndest].sin_family = AF_INET;
    s_dest[s_ndest].sin_addr.s_addr = addr_be;
    s_dest[s_ndest].sin_port = htons(port);
    s_dest_uni[s_ndest] = (unsigned char)uni;
    s_ndest++;
}
static void add_dest(uint32_t addr_be, unsigned short port) { add_dest_uni(addr_be, port, 0); }

/* "host[:port],..." (the peers setting, the app's server address): each one a destination */
static void add_peer_list_pub(const char *peers, int pub)
{
    char buf[1024], *tok, *ctx = NULL;
    if (!peers || !*peers) return;
    strncpy(buf, peers, sizeof buf - 1); buf[sizeof buf - 1] = 0;
    for (tok = strtok_s(buf, ",; ", &ctx); tok; tok = strtok_s(NULL, ",; ", &ctx)) {
        char *colon = strrchr(tok, ':');
        unsigned short port = s_port;
        struct addrinfo hints, *res = NULL;
        if (colon) { *colon = 0; if (atoi(colon + 1) > 0 && atoi(colon + 1) < 65536) port = (unsigned short)atoi(colon + 1); }
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(tok, NULL, &hints, &res) == 0 && res) {
            /* every address a name has: a public server name with several A records is several servers, so one
             * can be added later with a DNS record and no new release (2026-12-18) */
            struct addrinfo *r;
            for (r = res; r; r = r->ai_next) {
                uint32_t ip = ((struct sockaddr_in *)r->ai_addr)->sin_addr.s_addr;
                add_dest_uni(ip, port, 1);
                if (pub && !is_public_ip(ip) && s_pub_n < PUB_MAX) {
                    s_pub_ip[s_pub_n] = ip;
                    InterlockedIncrement(&s_pub_n);
                }
            }
            freeaddrinfo(res);
        }
    }
}

static void add_peer_list(const char *peers) { add_peer_list_pub(peers, 0); }

void nvlink_set_extra_peers(const char *peers)
{
    char *n = peers && *peers ? strdup(peers) : NULL;
    /* the old string is kept (a few bytes, once per change): scan_dests on another thread may be reading it */
    s_extra_peers = n;
    s_last_scan = GetTickCount() - 20000;      /* rescan at the next frame sent */
}

/* The public online servers the game lists (its "Public server" setting; NULL: none). Kept apart from the
 * app's server address and the peers setting, so turning one off never drops the others. */
void nvlink_set_public_peers(const char *peers)
{
    char *n = peers && *peers ? strdup(peers) : NULL;
    s_public_peers = n;                        /* the old string is kept, as in nvlink_set_extra_peers */
    fprintf(stderr, "  [NVNET] public servers: %s\n", n ? "on" : "off");    /* never the addresses */
    s_last_scan = GetTickCount() - 20000;
}

/* ---- remembered machines (RECOMP_NET_PEERS_FILE): "a.b.c.d:port" a line, newest first ---- */
static void seen_load(void)
{
    const char *p = getenv("RECOMP_NET_PEERS_FILE");
    FILE *f;
    char line[128];
    s_seen_n = 0;
    s_seen_path[0] = 0;
    if (!p || !*p || strlen(p) >= sizeof s_seen_path) return;
    strcpy(s_seen_path, p);
    if (!(f = fopen(p, "r"))) return;
    while (s_seen_n < SEEN_MAX && fgets(line, sizeof line, f)) {
        char *colon = strrchr(line, ':');
        struct in_addr a;
        int port = 0;
        if (colon) { *colon = 0; port = atoi(colon + 1); }
        if (port <= 0 || port >= 65536 || inet_pton(AF_INET, line, &a) != 1) continue;
        s_seen_ip[s_seen_n] = a.s_addr;
        s_seen_port[s_seen_n] = htons((unsigned short)port);
        s_seen_n++;
    }
    fclose(f);
    if (s_seen_n) fprintf(stderr, "  [NVNET] %d machine(s) remembered from earlier games over a VPN: searched too\n", s_seen_n);
}

/* under s_peer_lock: 1 = new (the caller saves the list) */
static int seen_add(uint32_t ip, unsigned short port)
{
    int i;
    if (!s_seen_path[0] || !ip || is_public_ip(ip)) return 0;
    for (i = 0; i < s_seen_n; i++)
        if (s_seen_ip[i] == ip && s_seen_port[i] == port) return 0;
    if (s_seen_n < SEEN_MAX) s_seen_n++;
    memmove(s_seen_ip + 1, s_seen_ip, sizeof s_seen_ip[0] * (size_t)(s_seen_n - 1));
    memmove(s_seen_port + 1, s_seen_port, sizeof s_seen_port[0] * (size_t)(s_seen_n - 1));
    s_seen_ip[0] = ip;
    s_seen_port[0] = port;
    return 1;
}

static void seen_save(void)
{
    uint32_t ip[SEEN_MAX];
    unsigned short port[SEEN_MAX];
    char tmp[1100];
    int i, n;
    FILE *f;
    EnterCriticalSection(&s_peer_lock);
    n = s_seen_n;
    memcpy(ip, s_seen_ip, sizeof ip);
    memcpy(port, s_seen_port, sizeof port);
    LeaveCriticalSection(&s_peer_lock);
    snprintf(tmp, sizeof tmp, "%s.tmp", s_seen_path);
    if (!(f = fopen(tmp, "w"))) return;
    for (i = 0; i < n; i++) {
        uint32_t a = ntohl(ip[i]);
        fprintf(f, "%u.%u.%u.%u:%u\n", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255, ntohs(port[i]));
    }
    if (fclose(f) == 0) rename(tmp, s_seen_path);
    else remove(tmp);
}

/* Every up IPv4 interface's directed broadcast, then the configured peers.
 * Rescanned now and then, so a laptop that joins Wi-Fi after the game started
 * is reached too. */
static void scan_dests(void)
{
    const char *peers = getenv("RECOMP_NET_PEERS");
    int ts_up = 0, nnet = 0;
    LinkNet nets[NET_MAX];
#if !defined(_WIN32)
    struct ifaddrs *ifs = NULL, *a;

    if (s_dest_ready) EnterCriticalSection(&s_dest_lock);   /* left at the end */
    s_ndest = 0;
    if (getifaddrs(&ifs) == 0) {
        for (a = ifs; a; a = a->ifa_next) {
            const struct sockaddr_in *sa = (const struct sockaddr_in *)a->ifa_addr;
            const struct sockaddr_in *nm = (const struct sockaddr_in *)a->ifa_netmask;
            uint32_t ip, mask;
            int prefix = 0;
            if (!sa || !nm || sa->sin_family != AF_INET || !(a->ifa_flags & IFF_UP) || (a->ifa_flags & IFF_LOOPBACK))
                continue;
            mask = ntohl(nm->sin_addr.s_addr);
            while (prefix < 32 && (mask & (0x80000000u >> prefix))) prefix++;
            ip = ntohl(sa->sin_addr.s_addr);
            if (strstr(a->ifa_name, "tailscale") || (prefix == 32 && (ip & 0xFFC00000u) == 0x64400000u))
                ts_up |= VPN_TAILSCALE;         /* tailscale0, or 100.64.0.0/10 alone: Tailscale's */
            if (strstr(a->ifa_name, "netbird") || (a->ifa_name[0] == 'w' && a->ifa_name[1] == 't' &&
                                                   a->ifa_name[2] >= '0' && a->ifa_name[2] <= '9'))
                ts_up |= VPN_NETBIRD;           /* NetBird's wt0 */
            /* no broadcast on a point-to-point or WireGuard-type link (Tailscale, NetBird, wg*): its peers come
             * from the tools, the peers setting and replies */
            if (prefix == 0 || prefix >= 31 || !(a->ifa_flags & IFF_BROADCAST) || (a->ifa_flags & IFF_POINTOPOINT) ||
                strstr(a->ifa_name, "tailscale") || strstr(a->ifa_name, "netbird") || !strncmp(a->ifa_name, "wg", 2) ||
                (a->ifa_name[0] == 'w' && a->ifa_name[1] == 't' && a->ifa_name[2] >= '0' && a->ifa_name[2] <= '9'))
                continue;
            add_dest(htonl(ip | ~mask), s_port);
            if (nnet < NET_MAX) { nets[nnet].net = ip & mask; nets[nnet].mask = mask; nnet++; }
        }
        freeifaddrs(ifs);
    }
#else
    ULONG size = 16 * 1024;
    IP_ADAPTER_ADDRESSES *aa = NULL, *a;
    int tries;

    if (s_dest_ready) EnterCriticalSection(&s_dest_lock);   /* left at the end */
    s_ndest = 0;
    for (tries = 0; tries < 3; tries++) {
        ULONG r;
        aa = (IP_ADAPTER_ADDRESSES *)malloc(size);
        if (!aa) break;
        r = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                 NULL, aa, &size);
        if (r == NO_ERROR) break;
        free(aa); aa = NULL;
        if (r != ERROR_BUFFER_OVERFLOW) break;
    }
    for (a = aa; a; a = a->Next) {
        IP_ADAPTER_UNICAST_ADDRESS *u;
        int is_ts, is_nb, no_bcast;
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
            continue;
        is_ts = (a->FriendlyName && wcsstr(a->FriendlyName, L"Tailscale")) ||
                (a->Description && wcsstr(a->Description, L"Tailscale"));
        is_nb = (a->FriendlyName && (wcsstr(a->FriendlyName, L"NetBird") || !wcscmp(a->FriendlyName, L"wt0"))) ||
                (a->Description && wcsstr(a->Description, L"NetBird"));
        if (is_ts) ts_up |= VPN_TAILSCALE;
        if (is_nb) ts_up |= VPN_NETBIRD;
        /* WireGuard-type tunnels carry no broadcast (Tailscale, NetBird, WireGuard, Wintun, PPP/VPN dial-ups): their
         * peers come from the tools, the peers setting and replies. Virtual Ethernet (ZeroTier, Hamachi, Radmin VPN,
         * SoftEther) keeps its broadcast. */
        no_bcast = is_ts || is_nb || a->IfType == IF_TYPE_PPP ||
                   (a->Description && (wcsstr(a->Description, L"WireGuard") || wcsstr(a->Description, L"Wintun")));
        for (u = a->FirstUnicastAddress; u; u = u->Next) {
            const struct sockaddr_in *sa = (const struct sockaddr_in *)u->Address.lpSockaddr;
            uint32_t ip, mask;
            if (sa->sin_family == AF_INET && u->OnLinkPrefixLength == 32 &&
                (ntohl(sa->sin_addr.s_addr) & 0xFFC00000u) == 0x64400000u)
                ts_up |= VPN_TAILSCALE;         /* 100.64.0.0/10, one address: Tailscale's */
            if (sa->sin_family != AF_INET || u->OnLinkPrefixLength == 0 || u->OnLinkPrefixLength >= 31 || no_bcast)
                continue;
            ip = ntohl(sa->sin_addr.s_addr);
            mask = 0xFFFFFFFFu << (32 - u->OnLinkPrefixLength);
            add_dest(htonl(ip | ~mask), s_port);
            if (nnet < NET_MAX) { nets[nnet].net = ip & mask; nets[nnet].mask = mask; nnet++; }
        }
    }
    free(aa);
#endif
    if (s_net_ready) {
        EnterCriticalSection(&s_net_lock);
        memcpy(s_lan_net, nets, sizeof nets[0] * (size_t)nnet);
        s_nnet = nnet;
        LeaveCriticalSection(&s_net_lock);
    }
#if defined(NVL_TS_SOCKET)
    if (s_ts_allowed && ts_sock_path())
        ts_up |= VPN_TAILSCALE;                 /* a container with the host's Tailscale socket (no tailscale0 inside it) */
#endif
    ts_seen(ts_up);
    if (s_ndest == 0)
        add_dest(htonl(INADDR_BROADCAST), s_port);
    {   /* a second copy on this PC: the copies before it, over loopback (they learn our port from what we send) */
        int j;
        for (j = 0; j < s_inst; j++)
            add_dest_uni(htonl(INADDR_LOOPBACK), (unsigned short)(s_port + j), 1);
    }
    add_peer_list(peers);
    add_peer_list(s_extra_peers);
    add_peer_list_pub(s_public_peers, 1);
    {
        int i;
        EnterCriticalSection(&s_ts_lock);
        for (i = 0; i < s_ts_n; i++)
            add_dest_uni(s_ts_ip[i], s_port, 1);
        LeaveCriticalSection(&s_ts_lock);
        if (s_peer_ready) {
            EnterCriticalSection(&s_peer_lock);
            for (i = 0; i < s_seen_n; i++)
                add_dest_uni(s_seen_ip[i], ntohs(s_seen_port[i]), 1);
            LeaveCriticalSection(&s_peer_lock);
        }
    }
    s_last_scan = GetTickCount();
    if (s_dest_ready) LeaveCriticalSection(&s_dest_lock);
}

/* ---- XLink Kai (DDS) ------------------------------------------------------ */

static void kai_send_text(const char *s)
{
    if (s_kai != INVALID_SOCKET)
        sendto(s_kai, s, (int)strlen(s), SEND_NOW, (const struct sockaddr *)&s_kai_to, sizeof s_kai_to);
}

static void kai_set_state(LONG st, const char *why)
{
    if (InterlockedExchange(&s_kai_state, st) == st)
        return;
    if (st != NVLINK_KAI_CONNECTED) {
        EnterCriticalSection(&s_kai_lock);
        s_kai_arena[0] = 0;
        LeaveCriticalSection(&s_kai_lock);
    }
    fprintf(stderr, "  [NVNET] XLink Kai: %s\n", why);
}

/* "connect;" while not connected (every KAI_RETRY_MS), and the silence check. */
static void kai_tick(void)
{
    DWORD now = GetTickCount();
    if (s_kai == INVALID_SOCKET || !s_kai_want)
        return;
    if (s_kai_state == NVLINK_KAI_CONNECTED && now - s_kai_heard > KAI_SILENT_MS)
        kai_set_state(NVLINK_KAI_WAITING, "no word from the engine for 90 s; reconnecting");
    if (s_kai_state != NVLINK_KAI_CONNECTED && now - s_kai_sent_connect >= KAI_RETRY_MS) {
        char msg[256];
        const char *app = getenv("RECOMP_NET_KAI_APP");      /* "<name>;<version>" from the title */
        if (!app || !*app || strlen(app) > 120)
            app = "Xbox recomp;0";
        snprintf(msg, sizeof msg, "connect;%s;%s;0;", s_kai_id, app);
        kai_send_text(msg);
        s_kai_sent_connect = now;
    }
}

static void kai_open(void)
{
    const char *e = getenv("RECOMP_NET_KAI");
    char host[256] = "127.0.0.1", *colon;
    unsigned short port = KAI_DEFAULT_PORT;
    struct addrinfo hints, *res = NULL;
    struct sockaddr_in me;

    int want = !(e && strcmp(e, "0") == 0);

    InitializeCriticalSection(&s_kai_lock);
    s_kai_state = NVLINK_KAI_OFF;
    if (e && *e && strcmp(e, "1") != 0 && strcmp(e, "0") != 0) {
        strncpy(host, e, sizeof host - 1); host[sizeof host - 1] = 0;
        colon = strrchr(host, ':');
        if (colon) { *colon = 0; if (atoi(colon + 1) > 0 && atoi(colon + 1) < 65536) port = (unsigned short)atoi(colon + 1); }
    }
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
        fprintf(stderr, "  [NVNET] XLink Kai: the engine's address in RECOMP_NET_KAI is not valid; off\n");
        return;
    }
    memset(&s_kai_to, 0, sizeof s_kai_to);
    s_kai_to.sin_family = AF_INET;
    s_kai_to.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    s_kai_to.sin_port = htons(port);
    freeaddrinfo(res);
#if !defined(_WIN32)
    s_kai = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
    if (s_kai == INVALID_SOCKET)
        return;
#else
    s_kai = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, 0, WSA_FLAG_NO_HANDLE_INHERIT);
    if (s_kai == INVALID_SOCKET)
        return;
    {
        BOOL off = FALSE;
        DWORD got = 0;
        WSAIoctl(s_kai, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &off, sizeof off, NULL, 0, &got, NULL, NULL);
    }
#endif
    memset(&me, 0, sizeof me);
    me.sin_family = AF_INET;
    me.sin_addr.s_addr = htonl(INADDR_ANY);    /* any port: the engine answers where "connect" came from */
    if (bind(s_kai, (struct sockaddr *)&me, sizeof me) != 0) {
        closesocket(s_kai); s_kai = INVALID_SOCKET;
        return;
    }
    snprintf(s_kai_id, sizeof s_kai_id, "xboxrecomp%lu", (unsigned long)GetCurrentProcessId());
    atexit(nvlink_close);                       /* "disconnect;" so the engine drops us at once */
    if (!want) {                                /* the socket stays: the setting can turn it on while running */
        fprintf(stderr, "  [NVNET] XLink Kai: off (setting)\n");
        return;
    }
    s_kai_want = 1;
    s_kai_state = NVLINK_KAI_WAITING;
    s_kai_sent_connect = GetTickCount() - KAI_RETRY_MS;
    fprintf(stderr, "  [NVNET] XLink Kai: looking for the engine%s\n", strcmp(host, "127.0.0.1") ? " on another PC" : " on this PC");
    kai_tick();
}

void nvlink_kai_enable(int on)
{
    if (s_kai == INVALID_SOCKET)
        return;                                 /* off at start (RECOMP_NET_KAI=0): the next start */
    if (on && !s_kai_want) {
        s_kai_want = 1;
        kai_set_state(NVLINK_KAI_WAITING, "on (setting); looking for the engine");
        s_kai_sent_connect = GetTickCount() - KAI_RETRY_MS;
        kai_tick();
    } else if (!on && s_kai_want) {
        char msg[64];
        s_kai_want = 0;
        snprintf(msg, sizeof msg, "disconnect;%s;", s_kai_id);
        kai_send_text(msg);
        kai_set_state(NVLINK_KAI_OFF, "off (setting)");
    }
}

int nvlink_kai_playing(unsigned ms)
{
    DWORD t = s_kai_play;
    /* only while XLink Kai is on and connected now (F1 "On: connected"), and a Kai player is sending to us */
    return s_kai_want && s_kai_state == NVLINK_KAI_CONNECTED && t && GetTickCount() - t < ms;
}

int nvlink_kai_status(char *arena, int n)
{
    if (arena && n > 0) {
        arena[0] = 0;
        if (s_kai != INVALID_SOCKET) {
            EnterCriticalSection(&s_kai_lock);
            snprintf(arena, (size_t)n, "%s", s_kai_arena);
            LeaveCriticalSection(&s_kai_lock);
        }
    }
    return s_kai == INVALID_SOCKET ? NVLINK_KAI_OFF : (int)s_kai_state;
}

void nvlink_close(void)
{
    if (s_kai != INVALID_SOCKET && s_kai_want && s_kai_state == NVLINK_KAI_CONNECTED) {
        char msg[64];
        snprintf(msg, sizeof msg, "disconnect;%s;", s_kai_id);
        kai_send_text(msg);
    }
}

/* A text message from the engine (not a frame). */
static void kai_text(const char *buf, int n)
{
    char m[256];
    if (n <= 0) return;
    if (n > (int)sizeof m - 1) n = (int)sizeof m - 1;
    memcpy(m, buf, (size_t)n); m[n] = 0;
    if (!strncmp(m, "connected;", 10)) {
        kai_set_state(NVLINK_KAI_CONNECTED, "connected");
    } else if (!strncmp(m, "keepalive;", 10)) {
        kai_send_text("keepalive;");
    } else if (!strncmp(m, "disconnected;", 13)) {
        kai_set_state(NVLINK_KAI_WAITING, "the engine closed the connection; reconnecting");
        s_kai_sent_connect = GetTickCount();
    } else if (!strncmp(m, "arena;", 6)) {
        char *end = strchr(m + 6, ';');
        if (end) *end = 0;
        EnterCriticalSection(&s_kai_lock);
        if (strcmp(s_kai_arena, m + 6) != 0) {
            snprintf(s_kai_arena, sizeof s_kai_arena, "%s", m + 6);
            fprintf(stderr, "  [NVNET] XLink Kai arena: %s\n", s_kai_arena[0] ? s_kai_arena : "(none)");
        }
        LeaveCriticalSection(&s_kai_lock);
    }
}

/* ---- the machines heard (for the log and a server's console): first frame, and quiet for PEER_QUIET_MS ---- */
/* 128 (2026-12-28; was 32): the public server had 38 machines at once, most of them only listing it. With the table full
 * they pushed each other out all the time, and a machine out of it is sent nothing until it is heard again (1-3 s). */
#define PEER_MAX 128
#define PEER_QUIET_MS 30000
/* ip/port: the path taken from this machine (the first heard; a broadcast-reachable one wins over a routed one, and
 * another takes over after LAN_FRESH_MS of silence on it); lan: that address is on a subnet our broadcast reaches;
 * path_at: the last frame on that path */
typedef struct { uint8_t mac[6]; uint32_t ip; unsigned short port; char via; DWORD first, last; unsigned long long rx, rx_bytes; int quiet;
                 int lan; DWORD path_at;
                 DWORD multi_at;               /* last frame from a second path: copies are then dropped by content */
                 /* ping (a server's statistics page, 2026-12-17): sent/answered counts, last and smoothed round trip */
                 unsigned ping_sent, ping_got; int rtt_last, rtt_avg; DWORD rtt_at; } LinkPeer;
static LinkPeer s_peer[PEER_MAX];
static CRITICAL_SECTION s_peer_lock;
static volatile LONG s_peer_ready;
static unsigned long long s_tx, s_tx_bytes;
static const char *peer_via(char v) { return v == 'k' ? "XLink Kai" : v == 'x' ? "xemu" : v == 'c' ? "an Xbox on the LAN" : "LAN"; }
/* Players attach logs to problem reports, so a machine shows as a short number made from its MAC address, never the
 * address itself or an IP address. nvlink_peers has both, for a server's own console. */
static void peer_line(const LinkPeer *p, const char *what, DWORD now)
{
    uint32_t h = 2166136261u;
    int k;
    for (k = 0; k < 6; k++) h = (h ^ p->mac[k]) * 16777619u;
    fprintf(stderr, "  [NVNET] peer %04X %s (%s)", (unsigned)((h >> 16) ^ h) & 0xFFFFu, what,
            p->via == 'l' && is_public_ip(p->ip) ? "public server" :
            p->via == 'l' && !p->lan ? "over a VPN" : peer_via(p->via));
    if (p->quiet) fprintf(stderr, " after %lu s, %llu frames\n", (unsigned long)((p->last - p->first) / 1000), p->rx);
    else fprintf(stderr, "\n");
    (void)now;
}
/* Every datagram of s_sock. Linux keeps what is sent to an address on the local network that nobody has in the socket's
 * send queue for the 3 s it looks for that machine; a full queue then made the next send wait, and the game with it, up
 * to 2.9 s at a time (a saved player who is off, 2026-12-30). So a send never waits; and when a quarter of the queue is
 * taken, an address not heard from in the last 3 s is left out, so the rest stays free for the players who are there
 * (without that, 80 of 100 of their frames were lost). Windows does not wait here. */
#define HEARD_MS 3000
static int link_send(const char *buf, int n, const struct sockaddr_in *to)
{
#if !defined(_WIN32)
    static int room, said, blind;               /* room: a quarter of the queue */
    int used = 0;
    if (!room) {
        int size = 0;
        socklen_t sl = sizeof size;
        room = getsockopt(s_sock, SOL_SOCKET, SO_SNDBUF, &size, &sl) == 0 && size > 0 ? size / 4 : 1 << 30;
    }
    if (!blind && ioctl(s_sock, TIOCOUTQ, &used) != 0) {   /* no way to tell: send as before, waiting */
        blind = 1;
        fprintf(stderr, "  [NVNET] the send queue cannot be read (error %d)\n", errno);
    }
    if (blind) return (int)sendto(s_sock, buf, n, 0, (const struct sockaddr *)to, sizeof *to);
    if (used > room && s_peer_ready) {
        DWORD now = GetTickCount();
        int i, heard = 0, broadcast = to->sin_addr.s_addr == htonl(INADDR_BROADCAST) ||
                                  (ntohl(to->sin_addr.s_addr) >> 24) == 127;   /* this PC itself */
        for (i = 0; i < s_ndest && !broadcast; i++)
            broadcast = !s_dest_uni[i] && s_dest[i].sin_addr.s_addr == to->sin_addr.s_addr;
        if (!broadcast) {
            EnterCriticalSection(&s_peer_lock);
            for (i = 0; i < PEER_MAX && !heard; i++)
                heard = s_peer[i].first && s_peer[i].ip == to->sin_addr.s_addr && s_peer[i].port == to->sin_port &&
                        now - s_peer[i].last <= HEARD_MS;
            LeaveCriticalSection(&s_peer_lock);
            if (!heard) {
                if (!said) { said = 1; fprintf(stderr, "  [NVNET] send queue filling (%d of %d bytes): addresses that do not answer are left out\n", used, room * 4); }
                return 0;
            }
        }
    }
#endif
    return (int)sendto(s_sock, buf, n, SEND_NOW, (const struct sockaddr *)to, sizeof *to);
}
/* 2: the machine is heard on a second path lately (the LAN and a VPN, two VPNs), so the caller drops a frame it
 * already delivered (frame_dup). Not the whole second path (2026-12-21): Wi-Fi does not retry broadcasts, so on a
 * Wi-Fi server the LAN copies were lost in runs while the VPN copies arrived and were dropped as "the second path",
 * and players were cut off in the middle of a match. Now each path fills the other's gaps. */
#define MULTI_MS 10000
static int peer_heard(const uint8_t *mac, const struct sockaddr_in *from, char via, int bytes)
{
    DWORD now = GetTickCount();
    int i, free_i = -1, old = 0, lan = from ? addr_on_lan(from->sin_addr.s_addr) : 1, remember = 0;
    if (!s_peer_ready) return 1;
    EnterCriticalSection(&s_peer_lock);
    for (i = 0; i < PEER_MAX; i++)
        if (s_peer[i].first && !memcmp(s_peer[i].mac, mac, 6)) break;
    if (i < PEER_MAX && via == 'l' && s_peer[i].via == 'l' && from &&
        (s_peer[i].ip != from->sin_addr.s_addr || s_peer[i].port != from->sin_port)) {
        s_peer[i].multi_at = now ? now : 1;
        if (now - s_peer[i].path_at < LAN_FRESH_MS && !(lan && !s_peer[i].lan)) {
            LeaveCriticalSection(&s_peer_lock);
            return 2;                           /* the path in use is fresh and no worse: keep it, deliver if new */
        }
        s_peer[i].ip = from->sin_addr.s_addr;   /* the old path went silent, or this one is the LAN: take it */
        s_peer[i].port = from->sin_port;
        s_peer[i].lan = lan;
        if (!s_peer[i].quiet) peer_line(&s_peer[i], "now on", now);
    }
    if (i < PEER_MAX) s_peer[i].path_at = now;
    for (i = 0; i < PEER_MAX; i++) {
        if (s_peer[i].first && !memcmp(s_peer[i].mac, mac, 6)) break;
        if (!s_peer[i].first && free_i < 0) free_i = i;
        if (now - s_peer[i].last > now - s_peer[old].last) old = i;
    }
    if (i == PEER_MAX) {
        i = free_i >= 0 ? free_i : old;
        memset(&s_peer[i], 0, sizeof s_peer[i]);
        memcpy(s_peer[i].mac, mac, 6);
        s_peer[i].first = now ? now : 1;
        s_peer[i].ip = from ? from->sin_addr.s_addr : 0;
        s_peer[i].port = from ? from->sin_port : 0;
        s_peer[i].via = via;
        s_peer[i].last = now;
        s_peer[i].lan = lan;
        s_peer[i].path_at = now;
        peer_line(&s_peer[i], "heard", now);
    } else if (s_peer[i].quiet) {
        s_peer[i].quiet = 0;
        s_peer[i].first = now ? now : 1;
        s_peer[i].rx = 0; s_peer[i].rx_bytes = 0;
        if (from) { s_peer[i].ip = from->sin_addr.s_addr; s_peer[i].port = from->sin_port; }
        s_peer[i].via = via;
        s_peer[i].lan = lan;
        s_peer[i].path_at = now;
        peer_line(&s_peer[i], "back", now);
    }
    s_peer[i].last = now;
    s_peer[i].rx++;
    s_peer[i].rx_bytes += (unsigned)bytes;
    if (via == 'l' && from && !lan)             /* over a routed VPN: remembered for the next start */
        remember = seen_add(from->sin_addr.s_addr, from->sin_port);
    i = s_peer[i].multi_at && now - s_peer[i].multi_at < MULTI_MS ? 2 : 1;
    LeaveCriticalSection(&s_peer_lock);
    if (remember) seen_save();
    return i;
}

/* A frame already delivered in the last DUP_MS (the same bytes from the same machine, its copy on the other path).
 * Receive thread only. A lost record only lets one copy through twice, which the game's own protocol survives. */
#define DUP_SLOTS 4096
#define DUP_MS 2000
static struct { unsigned long long h; DWORD at; } s_dup[DUP_SLOTS];
static unsigned long long s_dup_dropped;
static int frame_dup(const uint8_t *f, int n)
{
    unsigned long long h = 1469598103934665603ULL;
    DWORD now = GetTickCount();
    int k;
    for (k = 0; k < n; k++) { h ^= f[k]; h *= 1099511628211ULL; }
    h ^= (unsigned long long)n << 48;
    k = (int)(h & (DUP_SLOTS - 1));
    if (s_dup[k].h == h && s_dup[k].at && now - s_dup[k].at < DUP_MS) return 1;
    s_dup[k].h = h;
    s_dup[k].at = now ? now : 1;
    return 0;
}

/* "I'm here" to every single machine we send to, every HELLO_MS: a machine without a peer list (Android) hears of
 * us and answers us directly (peer_direct). Old builds drop it (not LINK_MAGIC). */
static void hello_tick(void)
{
    static DWORD last;
    struct sockaddr_in to[LINK_MAX_DEST];
    char msg[4 + 6];
    DWORD now = GetTickCount();
    int i, n = 0;
    if (s_sock == INVALID_SOCKET || !s_dest_ready || (last && now - last < HELLO_MS)) return;
    last = now ? now : 1;
    EnterCriticalSection(&s_dest_lock);
    for (i = 0; i < s_ndest; i++)
        if (s_dest_uni[i]) to[n++] = s_dest[i];
    LeaveCriticalSection(&s_dest_lock);
    memcpy(msg, HELLO_MAGIC, 4);
    memcpy(msg + 4, s_mac, 6);
    for (i = 0; i < n; i++)
        link_send(msg, (int)sizeof msg, &to[i]);
}

void nvlink_ping_enable(int on) { s_ping_on = on; }
void nvlink_set_say_handler(void (*cb)(const char *text)) { s_say_cb = cb; }

/* a server's message to everyone it plays with (macs: only to these machines): the number of machines it went to */
int nvlink_say_to(const char *text, const uint8_t (*macs)[6], int nmacs)
{
    static unsigned seq;
    struct sockaddr_in to[PEER_MAX];
    char msg[4 + 6 + 4 + SAY_MAX + 1];
    DWORD now = GetTickCount();
    int i, k, n = 0, len = text ? (int)strlen(text) : 0;
    if (s_sock == INVALID_SOCKET || !s_peer_ready || len <= 0) return 0;
    if (len > SAY_MAX) len = SAY_MAX;
    EnterCriticalSection(&s_peer_lock);
    for (i = 0; i < PEER_MAX; i++) {
        LinkPeer *p = &s_peer[i];
        if (!p->first || p->quiet || p->via != 'l' || !p->ip || now - p->last > 10000) continue;
        if (macs) {
            for (k = 0; k < nmacs && memcmp(macs[k], p->mac, 6); k++) {}
            if (k == nmacs) continue;
        }
        memset(&to[n], 0, sizeof to[n]);
        to[n].sin_family = AF_INET; to[n].sin_addr.s_addr = p->ip; to[n].sin_port = p->port;
        n++;
    }
    LeaveCriticalSection(&s_peer_lock);
    memcpy(msg, SAY_MAGIC, 4);
    memcpy(msg + 4, s_mac, 6);
    seq = seq ? seq + 1 : (now | 1u);
    memcpy(msg + 10, &seq, 4);
    memcpy(msg + 14, text, (size_t)len);
    for (k = 0; k < 3; k++)
        for (i = 0; i < n; i++)
            link_send(msg, 14 + len, &to[i]);
    return n;
}
int nvlink_say(const char *text) { return nvlink_say_to(text, NULL, 0); }

void nvlink_set_map_handler(void (*cb)(const uint8_t *msg, int n, const NvlinkAddr *from, int from_server)) { s_map_cb = cb; }
/* the machines played with in the last 10 s, as nvlink_say sends to */
int nvlink_players(NvlinkAddr *out, int max)
{
    DWORD now = GetTickCount();
    int i, n = 0;
    if (s_sock == INVALID_SOCKET || !s_peer_ready) return 0;
    EnterCriticalSection(&s_peer_lock);
    for (i = 0; i < PEER_MAX && n < max; i++) {
        LinkPeer *p = &s_peer[i];
        if (!p->first || p->quiet || p->via != 'l' || !p->ip || now - p->last > 10000) continue;
        out[n].ip = p->ip; out[n].port = p->port; n++;
    }
    LeaveCriticalSection(&s_peer_lock);
    return n;
}
void nvlink_own_mac(uint8_t mac[6]) { memcpy(mac, s_mac, 6); }
int nvlink_map_send(const NvlinkAddr *to, const void *msg, int n)
{
    struct sockaddr_in a;
    char b[1400];
    if (s_sock == INVALID_SOCKET || n <= 0 || n > (int)sizeof b - 4) return 0;
    memcpy(b, MAP_MAGIC, 4);
    memcpy(b + 4, msg, (size_t)n);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = to->ip; a.sin_port = to->port;
    return link_send(b, n + 4, &a) == n + 4;
}
static void map_heard(const char *buf, int n, const struct sockaddr_in *from)
{
    void (*cb)(const uint8_t *, int, const NvlinkAddr *, int) = s_map_cb;
    NvlinkAddr a;
    int srv, i, ok;
    if (!cb || n <= 4) return;
    a.ip = from->sin_addr.s_addr; a.port = from->sin_port;
    ok = srv = srv_known(from);
    if (!ok && s_peer_ready) {
        DWORD now = GetTickCount();
        EnterCriticalSection(&s_peer_lock);
        for (i = 0; i < PEER_MAX && !ok; i++)
            ok = s_peer[i].first && s_peer[i].ip == a.ip && s_peer[i].port == a.port && now - s_peer[i].last < 30000;
        LeaveCriticalSection(&s_peer_lock);
    }
    if (ok) cb((const uint8_t *)buf + 4, n - 4, &a, srv);
}

static void say_heard(const char *buf, int n, const struct sockaddr_in *from)
{
    static uint32_t last_seq;
    char text[SAY_MAX + 1];
    uint32_t seq;
    int i, o = 0;
    void (*cb)(const char *) = s_say_cb;
    if (!cb || n <= 14 || !srv_known(from))
        return;                               /* only a server that pings us */
    memcpy(&seq, buf + 10, 4);
    if (seq == last_seq) return;              /* the copies */
    last_seq = seq;
    n -= 14;
    if (n > SAY_MAX) n = SAY_MAX;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)buf[14 + i];
        text[o++] = c < 32 || c == 127 ? ' ' : (char)c;
    }
    text[o] = 0;
    cb(text);
}
static void ping_tick(void)
{
    static DWORD last;
    static unsigned seq;
    struct sockaddr_in to[PEER_MAX];
    LinkPeer *who[PEER_MAX];
    char msg[4 + 6 + 8];
    DWORD now = GetTickCount();
    int i, n = 0;
    if (!s_ping_on || s_sock == INVALID_SOCKET || !s_peer_ready || (last && now - last < PING_MS)) return;
    last = now ? now : 1;
    EnterCriticalSection(&s_peer_lock);
    for (i = 0; i < PEER_MAX; i++) {
        LinkPeer *p = &s_peer[i];
        if (!p->first || p->quiet || p->via != 'l' || !p->ip || now - p->last > 10000) continue;
        memset(&to[n], 0, sizeof to[n]);
        to[n].sin_family = AF_INET; to[n].sin_addr.s_addr = p->ip; to[n].sin_port = p->port;
        p->ping_sent++;
        who[n++] = p;
    }
    LeaveCriticalSection(&s_peer_lock);
    (void)who;
    memcpy(msg, PING_MAGIC, 4);
    memcpy(msg + 4, s_mac, 6);
    seq++;
    memcpy(msg + 10, &seq, 4);
    memcpy(msg + 14, &now, 4);
    for (i = 0; i < n; i++)
        link_send(msg, (int)sizeof msg, &to[i]);
}
static void pong_heard(const char *buf)
{
    DWORD now = GetTickCount(), sent;
    int i, rtt;
    memcpy(&sent, buf + 14, 4);
    rtt = (int)(now - sent);
    if (rtt < 0 || rtt > 10000 || !s_peer_ready) return;
    EnterCriticalSection(&s_peer_lock);
    for (i = 0; i < PEER_MAX; i++)
        if (s_peer[i].first && !memcmp(s_peer[i].mac, buf + 4, 6)) {
            LinkPeer *p = &s_peer[i];
            p->ping_got++;
            p->rtt_last = rtt;
            p->rtt_avg = p->rtt_at && now - p->rtt_at < 30000 ? (p->rtt_avg * 3 + rtt + 2) / 4 : rtt;
            p->rtt_at = now ? now : 1;
            break;
        }
    LeaveCriticalSection(&s_peer_lock);
}
/* a machine's ping by its MAC: 1 and the last/smoothed round trip in ms and the share of pings lost (percent) when
 * one was answered in the last 15 s; 0 when none (an old build, a machine through XLink Kai, or gone) */
int nvlink_peer_ping(const uint8_t mac[6], int *last_ms, int *avg_ms, int *loss_pct)
{
    DWORD now = GetTickCount();
    int i, ok = 0;
    if (!s_peer_ready) return 0;
    EnterCriticalSection(&s_peer_lock);
    for (i = 0; i < PEER_MAX; i++)
        if (s_peer[i].first && !memcmp(s_peer[i].mac, mac, 6)) {
            const LinkPeer *p = &s_peer[i];
            if (p->rtt_at && now - p->rtt_at < 15000) {
                if (last_ms) *last_ms = p->rtt_last;
                if (avg_ms) *avg_ms = p->rtt_avg;
                if (loss_pct) *loss_pct = p->ping_sent ? (int)(100 - (100ull * (p->ping_got < p->ping_sent ? p->ping_got : p->ping_sent)) / p->ping_sent) : 0;
                ok = 1;
            }
            break;
        }
    LeaveCriticalSection(&s_peer_lock);
    return ok;
}

/* Machines heard over a routed VPN lately (no broadcast of ours reaches them): sent every frame directly, unless a
 * destination already covers them (a VPN tool's peer list, the peers setting).
 * And the LAN's machines a frame is for (all of them for a broadcast one, a search or its answer): Wi-Fi sends a
 * broadcast once and never again, a frame to one machine until it is acknowledged. A server's answers by broadcast
 * alone were lost often enough on a handheld on Wi-Fi that its game left Available Games for a second about four times
 * a minute (2026-12-26). The broadcast still goes out, for machines not heard yet; the second copy to arrive is
 * dropped (frame_dup), or by the game's own protocol in older versions.
 * A frame for one machine heard this way goes to that machine only (2026-12-28): the public server sent every
 * player's frames to all 17 machines that had it in their list, playing or not, so 94% of what it sent was for
 * somebody else. Broadcast frames, and frames for a machine not heard (or heard another way), still go to all. */
static int peer_direct(const uint8_t *frame, struct sockaddr_in *out, int max)
{
    DWORD now = GetTickCount();
    int i, j, n = 0, only = -1;
    if (!s_peer_ready) return 0;
    EnterCriticalSection(&s_peer_lock);
    if (!(frame[0] & 1))
        for (i = 0; i < PEER_MAX && only < 0; i++) {
            const LinkPeer *p = &s_peer[i];
            if (p->first && !p->quiet && p->via == 'l' && p->ip && now - p->last <= PEER_QUIET_MS && !memcmp(frame, p->mac, 6))
                only = i;
        }
    for (i = 0; i < PEER_MAX && n < max; i++) {
        const LinkPeer *p = &s_peer[i];
        if (only >= 0 && i != only) continue;
        if (!p->first || p->quiet || p->via != 'l' || !p->ip || now - p->last > PEER_QUIET_MS)
            continue;
        /* a LAN machine is reached by our broadcasts, unless it listens on another port (a second copy on its PC) */
        if (p->lan && p->port == htons(s_port) && !(frame[0] & 1) && memcmp(frame, p->mac, 6) != 0)
            continue;
        for (j = 0; j < s_ndest; j++)
            if (s_dest[j].sin_addr.s_addr == p->ip && s_dest[j].sin_port == p->port) break;
        if (j < s_ndest) continue;
        memset(&out[n], 0, sizeof out[n]);
        out[n].sin_family = AF_INET;
        out[n].sin_addr.s_addr = p->ip;
        out[n].sin_port = p->port;
        n++;
    }
    LeaveCriticalSection(&s_peer_lock);
    return n;
}
static void peer_tick(void)
{
    static DWORD last;
    DWORD now = GetTickCount();
    int i;
    if (!s_peer_ready || now - last < 1000) return;
    last = now;
    EnterCriticalSection(&s_peer_lock);
    for (i = 0; i < PEER_MAX; i++)
        if (s_peer[i].first && !s_peer[i].quiet && now - s_peer[i].last > PEER_QUIET_MS) {
            s_peer[i].quiet = 1;
            peer_line(&s_peer[i], "went quiet", now);
        }
    LeaveCriticalSection(&s_peer_lock);
}
int nvlink_mac_ago(const uint8_t mac[6])
{
    DWORD now = GetTickCount();
    int i, ago = -1;
    if (!s_peer_ready) return -1;
    EnterCriticalSection(&s_peer_lock);
    for (i = 0; i < PEER_MAX; i++)
        if (s_peer[i].first && !memcmp(s_peer[i].mac, mac, 6)) { int a = (int)(now - s_peer[i].last); ago = a < 0 ? 0 : a; break; }
    LeaveCriticalSection(&s_peer_lock);
    return ago;
}
int nvlink_peers(char *out, int n)
{
    DWORD now = GetTickCount();
    int i, o = 0, k = 0;
    if (n <= 0) return 0;
    out[0] = 0;
    if (!s_peer_ready) return 0;
    EnterCriticalSection(&s_peer_lock);
    o += snprintf(out + o, n - o, "link: UDP port %u, sent %llu frames (%llu KB), %llu copies from a second path dropped\n",
                  s_port + (s_inst > 0 ? s_inst : 0), s_tx, s_tx_bytes / 1024, s_dup_dropped);
    for (i = 0; i < PEER_MAX && o < n - 200; i++) {
        const LinkPeer *p = &s_peer[i];
        if (!p->first) continue;
        k++;
        o += snprintf(out + o, n - o, "  %02X:%02X:%02X:%02X:%02X:%02X  %-9s ", p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4],
                      p->mac[5], peer_via(p->via));
        if (p->via != 'k' && is_public_ip(p->ip))
            o += snprintf(out + o, n - o, "public server  ");
        else if (p->via != 'k')
            o += snprintf(out + o, n - o, "%u.%u.%u.%u:%u  ", p->ip & 255, (p->ip >> 8) & 255, (p->ip >> 16) & 255, p->ip >> 24, ntohs(p->port));
        o += snprintf(out + o, n - o, "%s, %llu frames (%llu KB), last %lu s ago\n", p->quiet ? "quiet" : "active", p->rx,
                      p->rx_bytes / 1024, (unsigned long)((now - p->last) / 1000));
    }
    LeaveCriticalSection(&s_peer_lock);
    if (!k && o < n - 40) o += snprintf(out + o, n - o, "  (no other machine heard yet)\n");
    return k;
}

static void lan_seen(const uint8_t *src)
{
    DWORD now = GetTickCount();
    int i, old = 0;
    for (i = 0; i < (int)(sizeof s_lan_seen / sizeof s_lan_seen[0]); i++) {
        if (!memcmp(s_lan_seen[i].mac, src, 6)) { s_lan_seen[i].at = now; return; }
        if (now - s_lan_seen[i].at > now - s_lan_seen[old].at) old = i;
    }
    memcpy(s_lan_seen[old].mac, src, 6);
    s_lan_seen[old].at = now;
}

static int lan_fresh(const uint8_t *src)
{
    DWORD now = GetTickCount();
    int i;
    for (i = 0; i < (int)(sizeof s_lan_seen / sizeof s_lan_seen[0]); i++)
        if (!memcmp(s_lan_seen[i].mac, src, 6) && s_lan_seen[i].at && now - s_lan_seen[i].at < LAN_FRESH_MS)
            return 1;
    return 0;
}

/* A free UDP port, s_port + k (k = 0..INST_MAX-1), bound without SO_REUSEADDR: with it two copies on one PC (a
 * server and a game, 2026-12-15) both bound 30740, and Windows hands each unicast datagram (the replies over a VPN, a
 * peer's direct frames) to one of them only. The probe socket is closed again; nvlink_open binds the same port. */
#define INST_MAX 8
static void port_from_env(void)
{
    const char *p = getenv("RECOMP_NET_PORT");
    if (p && atoi(p) > 0 && atoi(p) < 65536 - INST_MAX)
        s_port = (unsigned short)atoi(p);
}
static int port_free(unsigned short port)
{
    struct sockaddr_in me;
    SOCKET t = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    int ok;
    if (t == INVALID_SOCKET) return 0;
#if defined(_WIN32)
    {   BOOL on = TRUE;                         /* no stealing from a socket bound with SO_REUSEADDR either */
        setsockopt(t, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&on, sizeof on); }
#endif
    memset(&me, 0, sizeof me);
    me.sin_family = AF_INET;
    me.sin_addr.s_addr = htonl(INADDR_ANY);
    me.sin_port = htons(port);
    ok = bind(t, (struct sockaddr *)&me, sizeof me) == 0;
    closesocket(t);
    return ok;
}
int nvlink_instance(void)
{
    if (s_inst < 0) {
        int k;
#if defined(_WIN32)
        WSADATA wd;
        if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) { s_inst = 0; return 0; }
#endif
        port_from_env();
        for (k = 0; k < INST_MAX && !port_free((unsigned short)(s_port + k)); k++) {}
        s_inst = k < INST_MAX ? k : 0;
        if (s_inst > 0)
            fprintf(stderr, "  [NVNET] another copy on this PC has UDP port %u: this one is copy %d (port %u, its own MAC)\n",
                    s_port, s_inst + 1, s_port + s_inst);
    }
    return s_inst;
}

/* Real Xbox consoles on the LAN (2026-12-20, issue #47; the reporter's h2bridge.py did this beside the server): a
 * console speaks System Link as raw Ethernet (IPv4 UDP port 3074), not as frames in our UDP datagrams. With
 * RECOMP_NET_CONSOLES set (1 or auto: the interface of the default route; else an interface name, e.g. eth0), Linux
 * opens a raw socket on that interface: System Link frames heard on it come in like a LAN player's, and every System
 * Link frame this machine sends also goes out on it as it is. The kernel filter passes only UDP 3074, so the LAN's
 * other traffic costs nothing. Promiscuous mode while it is open (the kernel undoes it on close): after discovery a
 * console sends to this machine's own (virtual) MAC, which the card would drop. Needs CAP_NET_RAW (Docker:
 * cap_add NET_RAW with host networking; a service: setcap cap_net_raw+ep). The console only accepts traffic keyed
 * with the retail System Link key, which the setting that turns this on also selects (the kernel's XboxLANKey). */
/* An IPv4 UDP frame to or from port 3074: System Link (what a console sends and accepts) */
static int raw_is_syslink(const uint8_t *f, int n)
{
    int ihl;
    unsigned sp, dp;
    if (n < 42 || f[12] != 0x08 || f[13] != 0x00 || f[23] != 17) return 0;
    ihl = (f[14] & 0x0F) * 4;
    if (ihl < 20 || n < 14 + ihl + 4) return 0;
    sp = ((unsigned)f[14 + ihl] << 8) | f[15 + ihl];
    dp = ((unsigned)f[16 + ihl] << 8) | f[17 + ihl];
    return sp == 3074 || dp == 3074;
}
/* Console frames that reach this program through its own UDP socket from this machine: "XBLC" + the frame. The
 * Linux game's helper (h2_console_link: it holds the raw-socket right the game, inside its read-only AppImage,
 * cannot) and the Windows Npcap reader (below) send them. "XBLC" alone is the helper's "I'm here" (every 2 s): frames
 * for the LAN go back to that address as "XBLC" + the frame. */
#define CON_MAGIC "XBLC"
static struct sockaddr_in s_con_helper;
static volatile DWORD s_con_helper_at;
static unsigned long s_con_in, s_con_out;
#if defined(NVL_RAW_LAN)
static int s_raw = -1;
static int raw_default_iface(char *out, size_t n)
{
    char line[256], name[64];
    unsigned long dst, gw, flags;
    FILE *f = fopen("/proc/net/route", "r");
    int ok = 0;
    if (!f) return 0;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "%63s %lx %lx %lx", name, &dst, &gw, &flags) == 4 && dst == 0 && (flags & 1)) {
            snprintf(out, n, "%s", name); ok = 1; break;
        }
    fclose(f);
    return ok;
}
static void raw_open(void)
{
    /* tcpdump -dd "ip and udp port 3074": IPv4, UDP, first fragment, source or destination port 3074 */
    static struct sock_filter prog[] = {
        { 0x28, 0, 0, 0x0000000C }, { 0x15, 0, 10, 0x00000800 }, { 0x30, 0, 0, 0x00000017 }, { 0x15, 0, 8, 0x00000011 },
        { 0x28, 0, 0, 0x00000014 }, { 0x45, 6, 0, 0x00001FFF }, { 0xB1, 0, 0, 0x0000000E }, { 0x48, 0, 0, 0x0000000E },
        { 0x15, 2, 0, 0x00000C02 }, { 0x48, 0, 0, 0x00000010 }, { 0x15, 0, 1, 0x00000C02 }, { 0x06, 0, 0, 0x00040000 },
        { 0x06, 0, 0, 0x00000000 },
    };
    struct sock_fprog fp = { (unsigned short)(sizeof prog / sizeof prog[0]), prog };
    struct sockaddr_ll ll;
    struct packet_mreq mr;
    const char *e = getenv("RECOMP_NET_CONSOLES");
    char ifn[64];
    int fd, idx;
    if (!e || !*e || !strcmp(e, "0")) return;
    if (!strcmp(e, "1") || !strcmp(e, "auto")) {
        if (!raw_default_iface(ifn, sizeof ifn)) {
            fprintf(stderr, "  [NVNET] consoles on the LAN: no default route to find the LAN card; set the interface name\n");
            return;
        }
    } else snprintf(ifn, sizeof ifn, "%s", e);
    idx = (int)if_nametoindex(ifn);
    if (!idx) { fprintf(stderr, "  [NVNET] consoles on the LAN: no interface %s\n", ifn); return; }
    fd = socket(AF_PACKET, SOCK_RAW, htons(0x0003 /* ETH_P_ALL */));
    if (fd < 0) {
        char self[1024], h[1100], *sl;
        ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
        int err = errno, helper = 0;
        if (n > 0) {
            self[n] = 0;
            if ((sl = strrchr(self, '/')) != NULL) *sl = 0;
            snprintf(h, sizeof h, "%s/h2_console_link", self);
            helper = access(h, X_OK) == 0;
        }
        if (helper)                             /* the Linux game: its helper holds the right instead */
            fprintf(stderr, "  [NVNET] consoles on the LAN: starting h2_console_link (this program has no raw-socket right)\n");
        else
            fprintf(stderr, "  [NVNET] consoles on the LAN: off, no raw socket here (%s): it needs CAP_NET_RAW "
                            "(Docker: cap_add NET_RAW and network_mode host; a service: setcap cap_net_raw+ep)\n", strerror(err));
        return;
    }
    memset(&ll, 0, sizeof ll);
    ll.sll_family = AF_PACKET; ll.sll_protocol = htons(0x0003); ll.sll_ifindex = idx;
    if (setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &fp, sizeof fp) < 0 || bind(fd, (struct sockaddr *)&ll, sizeof ll) < 0) {
        fprintf(stderr, "  [NVNET] consoles on the LAN: off, %s could not be opened (%s)\n", ifn, strerror(errno));
        close(fd);
        return;
    }
    memset(&mr, 0, sizeof mr);
    mr.mr_ifindex = idx; mr.mr_type = PACKET_MR_PROMISC;
    if (setsockopt(fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr, sizeof mr) < 0)
        fprintf(stderr, "  [NVNET] consoles on the LAN: promiscuous mode refused (%s): consoles may find games but not join\n", strerror(errno));
    s_raw = fd;
    fprintf(stderr, "  [NVNET] consoles on the LAN: on, System Link frames (UDP 3074) on %s%s\n", ifn,
            (getenv("RECOMP_XBOX_TITLE_LAN_KEY") && getenv("RECOMP_XBOX_TITLE_LAN_KEY")[0] == '1' && getenv("RECOMP_XBOX_TITLE_KEYS")) ||
            getenv("RECOMP_XBOX_LAN_KEY") ? "" : "; no retail System Link key (data/Identity): consoles will not accept this machine's games");
}
static void raw_send(const uint8_t *frame, int len)
{
    if (s_raw >= 0 && raw_is_syslink(frame, len) && send(s_raw, frame, (size_t)len, 0) == len)
        s_con_out++;
}
/* The Linux game runs from inside its AppImage (read-only), so it cannot be given the raw-socket right itself. Its
 * helper h2_console_link (beside the game in usr/bin) is copied to the install folder's data/ and given the right
 * once (pkexec setcap: the desktop asks for the password once; after an update that changed the helper, once more);
 * the game starts it and they talk through this program's UDP socket (CON_MAGIC). Without a password prompt (Steam
 * Deck Game Mode) the log gives the one command to run. */
static int helper_same(const char *a, const char *b)
{
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    int same = fa && fb, ca, cb;
    while (same) { ca = getc(fa); cb = getc(fb); if (ca != cb) same = 0; else if (ca == EOF) break; }
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    return same;
}
static int helper_copy(const char *src, const char *dst)
{
    char tmp[1100];
    FILE *fi, *fo;
    int c;
    if (helper_same(src, dst)) return 1;
    snprintf(tmp, sizeof tmp, "%s.tmp", dst);
    if (!(fi = fopen(src, "rb"))) return 0;
    if (!(fo = fopen(tmp, "wb"))) { fclose(fi); return 0; }
    while ((c = getc(fi)) != EOF) putc(c, fo);
    fclose(fi);
    if (fclose(fo) != 0 || chmod(tmp, 0755) != 0 || rename(tmp, dst) != 0) { unlink(tmp); return 0; }
    return 1;
}
static int helper_run(char *const argv[], int wait_ms)
{
    pid_t pid = fork(), r;
    int st = 0, waited = 0;
    if (pid < 0) return -1;
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) { dup2(fd, 0); if (fd > 2) close(fd); }
        execv(argv[0], argv);
        _exit(127);
    }
    for (;;) {
        r = waitpid(pid, &st, wait_ms < 0 ? 0 : WNOHANG);
        if (r == pid) return WIFEXITED(st) ? WEXITSTATUS(st) : 128;
        if (r < 0) return -1;
        if (wait_ms >= 0 && waited >= wait_ms) return -2;   /* still running */
        usleep(100000); waited += 100;
    }
}
static void *helper_thread(void *unused)
{
    char self[1024], src[1100], dst[1100], port[16], *sl;
    const char *dir = getenv("H2_DIR"), *e = getenv("RECOMP_NET_CONSOLES");
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    int tried = 0, r;
    (void)unused;
    if (n <= 0) return NULL;
    self[n] = 0;
    if ((sl = strrchr(self, '/')) != NULL) *sl = 0;
    snprintf(src, sizeof src, "%s/h2_console_link", self);
    if (access(src, X_OK) != 0) {
        fprintf(stderr, "  [NVNET] consoles on the LAN: off (no raw-socket right, and no h2_console_link beside the program)\n");
        return NULL;
    }
    if (dir && *dir) {
        snprintf(dst, sizeof dst, "%s/data/h2_console_link", dir);
        if (!helper_copy(src, dst)) { fprintf(stderr, "  [NVNET] consoles on the LAN: off, h2_console_link could not be copied to %s/data\n", dir); return NULL; }
    } else snprintf(dst, sizeof dst, "%s", src);
    snprintf(port, sizeof port, "%d", s_port + s_inst);
    for (;;) {
        char *argv[] = { dst, (char *)(e && strcmp(e, "1") ? e : "auto"), port, NULL };
        r = helper_run(argv, -1);              /* runs until the game ends, or exits at once without the right */
        if (r == 3 && !tried) {                /* no raw-socket right yet: ask once */
            char *pk[] = { (char *)"/usr/bin/pkexec", (char *)"/usr/sbin/setcap", (char *)"cap_net_raw+ep", dst, NULL };
            char *pk2[] = { (char *)"/usr/bin/pkexec", (char *)"/sbin/setcap", (char *)"cap_net_raw+ep", dst, NULL };
            tried = 1;
            fprintf(stderr, "  [NVNET] consoles on the LAN: asking for the password once, to let h2_console_link reach the LAN card\n");
            if (helper_run(access("/usr/sbin/setcap", X_OK) == 0 ? pk : pk2, -1) == 0) continue;
            fprintf(stderr, "  [NVNET] consoles on the LAN: off; to turn it on, run once in a terminal:\n"
                            "      sudo setcap cap_net_raw+ep \"%s\"\n", dst);
            return NULL;
        }
        if (r == 3 || r == 2 || r == 127 || r < 0) {
            fprintf(stderr, "  [NVNET] consoles on the LAN: off, h2_console_link stopped (%d)\n", r);
            return NULL;
        }
        sleep(5);                              /* it ended (the LAN card went away): start it again */
    }
}
static void con_helper_start(void)
{
    const char *e = getenv("RECOMP_NET_CONSOLES");
    pthread_t t;
    if (!e || !*e || !strcmp(e, "0")) return;
    if (pthread_create(&t, NULL, helper_thread, NULL) == 0) pthread_detach(t);
}
#endif

#if defined(_WIN32)
/* Windows: raw Ethernet needs Npcap (https://npcap.com, free for players; it cannot be shipped with the game). When
 * it is installed, wpcap.dll is loaded from System32\Npcap: the LAN card of the default route (or RECOMP_NET_CONSOLES=
 * the adapter's {GUID}) is opened promiscuous with the filter "udp port 3074"; a thread hands each frame heard to this
 * program's own socket (CON_MAGIC, above) and frames for the LAN go out with pcap_sendpacket. Without Npcap the log
 * and the setting's help say where to get it. */
typedef struct { unsigned bf_len; void *bf_insns; } nvl_bpf;
typedef struct { long tv_sec, tv_usec; unsigned caplen, len; } nvl_pkthdr;
static void *(__cdecl *p_open_live)(const char *, int, int, int, char *);
static int (__cdecl *p_compile)(void *, nvl_bpf *, const char *, int, unsigned);
static int (__cdecl *p_setfilter)(void *, nvl_bpf *);
static void (__cdecl *p_freecode)(nvl_bpf *);
static int (__cdecl *p_next_ex)(void *, nvl_pkthdr **, const unsigned char **);
static int (__cdecl *p_sendpacket)(void *, const unsigned char *, int);
static int (__cdecl *p_setdirection)(void *, int);
static void *s_pcap;
static DWORD WINAPI pcap_thread(LPVOID unused)
{
    SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in me;
    char buf[4 + NVLINK_MAX_FRAME];
    (void)unused;
    memset(&me, 0, sizeof me);
    me.sin_family = AF_INET; me.sin_addr.s_addr = htonl(INADDR_LOOPBACK); me.sin_port = htons((unsigned short)(s_port + s_inst));
    memcpy(buf, CON_MAGIC, 4);
    for (;;) {
        nvl_pkthdr *h; const unsigned char *d;
        int r = p_next_ex(s_pcap, &h, &d);
        if (r < 0) { fprintf(stderr, "  [NVNET] consoles on the LAN: Npcap stopped reading (%d)\n", r); break; }
        if (r == 0 || h->caplen < 14 || h->caplen > NVLINK_MAX_FRAME || !memcmp(d + 6, s_mac, 6) ||
            !raw_is_syslink(d, (int)h->caplen)) continue;
        memcpy(buf + 4, d, h->caplen);
        sendto(u, buf, 4 + (int)h->caplen, 0, (const struct sockaddr *)&me, sizeof me);
    }
    closesocket(u);
    return 0;
}
static void pcap_start(void)
{
    const char *e = getenv("RECOMP_NET_CONSOLES");
    char dll[MAX_PATH], dev[160] = "", err[512] = "";
    HMODULE m;
    nvl_bpf prog;
    UINT n;
    if (!e || !*e || !strcmp(e, "0")) return;
    n = GetSystemDirectoryA(dll, MAX_PATH - 24);
    if (!n || n >= MAX_PATH - 24) return;
    strcat(dll, "\\Npcap\\wpcap.dll");
    m = LoadLibraryExA(dll, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) {
        fprintf(stderr, "  [NVNET] consoles on the LAN: off, Npcap is not installed (https://npcap.com): Windows needs it "
                        "to reach the LAN card; Xbox consoles cannot see this game without it\n");
        return;
    }
    p_open_live = (void *(__cdecl *)(const char *, int, int, int, char *))GetProcAddress(m, "pcap_open_live");
    p_compile = (int (__cdecl *)(void *, nvl_bpf *, const char *, int, unsigned))GetProcAddress(m, "pcap_compile");
    p_setfilter = (int (__cdecl *)(void *, nvl_bpf *))GetProcAddress(m, "pcap_setfilter");
    p_freecode = (void (__cdecl *)(nvl_bpf *))GetProcAddress(m, "pcap_freecode");
    p_next_ex = (int (__cdecl *)(void *, nvl_pkthdr **, const unsigned char **))GetProcAddress(m, "pcap_next_ex");
    p_sendpacket = (int (__cdecl *)(void *, const unsigned char *, int))GetProcAddress(m, "pcap_sendpacket");
    p_setdirection = (int (__cdecl *)(void *, int))GetProcAddress(m, "pcap_setdirection");
    if (!p_open_live || !p_compile || !p_setfilter || !p_freecode || !p_next_ex || !p_sendpacket) {
        fprintf(stderr, "  [NVNET] consoles on the LAN: off, this Npcap is too old\n");
        return;
    }
    if (e[0] == '{') snprintf(dev, sizeof dev, "\\Device\\NPF_%s", e);
    else {   /* the adapter the default route leaves by (a routing-table lookup: nothing is sent) */
        DWORD idx = 0;
        ULONG sz = 32768;
        IP_ADAPTER_ADDRESSES *aa = (IP_ADAPTER_ADDRESSES *)malloc(sz), *a;
        if (aa && GetBestInterface(htonl(0x01010101), &idx) == NO_ERROR &&
            GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, aa, &sz) == NO_ERROR)
            for (a = aa; a; a = a->Next)
                if (a->IfIndex == idx) { snprintf(dev, sizeof dev, "\\Device\\NPF_%s", a->AdapterName); break; }
        free(aa);
    }
    if (!dev[0]) { fprintf(stderr, "  [NVNET] consoles on the LAN: off, no LAN card with a default route\n"); return; }
    s_pcap = p_open_live(dev, 65536, 1 /* promiscuous */, 20, err);
    if (!s_pcap) { fprintf(stderr, "  [NVNET] consoles on the LAN: off, Npcap could not open the LAN card (%s)\n", err); return; }
    if (p_setdirection) p_setdirection(s_pcap, 1 /* PCAP_D_IN */);
    if (p_compile(s_pcap, &prog, "ip and udp port 3074", 1, 0xFFFFFFFFu) == 0) { p_setfilter(s_pcap, &prog); p_freecode(&prog); }
    CloseHandle(CreateThread(NULL, 0, pcap_thread, NULL, 0, NULL));
    fprintf(stderr, "  [NVNET] consoles on the LAN: on, System Link frames (UDP 3074) through Npcap%s\n",
            (getenv("RECOMP_XBOX_TITLE_LAN_KEY") && getenv("RECOMP_XBOX_TITLE_LAN_KEY")[0] == '1' && getenv("RECOMP_XBOX_TITLE_KEYS")) ||
            getenv("RECOMP_XBOX_LAN_KEY") ? "" : "; no retail System Link key (a console identity): consoles will not accept this game");
}
#endif

/* System Link frames for consoles on the LAN: the raw socket, the helper, or Npcap */
static void con_send(const uint8_t *frame, int len)
{
    if (!raw_is_syslink(frame, len)) return;
#if defined(NVL_RAW_LAN)
    if (s_raw >= 0) { raw_send(frame, len); return; }
#endif
#if defined(_WIN32)
    if (s_pcap) { if (p_sendpacket(s_pcap, frame, len) == 0) s_con_out++; return; }
#endif
    if (s_con_helper_at && GetTickCount() - s_con_helper_at < 10000 && s_sock != INVALID_SOCKET) {
        char buf[4 + NVLINK_MAX_FRAME];
        memcpy(buf, CON_MAGIC, 4);
        memcpy(buf + 4, frame, (size_t)len);
        if (link_send(buf, 4 + len, &s_con_helper) == 4 + len) s_con_out++;
    }
}

int nvlink_open(const uint8_t mac[6])
{
#if defined(_WIN32)
    WSADATA wd;
#endif
    if (!s_peer_ready) { InitializeCriticalSection(&s_peer_lock); InterlockedExchange(&s_peer_ready, 1); }
    if (!s_net_ready) { InitializeCriticalSection(&s_net_lock); InterlockedExchange(&s_net_ready, 1); }
    if (!s_dest_ready) { InitializeCriticalSection(&s_dest_lock); InterlockedExchange(&s_dest_ready, 1); }
    EnterCriticalSection(&s_peer_lock);
    seen_load();
    LeaveCriticalSection(&s_peer_lock);
    struct sockaddr_in me;
    BOOL on = TRUE;
    const char *p = getenv("RECOMP_NET_PORT");
    int i;

    memcpy(s_mac, mac, 6);
    (void)p;
    port_from_env();
#if defined(_WIN32)
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0)
        return -1;
#endif
    /* Not inheritable: a title that relaunches itself (XLaunchNewImage as a new
     * process) would hand this socket to its successor, keep the port bound
     * after it exits, and the frames sent to it would go to a socket nobody
     * reads. */
#if !defined(_WIN32)
    s_sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
    if (s_sock == INVALID_SOCKET)
        return -1;
#else
    s_sock = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, 0, WSA_FLAG_NO_HANDLE_INHERIT);
    if (s_sock == INVALID_SOCKET)
        return -1;
    SetHandleInformation((HANDLE)s_sock, HANDLE_FLAG_INHERIT, 0);
#endif
#if defined(_WIN32)
    setsockopt(s_sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&on, sizeof on);   /* one copy per port */
#endif
    setsockopt(s_sock, SOL_SOCKET, SO_BROADCAST, (const char *)&on, sizeof on);
    {   /* A datagram to a closed port (a peer not started yet, xemu between
         * restarts) makes Windows fail the socket's next receive with
         * WSAECONNRESET. Turn that report off: UDP has no connection. (Linux: an ICMP error reaches only
         * a connected UDP socket; this one never connects.) */
#if defined(_WIN32)
        BOOL off = FALSE;
        DWORD got = 0;
        WSAIoctl(s_sock, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &off, sizeof off, NULL, 0, &got, NULL, NULL);
#endif
    }
    memset(&me, 0, sizeof me);
    me.sin_family = AF_INET;
    me.sin_addr.s_addr = htonl(INADDR_ANY);
    nvlink_instance();
    for (;;) {
        me.sin_port = htons((unsigned short)(s_port + s_inst));
        if (bind(s_sock, (struct sockaddr *)&me, sizeof me) == 0) break;
        if (s_inst + 1 >= INST_MAX) {
            fprintf(stderr, "  [NVNET] cannot bind UDP port %u (error %d)\n", s_port + s_inst, WSAGetLastError());
            closesocket(s_sock); s_sock = INVALID_SOCKET;
            return -1;
        }
        s_inst++;                               /* taken since the probe: the next one */
    }
    static int ts_init;
    if (!ts_init) {
        const char *ts = getenv("RECOMP_NET_TAILSCALE"), *nb = getenv("RECOMP_NET_NETBIRD");
        InitializeCriticalSection(&s_ts_lock);
        s_ts_allowed = !ts || strcmp(ts, "0") != 0;
        s_nb_allowed = !nb || strcmp(nb, "0") != 0;
        ts_init = 1;
    }
    scan_dests();
    {
        const char *x = getenv("RECOMP_NET_XEMU");
        memset(&s_xemu, 0, sizeof s_xemu);
        if (x && *x) {
            char host[256], *colon;
            struct addrinfo hints, *res = NULL;
            strncpy(host, x, sizeof host - 1); host[sizeof host - 1] = 0;
            colon = strrchr(host, ':');
            if (colon && atoi(colon + 1) > 0 && atoi(colon + 1) < 65536) {
                *colon = 0;
                memset(&hints, 0, sizeof hints);
                hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
                if (getaddrinfo(host, NULL, &hints, &res) == 0 && res) {
                    s_xemu.sin_family = AF_INET;
                    s_xemu.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
                    s_xemu.sin_port = htons((unsigned short)atoi(colon + 1));
                    freeaddrinfo(res);
                }
            }
            fprintf(stderr, "  [NVNET] xemu peer: %s\n", s_xemu.sin_port ? "on (untagged frames, its udp backend)"
                                                                        : "RECOMP_NET_XEMU is not host:port, ignored");
        }
    }
    fprintf(stderr, "  [NVNET] link: UDP port %u, %d destination(s):", s_port + s_inst, s_ndest);
    for (i = 0; i < s_ndest; i++) {
        uint32_t a = ntohl(s_dest[i].sin_addr.s_addr);
        if (is_public_ip(s_dest[i].sin_addr.s_addr))
            fprintf(stderr, " (public server)");
        else if (s_dest_uni[i])                 /* another player's machine: never its address */
            fprintf(stderr, " (peer)");
        else
            fprintf(stderr, " %u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255);
    }
    fprintf(stderr, "\n");
    if (s_ts_allowed)
        fprintf(stderr, "  [NVNET] Tailscale: %s\n", (s_ts_up & VPN_TAILSCALE) ? "connected, looking for peers" : "not connected");
    if (s_nb_allowed && (s_ts_up & VPN_NETBIRD))
        fprintf(stderr, "  [NVNET] NetBird: connected, looking for peers\n");
    fprintf(stderr, "  [NVNET] players heard over a VPN without broadcast are answered directly%s\n",
            getenv("RECOMP_NET_PEERS") && *getenv("RECOMP_NET_PEERS") ? "; peers setting in use" : "");
    kai_open();
#if defined(NVL_RAW_LAN)
    raw_open();
    if (s_raw < 0) con_helper_start();
#endif
#if defined(_WIN32)
    pcap_start();
#endif
    return 0;
}

static volatile DWORD s_tx_t;   /* when the game last sent a frame (nvlink_sent_recent) */
int nvlink_sent_recent(unsigned ms) { DWORD t = s_tx_t; return t && GetTickCount() - t < ms; }

void nvlink_send(const uint8_t *frame, int len)
{
    s_tx++; s_tx_bytes += (unsigned)len; s_tx_t = GetTickCount();
    char buf[4 + NVLINK_MAX_FRAME];
    int i;
    if (s_sock == INVALID_SOCKET || len < 14 || len > NVLINK_MAX_FRAME)
        return;
    if (GetTickCount() - s_last_scan > 10000)
        scan_dests();
    memcpy(buf, LINK_MAGIC, 4);
    memcpy(buf + 4, frame, (size_t)len);
    for (i = 0; i < s_ndest; i++)
        link_send(buf, 4 + len, &s_dest[i]);
    {   /* players who found us over a routed VPN: answered directly */
        struct sockaddr_in direct[PEER_MAX];
        int nd = peer_direct(frame, direct, PEER_MAX);
        for (i = 0; i < nd; i++)
            link_send(buf, 4 + len, &direct[i]);
    }
    if (s_xemu.sin_port)
        link_send(buf + 4, len, &s_xemu);
    con_send(frame, len);
    if (s_kai != INVALID_SOCKET && s_kai_want && s_kai_state == NVLINK_KAI_CONNECTED) {
        memcpy(buf, "e;e;", 4);                 /* the same buffer: "e;e;" + the frame */
        sendto(s_kai, buf, 4 + len, SEND_NOW, (const struct sockaddr *)&s_kai_to, sizeof s_kai_to);
    }
}

int nvlink_last_from_xemu(void) { return s_last_xemu; }

void nvlink_send_xemu(const uint8_t *frame, int len)
{
    if (s_sock != INVALID_SOCKET && s_xemu.sin_port && len >= 14 && len <= NVLINK_MAX_FRAME)
        link_send((const char *)frame, len, &s_xemu);
}

int nvlink_recv(uint8_t *frame, int max, int timeout_ms)
{
    char buf[4 + NVLINK_MAX_FRAME];
    fd_set rs;
    struct timeval tv;
    int n;

    if (s_sock == INVALID_SOCKET) { Sleep((DWORD)timeout_ms); return 0; }
    kai_tick();
    peer_tick();
    hello_tick();
    ping_tick();
    FD_ZERO(&rs); FD_SET(s_sock, &rs);
    if (s_kai != INVALID_SOCKET) FD_SET(s_kai, &rs);
    tv.tv_sec = timeout_ms / 1000; tv.tv_usec = (timeout_ms % 1000) * 1000;
    {   /* nfds: ignored by Windows, the highest descriptor + 1 elsewhere */
        int top = (int)(s_kai != INVALID_SOCKET && s_kai > s_sock ? s_kai : s_sock);
#if defined(NVL_RAW_LAN)
        if (s_raw >= 0) { FD_SET(s_raw, &rs); if (s_raw > top) top = s_raw; }
#endif
        if (select(top + 1, &rs, NULL, NULL, &tv) <= 0)
            return 0;
    }
#if defined(NVL_RAW_LAN)
    if (s_raw >= 0 && FD_ISSET(s_raw, &rs)) {   /* a console on the LAN */
        struct sockaddr_ll from;
        socklen_t fl = sizeof from;
        n = (int)recvfrom(s_raw, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (n >= 14 && from.sll_pkttype != PACKET_OUTGOING && raw_is_syslink((const uint8_t *)buf, n) &&
            memcmp(buf + 6, s_mac, 6) != 0 && peer_heard((const uint8_t *)buf + 6, NULL, 'c', n)) {
            s_con_in++;
            lan_seen((const uint8_t *)buf + 6);
            s_last_xemu = 0;
            if (n > max) n = max;
            memcpy(frame, buf, (size_t)n);
            return n;
        }
        if (!FD_ISSET(s_sock, &rs) && !(s_kai != INVALID_SOCKET && FD_ISSET(s_kai, &rs)))
            return 0;
    }
#endif
    if (s_kai != INVALID_SOCKET && FD_ISSET(s_kai, &rs)) {
        struct sockaddr_in from;
        nvl_socklen fl = sizeof from;
        n = recvfrom(s_kai, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (n > 0 && from.sin_addr.s_addr == s_kai_to.sin_addr.s_addr && from.sin_port == s_kai_to.sin_port) {
            s_kai_heard = GetTickCount();
            if (n >= 4 + 14 && !memcmp(buf, "e;e;", 4)) {
                if (s_kai_want && s_kai_state == NVLINK_KAI_CONNECTED &&
                    memcmp(buf + 4 + 6, s_mac, 6) != 0 &&        /* not our own */
                    !lan_fresh((const uint8_t *)buf + 4 + 6)) {  /* not a player the LAN already brings */
                    if (!memcmp(buf + 4, s_mac, 6)) {        /* to us, not a broadcast: playing with them */
                        DWORD now = GetTickCount();
                        s_kai_play = now ? now : 1u;         /* never in the future (| 1 was, by 1 ms) */
                    }
                    n -= 4;
                    peer_heard((const uint8_t *)buf + 4 + 6, NULL, 'k', n);
                    if (n > max) n = max;
                    memcpy(frame, buf + 4, (size_t)n);
                    s_last_xemu = 0;
                    return n;
                }
            } else {
                kai_text(buf, n);
            }
        }
        if (!FD_ISSET(s_sock, &rs))
            return 0;
    }
    int off = 4;
    struct sockaddr_in from;
    s_last_xemu = 0;
    {
        nvl_socklen fl = sizeof from;
        n = recvfrom(s_sock, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (n == 4 + 6 + 8 && !memcmp(buf, PING_MAGIC, 4)) {   /* a server's ping: echoed with our MAC */
            if (memcmp(buf + 4, s_mac, 6) != 0) {
                srv_pinged(&from);
                memcpy(buf, PONG_MAGIC, 4);
                memcpy(buf + 4, s_mac, 6);
                link_send(buf, n, &from);
            }
            return 0;
        }
        if (n == 4 + 6 + 8 && !memcmp(buf, PONG_MAGIC, 4)) { pong_heard(buf); return 0; }
        if (n > 14 && !memcmp(buf, SAY_MAGIC, 4)) { say_heard(buf, n, &from); return 0; }
        if (n > 4 && !memcmp(buf, MAP_MAGIC, 4)) { map_heard(buf, n, &from); return 0; }
        if (n >= 4 && !memcmp(buf, CON_MAGIC, 4) && from.sin_addr.s_addr == htonl(INADDR_LOOPBACK)) {
            if (n == 4) {                       /* the helper's "I'm here" */
                if (!s_con_helper_at) fprintf(stderr, "  [NVNET] consoles on the LAN: on, through h2_console_link\n");
                s_con_helper = from;
                s_con_helper_at = GetTickCount() | 1u;
                return 0;
            }
            n -= 4;                             /* a console's frame */
            if (n < 14 || !raw_is_syslink((const uint8_t *)buf + 4, n) || !memcmp(buf + 4 + 6, s_mac, 6) ||
                !peer_heard((const uint8_t *)buf + 4 + 6, NULL, 'c', n))
                return 0;
            s_con_in++;
            lan_seen((const uint8_t *)buf + 4 + 6);
            if (n > max) n = max;
            memcpy(frame, buf + 4, (size_t)n);
            return n;
        }
        if (n == 4 + 6 && !memcmp(buf, HELLO_MAGIC, 4)) {   /* "I'm here": a machine to answer, not a frame */
            if (memcmp(buf + 4, s_mac, 6) != 0)
                peer_heard((const uint8_t *)buf + 4, &from, 'l', 0);
            return 0;
        }
        if (n >= 14 && s_xemu.sin_port && from.sin_port == s_xemu.sin_port &&
            from.sin_addr.s_addr == s_xemu.sin_addr.s_addr && memcmp(buf, LINK_MAGIC, 4) != 0)
            off = 0;                            /* xemu's udp backend: a bare frame */
        else if (n < 4 + 14 || memcmp(buf, LINK_MAGIC, 4) != 0)
            return 0;
    }
    n -= off;
    s_last_xemu = off == 0;
    if (memcmp(buf + off + 6, s_mac, 6) == 0)   /* our own, looped back */
        return 0;
    {   int ph = peer_heard((const uint8_t *)buf + off + 6, &from, off == 0 ? 'x' : 'l', n);
        int dup = off != 0 && frame_dup((const uint8_t *)buf + off, n);   /* every frame recorded, the first copy too */
        /* an address lookup (ARP) asked again within the 2 s is byte for byte the same: a real retry, let through */
        int arp = n >= 14 && (uint8_t)buf[off + 12] == 0x08 && (uint8_t)buf[off + 13] == 0x06;
        if (!ph || (dup && (ph == 2 || !arp))) {
            s_dup_dropped++;
            return 0;                           /* this machine's frame again: its other path, or its direct copy */
        }
    }
    lan_seen((const uint8_t *)buf + off + 6);
    if (n > max) n = max;
    memcpy(frame, buf + off, (size_t)n);
    return n;
}

#else   /* other hosts: not yet */
#include <stdint.h>
#include "nvnet_link.h"
int  nvlink_open(const uint8_t mac[6]) { (void)mac; return -1; }
int  nvlink_instance(void) { return 0; }
void nvlink_send(const uint8_t *frame, int len) { (void)frame; (void)len; }
int  nvlink_sent_recent(unsigned ms) { (void)ms; return 0; }
void nvlink_set_say_handler(void (*cb)(const char *text)) { (void)cb; }
int  nvlink_say(const char *text) { (void)text; return 0; }
int  nvlink_say_to(const char *text, const uint8_t (*macs)[6], int n) { (void)text; (void)macs; (void)n; return 0; }
void nvlink_set_map_handler(void (*cb)(const uint8_t *msg, int n, const NvlinkAddr *from, int from_server)) { (void)cb; }
int  nvlink_players(NvlinkAddr *out, int max) { (void)out; (void)max; return 0; }
void nvlink_own_mac(uint8_t mac[6]) { (void)mac; }
int  nvlink_map_send(const NvlinkAddr *to, const void *msg, int n) { (void)to; (void)msg; (void)n; return 0; }
int  nvlink_recv(uint8_t *frame, int max, int timeout_ms) { (void)frame; (void)max; (void)timeout_ms; return 0; }
int  nvlink_last_from_xemu(void) { return 0; }
void nvlink_send_xemu(const uint8_t *frame, int len) { (void)frame; (void)len; }
int  nvlink_peers(char *out, int n) { if (n > 0) out[0] = 0; return 0; }
int  nvlink_kai_status(char *arena, int n) { if (arena && n > 0) arena[0] = 0; return NVLINK_KAI_OFF; }
void nvlink_kai_enable(int on) { (void)on; }
void nvlink_close(void) { }
void nvlink_set_extra_peers(const char *peers) { (void)peers; }
void nvlink_set_public_peers(const char *peers) { (void)peers; }
void nvlink_ping_enable(int on) { (void)on; }
int  nvlink_peer_ping(const uint8_t mac[6], int *last_ms, int *avg_ms, int *loss_pct) { (void)mac; (void)last_ms; (void)avg_ms; (void)loss_pct; return 0; }
#endif
