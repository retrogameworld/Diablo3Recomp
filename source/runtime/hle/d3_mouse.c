// SPDX-License-Identifier: GPL-2.0-only
// Diablo III with a mouse (Controls > Mouse: Off / Menus only / Menus and play; Off by default). Our own code; the
// research is work\nsd3\mouse_coop_design.md Part A, the notes and test recipes work\nsd3\mouse_integration.md.
//
// The Switch game reads no mouse at all (nn::hid: controllers only; the PC version's "what is under the cursor" pick
// is stripped), so the mouse drives the controller the game already understands:
// - Play (Menus and play): the left stick of player 1 points from the hero's spot on screen to the pointer. The game
//   itself turns its stick into a world direction the same way (sUpdateCachedStickInfo main+0xcd8d0: the hero's screen
//   point + stick * 50 px, un-projected onto the hero's ground plane), so the hero walks toward the ground under the
//   pointer. Left button held = walk / run that way; right button held = A held with the stick at the pointer, and the
//   move speed for the stick (the hook at main+0xc8000, d3_mods.c) is 0 meanwhile: the hero turns and attacks toward
//   the pointer without walking. The buttons themselves are read in input.c (mouse_*), which calls d3_mouse_steer.
// - Rings (the inventory's hero / follower slots, the skill choices and the game's other round menus): pointing at a
//   slot selects it, through the game's own RingWrapper::UpdateRingSelection (main+0x38a270: its sound, cursor and
//   item panel), from a hook on RingWrapper::UpdateInput (main+0x389d40, tools/d3_gen_patch.py MOD_ENTRIES). A click
//   is then A (input.c).
// Window -> game pixels: the presenter publishes where the game's picture is in the window (d3_mouse_present_rect, from
// nvn/vulkan/device.c and nvn/metal.m); the game's screen is d3_dev_width() x 900 pixels (hle/widescreen.c).
// D3_LOG_MOUSE=1 logs the points (hero, pointer, the game's viewport) once a second while a play button is held, and
// every ring pick.
#include <SDL3/SDL.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "../cpu.h"
#include "../hle.h"
#include "../settings.h"

extern void guest_call(Cpu *c, uint64_t addr);
extern uint64_t renderer_present_count(void);
extern uint32_t d3_dev_width(void);              // hle/widescreen.c: the game's screen width (1600, or Fill window's)
extern bool input_mouse_get(float *px, float *py, uint32_t *moves);  // hle/input.c: pointer in window pixels
extern bool input_cursor_hidden(void);

#define MAIN 0x7000000000ull
#define D3_SCREEN_H 900.0f
// game functions (2.7.7, checked in work\mods2\main.img)
enum {
    F_PLAYER_BY_PAD = 0x520360,   // Player *PlayerGetByControllerIndex(int)
    F_ACDGET = 0x669cb0,          // ActorCommonData *ACDTryToGet(ACDID)
    F_WORLD_TO_SCREEN = 0x267a70, // BOOL WorldPointToScreenPoint(const Vector3D &, Vector2D &, int camera = -1)
    F_VIEWPORT_PX = 0x3d940,      // CGameGetLetterboxedViewportPixels(IRect2D &) (logs only)
    F_UI_WINDOW = 0x3279d0,       // UIWindow &UI_GetWindowFromID(const UIID &): absolute rect (UI units) at +0x88
    F_PX_TO_UIC = 0x34bc80,       // ConvertPixelsToUIC(const Vector2D &, Vector2D &)
    F_RING_SELECT = 0x38a270,     // RingWrapper::UpdateRingSelection(const Vector2D &dir, changed fn, can-select fn)
    F_MODAL_MGR = 0x166b30,       // Screens::GetModalNotificationManager()
    F_MODAL_SHOWING = 0x259c10,   //   .IsNotificationShowing()
    F_SPLIT_VISIBLE = 0x22d940,   // UIStackSplit::Console::IsVisible()
};
// RingWrapper (0x68 bytes): +0x00 icons {float angle (from the ring's centre, y up), UIID at +8}, 16 bytes each;
// +0x08 count; +0x18 container UIID; +0x28 selected index; +0x2c enabled; +0x30 input sources (bit 0: the stick)
enum { RING_ICONS = 0x00, RING_COUNT = 0x08, RING_CONTAINER = 0x18, RING_ENABLED = 0x2c, RING_SOURCES = 0x30,
       WIN_RECT = 0x88, ACD_POS = 0x60, PLAYER_ACD = 0x04 };

