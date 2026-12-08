// LAN play, part 2: bsd:u / bsd:s (nn::socket) as virtual UDP sockets. See lan.h for the overview.
//
// The game's ad-hoc traffic is one UDP socket (DemonWare, port 3074, broadcast on, non-blocking). Here every socket
// is virtual: it can only reach the virtual 169.254.S.x addresses of the current ldn session (lan.c carries the
// datagrams inside its one real UDP socket), its own address, and 127.0.0.1 inside this process. Anything else - a
// real address, a TCP connection - fails with ENETUNREACH, so the game can never reach the internet through it.
// With LAN play off every command gets the generic IPC stub's answer (result 0, zeroed output, the same log line).
//
// Own code (GPL-2.0). Command ids were read from the game's SDK module (design 2.2); request layouts and the
// FreeBSD errno / option values follow Ryujinx's BSD service (MIT, third_party/ryujinx/LICENSE.txt) and switchbrew.
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lan.h"

#if LAN_INTEGRATED || defined(LAN_SELFTEST)

#include "../hle.h"

// FreeBSD values the game uses
enum {
    E_BADF = 9, E_ACCES = 13, E_INVAL = 22, E_MFILE = 24, E_AGAIN = 35, E_DESTADDRREQ = 39, E_MSGSIZE = 40,
    E_PROTOTYPE = 41, E_OPNOTSUPP = 45, E_AFNOSUPPORT = 47, E_ADDRINUSE = 48, E_ADDRNOTAVAIL = 49, E_NETUNREACH = 51,
    E_NOTCONN = 57,
};
enum { B_AF_INET = 2, B_SOCK_STREAM = 1, B_SOCK_DGRAM = 2, B_SOCK_NONBLOCK = 0x20000000 };
enum { B_SOL_SOCKET = 0xffff, B_SO_REUSEADDR = 4, B_SO_BROADCAST = 0x20, B_SO_SNDBUF = 0x1001, B_SO_RCVBUF = 0x1002,
       B_SO_RCVTIMEO = 0x1006, B_SO_ERROR = 0x1007, B_SO_TYPE = 0x1008 };
// (O_NONBLOCK is the SDK's 0x800: bdPlatformSocket::create ORs it into F_GETFL. With 4 the game's socket stayed
// blocking and its network thread hung in the first RecvFrom - Local Communication never finished switching.)
enum { B_MSG_PEEK = 2, B_MSG_DONTWAIT = 0x80, B_F_GETFL = 3, B_F_SETFL = 4, B_O_RDWR = 2, B_O_NONBLOCK = 0x800 };
enum { B_POLLIN = 1, B_POLLOUT = 4, B_POLLERR = 8, B_POLLNVAL = 0x20, B_POLLRDNORM = 0x40, B_POLLWRNORM = 4 };
#define B_FIONBIO 0x8004667eu
#define B_FIONREAD 0x4004667fu

#define NSOCK 64
#define FD_BASE 3
#define QMAX 256  // datagrams queued per socket (the oldest is dropped)

typedef struct Dg { struct Dg *next; uint32_t src_vip; uint16_t sport; uint16_t len; uint8_t data[]; } Dg;
typedef struct {
    bool used, nonblock, bcast, bound, connected;
    int type;
    uint32_t vip;  // bound address (0 = any)
    uint16_t port;
    uint32_t peer_vip;
    uint16_t peer_port;
    uint64_t rcvtimeo_ms;  // 0 = wait for ever
    Dg *head, *tail;
    int qn;
} VSock;

static pthread_mutex_t g_bsd_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_bsd_cond = PTHREAD_COND_INITIALIZER;
static VSock g_s[NSOCK];

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

// (g_bsd_mu) waits for a delivery; false once deadline (0 = none) passed or the game is being torn down
static bool wait_data(uint64_t deadline) {
    if (g_rt_unwind) return false;
    uint64_t t = mono_ms();
    if (deadline && t >= deadline) return false;
    uint64_t slice = 100;  // (re-checks g_rt_unwind)
    if (deadline && deadline - t < slice) slice = deadline - t;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)(slice * 1000000u);
    ts.tv_sec += ts.tv_nsec / 1000000000L;
    ts.tv_nsec %= 1000000000L;
    pthread_cond_timedwait(&g_bsd_cond, &g_bsd_mu, &ts);
    return true;
}

