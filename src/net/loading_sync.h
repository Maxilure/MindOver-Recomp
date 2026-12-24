// =============================================================================
// net/loading_sync.h -- ONE loading screen for everyone in an online game
// =============================================================================
//
// WHY (2026-12-24 playtest): every PC loaded a level by itself and started
// playing the moment it was done. A fast PC's player ran around, fought and
// triggered level scripts in a world the others hadn't loaded yet; when those
// came in, the two worlds had already gone different ways.
//
// WHAT:
//   * THE HOLD. A PC that has finished loading stays on the loading screen
//     until everyone is in. The HOST decides: it hears "I'm in" from each
//     guest and answers "go" to all of them at once. The place to hold is the
//     last step of the game's own load (sub_8227C368, see loading_sync.cpp):
//     the level is there, not one frame of it has run, and the game keeps its
//     loading screen up by itself.
//   * THE PAWS (players/more_players_loading.cpp). The original's loading
//     screen walks a trail of paw prints per player with a controller. Online
//     every player in the session has one, in their colour; a player whose PC
//     is in walks off the picture and doesn't come back. A paw still walking
//     around = someone is still loading.
//   * THE COUNT, bottom right like the movies' "Skip": "Players Loaded [3/4]";
//     while this PC waits for one player only, their name.
//
// NOBODY WAITS FOREVER:
//   * a guest who leaves or whose game crashes: dropped as at any other time
//     (its goodbye at once, else 16 s of silence: kPeerTimeout), the others
//     go on without them;
//   * a guest who answers but doesn't get in: removed two minutes after the
//     host was ready ("Your game took too long to load.");
//   * a guest who isn't coming (back in the menus): not waited for;
//   * the HOST gone (it ended the session, or 15 s of silence): the guest's
//     hold ends and it leaves the usual way (lost_controller.cpp HOST GONE,
//     leave_session.h), the screen already black.
//
// WIRE (kMsgLoading = 46, little-endian, sent again and again while a load is
// under way, so a lost packet costs a fifth of a second):
//   guest -> host  [46][1][slot][phase][area epoch u32]
//   host -> guests [46][2][expected mask][in mask][area epoch u32]
//                  [last epoch let go u32]
// "Area epoch" = world_sync::Epoch(): the same number on every PC for the same
// load (a new one per level change and per start from the lobby).
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

struct PPCContext;

namespace net::loading_sync {

constexpr uint8_t kMsgLoading = 46;

// At startup (net::Install): the count's text on the loading page.
void Install();

// Once per game frame, loading or not (session_sync's TickFrame; game thread).
void Tick(PPCContext& ctx, uint8_t* base);
// The session is over: the count goes, nothing is held (session_sync TickFrame
// while not online, and state_sync's Leave).
void Offline(PPCContext& ctx, uint8_t* base);
void Reset();
void OnReceive(const uint8_t* data, size_t size);  // state_sync's receive loop

// Was this area epoch's loading screen let go here (any thread)?
bool IsLetGo(uint32_t epoch);
// For the paws: who loads this level with us, and who of them is in. Both 0
// while no shared load is under way (then the original's paws walk).
uint32_t Expected();
uint32_t In();

// One line for the console's `online` status.
std::string DebugStatus();

}  // namespace net::loading_sync
