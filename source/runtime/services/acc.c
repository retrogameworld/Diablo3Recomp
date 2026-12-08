// acc:u0 (one local user) and the preselected-user launch parameter.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "../settings.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

// The user profile's nickname - the name the game shows under P1 on its main menu (the tester 2026-11-17: it said "Link",
// the Link's Awakening port's name): player_name in larecomp.ini, else the PC's user name, else "Player". UTF-8, at
// most 32 bytes (cut at a whole character).
static void nickname(char *out) {
    char n[64] = "";
    if (g_settings.player_name[0]) snprintf(n, sizeof n, "%s", g_settings.player_name);
#ifdef _WIN32
    else {
        wchar_t w[64];
        DWORD wn = 64;
        if (GetUserNameW(w, &wn) && wn > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, n, sizeof n, NULL, NULL);
    }
#else
    else if (getenv("USER")) snprintf(n, sizeof n, "%s", getenv("USER"));
#endif
    if (!n[0]) strcpy(n, "Player");
    size_t k = strlen(n);
    if (k > 32) {
        k = 32;
        while (k && ((unsigned char)n[k] & 0xC0) == 0x80) k--;  // (not inside a character)
    }
    memcpy(out, n, k);
    out[k] = 0;
}

const uint8_t g_user_id[16] = {0x4c, 0x41, 0x52, 0x65, 0x63, 0x6f, 0x6d, 0x70, 0x01, 0, 0, 0, 0, 0, 0, 0x01};

// Couch co-op (2026-12-08): players 2-4 are users of their own - player 1's id with the last byte 2..4 - with their own
// saves (fs.c: save_p2..save_p4). Before, the user picker always answered player 1, so player 2 chose from player 1's
// heroes and both players wrote player 1's save (the stash, gold and Paragon: whoever saved last won). Video > Player >
// "Players 2-4 save" (d3_coop_saves): 0 their own saves (default), 1 player 1's (the old way), 2 guests (no saving).
int acc_user_count(void) {
    extern bool game_is_d3(void);
    return game_is_d3() && g_settings.d3_coop_saves == 0 ? 4 : 1;
}
void acc_user_id_n(int n, uint8_t out[16]) {
    memcpy(out, g_user_id, 16);
    out[15] = (uint8_t)(n + 1);  // (player 1's own id ends in 0x01: unchanged)
}
int acc_user_index(const uint8_t *uid) {  // 0..3, -1: not one of ours
    if (memcmp(uid, g_user_id, 15)) return -1;
    int n = uid[15] - 1;
    return n >= 0 && n < acc_user_count() ? n : -1;
}

static void write_uid_list(IpcReq *req) {
    IpcBuf *c = out_buf(req, 0);
    if (!c) return;
    memset((void *)(uintptr_t)c->addr, 0, c->size);
    for (int n = 0; n < acc_user_count() && (uint64_t)(n + 1) * 16 <= c->size; n++)
        acc_user_id_n(n, (uint8_t *)(uintptr_t)c->addr + 16 * n);
}

static void profile(Service *s, IpcReq *req, IpcResp *resp) {
    int n = s ? (int)(intptr_t)s->state : 0;  // (the user: 0 = player 1)
    switch (req->cmd) {
    case 0: case 1: {  // Get / GetBase -> ProfileBase {uid, u64 timestamp, nickname[0x21]}
        memset(resp->data, 0, 0x38);
        acc_user_id_n(n, resp->data);
        *(uint64_t *)(resp->data + 16) = 1600000000;
        if (n) snprintf((char *)resp->data + 24, 0x21, "Player %d", n + 1);
        else nickname((char *)resp->data + 24);
        resp_size(resp, 0x38);
        if (req->cmd == 0 && out_buf(req, 0)) memset((void *)(uintptr_t)out_buf(req, 0)->addr, 0, out_buf(req, 0)->size);
        break;
    }
    case 10: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetImageSize
    case 11: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // LoadImage
    default: LOG("[acc] IProfile cmd %u (ok)\n", req->cmd);
    }
}

// The network service account id (GetAccountId). The game's parties (LAN play) tell players apart by it
// (Online.cpp: idOnlineUser = the NSA id), so with one id on every copy a joining copy took itself for the host when
// it entered the game, left the host's network and loaded forever. With LAN play on: a 64-bit hash of this PC's name,
// the save folder and the player number - different on every PC, every copy on one PC and every couch player, the same
// on every start, no file. Off: the fixed id as before.
static uint64_t account_id(int n) {
    extern bool lan_enabled(void);
    if (!lan_enabled()) return 0x1234567890abcdefull;
    extern const char *g_save_dir;
    char where[1024] = "", host[256] = "";
    const char *h = getenv("COMPUTERNAME");
    if (!h) h = getenv("HOSTNAME");
    snprintf(host, sizeof host, "%s", h ? h : "");
#ifdef _WIN32
    if (!_fullpath(where, g_save_dir, sizeof where)) snprintf(where, sizeof where, "%s", g_save_dir);
#else
    if (!realpath(g_save_dir, where)) snprintf(where, sizeof where, "%s", g_save_dir);
#endif
    uint64_t x = 0xcbf29ce484222325ull;  // FNV-1a
    const char *parts[2] = {host, where};
    for (int i = 0; i < 2; i++) {
        for (const char *c = parts[i]; *c; c++) x = (x ^ (uint8_t)*c) * 0x100000001b3ull;
        x = (x ^ 0xff) * 0x100000001b3ull;
    }
    x = (x ^ (uint64_t)(n + 1)) * 0x100000001b3ull;
    return x ? x : 1;
}

static void manager(Service *s, IpcReq *req, IpcResp *resp) {
    switch (req->cmd) {
    case 0: break;  // CheckAvailability
    case 1: OUT(uint64_t, 0) = account_id((int)(intptr_t)s->state); resp_size(resp, 8); break;  // GetAccountId
    default: LOG("[acc] IManagerForApplication cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}

SERVICE("acc:u0", acc_u0) {
    (void)s;
    switch (req->cmd) {
    case 0: OUT(int32_t, 0) = acc_user_count(); resp_size(resp, 4); break;  // GetUserCount
    case 1: OUT(uint8_t, 0) = acc_user_index(req->data) >= 0; resp_size(resp, 1); break;  // GetUserExistence
    case 2: case 3: case 141: write_uid_list(req); break;  // ListAllUsers / ListOpenUsers / ListQualifiedUsers
    case 4: case 51: memcpy(resp->data, g_user_id, 16); resp_size(resp, 16); break;  // GetLastOpenedUser
    case 5: {  // GetProfile(uid)
        int n = acc_user_index(req->data);
        ipc_return_object(resp, service_new("IProfile", profile, (void *)(intptr_t)(n < 0 ? 0 : n)));
        break;
    }
    case 50: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    case 100: case 140: break;  // InitializeApplicationInfo
    case 101: {  // GetBaasAccountManagerForApplication(uid)
        int n = acc_user_index(req->data);
        ipc_return_object(resp, service_new("IManagerForApplication", manager, (void *)(intptr_t)(n < 0 ? 0 : n)));
        break;
    }
    case 150: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // IsUserAccountSwitchLocked
    default: LOG("[acc] acc:u0 cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}