static void ret(IpcResp *resp, int32_t r, uint32_t err) {
    OUT(int32_t, 0) = r;
    OUT(uint32_t, 4) = err;
    resp_size(resp, 8);
}

static VSock *sock_get(uint32_t fd) {  // (g_bsd_mu)
    if (fd < FD_BASE || fd >= FD_BASE + NSOCK) return NULL;
    VSock *s = &g_s[fd - FD_BASE];
    return s->used ? s : NULL;
}

static void q_free(VSock *s) {
    for (Dg *d = s->head, *n; d; d = n) { n = d->next; free(d); }
    s->head = s->tail = NULL;
    s->qn = 0;
}

static bool port_taken(uint16_t port, uint32_t vip) {  // (g_bsd_mu)
    for (int i = 0; i < NSOCK; i++)
        if (g_s[i].used && g_s[i].bound && g_s[i].type == B_SOCK_DGRAM && g_s[i].port == port &&
            (!g_s[i].vip || !vip || g_s[i].vip == vip))
            return true;
    return false;
}

static bool bind_ephemeral(VSock *s) {  // (g_bsd_mu)
    for (uint32_t p = 49152; p < 65536; p++)
        if (!port_taken((uint16_t)p, 0)) {
            s->bound = true;
            s->vip = 0;
            s->port = (uint16_t)p;
            return true;
        }
    return false;
}

// guest sockaddr_in (BSD: u8 len, u8 family, u16 port BE, u32 addr BE, 8 zero bytes)
static bool sa_read(const IpcBuf *b, uint32_t *ip, uint16_t *port) {
    if (!b || b->size < 8) return false;
    const uint8_t *p = (const uint8_t *)(uintptr_t)b->addr;
    if (p[1] != B_AF_INET) return false;
    *port = (uint16_t)(p[2] << 8 | p[3]);
    *ip = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 8 | p[7];
    return true;
}
static uint32_t sa_write(IpcBuf *b, uint32_t ip, uint16_t port) {
    if (!b || !b->size) return 0;
    uint8_t a[16] = {16, B_AF_INET, (uint8_t)(port >> 8), (uint8_t)port, (uint8_t)(ip >> 24), (uint8_t)(ip >> 16),
                     (uint8_t)(ip >> 8), (uint8_t)ip};
    memcpy((void *)(uintptr_t)b->addr, a, b->size < 16 ? b->size : 16);
    return 16;
}

static bool is_bcast(uint32_t dst, uint32_t own) {
    return dst == 0xFFFFFFFFu || (own && dst == ((own & 0xFFFFFF00u) | 0xFF));
}

// ------------------------------------------------------------------ deliveries (lan.c's thread, and local sends)
static void enqueue(VSock *s, uint32_t src_vip, uint16_t sport, const void *data, uint32_t len) {  // (g_bsd_mu)
    Dg *d = malloc(sizeof *d + len);
    if (!d) return;
    d->next = NULL;
    d->src_vip = src_vip;
    d->sport = sport;
    d->len = (uint16_t)len;
    if (len) memcpy(d->data, data, len);
    if (s->qn >= QMAX) {  // (drop the oldest)
        Dg *o = s->head;
        s->head = o->next;
        if (!s->head) s->tail = NULL;
        free(o);
        s->qn--;
    }
    if (s->tail) s->tail->next = d;
    else s->head = d;
    s->tail = d;
    s->qn++;
}

