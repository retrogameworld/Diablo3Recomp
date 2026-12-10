// LAN play, part 1: ldn:u (IUserLocalCommunicationService) over the home network. See lan.h for the overview and the
// settings, work/nsd3/lan_design.md for the full design.
//
// Own code (GPL-2.0). Command ids: read from the game's SDK module (design 1.1). Struct layouts, request layouts and
// result codes follow Ryujinx's LDN service (MIT, third_party/ryujinx/LICENSE.txt). The idea of carrying ldn over
// UDP/TCP comes from NSD3Recomp (GPL-3); none of its code is used, and the two protocols are not compatible.
//
// How it works (one game copy = one process = one "console"):
//  - Real sockets, only while ldn is Initialized: U = one UDP socket on the first free port of base..base+7
//    (D3_LAN_PORT, 41800); T = a TCP listen socket while hosting; one TCP connection per station (host side) or to
//    the host (station side). The LAN thread select()s on all of them every 50 ms.
//  - Scan: PROBE datagrams to the private interfaces' broadcast addresses, 255.255.255.255, 127.0.0.1 and the
//    lan_peers addresses (on the 8 ports); hosts answer with an OFFER carrying their NetworkInfo. Incompatible
//    copies (other LAN protocol, other recomp version, other world rules, other room code) are not listed.
//  - Connect: TCP JOIN -> ACCEPT {node, token} / REJECT {result}; the station then sends UDP HELLOs until the host has
//    its UDP endpoint and sends NETINFO with the station in it. PING every second both ways; 10 s of silence, a closed
//    TCP connection or a BYE ends the link.
//  - Game data (bsd.c's virtual sockets): stations send everything to the host; the host delivers its own and relays
//    station-to-station and broadcast datagrams. Every datagram carries the session tag and the sender's token; the
//    host also checks the sender's UDP endpoint.
//  - Virtual addresses: subnet 169.254.S.0/24 (S from the session id), host .1, station node k .(k+1).
//  - Security: only private / link-local / loopback sources are accepted (lan_addr_private), every message has a
//    fixed size and is checked field by field, at most 4 joins pending, probes rate-limited per source.
//
// Integration (design 3.1):
//  - settings.h/.c: lan_play, lan_peers, lan_room (lan.h); lan.h: LAN_INTEGRATED 1.
//  - d3_offline.c ldn_root: lan_enabled() ? lan_ldn_user : ldn_user.
//  - Makefile: $(B)/rt/services/lan.o: RTFLAGS += -DD3_VERSION='"$(D3_VERSION)"' (the compatibility check).
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#undef IN   // (Windows headers define IN / OUT as nothing; ipc.h's payload macros replace them)
#undef OUT
#include "lan.h"

#if LAN_INTEGRATED || defined(LAN_SELFTEST)

#include "../hle.h"

#ifdef _WIN32
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define sock_close closesocket
#define sock_errno() WSAGetLastError()
#define ERR_WOULDBLOCK(e) ((e) == WSAEWOULDBLOCK)
#define ERR_INPROGRESS(e) ((e) == WSAEWOULDBLOCK || (e) == WSAEINPROGRESS)
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
typedef int socklen_t_;
#else
typedef int sock_t;
#define BAD_SOCK (-1)
#define sock_close close
#define sock_errno() errno
#define ERR_WOULDBLOCK(e) ((e) == EAGAIN || (e) == EWOULDBLOCK)
#define ERR_INPROGRESS(e) ((e) == EINPROGRESS || (e) == EAGAIN)
typedef socklen_t socklen_t_;
#endif

// ---- settings (lan.h) and the compatibility values
#ifdef LAN_SELFTEST
extern bool lan_test_play;
extern char lan_test_peers[256], lan_test_room[32];
const char *lan_test_version(void);
uint32_t lan_test_rules(void);
volatile int lan_test_freeze_ms;  // (the self-test: the LAN thread stops answering for this long)
#define CFG_PLAY lan_test_play
#define CFG_PEERS lan_test_peers
#define CFG_ROOM lan_test_room
#define LAN_VERSION lan_test_version()
static uint32_t rules_hash(void) { return lan_test_rules(); }
#else
#include "../settings.h"
#define CFG_PLAY g_settings.lan_play
#define CFG_PEERS g_settings.lan_peers
#define CFG_ROOM g_settings.lan_room
#ifndef D3_VERSION
#define D3_VERSION "dev"
#endif
#define LAN_VERSION D3_VERSION
// The Mods settings that change what the world drops and grants: the host's world is played by everyone, so copies
// that differ here are not listed (design 5.2; which settings count is the tester's call).
static uint32_t rules_hash(void) {
    const int v[] = {g_settings.d3_season, (int)g_settings.d3_buffs, g_settings.d3_item_level, g_settings.d3_loot,
                     g_settings.d3_xp, g_settings.d3_gold, g_settings.d3_mats, g_settings.d3_dmg};
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof v / sizeof v[0]; i++)
        for (int b = 0; b < 4; b++) h = (h ^ (uint8_t)((uint32_t)v[i] >> (8 * b))) * 16777619u;
    return h;
}
#endif

// ---- nn::ldn types (the game's DWARF headers; same as Ryujinx). Little-endian; Ipv4Address in host byte order.
typedef struct { uint64_t local_id; uint8_t rsv0[2]; uint16_t scene_id; uint8_t rsv1[4]; } IntentId;
typedef struct { uint8_t r[16]; } SessionId;
typedef struct { IntentId intent; SessionId session; } NetworkId;
typedef struct { uint8_t len; char raw[33]; } Ssid;
typedef struct { uint8_t b[6]; } Mac;
typedef struct { Mac bssid; Ssid ssid; int16_t channel; int8_t link_level; uint8_t network_type; uint8_t rsv[4]; } CommonNetworkInfo;
typedef struct {
    uint32_t ipv4; Mac mac; int8_t node_id; uint8_t connected; char user[33]; uint8_t rsv0; int16_t version;
    uint8_t rsv1[16];
} NodeInfo;
typedef struct {
    uint8_t server_random[16]; uint16_t security_mode; uint8_t accept_policy; uint8_t rsv0[3]; int8_t node_max;
    int8_t node_count; NodeInfo nodes[8]; uint8_t rsv1[2]; uint16_t adv_size; uint8_t adv[0x180]; uint8_t rsv2[0x94];
} LdnNetworkInfo;
typedef struct { NetworkId id; CommonNetworkInfo common; LdnNetworkInfo ldn; } NetworkInfo;
typedef struct { NetworkId id; uint32_t network_type; Mac bssid; Ssid ssid; uint8_t rsv[16]; uint32_t flag; } ScanFilter;
typedef struct { uint16_t mode; uint16_t pass_size; uint8_t pass[64]; } SecurityConfig;
typedef struct { char user[33]; uint8_t rsv[15]; } UserConfig;
typedef struct { IntentId intent; int16_t channel; int8_t node_max; uint8_t rsv0; int16_t version; uint8_t rsv1[10]; } NetworkConfig;

_Static_assert(sizeof(IntentId) == 0x10 && sizeof(NetworkId) == 0x20 && sizeof(Ssid) == 0x22, "ldn layout");
_Static_assert(sizeof(CommonNetworkInfo) == 0x30 && sizeof(NodeInfo) == 0x40, "ldn layout");
_Static_assert(offsetof(NodeInfo, user) == 0x0C && offsetof(NodeInfo, version) == 0x2E, "ldn layout");
_Static_assert(offsetof(LdnNetworkInfo, nodes) == 0x18 && offsetof(LdnNetworkInfo, adv_size) == 0x21A, "ldn layout");
_Static_assert(sizeof(LdnNetworkInfo) == 0x430 && sizeof(NetworkInfo) == 0x480, "ldn layout");
_Static_assert(offsetof(NetworkInfo, common) == 0x20 && offsetof(NetworkInfo, ldn) == 0x50, "ldn layout");
_Static_assert(offsetof(ScanFilter, network_type) == 0x20 && offsetof(ScanFilter, ssid) == 0x2A, "ldn layout");
_Static_assert(offsetof(ScanFilter, flag) == 0x5C && sizeof(ScanFilter) == 0x60, "ldn layout");
_Static_assert(sizeof(SecurityConfig) == 0x44 && sizeof(UserConfig) == 0x30 && sizeof(NetworkConfig) == 0x20, "ldn layout");
_Static_assert(offsetof(NetworkConfig, version) == 0x14, "ldn layout");

enum { ST_NONE, ST_INITIALIZED, ST_AP, ST_AP_CREATED, ST_STATION, ST_STATION_CONNECTED, ST_ERROR };
enum { DR_NONE, DR_USER, DR_SYSTEM, DR_DESTROYED_BY_USER, DR_DESTROYED_BY_SYSTEM, DR_REJECTED, DR_SIGNAL_LOST };
enum { SF_LOCAL_ID = 1, SF_SESSION = 2, SF_NETTYPE = 4, SF_BSSID = 8, SF_SSID = 16, SF_SCENE = 32 };
enum { UPD_CONNECT = 1, UPD_DISCONNECT = 2 };

#define LDN_RESULT(d) MAKE_RESULT(203, d)
#define R_DEVICE_NOT_AVAILABLE LDN_RESULT(16)
#define R_DEVICE_DISABLED LDN_RESULT(22)
#define R_INVALID_STATE LDN_RESULT(32)
#define R_NODE_NOT_FOUND LDN_RESULT(48)
#define R_CONNECT_FAILURE LDN_RESULT(64)
#define R_CONNECT_NOT_FOUND LDN_RESULT(65)
#define R_CONNECT_TIMEOUT LDN_RESULT(66)
#define R_CONNECT_REJECTED LDN_RESULT(67)
#define R_INVALID_ARGUMENT LDN_RESULT(96)
#define R_VERSION_TOO_LOW LDN_RESULT(113)
#define R_VERSION_TOO_HIGH LDN_RESULT(114)
#define R_TOO_MANY_PLAYERS LDN_RESULT(144)

// FreeBSD errno values the game sees through bsd.c
#define BSD_EMSGSIZE 40
#define BSD_ENETUNREACH 51

// ---- our wire protocol. All little-endian, fixed sizes, copied with memcpy (never cast onto a received buffer).
#define LAN_PROTO 1
#define PORT_COUNT 8
#define FRAME_MAX 4096u            // TCP frame (type + body) limit
#define RX_MAX (FRAME_MAX + 8)
#define MAX_PENDING 4              // TCP connections that have not joined yet (host)
#define JOIN_MS 5000               // the whole join, station side; a pending TCP join, host side
#define PING_MS 1000
#define PROBE_EVERY_MS 2000        // background re-probe while Initialized (keeps the list warm)
#define SCAN_WAIT_MS 250
#define OFFER_TTL_MS 5000
#define PROBES_PER_SEC 20          // answered per source address
#define CACHE_MAX 32

