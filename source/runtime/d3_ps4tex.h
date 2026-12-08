// SPDX-License-Identifier: GPL-2.0-only
// PS4 textures (runtime/d3_ps4tex.c): builds hotfix archives of larger textures from the player's own PS4 copy of the
// game, the same way tools/textures/d3_ps4_textures.py does (same checks, same layout, the same bytes out), so players
// need no Python. Idea from NSD3Recomp, own code.
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Converts every texture that is larger on the PS4 (same SNO, format, picture) into a Switch-layout .tex and writes
// them to out_dir as PS4Textures_00.cpk, PS4Textures_01.cpk, ... (about 1 GB each, each written as .part and then
// renamed) plus PS4Textures.txt (what was read and what was skipped). Old PS4Textures*.cpk / *.part in out_dir are
// removed first.
//   ps4_roots: nroots PS4 folders (CPKs\*.cpk, Update\CPKs, Update2\CPKs, Patch*.cpk; a separate update dump can be
//              given as one more root; newest patch wins)
//   romfs_dir: the Switch game files (CPKs\*.cpk, Update\CPKs)
//   progress:  called now and then with how far it is (0..1) and a line for the log; may be NULL
// Paths are UTF-8. Returns the number of converted textures, or -1 with the reason in err.
int d3_ps4tex_convert(const char *const *ps4_roots, int nroots, const char *romfs_dir, const char *out_dir,
                      void (*progress)(double frac, const char *msg, void *ud), void *ud, char *err, size_t errlen);

#ifdef __cplusplus
}
#endif