void bsd_deliver(uint32_t src_vip, uint16_t sport, uint32_t dst_vip, uint16_t dport, bool broadcast, const void *data,
                 uint32_t len) {
    if (len > LAN_MAX_DATAGRAM) return;
    pthread_mutex_lock(&g_bsd_mu);
    bool any = false;
    for (int i = 0; i < NSOCK; i++) {
        VSock *s = &g_s[i];
        if (!s->used || s->type != B_SOCK_DGRAM || !s->bound || s->port != dport) continue;
        if (s->vip && s->vip != dst_vip && !(broadcast && (s->vip & 0xFFFF0000u) == 0xA9FE0000u)) continue;
        if (s->connected && (s->peer_vip != src_vip || s->peer_port != sport)) continue;
        enqueue(s, src_vip, sport, data, len);
        any = true;
        if (!broadcast) break;
    }
    if (any) pthread_cond_broadcast(&g_bsd_cond);
    pthread_mutex_unlock(&g_bsd_mu);
}

// ------------------------------------------------------------------ commands
static void do_send(IpcReq *req, IpcResp *resp, uint32_t fd, const IpcBuf *data, const IpcBuf *addr) {
    uint32_t dst = 0;
    uint16_t dport = 0;
    bool have_addr = addr && addr->size >= 8;
    if (have_addr && !sa_read(addr, &dst, &dport)) { ret(resp, -1, E_AFNOSUPPORT); return; }
    uint32_t len = data ? (uint32_t)data->size : 0;
    pthread_mutex_lock(&g_bsd_mu);
    VSock *s = sock_get(fd);
    int err = 0;
    uint16_t sport = 0;
    bool sbcast = false;
    if (!s) err = E_BADF;
    else if (s->type != B_SOCK_DGRAM) err = E_NOTCONN;
    else if (!have_addr && !s->connected) err = E_DESTADDRREQ;
    else if (len > LAN_MAX_DATAGRAM) err = E_MSGSIZE;
    else if (!s->bound && !bind_ephemeral(s)) err = E_ADDRINUSE;
    if (!err) {
        if (!have_addr) dst = s->peer_vip, dport = s->peer_port;
        sport = s->port;
        sbcast = s->bcast;
    }
    pthread_mutex_unlock(&g_bsd_mu);
    if (err) {
        static int logged;
        if (logged++ < 20) LOG("[bsd] send of %u bytes on socket %u refused (error %d)\n", len, fd, err);
        ret(resp, -1, (uint32_t)err);
        return;
    }
    const void *p = len ? (const void *)(uintptr_t)data->addr : NULL;
    uint32_t own = lan_own_vip();
    if (is_bcast(dst, own) && !sbcast) { ret(resp, -1, E_ACCES); return; }
    if ((own && dst == own) || dst == 0x7F000001u) {  // (this process)
        bsd_deliver(dst, sport, dst, dport, false, p, len);
        ret(resp, (int32_t)len, 0);
        return;
    }
    err = lan_send(sport, dst, dport, p, len);
    if (err) {
        static int logged;
        if (logged++ < 20) LOG("[bsd] LAN send of %u bytes from socket %u failed (error %d)\n", len, fd, err);
        ret(resp, -1, (uint32_t)err);
    }
    else ret(resp, (int32_t)len, 0);
    (void)req;
}

static void do_recv(IpcReq *req, IpcResp *resp, uint32_t fd, uint32_t flags, IpcBuf *data, IpcBuf *addr) {
    pthread_mutex_lock(&g_bsd_mu);
    VSock *s = sock_get(fd);
    if (!s) { pthread_mutex_unlock(&g_bsd_mu); ret(resp, -1, E_BADF); return; }
    if (s->type != B_SOCK_DGRAM) { pthread_mutex_unlock(&g_bsd_mu); ret(resp, -1, E_NOTCONN); return; }
    bool block = !s->nonblock && !(flags & B_MSG_DONTWAIT);
    uint64_t deadline = block && s->rcvtimeo_ms ? mono_ms() + s->rcvtimeo_ms : 0;
    while (!s->head) {
        if (!block || !wait_data(deadline) || !s->used) {
            pthread_mutex_unlock(&g_bsd_mu);
            ret(resp, -1, E_AGAIN);
            return;
        }
    }
    Dg *d = s->head;
    uint32_t n = d->len;
    if (data && n > data->size) n = (uint32_t)data->size;
    if (!data) n = 0;
    if (n) memcpy((void *)(uintptr_t)data->addr, d->data, n);
    uint32_t alen = addr ? sa_write(addr, d->src_vip, d->sport) : 0;
    if (!(flags & B_MSG_PEEK)) {
        s->head = d->next;
        if (!s->head) s->tail = NULL;
        s->qn--;
        free(d);
    }
    pthread_mutex_unlock(&g_bsd_mu);
    ret(resp, (int32_t)n, 0);
    if (req->cmd == 9) {  // RecvFrom: + addrlen
        OUT(uint32_t, 8) = alen;
        resp_size(resp, 12);
    }
}

