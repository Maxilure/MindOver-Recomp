// =============================================================================
// net/lobby.h -- the online LOBBY's facts: who is in the session, their names,
// controllers, Ready, ping; the hosted game; kicks
// =============================================================================
//
// WHAT (2026-12-05, notes/online-coop.md s.16.15, stage S2 step 3): between
// "Host Game" / "Join Game" and the game itself, everyone waits in a LOBBY
// (drawn by options/options_menu.cpp: the Players screen's four cards in an
// online mode). This module is what the cards say, shared over the network:
//   * each player's NAME (setting online_name; empty = this PC's account
//     name), the picture of the controller they play with (keyboard, Xbox,
//     PlayStation, Switch: players_setup.h Picture), READY (a guest's own
//     choice; the host is always ready) and PING (the guest's own measure of
//     its link to the host, ms);
//   * the HOSTED GAME's description ("Wumpa Island, 12%, Tricky" / "New
//     Game: <name>"), picked by the host BEFORE the lobby (net/online_menu.h);
//   * KICKS: the host removes a guest; that guest can't come back into this
//     session (its CLIENT ID, a random number each install keeps in setting
//     online_client_id, is refused until the session closes);
//   * WHO CAN JOIN (2026-12-24), the host's saved settings, picked before the
//     lobby (Host Game -> Session Settings) or in it: friends only, friends of
//     friends, invite only (online_access; Steam only: over a typed address
//     anyone who has it can join), and HOW MANY players (online_max_players,
//     1 = the host plays alone);
//   * STARTED: once the host starts the game nobody else gets in, a player
//     who dropped out included (a joiner in mid-game isn't synced: the host
//     saves, quits and opens a new lobby for more players).
//
// THE DOOR (CheckAccess, asked by state_sync at every Hello): the host alone
// decides. "Friends of friends" = a friend of ANY player in the session. The
// host can't see its guests' friend lists, so it asks them (kMsgVouchAsk) and
// lets the newcomer wait meanwhile (their Hello comes again every 250 ms).
// "Invite only" = in the session's private Steam lobby (steam_api.h ROOM):
// invites are sent from Steam's own friends list, by anyone in the session.
//
// WIRE (little-endian; names UTF-8, at most 32 bytes):
//   Hello (state_sync's kMsgHello) carries, after the version line: [8] client
//     id, [1] name length, the name (protocol 3).
//   kMsgLobbyInfo 33, guest -> host, reliable, on a change and every second:
//     [1] ready [1] picture [2] ping ms [1] name length, name, [1] in game.
//   kMsgLobbyState 34, host -> every guest, reliable, on a change and every
//     second: [1] game length, game (UTF-8), [1] the rules' bits (bit i = rule
//     i on), [1] who can join (Access), [1] most players, [1] started, [8]
//     the session's Steam lobby (steam_api.h ROOM; 0 = none), then
//     for players 1-4: [1] here
//     [1] ready [1] picture [2] ping [1] name length, name, [1] in game.
//   kMsgVouchAsk 42, host -> every guest: [8] a Steam ID: "your friend?"
//   kMsgVouch 43, guest -> host: [8] that Steam ID [1] 1 = yes, 0 = no.
//   A kick = kMsgRefuse with reason kRefuseKicked (5), then the host drops the
//   slot like a guest who left.
// Threads: the network tick and the screen both run on the game's main
// thread; a mutex guards anyway.
// =============================================================================
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <rex/cvar.h>

REXCVAR_DECLARE(std::string, online_name);
REXCVAR_DECLARE(std::string, online_client_id);
REXCVAR_DECLARE(int32_t, online_access);
REXCVAR_DECLARE(int32_t, online_max_players);