typedef struct { uint16_t proto; uint16_t rsv; char version[16]; uint32_t rules; uint64_t room; } Compat;
typedef struct { char magic[4]; uint16_t proto; uint8_t type; uint8_t rsv; } UHdr;  // "D3LN" control datagrams
enum { U_PROBE = 1, U_OFFER = 2, U_HELLO = 3 };
typedef struct { UHdr h; uint32_t nonce; uint32_t rsv; uint64_t local_id; Compat c; } UProbe;
typedef struct { UHdr h; uint32_t nonce; uint16_t tcp_port; uint16_t rsv; Compat c; NetworkInfo info; } UOffer;
typedef struct { UHdr h; uint32_t tag; uint32_t token; uint8_t node; uint8_t rsv[7]; } UHello;
// "D3LD" game datagram header (+ payload)
typedef struct {
    char magic[4]; uint8_t proto; uint8_t type; uint8_t src; uint8_t dst; uint32_t tag; uint32_t token;
    uint16_t sport; uint16_t dport;
} DHdr;
enum { F_JOIN = 1, F_ACCEPT, F_REJECT, F_NETINFO, F_PING, F_BYE };  // TCP frames: u32 len (type + body), u8 type, body
typedef struct {
    Compat c; SessionId session; uint16_t sec_mode; uint16_t pass_size; uint8_t pass[64]; int16_t version;
    char user[33]; uint8_t rsv;
} FJoin;
typedef struct { uint8_t node; uint8_t rsv[3]; uint32_t token; uint32_t tag; uint32_t host_token; NetworkInfo info; } FAccept;

_Static_assert(sizeof(Compat) == 32 && sizeof(UHdr) == 8 && sizeof(UProbe) == 56, "lan wire");
_Static_assert(sizeof(UOffer) == 48 + 0x480 && sizeof(UHello) == 24 && sizeof(DHdr) == 20, "lan wire");
_Static_assert(sizeof(FJoin) == 152 && sizeof(FAccept) == 16 + 0x480, "lan wire");
_Static_assert(sizeof(UOffer) <= 1472 && sizeof(DHdr) + LAN_MAX_DATAGRAM <= 1472, "one Ethernet datagram");

// ---- session state (g_lan_mu)
typedef struct {
    bool active;     // a node slot: joining (ACCEPT sent) or joined
    bool joined;     // its HELLO arrived: connected in the NetworkInfo
    sock_t tcp;
    struct sockaddr_in udp;  // its data endpoint (from the HELLO)
    uint32_t token;
    uint64_t last_heard, deadline;
    uint32_t rxn;
    uint8_t rx[RX_MAX];
} Peer;
typedef struct { sock_t s; uint32_t ip; uint64_t deadline; uint32_t rxn; uint8_t rx[RX_MAX]; } Pending;
typedef struct { bool used; uint32_t ip; uint16_t uport, tport; uint64_t seen; NetworkInfo info; } Offer;

static pthread_mutex_t g_lan_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_state;  // ST_* (atomic loads: GetState runs every frame)
static KEvent *g_event;       // AttachStateChangeEvent (the game doesn't use it; signalled on every change)

static struct {
    bool inited, verbose, thread_up;
    volatile bool stop;
    pthread_t thread;
    uint32_t gen;  // + 1 whenever a TCP socket is closed or added: the LAN thread drops a stale select()
    // config (Initialize)
    uint16_t base;
    uint32_t bind_ip;  // host order, 0 = any
    uint32_t timeout_ms;
    uint32_t peers[16];
    int npeers;
    uint64_t room;
    Compat compat;
    // sockets
    sock_t U, T;
    uint16_t uport, tport;
    // the session
    NetworkInfo net;
    NetworkConfig cfg;
    SecurityConfig sec;
    uint8_t adv[0x180];
    uint16_t adv_size;
    uint8_t updates[8];
    uint16_t disc_reason;
    uint32_t subnet;  // 169.254.S.0
    uint32_t tag, my_token, host_token;
    int my_node;
    uint8_t accept_policy;
    // host
    Peer peers_[8];  // [1..7]
    Pending pend[MAX_PENDING];
    int npend;
    // station
    sock_t htcp;
    struct sockaddr_in hudp;
    uint64_t h_last_heard;
    uint32_t hrxn;
    uint8_t hrx[RX_MAX];
    uint64_t last_ping;
    // discovery
    Offer cache[CACHE_MAX];
    uint32_t nonces[8];
    uint64_t nonce_time[8];
    int nonce_i;
    uint64_t next_probe;
    uint32_t bcast[16];
    int nbcast;
    uint64_t bcast_time;
    struct { uint32_t ip; uint64_t win; int n; } rate[16];
    struct { uint32_t ip; uint16_t port; int why; uint64_t t; } mism[8];
    uint64_t drops, drops_logged_at;
} L = {.U = BAD_SOCK, .T = BAD_SOCK, .htcp = BAD_SOCK};

#define LANLOG(...) LOG("[lan] " __VA_ARGS__)
#define VLOG(...) do { if (L.verbose) LOG("[lan] " __VA_ARGS__); } while (0)

// ------------------------------------------------------------------ small helpers
static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }

static uint32_t rnd32(void) { return arc4random(); }
static void rnd_bytes(void *p, size_t n) {
    for (size_t i = 0; i < n; i += 4) {
        uint32_t r = rnd32();
        memcpy((uint8_t *)p + i, &r, n - i < 4 ? n - i : 4);
    }
}

static const char *ipstr(uint32_t ip, char b[16]) {
    snprintf(b, 16, "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
    return b;
}

bool lan_addr_private(uint32_t a) {
    return (a >> 24) == 10 || (a >> 20) == 0xAC1 || (a >> 16) == 0xC0A8 || (a >> 16) == 0xA9FE || (a >> 24) == 127;
}

// "a.b.c.d" (IPv4 literal only, no names); *end after it
static bool parse_ipv4(const char *s, const char **end, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        if (*s < '0' || *s > '9') return false;
        unsigned n = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9' && digits < 4) n = n * 10 + (unsigned)(*s++ - '0'), digits++;
        if (n > 255 || (*s >= '0' && *s <= '9')) return false;
        v = v << 8 | n;
        if (i < 3) { if (*s != '.') return false; s++; }
    }
    *out = v;
    *end = s;
    return true;
}