static int revents_of(VSock *s, int events) {  // (g_bsd_mu)
    if (!s) return B_POLLNVAL;
    if (s->type != B_SOCK_DGRAM) return B_POLLERR;
    int r = 0;
    if (s->head) r |= events & (B_POLLIN | B_POLLRDNORM);
    r |= events & (B_POLLOUT | B_POLLWRNORM);
    return r;
}

static void do_poll(IpcReq *req, IpcResp *resp) {
    uint32_t nfds = req->data_size >= 4 ? IN(uint32_t, 0) : 0;
    int32_t timeout = req->data_size >= 8 ? IN(int32_t, 4) : 0;
    IpcBuf *ib = in_buf(req, 0), *ob = out_buf(req, 0);
    if (!ib || !ob || nfds > NSOCK + 16 || nfds * 8 > ib->size || nfds * 8 > ob->size) { ret(resp, -1, E_INVAL); return; }
    uint8_t fds[(NSOCK + 16) * 8];
    memcpy(fds, (const void *)(uintptr_t)ib->addr, nfds * 8);
    uint64_t deadline = timeout > 0 ? mono_ms() + (uint64_t)timeout : 0;
    int ready = 0;
    pthread_mutex_lock(&g_bsd_mu);
    for (;;) {
        ready = 0;
        for (uint32_t i = 0; i < nfds; i++) {
            int32_t fd;
            int16_t ev;
            memcpy(&fd, fds + i * 8, 4);
            memcpy(&ev, fds + i * 8 + 4, 2);
            int16_t re = fd < 0 ? 0 : (int16_t)revents_of(sock_get((uint32_t)fd), ev | B_POLLERR | B_POLLNVAL);
            memcpy(fds + i * 8 + 6, &re, 2);
            ready += re != 0;
        }
        if (ready || timeout == 0 || !wait_data(deadline)) break;
    }
    pthread_mutex_unlock(&g_bsd_mu);
    memcpy((void *)(uintptr_t)ob->addr, fds, nfds * 8);
    ret(resp, ready, 0);
}

static void do_select(IpcReq *req, IpcResp *resp) {
    uint32_t nfds = req->data_size >= 4 ? IN(uint32_t, 0) : 0;
    bool forever = req->data_size < 0x19 || IN(uint8_t, 0x18);
    uint64_t sec = req->data_size >= 0x10 ? IN(uint64_t, 8) : 0, usec = req->data_size >= 0x18 ? IN(uint64_t, 0x10) : 0;
    if (nfds > 1024) nfds = 1024;
    uint8_t in[3][128], out[3][128];
    for (int k = 0; k < 3; k++) {
        IpcBuf *b = in_buf(req, k);
        memset(in[k], 0, 128);
        if (b && b->size) memcpy(in[k], (const void *)(uintptr_t)b->addr, b->size < 128 ? b->size : 128);
    }
    uint64_t deadline = forever ? 0 : mono_ms() + sec * 1000 + usec / 1000;
    bool zero = !forever && !sec && !usec;
    int ready;
    pthread_mutex_lock(&g_bsd_mu);
    for (;;) {
        ready = 0;
        memset(out, 0, sizeof out);
        for (uint32_t fd = 0; fd < nfds; fd++) {
            uint8_t bit = (uint8_t)(1u << (fd & 7));
            VSock *s = sock_get(fd);
            if ((in[0][fd / 8] & bit) && s && s->type == B_SOCK_DGRAM && s->head) out[0][fd / 8] |= bit, ready++;
            if ((in[1][fd / 8] & bit) && s && s->type == B_SOCK_DGRAM) out[1][fd / 8] |= bit, ready++;
            if ((in[2][fd / 8] & bit) && s && s->type != B_SOCK_DGRAM) out[2][fd / 8] |= bit, ready++;
        }
        if (ready || zero || !wait_data(deadline)) break;
    }
    pthread_mutex_unlock(&g_bsd_mu);
    for (int k = 0; k < 3; k++) {
        IpcBuf *b = out_buf(req, k);
        if (b && b->size) memcpy((void *)(uintptr_t)b->addr, out[k], b->size < 128 ? b->size : 128);
    }
    ret(resp, ready, 0);
}

