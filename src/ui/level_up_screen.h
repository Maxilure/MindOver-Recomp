// =============================================================================
// ui/level_up_screen.h -- LEVEL-UPS AS A CARD (2026-12-11): instead of the
// game's paused "Level Up!" screen, the level-up shows on the achievement
// card at the bottom (heading, the upgrade's name, "3/32", a picture, the
// game's own upgrade sound) and play goes on. Setting level_up_card (Options
// > Display > HUD "Level Ups": Card / Screen).
// =============================================================================
//
// HOW THE ORIGINAL OPENS ITS SCREEN (read 2026-12-11):
//   * a level-up is POSTED by Crash's level script action (sub_8229F368) or a
//     titan's upgrade (sub_82178088): both set the "level-up waiting" byte
//     (setter sub_822635F8 / getter sub_822635E8: the co-op block's byte 126,
//     moved by more_players) and fill the UPGRADE RECORD at *(*(0x8259B190)
//     +0x74) (its character, its level).
//   * the front end's in-play decision (GameRunning, node 489, sub_8211E850)
//     sees the byte and takes exit 495 ExitUpgrade -> state 839 UpgradeScreen
//     (CUpgradeScreenAction, vtable 0x82025AA4).
//   * the screen's Enter (sub_820E5350) picks its texts from the record (all
//     four take the RECORD): sub_82248EA8 = the titan's upgrade info (0 = not
//     a titan; +4: 0 Strength, 1 Special Attack; out of 5), sub_820C04B0 =
//     Crash's level (1-7 Spin Attack, 8-18 Strength, 19-32 Health; out of
//     32), sub_820F9938 = the count shown ("%d/%d"); at Crash's 32nd it sets
//     stat 20 (sub_822E0FE0(stats, 0x14, 1)). Keys of the "ingame" bank:
//     "Level Up!" 37349, Spin Attack 26401, Strength 52760, Health 24418,
//     Special Attack 27646. Its sound: FE_SFX objective4 (upgrade_reveal).
//   * closing it: its Exit (sub_820E5F20) resets the record (sub_822FFEF8)
//     and exit 840 ExitDone's action clears the waiting byte (traced).
//
// THE CARD: our wrapper of that decision (input/background_input.cpp) asks
// TakeInstead() when the game chose exit 495: the card is queued, the
// record reset, the byte cleared, stat 20 set at 32 like the Enter did, and
// the decision becomes "stay" (no screen, no pause). Co-op: nobody has to
// close anything (the screen also had to pick which player answered it:
// GitHub issue #40's crash lived there).
// =============================================================================
#pragma once

#include <cstdint>

#include <rex/cvar.h>

struct PPCContext;

REXCVAR_DECLARE(bool, level_up_card);

namespace level_up_screen {

// The GameRunning decision chose exit 495 (the level-up screen). True = the
// card was queued instead and the decision must stay (-1).
bool TakeInstead(PPCContext& ctx, uint8_t* base);

// Every front-end frame (achievements.cpp, game thread): the level-up
// models' animations go on; a model no card wants any more is let go.
void Tick(PPCContext& ctx, uint8_t* base);

// CARD ALWAYS IN CO-OP (2026-12-15): with two or more players in the game
// a level-up is ALWAYS the card, whatever level_up_card says: the game's
// screen pauses the game for everyone (it froze the partners mid-fight). The
// setting is left alone: with one player again it counts as before. The
// Options row shows "Card", greyed, meanwhile. Any thread.
bool CardForced();

// The exit number the game takes for the level-up screen.
constexpr int32_t kExitUpgrade = 495;

}  // namespace level_up_screen