static uint64_t fnv64(const char *a, const char *b) {
    uint64_t h = 1469598103934665603ull;
    for (const char *p = a; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ull;
    for (const char *p = b; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ull;
    return h;
}

// "v1.3.27" -> 1003027 (0: not a version number)
static uint32_t version_num(const char *v) {
    unsigned a = 0, b = 0, c = 0;
    if (*v == 'v' || *v == 'V') v++;
    return sscanf(v, "%u.%u.%u", &a, &b, &c) >= 2 ? a * 1000000u + b * 1000u + c : 0;
}

static void sa_make(struct sockaddr_in *sa, uint32_t ip, uint16_t port) {
    memset(sa, 0, sizeof *sa);
    sa->sin_family = AF_INET;
    sa->sin_port = htons(port);
    sa->sin_addr.s_addr = htonl(ip);
}
static uint32_t sa_ip(const struct sockaddr_in *sa) { return ntohl(sa->sin_addr.s_addr); }
static uint16_t sa_port(const struct sockaddr_in *sa) { return ntohs(sa->sin_port); }
static bool sa_eq(const struct sockaddr_in *a, const struct sockaddr_in *b) {
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

static void set_nonblocking(sock_t s) {
#ifdef _WIN32
    u_long v = 1;
    ioctlsocket(s, FIONBIO, &v);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
}

static void exclusive_port(sock_t s) {
#ifdef _WIN32
    int one = 1;  // (else Windows lets another socket bind the same port on a more specific address)
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&one, sizeof one);
#else
    (void)s;
#endif
}

static void wsa_start(void) {
#ifdef _WIN32
    static bool done;
    if (!done) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        done = true;
    }
#endif
}

static uint32_t vip_of(int node) { return L.subnet | (uint32_t)(node + 1); }
static void mac_of(Mac *m, int node) {
    const uint8_t *r = L.net.id.session.r;
    m->b[0] = 0x02;  // locally administered
    m->b[1] = r[1], m->b[2] = r[2], m->b[3] = r[3], m->b[4] = r[4];
    m->b[5] = (uint8_t)node;
}

static void copy_name(char *dst, const char *src) {  // 33-byte fields: always NUL-terminated
    memcpy(dst, src, 32);
    dst[32] = 0;
}

static const char *safe_name(const char *n, char out[33]) {  // for the log: printable only
    int i = 0;
    for (; i < 32 && n[i]; i++) out[i] = (unsigned char)n[i] < 0x20 || n[i] == 0x7f ? '?' : n[i];
    out[i] = 0;
    return out;
}

// ------------------------------------------------------------------ state + the (unused by the game) event
static void event_signal(void) {
    if (!g_event) return;
    pthread_mutex_lock(&g_klock);
    kernel_signal((KObject *)g_event);
    pthread_mutex_unlock(&g_klock);
}

static void set_state(int st) {  // (g_lan_mu)
    if (g_state == st) return;
    VLOG("state %d -> %d\n", g_state, st);
    __atomic_store_n(&g_state, st, __ATOMIC_SEQ_CST);
    event_signal();
}

static int get_state(void) { return __atomic_load_n(&g_state, __ATOMIC_SEQ_CST); }

// A NetworkInfo from the network or the game: every field inside its limits.
static void sanitize_info(NetworkInfo *n) {
    if (n->common.ssid.len > 32) n->common.ssid.len = 32;
    n->common.ssid.raw[32] = 0;
    if (n->ldn.node_max < 1 || n->ldn.node_max > 8) n->ldn.node_max = 8;
    if (n->ldn.node_count < 0) n->ldn.node_count = 0;
    if (n->ldn.node_count > n->ldn.node_max) n->ldn.node_count = n->ldn.node_max;
    if (n->ldn.adv_size > sizeof n->ldn.adv) n->ldn.adv_size = sizeof n->ldn.adv;
    for (int i = 0; i < 8; i++) {
        NodeInfo *d = &n->ldn.nodes[i];
        d->user[32] = 0;
        d->connected = d->connected ? 1 : 0;
        d->node_id = (int8_t)i;
        if (i >= n->ldn.node_max) memset(d, 0, sizeof *d);
        memset(d->rsv1, 0, sizeof d->rsv1);
    }
    memset(n->ldn.rsv2, 0, sizeof n->ldn.rsv2);
}

// ------------------------------------------------------------------ sending
static void udp_send(const struct sockaddr_in *to, const void *p, size_t n) {
    if (L.U == BAD_SOCK) return;
    sendto(L.U, (const char *)p, (int)n, 0, (const struct sockaddr *)to, sizeof *to);
}

// one frame on a (non-blocking) TCP socket; false = the connection is broken
static bool tcp_send(sock_t s, uint8_t type, const void *body, uint32_t n) {
    if (s == BAD_SOCK || n + 1 > FRAME_MAX) return false;
    uint8_t buf[5 + FRAME_MAX];
    uint32_t len = n + 1;
    memcpy(buf, &len, 4);
    buf[4] = type;
    if (n) memcpy(buf + 5, body, n);
    uint32_t off = 0, total = n + 5;
    uint64_t until = now_ms() + 200;
    while (off < total) {
        int r = (int)send(s, (const char *)buf + off, (int)(total - off), 0);
        if (r > 0) { off += (uint32_t)r; continue; }
        if (r < 0 && ERR_WOULDBLOCK(sock_errno()) && now_ms() < until) {
            fd_set w;
            FD_ZERO(&w);
            FD_SET(s, &w);
            struct timeval tv = {0, 20000};
            select((int)s + 1, NULL, &w, NULL, &tv);
            continue;
        }
        return false;
    }
    return true;
}

// The next complete frame in rx: 1 (type/body set, *used = bytes to drop), 0 (need more), -1 (malformed)
static int frame_peek(const uint8_t *rx, uint32_t rxn, uint8_t *type, const uint8_t **body, uint32_t *blen,
                      uint32_t *used) {
    if (rxn < 4) return 0;
    uint32_t len;
    memcpy(&len, rx, 4);
    if (len < 1 || len > FRAME_MAX) return -1;
    if (rxn < 4 + len) return 0;
    *type = rx[4];
    *body = rx + 5;
    *blen = len - 1;
    *used = 4 + len;
    return 1;
}
static void rx_drop(uint8_t *rx, uint32_t *rxn, uint32_t used) {
    memmove(rx, rx + used, *rxn - used);
    *rxn -= used;
}
// reads what is there; false = closed / error
static bool rx_fill(sock_t s, uint8_t *rx, uint32_t *rxn) {
    if (*rxn >= RX_MAX) return false;
    int r = (int)recv(s, (char *)rx + *rxn, (int)(RX_MAX - *rxn), 0);
    if (r > 0) { *rxn += (uint32_t)r; return true; }
    if (r < 0 && ERR_WOULDBLOCK(sock_errno())) return true;
    return false;
}

static void close_sock(sock_t *s) {
    if (*s != BAD_SOCK) { sock_close(*s); *s = BAD_SOCK; L.gen++; }
}

// ------------------------------------------------------------------ discovery
static void refresh_bcast(void) {
    uint64_t t = now_ms();
    if (L.bcast_time && t - L.bcast_time < 10000) return;
    L.bcast_time = t;
    L.nbcast = 0;
#ifdef _WIN32
    INTERFACE_INFO ifs[32];
    DWORD got = 0;
    if (WSAIoctl(L.U, SIO_GET_INTERFACE_LIST, NULL, 0, ifs, sizeof ifs, &got, NULL, NULL) == 0) {
        for (DWORD i = 0; i < got / sizeof ifs[0] && L.nbcast < 16; i++) {
            if (!(ifs[i].iiFlags & IFF_UP) || !(ifs[i].iiFlags & IFF_BROADCAST) || (ifs[i].iiFlags & IFF_LOOPBACK)) continue;
            uint32_t a = ntohl(ifs[i].iiAddress.AddressIn.sin_addr.s_addr);
            uint32_t m = ntohl(ifs[i].iiNetmask.AddressIn.sin_addr.s_addr);
            if (!lan_addr_private(a) || (a >> 24) == 127) continue;
            L.bcast[L.nbcast++] = a | ~m;
        }
    }
#else
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) == 0) {
        for (struct ifaddrs *i = ifa; i && L.nbcast < 16; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !i->ifa_netmask) continue;
            if (!(i->ifa_flags & IFF_UP) || !(i->ifa_flags & IFF_BROADCAST) || (i->ifa_flags & IFF_LOOPBACK)) continue;
            uint32_t a = ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
            uint32_t m = ntohl(((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr);
            if (!lan_addr_private(a) || (a >> 24) == 127) continue;
            L.bcast[L.nbcast++] = a | ~m;
        }
        freeifaddrs(ifa);
    }
#endif
}

static void send_probes(void) {  // (g_lan_mu)
    UProbe p;
    memset(&p, 0, sizeof p);
    memcpy(p.h.magic, "D3LN", 4);
    p.h.proto = LAN_PROTO;
    p.h.type = U_PROBE;
    p.nonce = rnd32();
    p.local_id = L.net.id.intent.local_id;  // (0 unless hosting: the scan filter decides)
    p.c = L.compat;
    L.nonces[L.nonce_i] = p.nonce;
    L.nonce_time[L.nonce_i] = now_ms();
    L.nonce_i = (L.nonce_i + 1) % 8;

    uint32_t dst[40];
    int nd = 0;
    dst[nd++] = 0x7F000001u;  // other copies on this PC
    if ((L.bind_ip >> 24) != 127) {
        refresh_bcast();
        for (int i = 0; i < L.nbcast; i++) dst[nd++] = L.bcast[i];
        dst[nd++] = 0xFFFFFFFFu;
    }
    for (int i = 0; i < L.npeers; i++) dst[nd++] = L.peers[i];
    for (int i = 0; i < nd; i++)
        for (int k = 0; k < PORT_COUNT; k++) {
            uint16_t port = (uint16_t)(L.base + k);
            if (port == L.uport && (dst[i] >> 24) == 127) continue;  // (ourselves)
            struct sockaddr_in to;
            sa_make(&to, dst[i], port);
            udp_send(&to, &p, sizeof p);
        }
    L.next_probe = now_ms() + PROBE_EVERY_MS;
}

static bool our_nonce(uint32_t n) {
    uint64_t t = now_ms();
    for (int i = 0; i < 8; i++)
        if (L.nonces[i] == n && L.nonce_time[i] && t - L.nonce_time[i] < OFFER_TTL_MS) return true;
    return false;
}

static bool rate_ok(uint32_t ip) {
    uint64_t t = now_ms();
    int slot = 0;
    for (int i = 0; i < 16; i++) {
        if (L.rate[i].ip == ip) { slot = i; goto found; }
        if (L.rate[i].win < L.rate[slot].win) slot = i;
    }
    L.rate[slot].ip = ip;
    L.rate[slot].win = t;
    L.rate[slot].n = 0;
found:
    if (t - L.rate[slot].win >= 1000) { L.rate[slot].win = t; L.rate[slot].n = 0; }
    return ++L.rate[slot].n <= PROBES_PER_SEC;
}

// 0 = compatible; else why: 1 LAN protocol, 2 recomp version, 3 world rules (Mods), 4 room code
static int compat_check(const Compat *c) {
    if (c->proto != LAN_PROTO) return 1;
    if (memcmp(c->version, L.compat.version, sizeof c->version)) return 2;
    if (c->rules != L.compat.rules) return 3;
    if (c->room != L.compat.room) return 4;
    return 0;
}

static void log_mismatch(uint32_t ip, uint16_t port, int why, const Compat *c, const char *name) {
    uint64_t t = now_ms();
    for (int i = 0; i < 8; i++)
        if (L.mism[i].ip == ip && L.mism[i].port == port && L.mism[i].why == why && t - L.mism[i].t < 60000) return;
    int slot = 0;
    for (int i = 1; i < 8; i++) if (L.mism[i].t < L.mism[slot].t) slot = i;
    L.mism[slot].ip = ip, L.mism[slot].port = port, L.mism[slot].why = why, L.mism[slot].t = t;
    char b[16], v[17], nm[33];
    memcpy(v, c->version, 16);
    v[16] = 0;
    for (int i = 0; v[i]; i++) if ((unsigned char)v[i] < 0x20 || v[i] == 0x7f) v[i] = '?';
    static const char *const whys[] = {"", "another LAN protocol", "", "other Gameplay / Cheats settings (drops / season)",
                                       "another room code"};
    if (why == 2)
        LANLOG("found %s at %s but it runs %s (this is %s): not listed\n", safe_name(name, nm), ipstr(ip, b), v,
               L.compat.version);
    else
        LANLOG("found %s at %s but it uses %s: not listed\n", safe_name(name, nm), ipstr(ip, b), whys[why]);
}

static void make_offer(UOffer *o, uint32_t nonce) {
    memset(o, 0, sizeof *o);
    memcpy(o->h.magic, "D3LN", 4);
    o->h.proto = LAN_PROTO;
    o->h.type = U_OFFER;
    o->nonce = nonce;
    o->tcp_port = L.tport;
    o->c = L.compat;
    o->info = L.net;
}

static void on_probe(const uint8_t *p, size_t n, const struct sockaddr_in *from) {  // (g_lan_mu)
    if (n != sizeof(UProbe) || get_state() != ST_AP_CREATED) return;
    UProbe pr;
    memcpy(&pr, p, sizeof pr);
    if (our_nonce(pr.nonce)) return;
    if (!rate_ok(sa_ip(from))) { L.drops++; return; }
    if (pr.local_id && pr.local_id != L.net.id.intent.local_id) return;
    if (pr.c.room != L.compat.room) return;  // (a room code hides the game from everyone without it)
    static UOffer o;  // (g_lan_mu; 1.2 KB off the thread's stack)
    make_offer(&o, pr.nonce);
    udp_send(from, &o, sizeof o);
    char b[16];
    VLOG("probe from %s:%u answered\n", ipstr(sa_ip(from), b), sa_port(from));
}

static void on_offer(const uint8_t *p, size_t n, const struct sockaddr_in *from) {  // (g_lan_mu)
    int st = get_state();
    if (n != sizeof(UOffer) || st == ST_NONE) return;
    static UOffer o;
    memcpy(&o, p, sizeof o);
    if (!our_nonce(o.nonce)) return;
    sanitize_info(&o.info);
    if (st == ST_AP_CREATED && !memcmp(&o.info.id.session, &L.net.id.session, sizeof(SessionId))) return;  // ourselves
    int why = compat_check(&o.c);
    if (why) { log_mismatch(sa_ip(from), sa_port(from), why, &o.c, o.info.ldn.nodes[0].user); return; }
    int slot = -1, oldest = 0;
    for (int i = 0; i < CACHE_MAX; i++) {
        if (L.cache[i].used && !memcmp(&L.cache[i].info.id.session, &o.info.id.session, sizeof(SessionId))) { slot = i; break; }
        if (!L.cache[i].used || L.cache[i].seen < L.cache[oldest].seen) oldest = i;
    }
    if (slot < 0) {
        slot = oldest;
        char b[16], nm[33];
        VLOG("found %s's game at %s:%u\n", safe_name(o.info.ldn.nodes[0].user, nm), ipstr(sa_ip(from), b), sa_port(from));
    }
    Offer *c = &L.cache[slot];
    c->used = true;
    c->ip = sa_ip(from);
    c->uport = sa_port(from);
    c->tport = o.tcp_port;
    c->seen = now_ms();
    c->info = o.info;
}

