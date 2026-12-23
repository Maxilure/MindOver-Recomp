// =============================================================================
// net/online_menu.h -- the main menu's "Play Online": Host Game / Join Game
// =============================================================================
//
// WHAT (2026-12-05, notes/online-coop.md s.16.14-15, stage S2): online play
// reached from the game's own main menu, in its own look:
//
//   Main menu:   New Game, Load Game, PLAY ONLINE, Options, Extras, Quit Game
//   Play Online -> the menu's third set of items (ui/main_menu_extras.h):
//     HOST GAME   -> NEW GAME / LOAD GAME (B: back): the host PICKS THE GAME
//                    first (the design, s.16.7): New Game = the game's own
//                    name + difficulty screens, Load Game = its save list;
//                    the pick is caught at its end (OnDifficulty /
//                    OnHostPickedSave) instead of starting, the menu comes
//                    back, the session opens (StartHost) and the LOBBY too.
//     JOIN GAME   -> the game's NAME SCREEN asks for the host's address (its
//                    own route: saves/rename_screen.h AddressExit; "." and ":"
//                    keys added to its keyboard meanwhile; "host:port" picks
//                    the port), prefilled with the last one (setting
//                    online_last_address); Done opens the connection card, then the LOBBY.
//     CHANGE NAME -> the name screen for this player's name (shown only when
//                    Steam isn't in use: on Steam the Steam name is the name).
//     NETWORK     -> A switches Steam / Direct IP (setting online_network,
//                    2026-12-20). Steam: a host opens Steam + direct IP, Join
//                    Game takes a friend's Steam name (net/steam_api.h);
//                    Direct IP: addresses only, Steam never started. When
//                    Steam can't be used (its file missing next to the game,
//                    Steam closed) the game's full-screen storage message
//                    (Load Game's "no game data" screen, our words) says why
//                    on picking Steam; Join Game's card says it for a typed
//                    Steam name. "Couldn't host" uses the same screen.
//   THE LOBBY = the Players screen's four cards in their online mode
//   (options/options_menu.cpp, layout "A": long player rows + the rules; facts:
//   net/lobby.h): name, "You" / ping, HOST / READY / NOT READY, the session's
//   rules. Host: A Start (everyone Ready), Y Kick (the game's Yes / No box), A
//   on a rule changes it, B Leave (the session closes). Guest: A Ready / Not
//   Ready, B Leave. In a session at the main menu = the lobby (MainMenuDecision
//   opens it again after a quit to the menu...).
//   NAMES are chosen only BEFORE hosting / joining (Play Online's Change Name;
//   the first Host / Join asks once), never in a lobby or a game.
//   START: Load = the save loads (quick_load); New = the New Game route
//   REPLAYED with the picked name and difficulty. Either way the save goes to
//   every guest (net/session_start.h) and everyone loads it.
//   Connection failures stay on the card until dismissed (findings/31 s.14).
//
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
// Whether item `index` of the Online set shows now.
bool ItemShown(int index);

// The menu must stay on the Online set (a session is open, or Host Game's
// choice of game is up).
bool StayInOnlineSet();
// B in the Online set: true = handled here (Host Game's choice closed).
bool OnBack();

// Item `index` of the Online set was picked (main menu screen, A). True =
// the pick leaves the menu (the main menu's decision then returns
// MainMenuExit); false = done here, the menu stays.
bool OnPick(PPCContext& ctx, uint8_t* base, int index);
// The main menu's decision for a pick of item `index` that leaves the menu:
// its exit, or -1 = stay.
int32_t MainMenuExit(PPCContext& ctx, uint8_t* base, int index);
// The main menu's decision, asked FIRST every time (options_menu.cpp): an
// exit of ours (the lobby, a started New Game, the name screen) or -2 = none.
int32_t MainMenuDecision(PPCContext& ctx, uint8_t* base);

// The New Game route's two decisions (game thread): the name screen (93;
// `game_exit` = its own answer) and the difficulty screen (save library's
// wrapper of sub_8211B8E8). Return the exit to take (the game's when not ours).
int32_t NameDecision(PPCContext& ctx, uint8_t* base, int32_t game_exit);
int32_t OnDifficulty(uint8_t* base, int32_t game_exit);
// The save list (save library): a host picking a save to host? Its pick.
bool HostPickingSave();
void OnHostPickedSave(int number);

// The lobby's buttons (options_menu.cpp). LobbyStart: false = not now (a
// guest isn't Ready). LobbyClosing: the lobby screen should close now.
bool LobbyStart();
void LobbyLeave();
bool LobbyClosing();
// The connection card shares the lobby page. It can outlive the socket
// (invalid address, timeout or refusal). These calls run on the menu thread.
bool LobbyOpen();
bool Connecting();
std::u16string ConnectionTitle();
const std::u16string& JoinError();
const std::u16string& JoinTarget();
// A player's name (UTF-8, as the lobby carries it) for a card.
std::u16string NameForCard(const std::string& name);

// At startup (net::Install): the name screen's decision (state 93).
void Install();

// Every front-end frame with the main menu's list on screen (`shown`) or
// not: the status line, a session's end seen from the menus.
void FrontEndFrame(bool shown);

// The name screen's own route ended (rename_screen.cpp): Done (true) / Back.
// The address typed (connects) or the new name (saved).
void OnAddressEntered(uint8_t* base, bool done);

// Back from the address screen (once): the main menu puts its cursor on Join
// Game (its item index; -1 = nothing to do).
int TakeSelectItem();

}  // namespace net::online_menu