static bool log_on(void) { return ENV("D3_LOG_MOUSE") != NULL; }
static bool guest_ptr(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI && !(p & 3); }  // (game memory: main, heaps)
static uint64_t gcall(Cpu *c, uint32_t fn, uint64_t a0, uint64_t a1, uint64_t a2) {
    c->x[0] = a0, c->x[1] = a1, c->x[2] = a2;
    guest_call(c, MAIN + fn);
    return c->x[0];
}

// ---- where the game's picture is in the window (render thread; read by the UI and game threads)
static volatile double g_view[4];               // x, y, w, h in window pixels
static volatile float g_crop[4] = {0, 0, 1, 1}; // the part of the game's image shown there (uv origin, size)
static volatile int g_view_set;
void d3_mouse_present_rect(double vx, double vy, double vw, double vh, const float crop[4]) {
    g_view[0] = vx, g_view[1] = vy, g_view[2] = vw, g_view[3] = vh;
    for (int i = 0; i < 4; i++) g_crop[i] = crop ? crop[i] : (i < 2 ? 0.0f : 1.0f);
    g_view_set = 1;
}
// window pixels -> the game's screen pixels; false outside the picture (the black bars)
bool d3_mouse_game_point(float px, float py, float *gx, float *gy) {
    double vw = g_view[2], vh = g_view[3];
    if (!g_view_set || vw <= 0 || vh <= 0 || g_crop[2] <= 0 || g_crop[3] <= 0) return false;
    double u = (px - g_view[0]) / vw, v = (py - g_view[1]) / vh;
    if (u < 0 || u > 1 || v < 0 || v > 1) return false;
    *gx = (float)((g_crop[0] + u * g_crop[2]) * d3_dev_width());
    *gy = (float)((g_crop[1] + v * g_crop[3]) * D3_SCREEN_H);
    return true;
}
// the game's screen pixels -> window pixels (the test input's "mouse:to=<x>/<y>")
bool d3_mouse_window_point(float gx, float gy, float *px, float *py) {
    double vw = g_view[2], vh = g_view[3];
    if (!g_view_set || vw <= 0 || vh <= 0 || g_crop[2] <= 0 || g_crop[3] <= 0) return false;
    *px = (float)(g_view[0] + (gx / d3_dev_width() - g_crop[0]) / g_crop[2] * vw);
    *py = (float)(g_view[1] + (gy / D3_SCREEN_H - g_crop[1]) / g_crop[3] * vh);
    return true;
}

// ---- play: player 1's stick toward the pointer (game thread, player 1's controller poll)
static volatile uint64_t s_p1;  // player 1's Player (the move speed hook asks about it)
static volatile int s_still;    // right button held: no walking from the stick
// The move speed hook (d3_mods.c, CPlayerGetMoveSpeedForStickInput(ACD &, Player &, ...)): 1 = answer 0.
int d3_mouse_hold_still(uint64_t player) { return s_still && player && player == s_p1; }

static bool hero_screen(Cpu *c, float out[2]) {
    uint64_t pl = gcall(c, F_PLAYER_BY_PAD, 0, 0, 0);
    if (!guest_ptr(pl)) { s_p1 = 0; return false; }
    s_p1 = pl;
    uint32_t id = LD32(pl + PLAYER_ACD);
    if (id == 0xffffffffu) return false;
    uint64_t acd = gcall(c, F_ACDGET, id, 0, 0);
    if (!guest_ptr(acd)) return false;
    static float pos[3], scr[2];  // (guest-visible buffers; this thread only)
    memcpy(pos, (const void *)(uintptr_t)(acd + ACD_POS), sizeof pos);
    scr[0] = scr[1] = -1;
    if (!((uint32_t)gcall(c, F_WORLD_TO_SCREEN, (uint64_t)(uintptr_t)pos, (uint64_t)(uintptr_t)scr, 0xffffffffu) & 1))
        return false;
    if (!isfinite(scr[0]) || !isfinite(scr[1])) return false;
    out[0] = scr[0], out[1] = scr[1];
    return true;
}

