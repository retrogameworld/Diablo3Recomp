// LAN play: the game's "Local Wireless" mode (nn::ldn + nn::socket) carried over the home network.
//
// Two services share this header:
//   lan.c - ldn:u (IUserLocalCommunicationService): the session state machine, the LAN thread, discovery (Scan),
//           joining (Connect), the host's node table and its relay of station-to-station traffic.
//   bsd.c - bsd:u / bsd:s: virtual UDP sockets. The game can only reach the virtual 169.254.S.x addresses of the
//           current ldn session; every datagram travels inside one real UDP socket of this process (lan.c).
// Design and protocol: work/nsd3/lan_design.md. Own code (GPL-2.0). Command ids were read from the game's SDK module;
// request layouts, struct layouts and result codes follow Ryujinx's LDN and BSD services (MIT,
// third_party/ryujinx/LICENSE.txt). The idea of carrying ldn over UDP/TCP comes from NSD3Recomp; no code from it.
//
// Off by default. The setting (larecomp.ini, read at boot, applies after a restart) lives in g_settings:
//   bool lan_play;       // lan_play = 0/1     LAN play on (Game tab)
//   char lan_peers[256]; // lan_peers = ...    extra IPv4 addresses to ask directly (comma separated, private only)
//   char lan_room[32];   // lan_room = ...     optional room code: only copies with the same code see each other
// With lan_play off nothing here opens a socket or starts a thread: d3_offline.c keeps its ldn stub and bsd.c answers
// exactly like the generic IPC stub.
//
// Test / tuning environment: D3_LAN=1/0 (force on / off), D3_LAN_PEERS=ip[,ip], D3_LAN_PORT=<base> (41800),
// D3_LAN_BIND=127.0.0.1 (one-PC tests: no firewall prompt), D3_LAN_TIMEOUT=<seconds> (10), D3_LAN_LOG=1 (every message).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "../ipc.h"

// Integration switch. 0: lan.c and bsd.c compile to nothing (the build stays as it was). Set it to 1 once settings.h
// has the three fields above and d3_offline.c hands out lan_ldn_user (see the integration notes in lan.c).
#ifndef LAN_INTEGRATED
#define LAN_INTEGRATED 1
#endif

// LAN play is on for this run (the setting, or D3_LAN; snapshot at the first call, so a menu change mid-run does
// nothing until a restart).
bool lan_enabled(void);

// ldn:u's IUserLocalCommunicationService handler (lan.c), for d3_offline.c's ldn_root when lan_enabled().
void lan_ldn_user(Service *s, IpcReq *req, IpcResp *resp);
// bsd:u / bsd:s handler (bsd.c; registered there). Off: the generic stub's answer.
void lan_bsd(Service *s, IpcReq *req, IpcResp *resp);

// ---- between lan.c and bsd.c. Virtual addresses are IPv4 in host byte order (0xA9FE2A01 = 169.254.42.1).
// Our own virtual address while hosting (state AccessPointCreated) or joined (StationConnected), else 0.
uint32_t lan_own_vip(void);
// Sends one game datagram from our virtual port sport to dst_vip:dport (a node of the session, the subnet's broadcast
// address or 255.255.255.255). Returns 0 or a FreeBSD errno (ENETUNREACH 51: no session or not a session address,
// EMSGSIZE 40: longer than LAN_MAX_DATAGRAM).
int lan_send(uint16_t sport, uint32_t dst_vip, uint16_t dport, const void *data, uint32_t len);
// lan.c -> bsd.c: a datagram for this process arrived (the LAN thread; never called with lan.c's lock held).
void bsd_deliver(uint32_t src_vip, uint16_t sport, uint32_t dst_vip, uint16_t dport, bool broadcast, const void *data,
                 uint32_t len);
// Private / link-local / loopback IPv4 (host byte order): 10/8, 172.16/12, 192.168/16, 169.254/16, 127/8.
bool lan_addr_private(uint32_t ip);

#define LAN_MAX_DATAGRAM 1400u
