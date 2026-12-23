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
//   * Who am I, who are my friends, which friends are HOSTING right now (the
//     host sets the rich-presence key "mor_hosting"; friends in the same app
//     see it), so a guest can type a FRIEND'S STEAM NAME in Join Game.
//   * STEAM INVITES: while hosting, the rich-presence key "connect" holds
//     "+mor_join <host's Steam ID>". That key is what makes Steam's friends
//     list offer "Invite to Game" (host right-clicks a friend) and "Join Game"
//     (guest right-clicks the host). When the guest accepts / clicks with the
//     game already running, Steam sends the game a "join requested" callback
//     (GameRichPresenceJoinRequested_t) carrying that text; TakeJoinRequest()
//     hands its host to Play Online (net/online_menu.cpp), which joins as if
//     the name had been typed. (A friend whose game ISN'T running gets Steam
//     launching app 480 Spacewar instead: start the port first.)
//   * Messages (ISteamNetworkingMessages): send / receive packets to a Steam
//     ID, sessions opened on demand; incoming sessions accepted only from
//     friends while hosting (setting online_steam_friends_only).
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

// This PC's Steam ID and Steam name ("" / 0 when not available).
uint64_t MySteamId();
std::string MyName();

// The host tells its friends "I'm hosting" (rich presence) and starts
// accepting their sessions; false = stops both.
void SetHosting(bool hosting);
bool Hosting();

struct Friend {
  uint64_t id = 0;
  std::string name;
};
// A Steam invite accepted / "Join Game" clicked in Steam's friends list: the
// host's Steam ID once (0 = none waiting), and that host's Steam name.
uint64_t TakeJoinRequest(std::string* host_name);

// Friends whose game currently says "hosting" (same Steam app only).
std::vector<Friend> HostingFriends();

// The Steam ID a Join Game text names: a 17-digit Steam ID, or a hosting
// friend's Steam name (case and spaces ignored, an unambiguous start is
// enough), or "" / "steam" when exactly one friend hosts. 0 = none; `why`
// then says what went wrong (in English: the caller picks its own text).
enum class FindResult { kFound, kNoFriendHosting, kNoMatch, kSeveral };
FindResult FindHost(std::string_view text, uint64_t& id, std::string* matched_name);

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

// --- checks (debug console `steam`, `steam selftest`) -------------------------
// Status lines: library, signed in as, hosting, friends hosting.
std::string DebugStatus();
// Sends one packet to this PC's own Steam ID through Steam and reports, from
// the next ticks, whether it came back intact (proves the message layout and
// the session callback work with this Steam library). Not while in a session.
std::string StartSelfTest();

}  // namespace net::steam
