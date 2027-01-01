// =============================================================================
// mods/texture_mods.h -- a mod's pictures in place of the game's textures
// =============================================================================
//
// HOW A MOD SAYS WHICH: by the texture's own name on the disc.
//   textures/sp_crateBounce.png      replaces "sp_crateBounce.tga", in every
//                                    file of the game that has a copy of it
// (sub-folders are free: textures/crates/sp_crateBounce.png is the same). Of
// the 1,076 names, 75 stand for more than one picture; to replace only one:
//   textures/<name>@<16 hex digits>.png
// where the digits are PictureId() of the texture's first picture file ON THE
// DISC (whatever the port's own patches do to it). The log prints them for
// every texture replaced (--debug_mod_textures: in every file, not only the
// first). Example: every outfit of Crash has a "Crash_Player1.bmp".
//
// How the game keeps its textures and what goes in their place: game_pictures.h.
//
// WHEN: after all of the port's own patches (data_patcher::SetLastPatch), when
// the game asks for a file; the changed file goes to cache/patched_data.
// =============================================================================
#pragma once

namespace texture_mods {

// Reads which pictures the mods bring and hooks in; nothing at all happens
// without any. Before data_patcher::Install().
void Register();

}  // namespace texture_mods