static bool filter_match(const ScanFilter *f, const NetworkInfo *n) {
    uint32_t fl = f->flag;
    if ((fl & SF_LOCAL_ID) && f->id.intent.local_id != n->id.intent.local_id) return false;
    if ((fl & SF_SESSION) && memcmp(&f->id.session, &n->id.session, sizeof(SessionId))) return false;
    if ((fl & SF_NETTYPE) && f->network_type != n->common.network_type) return false;
    if ((fl & SF_BSSID) && memcmp(&f->bssid, &n->common.bssid, sizeof(Mac))) return false;
    if ((fl & SF_SSID) && (f->ssid.len != n->common.ssid.len || memcmp(f->ssid.raw, n->common.ssid.raw, f->ssid.len > 32 ? 32 : f->ssid.len)))
        return false;
    if ((fl & SF_SCENE) && f->id.intent.scene_id != n->id.intent.scene_id) return false;
    return true;
}

// ------------------------------------------------------------------ host side
static int count_slots(void) {  // host + stations joined or joining
    int n = 1;
    for (int k = 1; k < 8; k++) n += L.peers_[k].active;
    return n;
}

static void host_send_netinfo(void) {  // (g_lan_mu) to every joined station
    for (int k = 1; k < 8; k++) {
        Peer *p = &L.peers_[k];
        if (p->joined && !tcp_send(p->tcp, F_NETINFO, &L.net, sizeof L.net)) p->last_heard = 0;  // (dropped at the next check)
    }
}

static void host_drop(int k, int bye_reason, const char *why) {  // (g_lan_mu)
    Peer *p = &L.peers_[k];
    if (!p->active) return;
    char nm[33];
    LANLOG("%s left (node %d): %s\n", safe_name(L.net.ldn.nodes[k].user, nm), k, why);
    if (bye_reason >= 0) {
        uint16_t r = (uint16_t)bye_reason;
        tcp_send(p->tcp, F_BYE, &r, sizeof r);
    }
    close_sock(&p->tcp);
    bool was = p->joined;
    memset(p, 0, sizeof *p);
    p->tcp = BAD_SOCK;
    memset(&L.net.ldn.nodes[k], 0, sizeof(NodeInfo));
    L.net.ldn.nodes[k].node_id = (int8_t)k;
    if (was) {
        L.net.ldn.node_count--;
        L.updates[k] |= UPD_DISCONNECT;
        host_send_netinfo();
        event_signal();
    }
}

static void host_close_all(int bye_reason) {  // (g_lan_mu) every station, every pending join, the listen socket
    for (int k = 1; k < 8; k++) host_drop(k, bye_reason, "the game was closed");
    for (int i = 0; i < L.npend; i++) close_sock(&L.pend[i].s);
    L.npend = 0;
    close_sock(&L.T);
    L.tport = 0;
}

static uint32_t join_check(const FJoin *j, uint32_t src_ip) {  // (g_lan_mu) 0 or the result for the station
    if (get_state() != ST_AP_CREATED) return R_CONNECT_NOT_FOUND;
    if (memcmp(&j->session, &L.net.id.session, sizeof(SessionId))) return R_CONNECT_NOT_FOUND;
    if (j->c.proto != LAN_PROTO) return j->c.proto < LAN_PROTO ? R_VERSION_TOO_LOW : R_VERSION_TOO_HIGH;
    if (memcmp(j->c.version, L.compat.version, sizeof j->c.version)) {
        char v[17];
        memcpy(v, j->c.version, 16);
        v[16] = 0;
        return version_num(v) < version_num(L.compat.version) ? R_VERSION_TOO_LOW : R_VERSION_TOO_HIGH;
    }
    if (j->c.rules != L.compat.rules || j->c.room != L.compat.room) return R_CONNECT_REJECTED;
    if (j->sec_mode != L.sec.mode || j->pass_size != L.sec.pass_size || j->pass_size > 64 ||
        memcmp(j->pass, L.sec.pass, j->pass_size))
        return R_CONNECT_REJECTED;
    if (j->version != L.cfg.version) return j->version < L.cfg.version ? R_VERSION_TOO_LOW : R_VERSION_TOO_HIGH;
    if (L.accept_policy == 1) return R_CONNECT_REJECTED;  // (StationAcceptPolicy RejectAll)
    if (count_slots() >= L.net.ldn.node_max) return R_TOO_MANY_PLAYERS;
    if (!lan_addr_private(src_ip)) return R_CONNECT_REJECTED;
    return 0;
}

// a pending connection sent its first frame; true = keep it (moved to a node), false = close it
static bool host_on_join(Pending *pd, uint8_t type, const uint8_t *body, uint32_t n) {  // (g_lan_mu)
    char b[16], nm[33];
    if (type != F_JOIN || n != sizeof(FJoin)) return false;
    FJoin j;
    memcpy(&j, body, sizeof j);
    j.user[32] = 0;
    uint32_t r = join_check(&j, pd->ip);
    if (r) {
        LANLOG("refused %s from %s (result %u/%u)\n", safe_name(j.user, nm), ipstr(pd->ip, b), r & 0x1ff, r >> 9);
        tcp_send(pd->s, F_REJECT, &r, sizeof r);
        return false;
    }
    int k = 1;
    while (k < 8 && L.peers_[k].active) k++;
    if (k >= L.net.ldn.node_max) return false;
    Peer *p = &L.peers_[k];
    memset(p, 0, sizeof *p);
    p->active = true;
    p->tcp = pd->s;
    p->token = rnd32() | 1;
    p->last_heard = now_ms();
    p->deadline = now_ms() + JOIN_MS;
    NodeInfo *d = &L.net.ldn.nodes[k];
    memset(d, 0, sizeof *d);
    d->ipv4 = vip_of(k);
    mac_of(&d->mac, k);
    d->node_id = (int8_t)k;
    d->connected = 0;
    copy_name(d->user, j.user);
    d->version = j.version;
    static FAccept a;
    memset(&a, 0, sizeof a);
    a.node = (uint8_t)k;
    a.token = p->token;
    a.tag = L.tag;
    a.host_token = L.host_token;
    a.info = L.net;
    if (!tcp_send(p->tcp, F_ACCEPT, &a, sizeof a)) {
        memset(d, 0, sizeof *d);
        d->node_id = (int8_t)k;
        memset(p, 0, sizeof *p);
        p->tcp = BAD_SOCK;
        return false;
    }
    LANLOG("%s is joining from %s (node %d)\n", safe_name(j.user, nm), ipstr(pd->ip, b), k);
    return true;
}

static void on_hello(const uint8_t *p, size_t n, const struct sockaddr_in *from) {  // (g_lan_mu)
    if (n != sizeof(UHello) || get_state() != ST_AP_CREATED) return;
    UHello h;
    memcpy(&h, p, sizeof h);
    if (h.tag != L.tag || h.node < 1 || h.node > 7) return;
    Peer *pe = &L.peers_[h.node];
    if (!pe->active || pe->token != h.token) { L.drops++; return; }
    pe->udp = *from;
    pe->last_heard = now_ms();
    if (pe->joined) return;
    pe->joined = true;
    L.net.ldn.nodes[h.node].connected = 1;
    L.net.ldn.node_count++;
    L.updates[h.node] |= UPD_CONNECT;
    char b[16], nm[33];
    LANLOG("%s joined (node %d, %s:%u)\n", safe_name(L.net.ldn.nodes[h.node].user, nm), h.node, ipstr(sa_ip(from), b),
           sa_port(from));
    host_send_netinfo();
    event_signal();
}

// ------------------------------------------------------------------ station side
static void station_apply(const NetworkInfo *in) {  // (g_lan_mu) a NETINFO from the host
    static NetworkInfo n;
    n = *in;
    sanitize_info(&n);
    if (memcmp(&n.id.session, &L.net.id.session, sizeof(SessionId))) return;
    for (int i = 0; i < 8; i++) {
        bool was = L.net.ldn.nodes[i].connected, is = n.ldn.nodes[i].connected;
        if (is && (!was || n.ldn.nodes[i].ipv4 != L.net.ldn.nodes[i].ipv4)) L.updates[i] |= UPD_CONNECT;
        if (was && !is) L.updates[i] |= UPD_DISCONNECT;
    }
    L.net = n;
    event_signal();
}

static void station_lost(uint16_t reason, const char *why) {  // (g_lan_mu)
    if (get_state() != ST_STATION_CONNECTED) return;
    LANLOG("left the host's game: %s\n", why);
    close_sock(&L.htcp);
    L.hrxn = 0;
    L.disc_reason = reason;
    for (int i = 0; i < 8; i++)
        if (L.net.ldn.nodes[i].connected) L.updates[i] |= UPD_DISCONNECT;
    set_state(ST_STATION);
}

// ------------------------------------------------------------------ game data
static void put_dhdr(DHdr *h, int src, int dst, uint32_t token, uint16_t sport, uint16_t dport) {
    memcpy(h->magic, "D3LD", 4);
    h->proto = LAN_PROTO;
    h->type = 1;
    h->src = (uint8_t)src;
    h->dst = (uint8_t)dst;
    h->tag = L.tag;
    h->token = token;
    h->sport = sport;
    h->dport = dport;
}

uint32_t lan_own_vip(void) {
    int st = get_state();
    if (st != ST_AP_CREATED && st != ST_STATION_CONNECTED) return 0;
    pthread_mutex_lock(&g_lan_mu);
    st = get_state();
    uint32_t v = st == ST_AP_CREATED || st == ST_STATION_CONNECTED ? vip_of(L.my_node) : 0;
    pthread_mutex_unlock(&g_lan_mu);
    return v;
}