namespace net::lobby {

constexpr uint8_t kMsgLobbyInfo = 33;
constexpr uint8_t kMsgLobbyState = 34;
constexpr uint8_t kMsgVouchAsk = 42;
constexpr uint8_t kMsgVouch = 43;
constexpr size_t kMaxNameBytes = 32;

struct Player {
  bool here = false;
  bool ready = false;
  int picture = -1;  // players_setup::Picture, -1 = not known
  int ping_ms = 0;
  std::string name;  // UTF-8
  bool in_game = false;  // in a level (not in the lobby): a newcomer waits for them
};

// This PC's name (setting online_name, or the account's), at most 16
// characters. And its client id (made and saved the first time).
std::string OwnName();
uint64_t ClientId();

// The four players as this PC knows them (host: from the guests' info; guest:
// from the host's lobby state; this PC's own card from its own facts).
std::array<Player, 4> Players();
// The hosted game, as the host described it ("" = not known yet).
std::u16string Game();
// HOST: the game picked (said in the lobby state).
void SetGame(std::u16string description);

// This PC's facts for its card: its controller's picture (the screen knows
// it), a guest's Ready (toggled on its card).
void SetOwnPicture(int picture);
void SetReady(bool ready);
bool Ready();
// HOST: every guest here is Ready (the host may start; alone = yes).
bool AllReady();

// THE SESSION'S RULES (Play Online -> Host Game -> Session Settings; not to be
// changed once the lobby is open, shown in a level on the Players screen's
// Settings tab): settings of the port the HOST decides for everyone. Its values go out in the lobby state; a
// guest's game uses them for the session (set at run time, never saved) and
// gets its own back when the session ends.
//   0 friendly_fire, 1 friendly_hits_break_combo, 2 skip_conversations,
//   3 online_allow_cheats
// (any player starting the story is no rule: always on online, 2026-12-18)
constexpr int kRuleCount = 4;
constexpr int kRuleSkipTalks = 2;  // one decides for everybody: a skipped conversation ends on every PC (talk_sync.h)
constexpr int kRuleCheats = 3;  // the last: the host's own business (session info), never applied to guests
bool RuleValue(int i);  // host: its setting; guest: the host's

// WHO CAN JOIN (see the header comment). The first three are the setting
// online_access; the last is what Direct IP always is.
enum Access : int { kFriendsOnly = 0, kFriendsOfFriends = 1, kInviteOnly = 2, kAnyone = 3 };
constexpr int kAccessChoices = 3;
// This session's: the host's own setting, a guest's copy of it. Without a
// session: what hosting now would use.
int WhoCanJoin();
std::u16string AccessName(int access);
// The most players this session takes (1-4), the host included.
int MaxPlayers();

// STARTED: the game runs (host: from Start on; guest: as the host says).
bool Started();
void SetStarted(bool started);  // HOST

// HOST: what the door says to the newcomer behind a Hello (state_sync).
// `steam_id` = who Steam says they are (0 = a direct IP peer). kWait = the
// guests are being asked: say nothing yet, the Hello comes again.
enum class Door { kOpen, kWait, kStarted, kNotFriend, kNotInvited };
Door CheckAccess(uint64_t steam_id);

// HOST: remove the guest in player slot `slot` (1-3) and refuse its client id
// until the session closes. False = nobody there.
bool Kick(int slot);
// HOST: a Hello from a guest (state_sync): `client_id` refused (kicked)? And
// the name it brought, for its card from the start.
bool Refused(uint64_t client_id);
void NoteHello(int slot, uint64_t client_id, const std::string& name);
// The slot's guest left (state_sync drops it): its card empties.
void Forget(int slot);

// Called from state_sync's network tick (game thread, its lock held): sends
// this PC's info / the lobby state when due. `rtt_ms` = the guest's measure.
void Tick(double rtt_ms);
// A kMsgLobbyInfo / kMsgLobbyState / kMsgVouchAsk / kMsgVouch packet (state_sync; `slot` = the sender's
// player slot on the host, -1 on a guest).
void OnReceive(const uint8_t* data, size_t size, int slot);

// The session closed / a new one opened: everything forgotten (kicks too).
void Reset();

// For Hello: [8] client id, [1] length, name.
std::vector<uint8_t> HelloTail();
// Reads HelloTail's fields from a Hello's bytes after the version line (false
// = an older Hello without them).
bool ReadHelloTail(const uint8_t* data, size_t size, uint64_t* client_id, std::string* name);

}  // namespace net::lobby
