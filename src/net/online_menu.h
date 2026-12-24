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
//                    SESSION SETTINGS beside them (2026-12-24): who can
//                    join, how many players, the session's rules (the Options
//                    screen's rows, options_settings.h HostTabs; kept in
//                    settings.toml, changeable in the lobby too);
//                    the pick is caught at its end (OnDifficulty /
//                    OnHostPickedSave) instead of starting, the menu comes
//                    back, the session opens (StartHost) and the LOBBY too.
//     JOIN GAME   -> on STEAM: the list of friends' open lobbies (the
//                    lobby's screen in its list form, options_menu.cpp;
//                    net/steam_api.h OpenLobbies): A joins. On DIRECT IP: the
//                    game's NAME SCREEN asks for the host's address (its own
//                    route: saves/rename_screen.h AddressExit; "." and ":"
//                    keys added to its keyboard meanwhile; "host:port" picks
//                    the port), prefilled with the last one (setting
//                    online_last_address). Then the connection card, the LOBBY.
//     NAME: ...   -> the name screen for this player's name (shown only when
//                    Steam isn't in use: on Steam the Steam name is the name).
//     NETWORK     -> A switches Steam / Direct IP (setting online_network,
//                    2026-12-20). It says what is REALLY used: Steam picked
//                    but not usable (its file missing next to the game, Steam
//                    closed) = Direct IP, everywhere in this menu; A then
//                    tries Steam again, and the game's full-screen storage
//                    message (Load Game's "no game data" screen, our words)
//                    says why it can't be used. "Couldn't host" and "The host
//                    has started the session." use the same screen.
//   THE LOBBY = the Players screen's four cards in their online mode
//   (options/options_menu.cpp, layout "A": long player rows + the rules; facts:
//   net/lobby.h): name, "You" / ping, HOST / READY / NOT READY, the session's
//   rules. Host: A Start (everyone Ready), Y Kick (the game's Yes / No box), A
//   on a rule changes it, B Leave (the session closes). (No Invite here:
//   friends are invited from Steam's own friends list, steam_api.h.) Guest: A Ready / Not
//   Ready, B Leave. In a session at the main menu = the lobby (MainMenuDecision
//   opens it again after a quit to the menu...).
//   NAMES are chosen only BEFORE hosting / joining (the Name item), never in a
//   lobby or a game.
//   START: Load = the save loads (quick_load); New = the New Game route
//   REPLAYED with the picked name and difficulty. Either way the save goes to
//   every guest (net/session_start.h) and everyone loads it. From then on
//   nobody else gets in (net/lobby.h STARTED): a joiner sees "The host has
//   started the session."
//   MESSAGES (connecting, why it failed, the session ended...) = the game's own
//   full-screen message, the "do not turn off your Xbox 360" one (state 263).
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
// The main menu is only passed through right now (on to the lobby, a message,
// a New Game being started): its items aren't shown for that frame or two.
bool PassingThrough();
// B in the Online set: true = handled here (Host Game's choice closed).
bool OnBack();
// Play Online was picked: its items are about to show (tries Steam again).
void Opened();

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
// The lobby's screen has something to show: a session this PC is in, or Join
// Game's list. (Connecting to a host = the message screen, not this one.)
bool LobbyOpen();
// The main menu's Options screen (the lobby's) closed with `game_exit` (-1 =
// still open): the message screen's exit instead when there is something to say.
int32_t LobbyScreenExit(int32_t game_exit);
// Join Game's list of open Steam lobbies is up (no session yet); JoinLobby =
// the one picked in it (its host's Steam ID and name).
bool Browsing();
void JoinLobby(uint64_t host, const std::string& name);
// Once: the Options screen opening now is Host Game's Session Settings.
bool TakeOpenHostSettings();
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

// Back from a screen Play Online opened (once): the item the main menu puts
// its cursor on (-1 = nothing to do; the menu itself comes back on Host Game,
// where one more A would host).
int TakeSelectItem();
// True once after a session ended (any way): the main menu shows its first
// list, not Play Online's.
bool TakeFirstList();
// A level was left because the session ended (net/leave_session.h): `why` goes
// on the message screen in place of the title screen, then the main menu.
void ShowSessionEnded(std::u16string why);

}  // namespace net::online_menu