static void stub_answer(Service *s, IpcReq *req, IpcResp *resp) {  // (LAN play off: as runtime/ipc.c's stub_handler)
    LOG("[ipc] STUB %s cmd %u (in %u bytes, x%d a%d b%d c%d) -> ok\n", s->name, req->cmd, req->data_size, req->nx,
        req->na, req->nb, req->nc);
    resp->result = 0;
    resp_size(resp, 0x40);
}

void lan_bsd(Service *svc, IpcReq *req, IpcResp *resp) {
    if (!lan_enabled()) { stub_answer(svc, req, resp); return; }
    uint32_t fd = req->data_size >= 4 ? IN(uint32_t, 0) : 0;
    uint32_t a1 = req->data_size >= 8 ? IN(uint32_t, 4) : 0, a2 = req->data_size >= 12 ? IN(uint32_t, 8) : 0;
    resp->result = 0;
    switch (req->cmd) {
    case 0:  // RegisterClient
        OUT(uint32_t, 0) = 0;
        resp_size(resp, 8);
        return;
    case 1: return;  // StartMonitoring
    case 2: case 3: {  // Socket / SocketExempt (domain, type, protocol)
        uint32_t dom = fd, type = a1 & 0xFFFF;
        if (dom != B_AF_INET) { ret(resp, -1, E_AFNOSUPPORT); return; }
        if (type != B_SOCK_DGRAM && type != B_SOCK_STREAM) { ret(resp, -1, E_PROTOTYPE); return; }
        pthread_mutex_lock(&g_bsd_mu);
        int i = 0;
        while (i < NSOCK && g_s[i].used) i++;
        if (i < NSOCK) {
            memset(&g_s[i], 0, sizeof g_s[i]);
            g_s[i].used = true;
            g_s[i].type = (int)type;
            g_s[i].nonblock = (a1 & B_SOCK_NONBLOCK) != 0;
        }
        pthread_mutex_unlock(&g_bsd_mu);
        if (i >= NSOCK) { ret(resp, -1, E_MFILE); return; }
        LOG("[bsd] socket %d (%s)\n", FD_BASE + i, type == B_SOCK_DGRAM ? "udp" : "tcp: no connections");
        ret(resp, FD_BASE + i, 0);
        return;
    }
    case 5: do_select(req, resp); return;
    case 6: do_poll(req, resp); return;
    case 8: case 25: do_recv(req, resp, fd, req->cmd == 8 ? a1 : 0, out_buf(req, 0), NULL); return;  // Recv / Read
    case 9: do_recv(req, resp, fd, a1, out_buf(req, 0), out_buf(req, 1)); return;                    // RecvFrom
    case 10: case 24: do_send(req, resp, fd, in_buf(req, 0), NULL); return;                         // Send / Write
    case 11: do_send(req, resp, fd, in_buf(req, 0), in_buf(req, 1)); return;                        // SendTo
    case 13: {  // Bind
        uint32_t ip;
        uint16_t port;
        if (!sa_read(in_buf(req, 0), &ip, &port)) { ret(resp, -1, E_INVAL); return; }
        uint32_t own = lan_own_vip();
        if (ip && ip != own && ip != 0x7F000001u) { ret(resp, -1, E_ADDRNOTAVAIL); return; }
        pthread_mutex_lock(&g_bsd_mu);
        VSock *s = sock_get(fd);
        int err = !s ? E_BADF : s->bound ? E_INVAL : 0;
        if (!err && s->type == B_SOCK_DGRAM) {
            if (!port) { if (!bind_ephemeral(s)) err = E_ADDRINUSE; else s->vip = ip; }
            else if (port_taken(port, ip)) err = E_ADDRINUSE;
            else s->bound = true, s->vip = ip, s->port = port;
        } else if (!err) s->bound = true, s->vip = ip, s->port = port;
        if (!err) port = s->port;
        pthread_mutex_unlock(&g_bsd_mu);
        if (err) { ret(resp, -1, (uint32_t)err); return; }
        LOG("[bsd] socket %u bound to %u.%u.%u.%u:%u\n", fd, ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, port);
        ret(resp, 0, 0);
        return;
    }
    case 14: {  // Connect
        uint32_t ip = 0;
        uint16_t port = 0;
        bool have = sa_read(in_buf(req, 0), &ip, &port);
        uint32_t own = lan_own_vip();
        pthread_mutex_lock(&g_bsd_mu);
        VSock *s = sock_get(fd);
        int err = 0;
        if (!s) err = E_BADF;
        else if (s->type != B_SOCK_DGRAM) err = E_NETUNREACH;  // (only the online lobby uses TCP)
        else if (!have) err = E_INVAL;
        else if (!ip) s->connected = false;  // (disconnect)
        else if (ip != 0x7F000001u && (!own || (ip & 0xFFFFFF00u) != (own & 0xFFFFFF00u)) && ip != 0xFFFFFFFFu)
            err = E_NETUNREACH;
        else if (!s->bound && !bind_ephemeral(s)) err = E_ADDRINUSE;
        else s->connected = true, s->peer_vip = ip, s->peer_port = port;
        pthread_mutex_unlock(&g_bsd_mu);
        ret(resp, err ? -1 : 0, (uint32_t)err);
        return;
    }
    case 15: case 16: {  // GetPeerName / GetSockName
        pthread_mutex_lock(&g_bsd_mu);
        VSock *s = sock_get(fd);
        int err = !s ? E_BADF : (req->cmd == 15 && !s->connected) ? E_NOTCONN : 0;
        uint32_t ip = 0, len = 0;
        uint16_t port = 0;
        if (!err) {
            ip = req->cmd == 15 ? s->peer_vip : s->vip;
            port = req->cmd == 15 ? s->peer_port : s->port;
        }
        pthread_mutex_unlock(&g_bsd_mu);
        if (!err) len = sa_write(out_buf(req, 0), ip, port);
        ret(resp, err ? -1 : 0, (uint32_t)err);
        OUT(uint32_t, 8) = len;
        resp_size(resp, 12);
        return;
    }
    case 17: {  // GetSockOpt(fd, level, option)
        pthread_mutex_lock(&g_bsd_mu);
        VSock *s = sock_get(fd);
        int32_t v = 0;
        int err = s ? 0 : E_BADF;
        if (s) {
            if (a2 == B_SO_BROADCAST) v = s->bcast ? B_SO_BROADCAST : 0;
            else if (a2 == B_SO_TYPE) v = s->type;
            else if (a2 == B_SO_SNDBUF || a2 == B_SO_RCVBUF) v = 0x10000;
        }
        pthread_mutex_unlock(&g_bsd_mu);
        IpcBuf *ob = out_buf(req, 0);
        uint32_t len = 0;
        if (!err && ob && ob->size >= 4) { memcpy((void *)(uintptr_t)ob->addr, &v, 4); len = 4; }
        ret(resp, err ? -1 : 0, (uint32_t)err);
        OUT(uint32_t, 8) = len;
        resp_size(resp, 12);
        return;
    }
    case 21: {  // SetSockOpt(fd, level, option; value)
        IpcBuf *ib = in_buf(req, 0);
        const uint8_t *v = ib && ib->size ? (const uint8_t *)(uintptr_t)ib->addr : NULL;
        pthread_mutex_lock(&g_bsd_mu);
        VSock *s = sock_get(fd);
        int err = s ? 0 : E_BADF;
        if (s && a1 == B_SOL_SOCKET && v) {
            if (a2 == B_SO_BROADCAST && ib->size >= 4) { int32_t x; memcpy(&x, v, 4); s->bcast = x != 0; }
            else if (a2 == B_SO_RCVTIMEO && ib->size >= 16) {
                int64_t sec, usec;
                memcpy(&sec, v, 8);
                memcpy(&usec, v + 8, 8);
                s->rcvtimeo_ms = sec < 0 || usec < 0 ? 0 : (uint64_t)sec * 1000 + (uint64_t)usec / 1000;
            }
        }
        pthread_mutex_unlock(&g_bsd_mu);
        ret(resp, err ? -1 : 0, (uint32_t)err);  // (everything else: accepted, nothing to do)
        return;
    }
    case 19: {  // Ioctl(fd, request, buffer count)
        pthread_mutex_lock(&g_bsd_mu);
        VSock *s = sock_get(fd);
        int err = s ? 0 : E_BADF;
        if (s && a1 == B_FIONBIO) {
            IpcBuf *b = in_buf(req, 0);
            if (!b || !b->size) b = out_buf(req, 0);
            if (b && b->size >= 4) { int32_t x; memcpy(&x, (const void *)(uintptr_t)b->addr, 4); s->nonblock = x != 0; }
        } else if (s && a1 == B_FIONREAD) {
            IpcBuf *b = out_buf(req, 0);
            int32_t x = s->head ? s->head->len : 0;
            if (b && b->size >= 4) memcpy((void *)(uintptr_t)b->addr, &x, 4);
        }
        pthread_mutex_unlock(&g_bsd_mu);
        ret(resp, err ? -1 : 0, (uint32_t)err);
        return;
    }
    case 20: {  // Fcntl(fd, cmd, arg)
        pthread_mutex_lock(&g_bsd_mu);
        VSock *s = sock_get(fd);
        int32_t r = 0;
        int err = s ? 0 : E_BADF;
        if (s && a1 == B_F_GETFL) r = B_O_RDWR | (s->nonblock ? B_O_NONBLOCK : 0);
        else if (s && a1 == B_F_SETFL) s->nonblock = (a2 & B_O_NONBLOCK) != 0;
        pthread_mutex_unlock(&g_bsd_mu);
        ret(resp, err ? -1 : r, (uint32_t)err);
        return;
    }
    case 12: case 18: ret(resp, -1, E_OPNOTSUPP); return;  // Accept / Listen (no servers)
    case 22: case 23: ret(resp, 0, 0); return;             // Shutdown / ShutdownAllSockets
    case 26: {  // Close
        pthread_mutex_lock(&g_bsd_mu);
        VSock *s = sock_get(fd);
        if (s) { q_free(s); memset(s, 0, sizeof *s); }
        pthread_cond_broadcast(&g_bsd_cond);
        pthread_mutex_unlock(&g_bsd_mu);
        if (s) LOG("[bsd] socket %u closed\n", fd);
        ret(resp, s ? 0 : -1, s ? 0 : E_BADF);
        return;
    }
    default: {
        static int n;
        if (n++ < 20) LOG("[bsd] cmd %u: not supported\n", req->cmd);
        ret(resp, -1, E_OPNOTSUPP);
    }
    }
}

RT_ON_RESET(bsd_reset) {
    pthread_mutex_lock(&g_bsd_mu);
    for (int i = 0; i < NSOCK; i++) q_free(&g_s[i]);
    memset(g_s, 0, sizeof g_s);
    pthread_mutex_unlock(&g_bsd_mu);
}

SERVICE("bsd:u", bsd_u) { lan_bsd(s, req, resp); }
SERVICE("bsd:s", bsd_s) { lan_bsd(s, req, resp); }

#else
typedef int bsd_c_unused;  // (LAN_INTEGRATED 0: nothing is built)
#endif
