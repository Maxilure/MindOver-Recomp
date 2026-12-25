// =============================================================================
// net/steam_api.h -- Steam, loaded at run time, for online co-op over the internet
// =============================================================================
//
// WHAT: the few Steam services online co-op needs, reached through Steam's own
// library (libsteam_api.so on Linux, steam_api64.dll on Windows) that this
// file LOADS WHILE THE GAME RUNS (dlopen / LoadLibrary). Nothing from Valve's
// Steamworks SDK is compiled in or kept in this repository: the handful of
// "flat" C functions we call are declared by hand in steam_api.cpp, and the
// library is an optional file next to the game. No library, no Steam running,
// or Direct IP picked in Play Online (setting online_network 1) = this whole file answers "not available"
// and online play works as before (direct IP over UDP).
//
// WHY STEAM: the UDP transport needs the host's port reachable from the
// internet (port forwarding) or a VPN. Steam's networking sends through Valve's
// relay network (SDR) when a direct path can't be made, so two friends behind
// ordinary home routers can play with nothing set up. Peers are named by their
// 64-bit Steam ID instead of an IP address.
//
// WHAT IT GIVES:
//   * Init / Tick: start Steam once (app id from online_steam_app_id, 480 =
//     Valve's public test app "Spacewar" by default: this port has no app of
//     its own, so Steam shows the player as "playing Spacewar") and run its
//     callbacks once a frame.
//   * Who am I, who are my friends, and WHOSE LOBBY IS OPEN right now
//     (OpenLobbies): a lobby is advertised with the rich-presence key
//     "mor_lobby" (Advertise), which friends in the same app can read. Join
//     Game lists them (net/online_menu.cpp). On a "Friends of Friends" lobby
//     the GUESTS advertise it too, so their friends see it although the host
//     isn't their friend.
//   * STEAM INVITES, sent from Steam itself (its friends list -> "Invite to
//     Game"), never from inside this port (2026-12-24: Steam's own way is the
//     one players know). What makes Steam offer that is being in a STEAM LOBBY
//     (ISteamMatchmaking), called a ROOM here because "lobby" is our own
//     screen: the host keeps one open for the whole session (KeepRoom),
//     "friends only" (Steam then also offers "Join Game" on the host) or, for
//     an Invite Only session, "private": nobody gets into a private one
//     without an invite, so WHO IS IN THE ROOM is the proof the host checks at
//     the door (InRoom). Accepting an invite with this port running arrives
//     here (TakeInvite); entering its room (EnterRoom) tells which PC hosts.
//     Nothing of the game travels through the room itself.
//     (A friend whose game ISN'T running gets Steam starting app 480,
//     Spacewar, instead: both players open this port first.)
//   * Messages (ISteamNetworkingMessages): send / receive packets to a Steam
//     ID, sessions opened on demand. A host accepts the CONNECTION of anyone,
//     so it can answer; who gets a place is decided by the session code when
//     the guest says Hello (net/lobby.h CheckAccess: friends, friends of
//     friends, invited through Steam).
//
// THREADING: everything runs on the game's main thread (the online tick);
// Steam calls our session-request function from inside Tick().
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace net::steam {

// Whether Play Online's Network item says Steam (setting online_network 0).
// Direct IP = Init() does nothing and Steam is never touched.
bool Wanted();

// Starts Steam if the setting allows it and the library + client are there.
// Safe to call more than once (only the first call does the work). Returns
// Available().
bool Init();

// True once Steam started. Everything below returns empty / false otherwise.
bool Available();

// Why Steam isn't available (English, for the log), "" when it is.
const std::string& WhyNotAvailable();
// The same as a kind, for the player's own words (net/online_menu.cpp):
// not picked (Direct IP), the Steam file missing next to the game, that file
// too old, Steam not running / not signed in, something else.
enum class Problem { kNone, kNotPicked, kNoLibrary, kOldLibrary, kNotRunning, kOther };
Problem WhatsWrong();

// Runs Steam's callbacks (session requests, rich presence updates). Once a
// frame from the online tick, hosting or not.
void Tick();

// CONTROLLERS (steam_api.cpp ControllerEnvironment): the ones Steam Input
// handles, as Steam wrote them at start-up in SDL's form ("0x045e/0x0b12,...";
// "" = none, or Steam not used). For input/native_controllers.cpp.
const std::string& HandledControllers();
// For the log: what Windows' own controller interface (XInput) answers in this
// process, "slot 1 = 045e:0b12" (28de:11ff = Steam's virtual controller stands
// there). "" on Linux.
std::string WindowsControllerSlots();

// This PC's Steam ID and Steam name ("" / 0 when not available).
uint64_t MySteamId();
std::string MyName();

// Hosting: sessions from guests are accepted (their Hello is answered);
// false = no more, and the lobby's ad is taken down.
void SetHosting(bool hosting);
bool Hosting();

// AN OPEN LOBBY as its members advertise it to their Steam friends.
struct Lobby {
  uint64_t host = 0;      // the host's Steam ID (what a guest connects to)
  std::string host_name;  // UTF-8
  std::string game;       // the hosted game's line ("Wumpa Island, 12%, Tricky")
  int players = 1, limit = 4;
  int access = 0;         // net/lobby.h Access
  uint8_t rules = 0;      // net/lobby.h: bit i = rule i on
  std::string via;        // the friend we see it through, when that isn't the host
};
// This PC is in a lobby others may join: tell our Steam friends (null = take
// it down: the game started, the session closed, invite only). Cheap to call
// often: Steam only hears changes.
void Advertise(const Lobby* lobby);
// The lobbies this PC's friends advertise, one entry per host.
std::vector<Lobby> OpenLobbies();

// --- the Steam lobby behind a session ("room", see the header comment) --------
// HOST, once a second while hosting: the room exists and is of the right kind
// (invite only = private). It stays open while the game runs: a late invite
// still reaches the host, who answers "The host has started the session."
void KeepRoom(bool invite_only);
// Enters the room behind an invite (or, a guest in a "Friends of Friends"
// session, its host's room, so that ITS Steam friends list offers invites too).
// The answer takes a moment: Room() says how it stands, and the host's Steam ID
// once in. False = can't be asked (Steam not available, an old library).
bool EnterRoom(uint64_t room);
enum class RoomState { kNone, kEntering, kIn, kFailed };
RoomState Room(uint64_t* host = nullptr);
void LeaveRoom();
uint64_t RoomId();             // the room this PC is in (0 = none)
bool InRoom(uint64_t steam_id);  // that player is in our room
bool IsFriend(uint64_t id);
std::string NameOf(uint64_t id);

// A Steam invite accepted / "Join Game" clicked on a friend in Steam: the room
// to enter, once (0 = none waiting), and that friend's Steam name.
uint64_t TakeInvite(std::string* friend_name);

// --- messages (net/steam_transport.cpp) --------------------------------------
// One received packet. `data` lives until the callback returns.
struct Packet {
  uint64_t from = 0;
  const uint8_t* data = nullptr;
  size_t size = 0;
};
bool SendTo(uint64_t id, const uint8_t* data, size_t size, bool reliable);
// Drains every waiting packet on our channel, calling `cb` for each.
void Receive(const std::function<void(const Packet&)>& cb);
// Forgets the session with `id` (after a disconnect / kick).
void CloseSession(uint64_t id);

// A guest names the host it joins (0 = none). Steam asks the guest too when the
// HOST side opens a session (e.g. Steam restarting a broken one), and the
// guest must say yes to its own host, or the host's packets would be dropped.
void ExpectHost(uint64_t id);
uint64_t ExpectedHost();

// --- checks (debug console `steam`, `steam selftest`) -------------------------
// Status lines: library, signed in as, hosting, our ad, our room, open lobbies.
std::string DebugStatus();
// Sends one packet to this PC's own Steam ID through Steam and reports, from
// the next ticks, whether it came back intact (proves the message layout and
// the session callback work with this Steam library). Not while in a session.
std::string StartSelfTest();

}  // namespace net::steam
