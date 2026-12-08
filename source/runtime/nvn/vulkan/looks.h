// (Diablo III, Video tab "Picture look" and friends) picture looks over the finished 3D picture: idea from NSD3Recomp,
// own code (GPL-2.0). looks.c; exec.c calls these (work\nsd3\looks_integration.md lists where).
#pragma once
#include <stdbool.h>
#include <stdint.h>

struct NvnTexture;

// Any look is on (a colour look, distance fog, depth outlines, vignette or film grain). Cheap: settings + a cached
// getenv. All off: nothing runs and nothing is allocated.
bool looks_active(void);
// The looks need the ambient occlusion hook's scene capture (exec.c gtao_draw_hook): the part of the picture the game
// drew the world into, and for fog / outlines the depth and camera. exec.c runs that hook while this is true, even
// with ambient occlusion off. (= looks_active)
bool looks_need_scene(void);
// The ambient occlusion hook's scene capture, once a frame when the world's opaque part is done: the scene colour and
// depth images, the camera (P00, P11, A, B: view distance = B / (depth - A)), the scene draws' viewport (guest pixels)
// and the frame (renderer_exec_frame). Only remembered; used by looks_apply in the same frame.
void looks_scene(struct NvnTexture *color, struct NvnTexture *depth, const float proj[4], float vp_w, float vp_h,
                 uint64_t frame);
// Just before the game's composite of the finished picture `src` into the window image (exec.c's mirror-mode block):
// copies the picture and draws the looks back over it, outside any render pass of the game's. True: the game's render
// pass was ended and commands recorded - the caller forgets its remembered draw state (exec.c ss_forget) and begins
// its pass again as usual. At most once per frame and picture.
bool looks_apply(struct NvnTexture *src);