int lan_send(uint16_t sport, uint32_t dst, uint16_t dport, const void *data, uint32_t len) {
    if (len > LAN_MAX_DATAGRAM) return BSD_EMSGSIZE;
    uint8_t pkt[sizeof(DHdr) + LAN_MAX_DATAGRAM];
    pthread_mutex_lock(&g_lan_mu);
    int st = get_state(), err = 0;
    if (st != ST_AP_CREATED && st != ST_STATION_CONNECTED) { err = BSD_ENETUNREACH; goto out; }
    bool bc = dst == 0xFFFFFFFFu || dst == (L.subnet | 0xFF);
    int node = bc ? 0xFF : (int)(dst & 0xFF) - 1;
    if (!bc && ((dst & 0xFFFFFF00u) != L.subnet || node < 0 || node > 7)) { err = BSD_ENETUNREACH; goto out; }
    if (node == L.my_node) goto out;  // (bsd.c delivers those itself)
    if (len) memcpy(pkt + sizeof(DHdr), data, len);
    if (st == ST_AP_CREATED) {
        put_dhdr((DHdr *)pkt, 0, node, L.host_token, sport, dport);
        for (int k = 1; k < 8; k++)
            if (L.peers_[k].joined && (bc || k == node)) udp_send(&L.peers_[k].udp, pkt, sizeof(DHdr) + len);
    } else {
        if (!bc && !L.net.ldn.nodes[node].connected) goto out;  // (nobody there: dropped, like UDP)
        put_dhdr((DHdr *)pkt, L.my_node, node, L.my_token, sport, dport);
        udp_send(&L.hudp, pkt, sizeof(DHdr) + len);
    }
out:
    pthread_mutex_unlock(&g_lan_mu);
    return err;
}

// a "D3LD" datagram; delivery happens after the lock is released
static void on_data(const uint8_t *p, size_t n, const struct sockaddr_in *from) {
    if (n < sizeof(DHdr)) return;
    DHdr h;
    memcpy(&h, p, sizeof h);
    const uint8_t *payload = p + sizeof h;
    uint32_t plen = (uint32_t)(n - sizeof h);
    if (h.proto != LAN_PROTO || h.type != 1 || plen > LAN_MAX_DATAGRAM) return;
    bool deliver = false, bc = false;
    uint32_t src_vip = 0, dst_vip = 0;
    pthread_mutex_lock(&g_lan_mu);
    int st = get_state();
    if (h.tag != L.tag) goto drop;
    if (st == ST_AP_CREATED) {
        if (h.src < 1 || h.src > 7) goto drop;
        Peer *pe = &L.peers_[h.src];
        if (!pe->joined || pe->token != h.token || !sa_eq(&pe->udp, from)) goto drop;
        pe->last_heard = now_ms();
        bc = h.dst == 0xFF;
        if (!bc && h.dst > 7) goto drop;
        if (bc || h.dst != 0) {  // relay to the other stations (as the host: its token)
            uint8_t fwd[sizeof(DHdr) + LAN_MAX_DATAGRAM];
            memcpy(fwd, p, n);
            ((DHdr *)fwd)->token = L.host_token;
            for (int k = 1; k < 8; k++)
                if (k != h.src && L.peers_[k].joined && (bc || k == h.dst)) udp_send(&L.peers_[k].udp, fwd, n);
        }
        deliver = bc || h.dst == 0;
    } else if (st == ST_STATION_CONNECTED) {
        if (h.token != L.host_token || sa_port(from) != sa_port(&L.hudp)) goto drop;
        if (h.src > 7 || h.src == L.my_node || !L.net.ldn.nodes[h.src].connected) goto drop;
        bc = h.dst == 0xFF;
        if (!bc && h.dst != L.my_node) goto drop;
        L.h_last_heard = now_ms();
        deliver = true;
    } else
        goto drop;
    src_vip = vip_of(h.src);
    dst_vip = bc ? (L.subnet | 0xFF) : vip_of(st == ST_AP_CREATED ? 0 : L.my_node);
    pthread_mutex_unlock(&g_lan_mu);
    if (deliver) bsd_deliver(src_vip, h.sport, dst_vip, h.dport, bc, payload, plen);
    return;
drop:
    L.drops++;
    pthread_mutex_unlock(&g_lan_mu);
}

static void on_udp(const uint8_t *p, size_t n, const struct sockaddr_in *from) {
    if (from->sin_family != AF_INET || !lan_addr_private(sa_ip(from))) { L.drops++; return; }
    if (n >= 4 && !memcmp(p, "D3LD", 4)) { on_data(p, n, from); return; }
    if (n < sizeof(UHdr) || memcmp(p, "D3LN", 4)) { L.drops++; return; }
    UHdr h;
    memcpy(&h, p, sizeof h);
    if (h.proto != LAN_PROTO) return;  // (another protocol version: its OFFERs are told apart by the compat block)
    pthread_mutex_lock(&g_lan_mu);
    switch (h.type) {
    case U_PROBE: on_probe(p, n, from); break;
    case U_OFFER: on_offer(p, n, from); break;
    case U_HELLO: on_hello(p, n, from); break;
    default: L.drops++;
    }
    pthread_mutex_unlock(&g_lan_mu);
}

// ------------------------------------------------------------------ the LAN thread
static void host_tcp(void) {  // (g_lan_mu) after select: accepts, pending joins, station frames
    uint64_t t = now_ms();
    for (int k = 1; k < 8; k++) {
        Peer *p = &L.peers_[k];
        if (!p->active) continue;
        bool alive = rx_fill(p->tcp, p->rx, &p->rxn);
        uint8_t type;
        const uint8_t *body;
        uint32_t blen, used;
        int r;
        while (alive && (r = frame_peek(p->rx, p->rxn, &type, &body, &blen, &used)) == 1) {
            p->last_heard = t;
            if (type == F_BYE) { host_drop(k, -1, "left the game"); break; }
            if (type != F_PING) { alive = false; break; }
            rx_drop(p->rx, &p->rxn, used);
        }
        if (!L.peers_[k].active) continue;
        if (!alive || r < 0) host_drop(k, -1, "connection closed");
    }
    for (int i = 0; i < L.npend; i++) {
        Pending *pd = &L.pend[i];
        bool keep = rx_fill(pd->s, pd->rx, &pd->rxn);
        uint8_t type;
        const uint8_t *body;
        uint32_t blen, used;
        int r = keep ? frame_peek(pd->rx, pd->rxn, &type, &body, &blen, &used) : -1;
        if (r == 0 && t < pd->deadline) continue;
        if (r == 1 && host_on_join(pd, type, body, blen)) pd->s = BAD_SOCK;  // (now a node's)
        else close_sock(&pd->s);
        L.gen++;
        L.pend[i--] = L.pend[--L.npend];
    }
    if (L.T != BAD_SOCK) {
        for (int n = 0; n < 4; n++) {
            struct sockaddr_in from;
            socklen_t_ fl = sizeof from;
            sock_t s = accept(L.T, (struct sockaddr *)&from, &fl);
            if (s == BAD_SOCK) break;
            char b[16];
            if (from.sin_family != AF_INET || !lan_addr_private(sa_ip(&from)) || L.npend >= MAX_PENDING) {
                VLOG("join connection from %s refused\n", ipstr(sa_ip(&from), b));
                sock_close(s);
                continue;
            }
            set_nonblocking(s);
            int one = 1;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
            Pending *pd = &L.pend[L.npend++];
            pd->s = s;
            pd->ip = sa_ip(&from);
            pd->deadline = t + JOIN_MS;
            pd->rxn = 0;
            L.gen++;
        }
    }
}

static void station_tcp(void) {  // (g_lan_mu)
    if (L.htcp == BAD_SOCK) return;
    bool alive = rx_fill(L.htcp, L.hrx, &L.hrxn);
    uint8_t type;
    const uint8_t *body;
    uint32_t blen, used;
    int r = 0;
    while (alive && (r = frame_peek(L.hrx, L.hrxn, &type, &body, &blen, &used)) == 1) {
        L.h_last_heard = now_ms();
        if (type == F_NETINFO && blen == sizeof(NetworkInfo)) {
            static NetworkInfo n;
            memcpy(&n, body, sizeof n);
            station_apply(&n);
        } else if (type == F_BYE && blen == 2) {
            uint16_t reason;
            memcpy(&reason, body, 2);
            station_lost(reason == DR_REJECTED ? DR_REJECTED : DR_DESTROYED_BY_USER,
                         reason == DR_REJECTED ? "the host removed us" : "the host closed its game");
            return;
        } else if (type != F_PING) {
            alive = false;
            break;
        }
        rx_drop(L.hrx, &L.hrxn, used);
    }
    if (!alive || r < 0) station_lost(DR_SIGNAL_LOST, "connection to the host closed");
}

static void periodic(void) {  // (g_lan_mu) pings, timeouts, background probes, the drop counter
    uint64_t t = now_ms();
    int st = get_state();
    bool ping = t - L.last_ping >= PING_MS;
    if (ping) L.last_ping = t;
    if (st == ST_AP_CREATED) {
        for (int k = 1; k < 8; k++) {
            Peer *p = &L.peers_[k];
            if (!p->active) continue;
            if (!p->joined && t > p->deadline) { host_drop(k, -1, "its join did not finish"); continue; }
            if (t - p->last_heard > L.timeout_ms) { host_drop(k, DR_SIGNAL_LOST, "no answer"); continue; }
            if (ping && p->joined && !tcp_send(p->tcp, F_PING, NULL, 0)) host_drop(k, -1, "connection closed");
        }
    } else if (st == ST_STATION_CONNECTED) {
        if (t - L.h_last_heard > L.timeout_ms) station_lost(DR_SIGNAL_LOST, "the host stopped answering");
        else if (ping && !tcp_send(L.htcp, F_PING, NULL, 0)) station_lost(DR_SIGNAL_LOST, "connection to the host closed");
    }
    if (st != ST_NONE && t >= L.next_probe) send_probes();
    if (L.drops && t - L.drops_logged_at >= (L.verbose ? 5000u : 60000u)) {
        VLOG("%llu stray / invalid packets dropped\n", (unsigned long long)L.drops);
        L.drops = 0;
        L.drops_logged_at = t;
    }
}