// play: bit 0 = left held (walk toward the pointer), bit 1 = right held (A held, aimed at the pointer, no walking).
// True: the left stick is *lx / *ly this poll. Computed once per presented frame (the game polls several times).
#define STEER_DEAD 12.0f  // (game pixels: the pointer on the hero - no stick, so he doesn't jitter)
#define STEER_FULL 60.0f  // (from here on full tilt: run)
bool d3_mouse_steer(Cpu *c, uint32_t play, int32_t *lx, int32_t *ly) {
    static uint64_t last_f = ~0ull, log_f;
    static bool have;
    static int32_t sx, sy;
    if (!play || g_settings.d3_mouse < 2) { s_still = 0; last_f = ~0ull; return false; }
    s_still = (play & 2) != 0;
    uint64_t f = renderer_present_count();
    if (f != last_f) {
        last_f = f, have = false;
        float px, py, gx = 0, gy = 0, hero[2] = {0, 0};
        bool in = input_mouse_get(&px, &py, NULL) && d3_mouse_game_point(px, py, &gx, &gy);
        bool hs = in && hero_screen(c, hero);
        if (hs) {
            float dx = gx - hero[0], dy = gy - hero[1], d = sqrtf(dx * dx + dy * dy), m;
            if (d < STEER_DEAD) m = 0;
            else if (play & 2) m = 1;  // (aiming: the direction is all that counts)
            else m = d >= STEER_FULL ? 1 : (d - STEER_DEAD) / (STEER_FULL - STEER_DEAD);
            sx = d > 0 ? (int32_t)lroundf(dx / d * m * 32767) : 0;
            sy = d > 0 ? (int32_t)lroundf(-dy / d * m * 32767) : 0;  // (screen y down, stick y up)
            have = true;
        }
        if (log_on() && f >= log_f) {
            log_f = f + 60;
            static int32_t vp[4];
            memset(vp, 0, sizeof vp);
            if (hs) gcall(c, F_VIEWPORT_PX, (uint64_t)(uintptr_t)vp, 0, 0);
            LOG("[mouse] frame %llu: %s, pointer %s (%.0f, %.0f) of %ux900, hero %s (%.0f, %.0f), viewport %d,%d-%d,%d, "
                "stick %d,%d\n", (unsigned long long)f, play & 2 ? "aim (right)" : "walk (left)", in ? "in picture" : "outside",
                gx, gy, d3_dev_width(), hs ? "on screen" : "not found", hero[0], hero[1], vp[0], vp[1], vp[2], vp[3],
                have ? sx : 0, have ? sy : 0);
        }
    }
    if (!have) return false;
    *lx = sx, *ly = sy;
    return true;
}

