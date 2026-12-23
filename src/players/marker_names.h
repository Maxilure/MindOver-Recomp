// =============================================================================
// players/marker_names.h -- ONLINE: the players' NAMES over their heads,
// instead of the markers' numbers (the coloured arrow stays)
// =============================================================================
//
// WHAT (2026-12-23): in an online session the marker over each player's head
// shows the name from the lobby (net/lobby.h: the Steam name, or the name set
// in Play Online) where the original has its "1" / "2" banner. White letters
// with a dark edge, in the game's own font; the little arrow under it is the
// game's, untouched, in the player's colour. Offline: the numbers, as always.
// Setting: online_marker_names (default on).
//
// HOW (findings/72 section 21): the marker (CPlayerIdentifierArrow, findings/26
// section 29) is TWO quads drawn by its slot 4 (sub_8226D358) through
// sub_8225F108: the arrow (texture +20), then the banner (texture +12).
//   * A data patch adds four empty 512 x 64 textures (one per player) to the
//     in-game menu packages, next to the banners.
//   * The marker's set-up also looks up "the other player's number" into
//     +16, which nothing ever draws: that field now holds the player's name
//     texture. It's reference counted and released by the game's own
//     teardown, so its life needs no care of ours.
//   * The name is drawn into the texture's memory with the disc's font when
//     it's first needed or changes (someone else took the slot).
//   * The banner's quad is given that texture and a place as wide as the
//     name; everything else (fades, distance, order) is the game's.
//   * A player off screen has the marker at the screen's edge, TURNED toward
//     them. A turned number reads fine, a turned name doesn't: there the name
//     stays level, beside the arrow and inside the screen. On screen, a name
//     near the picture's side slides sideways instead of being cut off.
// No name known, or none of its letters in the game's font (a Steam name in
// another alphabet): the number, as in the original.
// =============================================================================
#pragma once

#include <cstdint>

#include <rex/ppc/context.h>

namespace marker_names {

// Registers the data patch (before data_patcher::Install()).
void Register();

// After the marker's own set-up (sub_8226CF10): its name texture into +16.
void AfterSetUp(PPCContext& ctx, uint8_t* base, uint32_t marker);

// Before every front-end sprite quad (sub_8225F108: r3 element, r4 four
// corners, r5 their uvs, r6 colour, r7 texture): a marker's banner quad of a
// player with a name becomes the name's. Any other quad: untouched.
void BeforeQuad(PPCContext& ctx, uint8_t* base);

// A PLAYER OUT OF THE GAME (2026-12-23): after a death their HUD corner on the
// OTHER players' screens said "Please Wait" / "Join Game" + a button nobody
// there can press. Online it now says who and what: their name, and under it
// "Waiting to join back", until they're in again (or leave the session: the
// game's own corner then). Their own screen keeps the game's countdown and
// its "Join Game" button: those are for them. After the corner's own update
// (sub_82269480, r3 = `display`), every frame.
void AfterCorner(PPCContext& ctx, uint8_t* base, uint32_t display);

}  // namespace marker_names