static void *lan_thread(void *arg) {
    (void)arg;
    static uint8_t buf[2048];  // (one LAN thread)
    while (!L.stop) {
#ifdef LAN_SELFTEST
        if (lan_test_freeze_ms) {
            int ms = lan_test_freeze_ms;
            lan_test_freeze_ms = 0;
            sleep_ms(ms);
        }
#endif
        fd_set rf;
        FD_ZERO(&rf);
        sock_t maxs = L.U;
        pthread_mutex_lock(&g_lan_mu);
        uint32_t gen = L.gen;
        FD_SET(L.U, &rf);
#define ADD(s) do { if ((s) != BAD_SOCK) { FD_SET((s), &rf); if ((s) > maxs) maxs = (s); } } while (0)
        ADD(L.T);
        ADD(L.htcp);
        for (int i = 0; i < L.npend; i++) ADD(L.pend[i].s);
        for (int k = 1; k < 8; k++) if (L.peers_[k].active) ADD(L.peers_[k].tcp);
#undef ADD
        pthread_mutex_unlock(&g_lan_mu);
        struct timeval tv = {0, 50000};
        int r = select((int)maxs + 1, &rf, NULL, NULL, &tv);
        if (L.stop) break;
        if (r > 0 && FD_ISSET(L.U, &rf)) {
            for (int i = 0; i < 64; i++) {  // (bounded: the rest waits for the next round)
                struct sockaddr_in from;
                socklen_t_ fl = sizeof from;
                int n = (int)recvfrom(L.U, (char *)buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
                if (n < 0) break;
                if ((size_t)fl >= sizeof from) on_udp(buf, (size_t)n, &from);
            }
        }
        pthread_mutex_lock(&g_lan_mu);
        if (r > 0 && gen == L.gen) {  // (a socket closed meanwhile: its readiness means nothing; next round)
            int st = get_state();
            if (st == ST_AP_CREATED) host_tcp();
            else if (st == ST_STATION_CONNECTED) station_tcp();
        } else if (r < 0 && gen == L.gen) {
            sleep_ms(10);
        }
        periodic();
        pthread_mutex_unlock(&g_lan_mu);
    }
    return NULL;
}

// ------------------------------------------------------------------ start / stop
static void read_config(void) {
    const char *e;
    L.verbose = (e = getenv("D3_LAN_LOG")) && *e == '1';
    L.base = 41800;
    if ((e = getenv("D3_LAN_PORT")) && atoi(e) >= 1024 && atoi(e) <= 65535 - PORT_COUNT) L.base = (uint16_t)atoi(e);
    L.bind_ip = 0;
    const char *end;
    uint32_t ip;
    if ((e = getenv("D3_LAN_BIND")) && parse_ipv4(e, &end, &ip)) {
        if (lan_addr_private(ip)) L.bind_ip = ip;
        else LANLOG("D3_LAN_BIND %s is not a home-network address: ignored\n", e);
    }
    L.timeout_ms = 10000;
    if ((e = getenv("D3_LAN_TIMEOUT")) && atoi(e) >= 1 && atoi(e) <= 120) L.timeout_ms = (uint32_t)atoi(e) * 1000u;
    // lan_peers (+ D3_LAN_PEERS): IPv4 literals, private only
    L.npeers = 0;
    const char *lists[2] = {CFG_PEERS, getenv("D3_LAN_PEERS")};
    for (int li = 0; li < 2; li++) {
        const char *s = lists[li];
        while (s && *s && L.npeers < 16) {
            while (*s == ' ' || *s == ',' || *s == ';' || *s == '\t') s++;
            if (!*s) break;
            if (parse_ipv4(s, &end, &ip) && (!*end || *end == ',' || *end == ' ' || *end == ';')) {
                char b[16];
                if (lan_addr_private(ip)) L.peers[L.npeers++] = ip;
                else LANLOG("LAN address %s is not on a home network: ignored\n", ipstr(ip, b));
                s = end;
            } else {
                LANLOG("LAN addresses: '%.20s' is not an IPv4 address: ignored\n", s);
                while (*s && *s != ',' && *s != ' ' && *s != ';') s++;
            }
        }
    }
    const char *room = CFG_ROOM;
    L.room = room && room[0] ? fnv64("d3lan-room:", room) : 0;
    memset(&L.compat, 0, sizeof L.compat);
    L.compat.proto = LAN_PROTO;
    snprintf(L.compat.version, sizeof L.compat.version, "%s", LAN_VERSION);
    L.compat.rules = rules_hash();
    L.compat.room = L.room;
}

static bool open_udp(void) {
    for (int i = 0; i < PORT_COUNT; i++) {
        sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == BAD_SOCK) return false;
        exclusive_port(s);
        int one = 1;
        setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof one);
        struct sockaddr_in a;
        sa_make(&a, L.bind_ip, (uint16_t)(L.base + i));
        if (bind(s, (struct sockaddr *)&a, sizeof a) == 0) {
            set_nonblocking(s);
#ifdef _WIN32
            BOOL off = FALSE;  // (else an ICMP "port unreachable" breaks the next recvfrom with WSAECONNRESET)
            DWORD got = 0;
            WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &got, NULL, NULL);
#endif
            L.U = s;
            L.uport = (uint16_t)(L.base + i);
            return true;
        }
        sock_close(s);
    }
    return false;
}

static bool open_tcp_listen(void) {
    for (int attempt = 0; attempt < 2; attempt++) {
        sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == BAD_SOCK) return false;
        exclusive_port(s);
        struct sockaddr_in a;
        sa_make(&a, L.bind_ip, attempt == 0 ? L.uport : 0);  // (the UDP port's number, else any)
        if (bind(s, (struct sockaddr *)&a, sizeof a) == 0 && listen(s, 8) == 0) {
            socklen_t_ al = sizeof a;
            getsockname(s, (struct sockaddr *)&a, &al);
            set_nonblocking(s);
            L.T = s;
            L.tport = sa_port(&a);
            L.gen++;
            return true;
        }
        sock_close(s);
    }
    return false;
}

// D3_LAN_WATCH=1 (bring-up): the game's own network state once a second (Console::Online statics through the GOT
// entries its functions read: seNetworkMode 0x114ad98, IsNetworkChanging's 0x114b0b8 / 0x114b0c0, 0x114b0c8,
// 0x114b198, 0x114b1a8, sbNetworkConnected 0x114b130; bdNetImpl singleton 0x114b200, status at +0x218)
static void *lan_watch(void *arg) {
    (void)arg;
    static const uint32_t got[] = {0x114ad98, 0x114b0b8, 0x114b0c0, 0x114b0c8, 0x114b198, 0x114b1a8, 0x114b130};
    for (;;) {
        sleep_ms(1000);
        char b[256];
        int n = 0;
        for (size_t i = 0; i < sizeof got / sizeof got[0]; i++) {
            uint64_t p = *(volatile uint64_t *)(uintptr_t)(0x7000000000ull + got[i]);
            n += snprintf(b + n, sizeof b - n, " %x=%d", got[i], p ? *(volatile int32_t *)(uintptr_t)p : -99);
        }
        uint64_t pp = *(volatile uint64_t *)(uintptr_t)(0x7000000000ull + 0x114b200);
        uint64_t net = pp ? *(volatile uint64_t *)(uintptr_t)pp : 0;
        uint64_t ppp = *(volatile uint64_t *)(uintptr_t)(0x7000000000ull + 0x114b1b8);  // sptParty
        uint64_t party = ppp ? *(volatile uint64_t *)(uintptr_t)ppp : 0;
        uint64_t pt = *(volatile uint64_t *)(uintptr_t)(0x7000000000ull + 0x114aa30);  // GamerProfile users (0x1e98 each)
        LOG("[lan] watch%s net status %d ldn state %d party host %d conn %d state %d/%d signed %d %llx %llx\n", b,
            net ? *(volatile int32_t *)(uintptr_t)(net + 0x218) : -99, get_state(),
            party ? *(volatile int32_t *)(uintptr_t)(party + 0x90) : -99,
            party ? *(volatile int32_t *)(uintptr_t)(party + 0x20) : -99,
            party ? *(volatile int32_t *)(uintptr_t)(party + 0xb4) : -99,
            party ? *(volatile int32_t *)(uintptr_t)(party + 0xb8) : -99,
            pt ? *(volatile int32_t *)(uintptr_t)(pt + 0x228) : -99,
            pt ? (unsigned long long)*(volatile uint64_t *)(uintptr_t)pt : 0ull,
            pt ? (unsigned long long)*(volatile uint64_t *)(uintptr_t)(pt + 8) : 0ull);
    }
    return NULL;
}

static uint32_t lan_initialize(void) {
    static int watch;
    if (!watch++ && getenv("D3_LAN_WATCH")) {
        pthread_t t;
        pthread_create(&t, NULL, lan_watch, NULL);
        pthread_detach(t);
    }
    pthread_mutex_lock(&g_lan_mu);
    if (L.inited) { pthread_mutex_unlock(&g_lan_mu); return 0; }
    wsa_start();
    read_config();
    if (!open_udp()) {
        char b[16];
        LANLOG("no free LAN port (%s, %u..%u): LAN play is not available\n", ipstr(L.bind_ip, b), L.base,
               L.base + PORT_COUNT - 1);
        pthread_mutex_unlock(&g_lan_mu);
        return R_DEVICE_NOT_AVAILABLE;
    }
    L.stop = false;
    L.next_probe = 0;
    L.last_ping = now_ms();
    L.disc_reason = DR_NONE;
    if (pthread_create(&L.thread, NULL, lan_thread, NULL) != 0) {
        close_sock(&L.U);
        pthread_mutex_unlock(&g_lan_mu);
        return R_DEVICE_NOT_AVAILABLE;
    }
    L.thread_up = true;
    L.inited = true;
    char b[16];
    LANLOG("LAN play ready on %s port %u (%s, %d extra addresses%s)\n", ipstr(L.bind_ip, b), L.uport, L.compat.version,
           L.npeers, L.room ? ", room code set" : "");
    set_state(ST_INITIALIZED);
    pthread_mutex_unlock(&g_lan_mu);
    return 0;
}

static void station_close(int reason) {  // (g_lan_mu) a BYE to the host, then the connection
    if (L.htcp != BAD_SOCK) {
        uint16_t r = (uint16_t)reason;
        tcp_send(L.htcp, F_BYE, &r, sizeof r);
        close_sock(&L.htcp);
    }
    L.hrxn = 0;
}

static void clear_session(void) {  // (g_lan_mu)
    memset(&L.net, 0, sizeof L.net);
    memset(L.updates, 0, sizeof L.updates);
    L.subnet = 0;
    L.my_node = 0;
    L.tag = L.my_token = L.host_token = 0;
}

static void lan_finalize(void) {
    pthread_mutex_lock(&g_lan_mu);
    if (!L.inited) { pthread_mutex_unlock(&g_lan_mu); return; }
    host_close_all(DR_DESTROYED_BY_USER);
    station_close(DR_USER);
    L.stop = true;
    pthread_mutex_unlock(&g_lan_mu);
    if (L.thread_up) pthread_join(L.thread, NULL);
    pthread_mutex_lock(&g_lan_mu);
    L.thread_up = false;
    close_sock(&L.U);
    clear_session();
    memset(L.cache, 0, sizeof L.cache);
    L.inited = false;
    set_state(ST_NONE);
    LANLOG("LAN play closed\n");
    pthread_mutex_unlock(&g_lan_mu);
}

