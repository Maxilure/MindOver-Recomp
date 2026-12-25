// =============================================================================
// players/outfit_rows.h -- the outfit chest: one player at a time, by choice
// =============================================================================
//
// THE GAME'S OWN CHEST does everything: its page, its 3D model, its slides and
// sounds, "Would you like to put on this skin?", wearing it. The port adds two
// things (2026-12-25, findings/46 s.3q):
//
//   * WHOEVER OPENS IT HAS IT TO THEMSELVES, all four players alike: the page
//     shows their outfit, hears only their buttons and changes only them. The
//     original turned the page to the other player ("Goto Player 2"); now that
//     player walks up to the chest instead.
//   * THREE CHOICES instead of one long list: character, look, fur colour, by
//     name, in the page's panel over the outfit's description.
//
// (Two menus that let everybody choose at once came before this one: findings/46
// s.3i-3n. They kept breaking and hid parts of the original.)
// =============================================================================
#pragma once

#include <cstdint>
#include <string>

#include <rex/ppc/context.h>

namespace outfit_rows {

// Registers the data patch (call before the game runs: CrashMomApp).
void Register();

// The three choices are on the page (setting outfit_rows, and the page could be
// patched); false = the game's one list, left / right.
bool Enabled();

// The whole name of an outfit in a fur colour ("Ruby Greeny"); empty for the
// others (the game writes theirs).
std::u16string FullName(int outfit);
// The chest's page opens for a player.
void Open();
// Right after the page's own Update (outfits.cpp, sub_820E0858).
void AfterUpdate(PPCContext& ctx, uint8_t* base, uint32_t screen);

}  // namespace outfit_rows