// ---- rings: pointing at a slot selects it (the hook on RingWrapper::UpdateInput; game thread). Only when the mouse
// moved since this ring last looked, and was the last thing used (the cursor shows), so a controller / the keys keep
// the ring as before. Returns 0: the game's own UpdateInput then runs as always (arguments put back).
static bool rect_ok(const float *r) {
    return isfinite(r[0]) && isfinite(r[1]) && isfinite(r[2]) && isfinite(r[3]) && r[2] > r[0] && r[3] > r[1] &&
           r[2] - r[0] < 1e5f && r[3] - r[1] < 1e5f;
}
static bool win_rect(Cpu *c, uint64_t uiid_addr, float r[4]) {
    uint64_t w = gcall(c, F_UI_WINDOW, uiid_addr, 0, 0);
    if (!guest_ptr(w)) return false;
    memcpy(r, (const void *)(uintptr_t)(w + WIN_RECT), 16);  // (left, top, right, bottom)
    return rect_ok(r);
}
int d3_mouse_ring(Cpu *c) {
    if (g_settings.d3_mouse < 1 || (uint32_t)c->x[1] != 0) return 0;  // (player 1's ring only)
    uint64_t ring = c->x[0];
    if (!guest_ptr(ring) || !LD32(ring + RING_ENABLED) || !(*(volatile uint8_t *)(uintptr_t)(ring + RING_SOURCES) & 1))
        return 0;
    float px, py, g[2];
    uint32_t moves;
    if (input_cursor_hidden() || !input_mouse_get(&px, &py, &moves)) return 0;
    static struct { uint64_t ring; uint32_t moves; } seen[8];
    int k = 0;
    for (; k < 8 && seen[k].ring && seen[k].ring != ring; k++) {}
    if (k == 8) memmove(seen, seen + 1, sizeof seen - sizeof *seen), k = 7, seen[7].ring = 0;
    if (!seen[k].ring) { seen[k].ring = ring, seen[k].moves = moves; return 0; }  // (a ring just shown: not before a move)
    if (seen[k].moves == moves) return 0;
    seen[k].moves = moves;
    if (!d3_mouse_game_point(px, py, &g[0], &g[1])) return 0;
    uint64_t n = LD64(ring + RING_COUNT), icons = LD64(ring + RING_ICONS);
    if (n < 1 || n > 64 || !guest_ptr(icons)) return 0;
    uint64_t a[4] = {c->x[0], c->x[1], c->x[2], c->x[3]};
    do {
        uint64_t mgr = gcall(c, F_MODAL_MGR, 0, 0, 0);  // (as UpdateInput: not under a message box / the split screen)
        if ((uint32_t)gcall(c, F_MODAL_SHOWING, mgr, 0, 0)) break;
        if ((uint32_t)gcall(c, F_SPLIT_VISIBLE, 0, 0, 0)) break;
        static float pt[2], uic[2], dir[2];
        pt[0] = g[0], pt[1] = g[1];
        gcall(c, F_PX_TO_UIC, (uint64_t)(uintptr_t)pt, (uint64_t)(uintptr_t)uic, 0);
        int pick = -1;
        float ang = 0, r[4];
        for (uint64_t i = 0; i < n && pick < 0; i++)  // a slot under the pointer
            if (win_rect(c, icons + i * 16 + 8, r) && uic[0] >= r[0] && uic[0] < r[2] && uic[1] >= r[1] && uic[1] < r[3])
                pick = (int)i, ang = *(volatile float *)(uintptr_t)(icons + i * 16);
        const char *how = "slot";
        if (pick < 0 && win_rect(c, ring + RING_CONTAINER, r) && uic[0] >= r[0] && uic[0] < r[2] && uic[1] >= r[1] &&
            uic[1] < r[3]) {  // else inside the ring, away from its centre: the slot in that direction (as the stick)
            float cx = (r[0] + r[2]) / 2, cy = (r[1] + r[3]) / 2, dx = uic[0] - cx, dy = -(uic[1] - cy);
            float half = fminf(r[2] - r[0], r[3] - r[1]) / 2;
            if (sqrtf(dx * dx + dy * dy) > half / 4) pick = -2, ang = atan2f(dy, dx), how = "direction";
        }
        if (pick == -1) break;
        dir[0] = cosf(ang), dir[1] = sinf(ang);
        int before = (int32_t)LD32(ring + 0x28);
        c->x[0] = ring, c->x[1] = (uint64_t)(uintptr_t)dir, c->x[2] = a[2], c->x[3] = a[3];
        guest_call(c, MAIN + F_RING_SELECT);
        if (log_on() && (int32_t)LD32(ring + 0x28) != before)
            LOG("[mouse] ring %#llx: pointer (%.0f, %.0f) px = (%.1f, %.1f) UI, %s %d at %.0f deg -> selected %d (was %d)\n",
                (unsigned long long)ring, g[0], g[1], uic[0], uic[1], how, pick, ang * 57.29578f,
                (int32_t)LD32(ring + 0x28), before);
    } while (0);
    c->x[0] = a[0], c->x[1] = a[1], c->x[2] = a[2], c->x[3] = a[3];
    return 0;
}