RT_ON_RESET(lan_reset) {
    lan_finalize();
    g_event = NULL;  // (the kernel's handles are gone)
}

// ------------------------------------------------------------------ the commands
static void create_network(const SecurityConfig *sec, const UserConfig *user, const NetworkConfig *cfg) {  // (g_lan_mu)
    clear_session();
    L.sec = *sec;
    L.cfg = *cfg;
    NetworkInfo *n = &L.net;
    n->id.intent = cfg->intent;
    rnd_bytes(&n->id.session, sizeof n->id.session);
    L.subnet = 0xA9FE0000u | (uint32_t)(1 + n->id.session.r[0] % 254) << 8;
    mac_of(&n->common.bssid, 0);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) n->common.ssid.raw[i] = hex[rnd32() & 15];
    n->common.ssid.len = 32;
    n->common.channel = cfg->channel ? cfg->channel : 6;
    n->common.link_level = 3;
    n->common.network_type = 2;
    rnd_bytes(n->ldn.server_random, sizeof n->ldn.server_random);
    n->ldn.security_mode = sec->mode;
    n->ldn.accept_policy = L.accept_policy;
    n->ldn.node_max = cfg->node_max;
    n->ldn.node_count = 1;
    for (int k = 0; k < 8; k++) n->ldn.nodes[k].node_id = (int8_t)k;
    NodeInfo *h = &n->ldn.nodes[0];
    h->ipv4 = vip_of(0);
    mac_of(&h->mac, 0);
    h->connected = 1;
    copy_name(h->user, user->user);
    h->version = cfg->version;
    n->ldn.adv_size = L.adv_size;
    memcpy(n->ldn.adv, L.adv, L.adv_size);
    L.tag = rnd32() | 1;
    L.host_token = rnd32() | 1;
    L.my_node = 0;
    L.updates[0] = UPD_CONNECT;
    for (int k = 1; k < 8; k++) { memset(&L.peers_[k], 0, sizeof(Peer)); L.peers_[k].tcp = BAD_SOCK; }
}

static uint32_t cmd_create(IpcReq *req) {  // 202 / 203
    if (req->data_size < 0x98) return R_INVALID_ARGUMENT;
    SecurityConfig sec;
    UserConfig user;
    NetworkConfig cfg;
    memcpy(&sec, req->data, sizeof sec);
    memcpy(&user, req->data + 0x44, sizeof user);
    memcpy(&cfg, req->data + 0x78, sizeof cfg);
    user.user[32] = 0;
    if (cfg.node_max < 1 || cfg.node_max > 8 || sec.pass_size > 64) return R_INVALID_ARGUMENT;
    pthread_mutex_lock(&g_lan_mu);
    uint32_t r = 0;
    if (get_state() != ST_AP) r = R_INVALID_STATE;
    else if (!open_tcp_listen()) {
        LANLOG("could not open the join port: hosting is not available\n");
        r = R_DEVICE_NOT_AVAILABLE;
    } else {
        create_network(&sec, &user, &cfg);
        char b[16], nm[33];
        LANLOG("hosting as %s (%s, up to %d players, join port %u)\n", safe_name(user.user, nm), ipstr(vip_of(0), b),
               cfg.node_max, L.tport);
        set_state(ST_AP_CREATED);
        L.next_probe = 0;
    }
    pthread_mutex_unlock(&g_lan_mu);
    return r;
}

static void destroy_network(void) {  // (g_lan_mu)
    host_close_all(DR_DESTROYED_BY_USER);
    clear_session();
    set_state(ST_AP);
}

static uint32_t cmd_scan(IpcReq *req, IpcResp *resp) {  // 102 / 103
    if (req->data_size < 0x68) return R_INVALID_ARGUMENT;
    ScanFilter f;
    memcpy(&f, req->data + 8, sizeof f);
    IpcBuf *ob = out_buf(req, 0);
    uint32_t cap = ob ? (uint32_t)(ob->size / sizeof(NetworkInfo)) : 0;
    pthread_mutex_lock(&g_lan_mu);
    int st = get_state();
    if (st == ST_NONE || st == ST_ERROR) { pthread_mutex_unlock(&g_lan_mu); return R_INVALID_STATE; }
    send_probes();
    pthread_mutex_unlock(&g_lan_mu);
    for (int i = 0; i < SCAN_WAIT_MS / 10 && !g_rt_unwind; i++) sleep_ms(10);
    uint32_t n = 0;
    pthread_mutex_lock(&g_lan_mu);
    uint64_t t = now_ms();
    for (int i = 0; i < CACHE_MAX && n < cap; i++) {
        Offer *c = &L.cache[i];
        if (!c->used || t - c->seen > OFFER_TTL_MS || !filter_match(&f, &c->info)) continue;
        if (get_state() == ST_AP_CREATED && !memcmp(&c->info.id.session, &L.net.id.session, sizeof(SessionId))) continue;
        memcpy((uint8_t *)(uintptr_t)ob->addr + (size_t)n * sizeof(NetworkInfo), &c->info, sizeof(NetworkInfo));
        n++;
    }
    pthread_mutex_unlock(&g_lan_mu);
    VLOG("scan: %u game(s)\n", n);
    OUT(uint32_t, 0) = n;
    resp_size(resp, 4);
    return 0;
}

// Station join (302). Runs on the calling game thread; the lock is only taken for short moments.
static uint32_t cmd_connect(IpcReq *req) {
    IpcBuf *ib = in_buf(req, 0);
    if (req->data_size < 0x7C || !ib || ib->size < sizeof(NetworkInfo)) return R_INVALID_ARGUMENT;
    SecurityConfig sec;
    UserConfig user;
    int32_t version;
    static NetworkInfo want;  // (guest calls are serialised by the game's network thread; g_lan_mu below)
    memcpy(&sec, req->data, sizeof sec);
    memcpy(&user, req->data + 0x44, sizeof user);
    memcpy(&version, req->data + 0x74, 4);
    user.user[32] = 0;
    if (sec.pass_size > 64) return R_INVALID_ARGUMENT;

    pthread_mutex_lock(&g_lan_mu);
    memcpy(&want, (const void *)(uintptr_t)ib->addr, sizeof want);
    if (get_state() != ST_STATION) { pthread_mutex_unlock(&g_lan_mu); return R_INVALID_STATE; }
    Offer *o = NULL;
    for (int i = 0; i < CACHE_MAX; i++)
        if (L.cache[i].used && !memcmp(&L.cache[i].info.id.session, &want.id.session, sizeof(SessionId))) o = &L.cache[i];
    if (!o) { pthread_mutex_unlock(&g_lan_mu); LANLOG("join: that game is no longer there\n"); return R_CONNECT_NOT_FOUND; }
    uint32_t hip = o->ip;
    uint16_t tport = o->tport, uport = o->uport;
    FJoin j;
    memset(&j, 0, sizeof j);
    j.c = L.compat;
    j.session = want.id.session;
    j.sec_mode = sec.mode;
    j.pass_size = sec.pass_size;
    memcpy(j.pass, sec.pass, sec.pass_size);
    j.version = (int16_t)version;
    copy_name(j.user, user.user);
    pthread_mutex_unlock(&g_lan_mu);

    char b[16], nm[33];
    LANLOG("joining %s's game at %s\n", safe_name(want.ldn.nodes[0].user, nm), ipstr(hip, b));
    uint64_t deadline = now_ms() + JOIN_MS;
    uint32_t result = R_CONNECT_TIMEOUT;
    sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == BAD_SOCK) return R_CONNECT_FAILURE;
    set_nonblocking(s);
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    struct sockaddr_in ha;
    sa_make(&ha, hip, tport);
    bool connected = connect(s, (struct sockaddr *)&ha, sizeof ha) == 0;
    if (!connected && !ERR_INPROGRESS(sock_errno())) { result = R_CONNECT_FAILURE; goto fail; }
    while (!connected) {
        if (now_ms() >= deadline || g_rt_unwind) goto fail;
        fd_set w, e;
        FD_ZERO(&w);
        FD_ZERO(&e);
        FD_SET(s, &w);
        FD_SET(s, &e);
        struct timeval tv = {0, 100000};
        if (select((int)s + 1, NULL, &w, &e, &tv) > 0) {
            int err = 0;
            socklen_t_ el = sizeof err;
            getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &el);
            if (err || FD_ISSET(s, &e)) { result = R_CONNECT_FAILURE; goto fail; }
            connected = true;
        }
    }
    if (!tcp_send(s, F_JOIN, &j, sizeof j)) { result = R_CONNECT_FAILURE; goto fail; }

    static uint8_t rx[RX_MAX];  // (see `want`)
    uint32_t rxn = 0;
    FAccept acc;
    bool accepted = false;
    uint64_t next_hello = 0;
    for (;;) {
        uint64_t t = now_ms();
        if (t >= deadline || g_rt_unwind) goto fail;
        if (accepted && t >= next_hello) {
            UHello h;
            memset(&h, 0, sizeof h);
            memcpy(h.h.magic, "D3LN", 4);
            h.h.proto = LAN_PROTO;
            h.h.type = U_HELLO;
            h.tag = acc.tag;
            h.token = acc.token;
            h.node = acc.node;
            struct sockaddr_in hu;
            sa_make(&hu, hip, uport);
            pthread_mutex_lock(&g_lan_mu);
            udp_send(&hu, &h, sizeof h);
            pthread_mutex_unlock(&g_lan_mu);
            next_hello = t + 200;
        }
        fd_set r;
        FD_ZERO(&r);
        FD_SET(s, &r);
        struct timeval tv = {0, 50000};
        if (select((int)s + 1, &r, NULL, NULL, &tv) > 0 && !rx_fill(s, rx, &rxn)) { result = R_CONNECT_FAILURE; goto fail; }
        uint8_t type;
        const uint8_t *body;
        uint32_t blen, used;
        int fr;
        while ((fr = frame_peek(rx, rxn, &type, &body, &blen, &used)) == 1) {
            if (type == F_REJECT && blen == 4) {
                memcpy(&result, body, 4);
                if ((result & 0x1ff) != 203) result = R_CONNECT_REJECTED;  // (only ldn results reach the game)
                LANLOG("join refused by the host (result %u)\n", result >> 9);
                goto fail;
            } else if (type == F_ACCEPT && blen == sizeof(FAccept) && !accepted) {
                memcpy(&acc, body, sizeof acc);
                if (acc.node < 1 || acc.node > 7 || memcmp(&acc.info.id.session, &want.id.session, sizeof(SessionId))) {
                    result = R_CONNECT_FAILURE;
                    goto fail;
                }
                accepted = true;
                next_hello = 0;
            } else if (type == F_NETINFO && blen == sizeof(NetworkInfo) && accepted) {
                static NetworkInfo n;
                memcpy(&n, body, sizeof n);
                sanitize_info(&n);
                if (memcmp(&n.id.session, &want.id.session, sizeof(SessionId))) { result = R_CONNECT_FAILURE; goto fail; }
                if (acc.node < n.ldn.node_max && n.ldn.nodes[acc.node].connected) {
                    rx_drop(rx, &rxn, used);
                    // joined: hand the connection to the LAN thread
                    pthread_mutex_lock(&g_lan_mu);
                    if (get_state() != ST_STATION || L.stop) {
                        pthread_mutex_unlock(&g_lan_mu);
                        result = R_INVALID_STATE;
                        goto fail;
                    }
                    L.net = n;
                    L.subnet = n.ldn.nodes[0].ipv4 & 0xFFFFFF00u;
                    L.my_node = acc.node;
                    L.tag = acc.tag;
                    L.my_token = acc.token;
                    L.host_token = acc.host_token;
                    L.htcp = s;
                    sa_make(&L.hudp, hip, uport);
                    memcpy(L.hrx, rx, rxn);
                    L.hrxn = rxn;
                    L.h_last_heard = now_ms();
                    L.disc_reason = DR_NONE;
                    L.gen++;
                    memset(L.updates, 0, sizeof L.updates);
                    for (int i = 0; i < 8; i++) if (n.ldn.nodes[i].connected) L.updates[i] = UPD_CONNECT;
                    set_state(ST_STATION_CONNECTED);
                    LANLOG("joined as node %d (%s)\n", acc.node, ipstr(vip_of(acc.node), b));
                    pthread_mutex_unlock(&g_lan_mu);
                    return 0;
                }
            } else if (type == F_BYE) {
                result = R_CONNECT_REJECTED;
                goto fail;
            } else if (type != F_PING && type != F_NETINFO) {
                result = R_CONNECT_FAILURE;
                goto fail;
            }
            rx_drop(rx, &rxn, used);
        }
        if (fr < 0) { result = R_CONNECT_FAILURE; goto fail; }
    }
