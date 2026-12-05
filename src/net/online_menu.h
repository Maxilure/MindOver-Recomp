// =============================================================================
// net/online_menu.h -- the main menu's "Play Online": Host Game / Join Game
// =============================================================================
//
// WHAT (2026-12-05, notes/online-coop.md s.16.14, stage S2 step 2): online
// play reached from the game's own main menu, in its own look, instead of
// launch options (--online_host / --online_join) and the debug console:
//
//   Main menu:   New Game, Load Game, PLAY ONLINE, Options, Extras, Quit Game
//   Play Online -> the menu's third set of items (ui/main_menu_extras.h):
//     not in a session:  HOST GAME        JOIN GAME
//     hosting:           NEW GAME         LOAD GAME        STOP HOSTING
//     joined / joining:  LEAVE SESSION    (one item)
//   A STATUS LINE under the list says what's going on ("Hosting on port 37373:
//   2 of 4 players here", "Connected as player 2: waiting for the host to
//   start", the host's refusal, ...), drawn in the game's font over the
//   picture (fps_overlay.h SetStatusLine).
//
// THE PICKS:
//   Host Game     opens the session at once (net::StartHost, port
//                 online_port); guests can join from then on.
//   New Game      the game's own New Game (name, difficulty); its first save,
//                 written before the level starts, is sent to every guest and
//                 they load it (net/session_start.h OnFrontEndExit).
//   Load Game     the game's own Load Game list: the save the host picks is
//                 sent to every guest and everyone loads it
//                 (net/session_start.h: the save library's LoadGame tells it).
//   Stop Hosting  closes the session (guests are told: S1's "ended" box).
//   Join Game     the game's NAME SCREEN asks for the host's address (its own
//                 route in the menus' tree: saves/rename_screen.h
//                 AddressExit), prefilled with the last one used (setting
//                 online_last_address); "." and ":" keys are added to its
//                 keyboard meanwhile (online_menu.cpp). Done connects (port
//                 online_port, or the one in a typed "host:port").
//   Leave Session leaves (net::Leave).
// While a session is open the menu stays on this set (B does nothing): the
// other items (New Game, Load Game, ...) would start a game of this PC's own.
//
// INTERIM (until the lobby, S2's next steps): no lobby screen, no Ready, no
// usernames, no kick; the host picks the game at the end (the design picks it
// BEFORE the lobby, s.16.7).
// =============================================================================
#pragma once

#include <cstdint>
#include <string>

#include <rex/cvar.h>

struct PPCContext;

REXCVAR_DECLARE(std::string, online_last_address);

namespace net::online_menu {

// The words of main menu item `index` (options_page.h: Play Online, Host,
// Join), in the player's language; empty = not ours.
std::u16string ItemWords(int index);
// Whether item `index` of the Online set shows now (a guest has one item).
bool ItemShown(int index);

// The menu must stay on the Online set (a session is open).
bool StayInOnlineSet();

// Item `index` of the Online set was picked (main menu screen, A). True =
// the pick leaves the menu (the main menu's decision then returns
// MainMenuExit); false = done here, the menu stays.
bool OnPick(PPCContext& ctx, uint8_t* base, int index);
// The main menu's decision for a pick of item `index` that leaves the menu:
// its exit, or -1 = stay.
int32_t MainMenuExit(PPCContext& ctx, uint8_t* base, int index);

// Every front-end frame with the main menu's list on screen (`shown`) or
// not: the status line.
void FrontEndFrame(bool shown);

// The address screen's Done (true) / Back: reads the typed address and
// connects. Returns nothing; the screen goes back to the main menu either way.
void OnAddressEntered(uint8_t* base, bool done);

// Back from the address screen (once): the main menu puts its cursor on Join Game.
bool TakeSelectJoin();

}  // namespace net::online_menu
