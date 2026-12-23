// =============================================================================
// net/session_start.h -- the host starts the game: its save goes to every guest
// =============================================================================
//
// WHAT (2026-12-05, notes/online-coop.md s.16.13, stage S2 step 1): before
// this, every PC of a session loaded "the same" save by itself (--load_save on
// both, the guest holding a copy of the host's file). A real guest has no such
// file. Now the HOST starts the game:
//   1. the host picks one of its saves: Play Online -> Start Game opens the
//      game's Load Game list (net/online_menu.h); console `online start
//      <n|last>` does the same in tests. The save library's LoadGame then
//      calls OnLoadGame: the file goes out right before the host's own load,
//   2. its WHOLE save file (the game's 0x4EED bytes + the port's trailer with
//      the outfit picks, saves/save_files.h) goes to every connected guest in
//      reliable chunks (kMsgStartGame),
//   3. each guest writes it as its ONLINE SESSION SAVE (save_files
//      kOnlineSessionNumber, in user/saves/Online/: never in its own list),
//   4. every PC, host included, then loads its file from the main menu by the
//      game's own "Load Game" route (saves/quick_load.h LoadFromMainMenu: the
//      main menu's exit 87 -> the scan -> the save picked -> into the level).
// Everyone thus plays the same progress, outfits and level; what happens in
// the level from there on is the other net modules' job.
//
// WIRE (kMsgStartGame = 32, host -> guests, reliable, little-endian):
//   [0] 32  [1..2] start number (a new number per start)  [3..6] offset
//   [7..10] whole file size  [11..12] chunk length  [13..] the chunk's bytes
// A guest takes the file once its bytes from 0 to the end have all come
// (chunks of one start arrive in order on the reliable channel).
//
// NEW GAME (2026-12-05, Play Online -> New Game): the host plays the game's own
// New Game (name, difficulty). The save library makes it write its first save
// before the level (SaveGameScreen 289); the exit taken once that save is
// written (292 ExitSaveSuccessful) sends that file the same way, and the
// guests load it like any other start.
//
// LIMITS (step 1): every PC must be at the MAIN MENU when the start arrives
// (a PC elsewhere loads once it gets there; the lobby will keep everyone in
// one place). A guest joining after the start gets nothing (mid-game join =
// stage S6).
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace net::session_start {

constexpr uint8_t kMsgStartGame = 32;

// At startup (net::Install): listens to the front end's exits (a New Game's
// first save, OnLoadGame's twin for New Game).
void Install();

// HOST: start the game in save `number` (1, 2, ...): it loads from the main
// menu, and its load sends the file (OnLoadGame). False + `why` (one English
// line) when it can't: not hosting, no such save. Game thread or console thread.
bool HostStart(int number, std::string* why);

// The save library's LoadGame is reading save `number` (main thread). A HOST
// in the menus (Play Online -> Start Game picks it in the Load Game list, or
// HostStart) sends that file to every guest first, so everyone loads the same.
void OnLoadGame(int number);

// A kMsgStartGame packet arrived (state_sync's receive loop; game thread).
void OnReceive(const uint8_t* data, size_t size);

// The session closed: a half-received file is dropped.
void Reset();

// One line for the console's `online` status.
std::string DebugStatus();

}  // namespace net::session_start