fail:
    sock_close(s);
    if (result == R_CONNECT_TIMEOUT) LANLOG("join timed out\n");
    else if (result == R_CONNECT_FAILURE) LANLOG("join failed: no connection to %s:%u\n", ipstr(hip, b), tport);
    return result;
}

void lan_ldn_user(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    uint32_t r = 0;
    int st = get_state();
    if (req->cmd != 0 && req->cmd != 1 && req->cmd != 101) VLOG("ldn cmd %u (state %d)\n", req->cmd, st);
    switch (req->cmd) {
    case 0:  // GetState
        OUT(uint32_t, 0) = (uint32_t)st;
        resp_size(resp, 4);
        return;
    case 1: case 101: {  // GetNetworkInfo / GetNetworkInfoLatestUpdate
        IpcBuf *b0 = out_buf(req, 0), *b1 = req->cmd == 101 ? out_buf(req, 1) : NULL;
        pthread_mutex_lock(&g_lan_mu);
        st = get_state();
        if (st != ST_AP_CREATED && st != ST_STATION_CONNECTED) r = R_INVALID_STATE;
        else {
            if (b0 && b0->size >= sizeof(NetworkInfo)) memcpy((void *)(uintptr_t)b0->addr, &L.net, sizeof L.net);
            if (b1) {
                uint8_t *u = (uint8_t *)(uintptr_t)b1->addr;
                for (uint64_t i = 0; i < b1->size / 8; i++) {
                    memset(u + i * 8, 0, 8);
                    if (i < 8) u[i * 8] = L.updates[i];
                }
                memset(L.updates, 0, sizeof L.updates);
            }
        }
        pthread_mutex_unlock(&g_lan_mu);
        break;
    }
    case 2:  // GetIpv4Address
        pthread_mutex_lock(&g_lan_mu);
        st = get_state();
        if (st != ST_AP_CREATED && st != ST_STATION_CONNECTED) r = R_INVALID_STATE;
        else {
            OUT(uint32_t, 0) = vip_of(L.my_node);
            OUT(uint32_t, 4) = 0xFFFFFF00u;
            resp_size(resp, 8);
        }
        pthread_mutex_unlock(&g_lan_mu);
        break;
    case 3:  // GetDisconnectReason
        OUT(uint16_t, 0) = L.disc_reason;
        resp_size(resp, 4);
        break;
    case 4: case 5:  // GetSecurityParameter / GetNetworkConfig
        pthread_mutex_lock(&g_lan_mu);
        st = get_state();
        if (st != ST_AP_CREATED && st != ST_STATION_CONNECTED) r = R_INVALID_STATE;
        else if (req->cmd == 4) {
            memcpy(resp->data, L.net.ldn.server_random, 16);
            memcpy(resp->data + 16, &L.net.id.session, 16);
            resp_size(resp, 0x20);
        } else {
            NetworkConfig c;
            memset(&c, 0, sizeof c);
            c.intent = L.net.id.intent;
            c.channel = L.net.common.channel;
            c.node_max = L.net.ldn.node_max;
            c.version = L.net.ldn.nodes[0].version;
            memcpy(resp->data, &c, sizeof c);
            resp_size(resp, sizeof c);
        }
        pthread_mutex_unlock(&g_lan_mu);
        break;
    case 100:  // AttachStateChangeEvent
        if (!g_event) {
            uint32_t w, rd;
            g_event = kernel_create_event_pair(&w, &rd);
            resp->copy_handles[resp->ncopy++] = rd;
        } else
            resp->copy_handles[resp->ncopy++] = kernel_new_handle((KObject *)g_event);
        break;
    case 102: case 103: r = cmd_scan(req, resp); break;
    case 104: case 207: case 208: case 209:  // wireless controller restriction, accept policy / filter
        if (req->cmd == 207 && req->data_size >= 1) {
            pthread_mutex_lock(&g_lan_mu);
            L.accept_policy = req->data[0];
            L.net.ldn.accept_policy = req->data[0];
            pthread_mutex_unlock(&g_lan_mu);
        }
        break;
    case 200:  // OpenAccessPoint
        pthread_mutex_lock(&g_lan_mu);
        st = get_state();
        if (st == ST_INITIALIZED || st == ST_AP) set_state(ST_AP);
        else r = R_INVALID_STATE;
        pthread_mutex_unlock(&g_lan_mu);
        break;
    case 201:  // CloseAccessPoint
        pthread_mutex_lock(&g_lan_mu);
        st = get_state();
        if (st == ST_AP_CREATED) destroy_network();
        if (st == ST_AP || st == ST_AP_CREATED) set_state(ST_INITIALIZED);
        else r = R_INVALID_STATE;
        pthread_mutex_unlock(&g_lan_mu);
        break;
    case 202: case 203: r = cmd_create(req); break;
    case 204:  // DestroyNetwork
        pthread_mutex_lock(&g_lan_mu);
        if (get_state() == ST_AP_CREATED) { destroy_network(); LANLOG("hosting ended\n"); }
        else r = R_INVALID_STATE;
        pthread_mutex_unlock(&g_lan_mu);
        break;
    case 205: {  // Reject(ipv4)
        uint32_t ip = req->data_size >= 4 ? IN(uint32_t, 0) : 0;
        pthread_mutex_lock(&g_lan_mu);
        if (get_state() != ST_AP_CREATED) r = R_INVALID_STATE;
        else {
            r = R_NODE_NOT_FOUND;
            for (int k = 1; k < 8; k++)
                if (L.peers_[k].active && L.net.ldn.nodes[k].ipv4 == ip) { host_drop(k, DR_REJECTED, "removed by the host"); r = 0; }
        }
        pthread_mutex_unlock(&g_lan_mu);
        break;
    }
    case 206: {  // SetAdvertiseData
        IpcBuf *ib = in_buf(req, 0);
        uint64_t n = ib ? ib->size : 0;
        if (n > sizeof L.adv) { r = R_INVALID_ARGUMENT; break; }
        pthread_mutex_lock(&g_lan_mu);
        st = get_state();
        if (st == ST_NONE) r = R_INVALID_STATE;
        else {
            memset(L.adv, 0, sizeof L.adv);
            if (n) memcpy(L.adv, (const void *)(uintptr_t)ib->addr, n);
            L.adv_size = (uint16_t)n;
            if (st == ST_AP_CREATED) {
                memcpy(L.net.ldn.adv, L.adv, sizeof L.adv);
                L.net.ldn.adv_size = L.adv_size;
                host_send_netinfo();
            }
        }
        pthread_mutex_unlock(&g_lan_mu);
        break;
    }
    case 300:  // OpenStation
        pthread_mutex_lock(&g_lan_mu);
        st = get_state();
        if (st == ST_INITIALIZED || st == ST_STATION) { L.disc_reason = DR_NONE; set_state(ST_STATION); }
        else r = R_INVALID_STATE;
        pthread_mutex_unlock(&g_lan_mu);
        break;
    case 301:  // CloseStation
        pthread_mutex_lock(&g_lan_mu);
        st = get_state();
        if (st == ST_STATION || st == ST_STATION_CONNECTED) {
            if (st == ST_STATION_CONNECTED) LANLOG("left the host's game\n");
            station_close(DR_USER);
            clear_session();
            set_state(ST_INITIALIZED);
        } else r = R_INVALID_STATE;
        pthread_mutex_unlock(&g_lan_mu);
        break;
    case 302: r = cmd_connect(req); break;
    case 303: r = R_CONNECT_NOT_FOUND; break;  // ConnectPrivate (not used by the game)
    case 304:  // Disconnect
        pthread_mutex_lock(&g_lan_mu);
        if (get_state() == ST_STATION_CONNECTED) {
            LANLOG("left the host's game\n");
            station_close(DR_USER);
            clear_session();
            L.disc_reason = DR_USER;
            set_state(ST_STATION);
        }
        pthread_mutex_unlock(&g_lan_mu);
        break;
    case 400: case 402: case 403: case 404:  // Initialize / Initialize2 (the SDK calls 402)
        r = lan_enabled() ? lan_initialize() : R_DEVICE_DISABLED;
        break;
    case 401: lan_finalize(); break;  // Finalize
    default: {
        static int n;
        if (n++ < 20) LANLOG("ldn cmd %u: not supported\n", req->cmd);
        r = R_INVALID_STATE;
    }
    }
    resp->result = r;
}

bool lan_enabled(void) {
    static volatile int v = -1;
    if (v < 0) {
        const char *e = getenv("D3_LAN");
        v = e && *e ? *e == '1' : CFG_PLAY ? 1 : 0;
    }
    return v == 1;
}

#else
typedef int lan_c_unused;  // (LAN_INTEGRATED 0: nothing is built)
#endif
