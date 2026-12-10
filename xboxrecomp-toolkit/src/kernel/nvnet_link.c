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
 * One path per machine: a machine heard on two paths (the LAN and a VPN) is taken
 * from the first only while it stays fresh (LAN_FRESH_MS), a broadcast path before a
 * routed one, so no frame is delivered twice.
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

static SOCKET s_sock = INVALID_SOCKET;
static struct sockaddr_in s_dest[LINK_MAX_DEST];
static int s_ndest;
static uint8_t s_mac[6];
static unsigned short s_port = 30740;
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
            if (vpn_find_exe("Tailscale", "tailscale", exe, sizeof exe)) {
                char *json = ts_run(exe);
                k = 0;
                if (json) { k = ts_parse(json, ip + n, TS_MAX_PEERS - n); free(json); }
                n += k;
                if (k != last_ts) fprintf(stderr, "  [NVNET] Tailscale: %d online peer(s)\n", k);
                last_ts = k;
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

static void add_dest(uint32_t addr_be, unsigned short port)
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
    s_ndest++;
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
    ts_seen(ts_up);
    if (s_ndest == 0)
        add_dest(htonl(INADDR_BROADCAST), s_port);
    if (peers && *peers) {
        char buf[1024], *tok, *ctx = NULL;
        strncpy(buf, peers, sizeof buf - 1); buf[sizeof buf - 1] = 0;
        for (tok = strtok_s(buf, ",; ", &ctx); tok; tok = strtok_s(NULL, ",; ", &ctx)) {
            char *colon = strrchr(tok, ':');
            unsigned short port = s_port;
            struct addrinfo hints, *res = NULL;
            if (colon) { *colon = 0; port = (unsigned short)atoi(colon + 1); }
            memset(&hints, 0, sizeof hints);
            hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
            if (getaddrinfo(tok, NULL, &hints, &res) == 0 && res) {
                add_dest(((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr, port);
                freeaddrinfo(res);
            }
        }
    }
    {
        int i;
        EnterCriticalSection(&s_ts_lock);
        for (i = 0; i < s_ts_n; i++)
            add_dest(s_ts_ip[i], s_port);
        LeaveCriticalSection(&s_ts_lock);
    }
    s_last_scan = GetTickCount();
}

/* ---- XLink Kai (DDS) ------------------------------------------------------ */

static void kai_send_text(const char *s)
{
    if (s_kai != INVALID_SOCKET)
        sendto(s_kai, s, (int)strlen(s), 0, (const struct sockaddr *)&s_kai_to, sizeof s_kai_to);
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
#define PEER_MAX 32
#define PEER_QUIET_MS 30000
/* ip/port: the path taken from this machine (the first heard; a broadcast-reachable one wins over a routed one, and
 * another takes over after LAN_FRESH_MS of silence on it); lan: that address is on a subnet our broadcast reaches;
 * path_at: the last frame on that path */
typedef struct { uint8_t mac[6]; uint32_t ip; unsigned short port; char via; DWORD first, last; unsigned long long rx, rx_bytes; int quiet;
                 int lan; DWORD path_at; } LinkPeer;
static LinkPeer s_peer[PEER_MAX];
static CRITICAL_SECTION s_peer_lock;
static volatile LONG s_peer_ready;
static unsigned long long s_tx, s_tx_bytes;
static const char *peer_via(char v) { return v == 'k' ? "XLink Kai" : v == 'x' ? "xemu" : "LAN"; }
static void peer_line(const LinkPeer *p, const char *what, DWORD now)
{
    if (p->via == 'k')
        fprintf(stderr, "  [NVNET] peer %02X:%02X:%02X:%02X:%02X:%02X %s (through XLink Kai)", p->mac[0], p->mac[1], p->mac[2],
                p->mac[3], p->mac[4], p->mac[5], what);
    else
        fprintf(stderr, "  [NVNET] peer %02X:%02X:%02X:%02X:%02X:%02X %s (%s %u.%u.%u.%u:%u)", p->mac[0], p->mac[1], p->mac[2],
                p->mac[3], p->mac[4], p->mac[5], what, peer_via(p->via), p->ip & 255, (p->ip >> 8) & 255, (p->ip >> 16) & 255,
                p->ip >> 24, ntohs(p->port));
    if (p->quiet) fprintf(stderr, " after %lu s, %llu frames\n", (unsigned long)((p->last - p->first) / 1000), p->rx);
    else fprintf(stderr, "\n");
    (void)now;
}
/* 0: the same machine's frame on a second path (the LAN and a VPN, two VPNs): dropped, so nothing arrives twice */
static int peer_heard(const uint8_t *mac, const struct sockaddr_in *from, char via, int bytes)
{
    DWORD now = GetTickCount();
    int i, free_i = -1, old = 0, lan = from ? addr_on_lan(from->sin_addr.s_addr) : 1;
    if (!s_peer_ready) return 1;
    EnterCriticalSection(&s_peer_lock);
    for (i = 0; i < PEER_MAX; i++)
        if (s_peer[i].first && !memcmp(s_peer[i].mac, mac, 6)) break;
    if (i < PEER_MAX && via == 'l' && s_peer[i].via == 'l' && from &&
        (s_peer[i].ip != from->sin_addr.s_addr || s_peer[i].port != from->sin_port)) {
        if (now - s_peer[i].path_at < LAN_FRESH_MS && !(lan && !s_peer[i].lan)) {
            LeaveCriticalSection(&s_peer_lock);
            return 0;                           /* the path in use is fresh and no worse: drop this copy */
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
    LeaveCriticalSection(&s_peer_lock);
    return 1;
}

/* Machines heard over a routed VPN lately (no broadcast of ours reaches them): sent every frame directly, unless a
 * destination already covers them (a VPN tool's peer list, the peers setting). */
static int peer_direct(struct sockaddr_in *out, int max)
{
    DWORD now = GetTickCount();
    int i, j, n = 0;
    if (!s_peer_ready) return 0;
    EnterCriticalSection(&s_peer_lock);
    for (i = 0; i < PEER_MAX && n < max; i++) {
        const LinkPeer *p = &s_peer[i];
        if (!p->first || p->quiet || p->via != 'l' || p->lan || !p->ip || now - p->last > PEER_QUIET_MS)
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
int nvlink_peers(char *out, int n)
{
    DWORD now = GetTickCount();
    int i, o = 0, k = 0;
    if (n <= 0) return 0;
    out[0] = 0;
    if (!s_peer_ready) return 0;
    EnterCriticalSection(&s_peer_lock);
    o += snprintf(out + o, n - o, "link: UDP port %u, sent %llu frames (%llu KB)\n", s_port, s_tx, s_tx_bytes / 1024);
    for (i = 0; i < PEER_MAX && o < n - 200; i++) {
        const LinkPeer *p = &s_peer[i];
        if (!p->first) continue;
        k++;
        o += snprintf(out + o, n - o, "  %02X:%02X:%02X:%02X:%02X:%02X  %-9s ", p->mac[0], p->mac[1], p->mac[2], p->mac[3], p->mac[4],
                      p->mac[5], peer_via(p->via));
        if (p->via != 'k')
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

int nvlink_open(const uint8_t mac[6])
{
#if defined(_WIN32)
    WSADATA wd;
#endif
    if (!s_peer_ready) { InitializeCriticalSection(&s_peer_lock); InterlockedExchange(&s_peer_ready, 1); }
    if (!s_net_ready) { InitializeCriticalSection(&s_net_lock); InterlockedExchange(&s_net_ready, 1); }
    struct sockaddr_in me;
    BOOL on = TRUE;
    const char *p = getenv("RECOMP_NET_PORT");
    int i;

    memcpy(s_mac, mac, 6);
    if (p && atoi(p) > 0 && atoi(p) < 65536)
        s_port = (unsigned short)atoi(p);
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
    setsockopt(s_sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&on, sizeof on);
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
    me.sin_port = htons(s_port);
    if (bind(s_sock, (struct sockaddr *)&me, sizeof me) != 0) {
        fprintf(stderr, "  [NVNET] cannot bind UDP port %u (error %d)\n", s_port, WSAGetLastError());
        closesocket(s_sock); s_sock = INVALID_SOCKET;
        return -1;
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
    fprintf(stderr, "  [NVNET] link: UDP port %u, %d destination(s):", s_port, s_ndest);
    for (i = 0; i < s_ndest; i++) {
        uint32_t a = ntohl(s_dest[i].sin_addr.s_addr);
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
    return 0;
}

void nvlink_send(const uint8_t *frame, int len)
{
    s_tx++; s_tx_bytes += (unsigned)len;
    char buf[4 + NVLINK_MAX_FRAME];
    int i;
    if (s_sock == INVALID_SOCKET || len < 14 || len > NVLINK_MAX_FRAME)
        return;
    if (GetTickCount() - s_last_scan > 10000)
        scan_dests();
    memcpy(buf, LINK_MAGIC, 4);
    memcpy(buf + 4, frame, (size_t)len);
    for (i = 0; i < s_ndest; i++)
        sendto(s_sock, buf, 4 + len, 0, (const struct sockaddr *)&s_dest[i], sizeof s_dest[i]);
    {   /* players who found us over a routed VPN: answered directly */
        struct sockaddr_in direct[PEER_MAX];
        int nd = peer_direct(direct, PEER_MAX);
        for (i = 0; i < nd; i++)
            sendto(s_sock, buf, 4 + len, 0, (const struct sockaddr *)&direct[i], sizeof direct[i]);
    }
    if (s_xemu.sin_port)
        sendto(s_sock, buf + 4, len, 0, (const struct sockaddr *)&s_xemu, sizeof s_xemu);
    if (s_kai != INVALID_SOCKET && s_kai_want && s_kai_state == NVLINK_KAI_CONNECTED) {
        memcpy(buf, "e;e;", 4);                 /* the same buffer: "e;e;" + the frame */
        sendto(s_kai, buf, 4 + len, 0, (const struct sockaddr *)&s_kai_to, sizeof s_kai_to);
    }
}

int nvlink_last_from_xemu(void) { return s_last_xemu; }

void nvlink_send_xemu(const uint8_t *frame, int len)
{
    if (s_sock != INVALID_SOCKET && s_xemu.sin_port && len >= 14 && len <= NVLINK_MAX_FRAME)
        sendto(s_sock, (const char *)frame, len, 0, (const struct sockaddr *)&s_xemu, sizeof s_xemu);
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
    FD_ZERO(&rs); FD_SET(s_sock, &rs);
    if (s_kai != INVALID_SOCKET) FD_SET(s_kai, &rs);
    tv.tv_sec = timeout_ms / 1000; tv.tv_usec = (timeout_ms % 1000) * 1000;
    /* nfds: ignored by Windows, the highest descriptor + 1 elsewhere */
    if (select((int)((s_kai != INVALID_SOCKET && s_kai > s_sock ? s_kai : s_sock) + 1), &rs, NULL, NULL, &tv) <= 0)
        return 0;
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
    if (!peer_heard((const uint8_t *)buf + off + 6, &from, off == 0 ? 'x' : 'l', n))
        return 0;                               /* this machine's frame again, on a second path */
    lan_seen((const uint8_t *)buf + off + 6);
    if (n > max) n = max;
    memcpy(frame, buf + off, (size_t)n);
    return n;
}

#else   /* other hosts: not yet */
#include <stdint.h>
#include "nvnet_link.h"
int  nvlink_open(const uint8_t mac[6]) { (void)mac; return -1; }
void nvlink_send(const uint8_t *frame, int len) { (void)frame; (void)len; }
int  nvlink_recv(uint8_t *frame, int max, int timeout_ms) { (void)frame; (void)max; (void)timeout_ms; return 0; }
int  nvlink_last_from_xemu(void) { return 0; }
void nvlink_send_xemu(const uint8_t *frame, int len) { (void)frame; (void)len; }
int  nvlink_peers(char *out, int n) { if (n > 0) out[0] = 0; return 0; }
int  nvlink_kai_status(char *arena, int n) { if (arena && n > 0) arena[0] = 0; return NVLINK_KAI_OFF; }
void nvlink_kai_enable(int on) { (void)on; }
void nvlink_close(void) { }
#endif
