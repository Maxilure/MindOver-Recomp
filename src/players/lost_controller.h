// =============================================================================
// players/lost_controller.h -- a player's controller is gone: pause, say so,
// let anyone continue or drop that player out (findings/26 s.33)
// =============================================================================
//
// THE PROBLEM: when a player's controller disconnects in a level (or the
// Controls menu, F6, moves it to another player), the 360 game pauses with
// THAT player's pause menu ("P2 Paused"): its front-end check sub_82262D78
// sees the controller list's "controller missing" flags (+80, players 1-2
// only) and requests a pause owned by the player who lost it (+8536). Menus
// answer only to their owner (menu_input.cpp), so nobody could close it until
// that very controller came back. Players 3-4 had no handling at all.
//
// THE PORT'S WAY (always on in a level, --lost_controller=false = the game's):
//   * the game's own check doesn't run in a level (it still does in the
//     menus), so the owner-only pause never opens;
//   * every frame: a player IN GAME (co-op state other than "not joined")
//     with no device playing as them (input/players.h: unplugged, or moved to
//     another player) pauses the game (the game's own pause, sub_8227C8E8)
//     and the GAME'S OWN QUESTION BOX (the save
//     totem's "Do you want to save the game?", its Yes / No row hidden) says:
//         Player 2's controller disconnected.
//         Reconnect it, or press (Y) to drop out Player 2.
//     "drop out" is offered only if someone else is in game (the last player
//     in game can't drop out, like the pause menu's Drop Out);
//   * player 1's controller unplugged (player 1 still has the keyboard):
//     "... or press any key to use the keyboard", and with others in game
//     "Or (Y) to drop out Player 1." (s.62);
//   * every box listens only 1 s after it opens (no accidental drop out);
//   * the last player ON FOOT with masks riding them: a mask's Y makes THAT
//     player come out of the mask first, then the player without a controller
//     drops out (STEPPING IN, lost_controller.cpp; findings/26 s.60);
//   * ANY player's Y drops that player out (the pause menu's own Drop Out:
//     sub_82266040 with the front end's menu owner set to them); the game
//     hears none of the presses (its pads read idle while the box is up);
//   * once a device plays as that player again the box says
//         Player 2's controller is back.
//         Player 2: press any button to resume.
//     and that player's press resumes the game.
//   * the only player in game: "Controller disconnected. Reconnect your
//     controller to continue." / "Controller reconnected. Press any button
//     to resume." (no number, no drop out);
//   * the only player in game, while another player with a device is OUT
//     (player 1 dropped out earlier, then player 2's controller went):
//     "... Reconnect it, or Player 1: press START to take over." That START
//     closes the box, the game's own join takes it, and the player without a
//     controller drops out (findings/26 s.58; lost_controller.cpp TAKING OVER);
//   * several controllers gone: one player at a time, straight from one to
//     the next (the game stays paused);
//   * a pause menu that is up when it happens comes first (the box waits);
//     if it belongs to the player without a controller, any player may work
//     it (menu_input.cpp).
// (A first version, 2026-10-06, drew its own ImGui box with "Continue"; the
// game's box looks like the rest of the game.)
//
// Testing without unplugging anything: FIFO "p<N>.unplug" / "p<N>.plug"
// (debug_input_script.h).
// =============================================================================
#pragma once

#include <cstdint>

struct PPCContext;

namespace lost_controller {

// Is the box ours right now? (Any thread.)
bool Active();

// Called by the game's XInputGetState wrapper (saves/save_library.cpp,
// sub_824742F0) after each read: `user` = the socket (0-3), `gamepad` = the
// guest XINPUT_GAMEPAD (12 bytes, big-endian), `connected` = the read
// succeeded. While the box is ours it takes the presses (Y, any button) and leaves
// the game an untouched pad.
void FilterPad(int user, uint8_t* gamepad, bool connected);

// The Players screen (players/players_setup.h) took player p's last
// controller away in a level: p drops out at once, the pause menu's own Drop
// Out (sub_82266040 with the menu owner set to p, as the Y here does), and
// the "controller disconnected" box isn't asked for p meanwhile. False =
// not dropped (p isn't in game, or nobody else is). Game main thread.
// `why` goes in the log. Also the pause menu's Back (players/pause_drop_out.h)
// for a player who isn't the menu's owner.
bool DropOut(PPCContext& ctx, uint8_t* base, int p, const char* why);

// May player p drop out now? In game, not already dropping, someone else
// stays in game (the last player can't), and a player on foot leaves only if
// someone else is on foot too (masks need a Crash to ride; findings/26 s.60).
// A player riding a titan gets off it first (DropOut waits for that).
// Game main thread.
bool CanDropOut(int p);

// ONLINE: player p's PC left the session (disconnected: host's peer gone /
// a guest's roster lost the slot). Network thread; any thread. The next
// TickOnline drops p's copy out the way the normal game's Drop Out does.
void NetworkLeft(int p);
// True: only players of PCs that left are in the game, this PC's own is out. Its
// START is then pressed for it (state_sync.cpp), and the others can drop out.
bool LocalPlayerWanted();

// Online, once per game frame in a level (the game's controller check is
// switched off online): drops out the players whose PC left (NetworkLeft)
// and finishes a titan rider's "off first, then drop out". Game main thread.
void TickOnline(PPCContext& ctx, uint8_t* base);

}  // namespace lost_controller
