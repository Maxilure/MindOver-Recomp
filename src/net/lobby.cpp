// =============================================================================
// net/lobby.cpp -- the online lobby's facts (see lobby.h)
// =============================================================================

#include "lobby.h"
#include "steam_api.h"  // OwnName: the Steam name on Steam

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <mutex>
#include <random>
#include <set>

#include <fmt/format.h>
#include <rex/logging.h>

#include "../language/texts.h"
#include "../options/options_settings.h"
#include "../players/more_players.h"
#include "state_sync.h"

REXCVAR_DEFINE_STRING(online_name, "", "CrashMoM",
                      "Online: the name the other players see in the lobby (empty = this PC's "
                      "account name)");
REXCVAR_DEFINE_STRING(online_client_id, "", "CrashMoM",
                      "Online: this install's own random number (made the first time it plays "
                      "online): a host that removed this player refuses it for the session");

// WHO CAN JOIN and HOW MANY (lobby.h): the host's choices, kept for next time
// (Play Online -> Host Game -> Session Settings).
REXCVAR_DEFINE_INT32(online_access, 0, "CrashMoM",
                     "Online, hosting on Steam: who can join: 0 = friends, 1 = friends of friends (a friend of "
                     "any player in the lobby), 2 = only those invited through Steam");
REXCVAR_DEFINE_INT32(online_max_players, 4, "CrashMoM",
                     "Online, hosting: the most players in the session, the host included (1 = alone, up to 4)");
// Network tests join a level that already runs; players never can.
REXCVAR_DEFINE_BOOL(debug_online_late_join, false, "CrashMoM",
                    "Online, for tests: let players join after the host started the game");

namespace net {
// state_sync.cpp's senders (as session_sync.cpp declares them).
void SendToHost(const uint8_t* data, size_t size, bool reliable);
void BroadcastFromHost(const uint8_t* data, size_t size, bool reliable);
}  // namespace net

namespace net::lobby {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kEvery = std::chrono::seconds(1);  // info / state resent (ping changes)

std::recursive_mutex g_mutex;
std::array<Player, 4> g_players{};  // HOST: what the guests said; GUEST: the host's state
std::array<uint64_t, 4> g_ids{};    // HOST: each slot's client id (from its Hello)
std::u16string g_game;
std::set<uint64_t> g_kicked;  // HOST: client ids refused this session
bool g_ready = false;         // GUEST: this PC's Ready
int g_own_picture = -1;
bool g_dirty = true;  // something to send now
Clock::time_point g_last_sent{};

// THE RULES (lobby.h): the settings behind them.
// ("Anyone Starts the Story" = coop_any_player_triggers was rule 2 until
// 2026-12-18; user: "it's online, of course they can": always on online now,
// more_players.cpp.)
constexpr const char* kRuleFlags[kRuleCount] = {"friendly_fire", "friendly_hits_break_combo",
                                                "skip_conversations", "online_allow_cheats"};
// THE DOOR.
bool g_started = false;                // HOST: Start was pressed; GUEST: the host said so
int g_host_access = kAnyone;           // GUEST: the host's
int g_host_limit = 4;                  // GUEST: the host's
uint64_t g_room_tried = 0;             // GUEST: ... already asked to enter
uint64_t g_host_room = 0;              // GUEST: the host's Steam lobby (steam_api.h ROOM)
struct Vouch {                         // HOST: a stranger the guests were asked about
  Clock::time_point asked{};
  uint32_t asked_mask = 0;             // the guests asked
  uint32_t answered_mask = 0;
  bool yes = false;
};
std::map<uint64_t, Vouch> g_vouches;
constexpr auto kVouchTime = std::chrono::seconds(3);        // no answer by then = no
constexpr auto kVouchAskAgain = std::chrono::seconds(10);   // a later try asks afresh
void PutId(std::vector<uint8_t>& out, uint64_t id) {
  for (int i = 0; i < 8; ++i) out.push_back(uint8_t(id >> (8 * i)));
}
uint64_t GetId(const uint8_t* d) {
  uint64_t id = 0;
  for (int i = 0; i < 8; ++i) id |= uint64_t(d[i]) << (8 * i);
  return id;
}

uint8_t g_host_rules = 0;          // GUEST: the host's bits
bool g_rules_known = false;        // GUEST: a lobby state came
std::array<int, kRuleCount> g_own_rules{-1, -1, -1, -1};  // GUEST: its own values, while the host's apply
bool Own(int i) { return rex::cvar::Query<bool>(kRuleFlags[i]); }
uint8_t OwnBits() {
  uint8_t bits = 0;
  for (int i = 0; i < kRuleCount; ++i) bits |= Own(i) ? uint8_t(1u << i) : 0;
  return bits;
}
// GUEST: the host's rules into this game (allow cheats is the host's own
// business: state_sync's session info carries it), the guest's own kept.
void ApplyHostRules(uint8_t bits) {
  for (int i = 0; i < kRuleCount - 1; ++i) {
    const bool want = (bits >> i) & 1;
    if (Own(i) == want) continue;
    if (g_own_rules[size_t(i)] < 0) g_own_rules[size_t(i)] = Own(i) ? 1 : 0;
    rex::cvar::SetFlagByName(kRuleFlags[i], want ? "true" : "false");
    REXLOG_INFO("Online lobby: the host's rule {} = {}", kRuleFlags[i], want);
  }
}
void RestoreOwnRules() {
  for (int i = 0; i < kRuleCount; ++i) {
    if (g_own_rules[size_t(i)] < 0) continue;
    rex::cvar::SetFlagByName(kRuleFlags[i], g_own_rules[size_t(i)] ? "true" : "false");
    g_own_rules[size_t(i)] = -1;
  }
}

std::string Utf8(const std::u16string& s) {
  std::string out;
  for (char32_t c : s) {
    if (c < 0x80) {
      out.push_back(char(c));
    } else if (c < 0x800) {
      out.push_back(char(0xC0 | (c >> 6)));
      out.push_back(char(0x80 | (c & 0x3F)));
    } else {
      out.push_back(char(0xE0 | (c >> 12)));
      out.push_back(char(0x80 | ((c >> 6) & 0x3F)));
      out.push_back(char(0x80 | (c & 0x3F)));
    }
  }
  return out;
}
std::u16string Utf16(const std::string& s) {
  std::u16string out;
  for (size_t i = 0; i < s.size();) {
    const uint8_t c = uint8_t(s[i]);
    if (c < 0x80) {
      out.push_back(c);
      i += 1;
    } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
      out.push_back(char16_t(((c & 0x1F) << 6) | (uint8_t(s[i + 1]) & 0x3F)));
      i += 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
      out.push_back(char16_t(((c & 0x0F) << 12) | ((uint8_t(s[i + 1]) & 0x3F) << 6) | (uint8_t(s[i + 2]) & 0x3F)));
      i += 3;
    } else {
      out.push_back(u'?');
      i += 1;
    }
  }
  return out;
}
// A name as sent: at most kMaxNameBytes, never cut inside a character.
std::string Clip(std::string name) {
  if (name.size() <= kMaxNameBytes) return name;
  size_t n = kMaxNameBytes;
  while (n > 0 && (uint8_t(name[n]) & 0xC0) == 0x80) --n;
  name.resize(n);
  return name;
}
void PutName(std::vector<uint8_t>& out, const std::string& name) {
  const std::string n = Clip(name);
  out.push_back(uint8_t(n.size()));
  out.insert(out.end(), n.begin(), n.end());
}
// Reads [1] length + name at `at`; false = too short.
bool GetName(const uint8_t* d, size_t size, size_t& at, std::string* name) {
  if (at >= size) return false;
  const size_t len = std::min<size_t>(d[at], kMaxNameBytes);
  if (at + 1 + len > size) return false;
  name->assign(reinterpret_cast<const char*>(d + at + 1), len);
  at += 1 + len;
  return true;
}

// The account's name: Linux $USER, Windows %USERNAME%; "Player" without one.
std::string AccountName() {
  for (const char* var : {"USER", "USERNAME", "LOGNAME"}) {
    if (const char* v = std::getenv(var); v && *v) return v;
  }
  return "Player";
}

}  // namespace

std::string OwnName() {
  // On Steam the name IS the Steam name (Play Online shows no name item then):
  // the one friends see in Join Game's list.
  std::string name = steam::Available() ? steam::MyName() : REXCVAR_GET(online_name);
  if (name.empty()) name = AccountName();
  // At most 16 characters (the game's name screen's room), never cut in a
  // character.
  const std::u16string wide = Utf16(name);
  return Clip(Utf8(wide.substr(0, 16)));
}

uint64_t ClientId() {
  static uint64_t id = 0;
  if (id) return id;
  const std::string saved = REXCVAR_GET(online_client_id);
  id = saved.empty() ? 0 : std::strtoull(saved.c_str(), nullptr, 16);
  if (!id) {
    std::random_device rd;
    id = (uint64_t(rd()) << 32) ^ rd();
    if (!id) id = 1;
    options_settings::SetFlagToSave("online_client_id", fmt::format("{:016x}", id));
    options_settings::SaveChanged();
    REXLOG_INFO("Online: this install's client id made");
  }
  return id;
}

std::array<Player, 4> Players() {
  std::lock_guard lock(g_mutex);
  std::array<Player, 4> out = g_players;
  const int me = LocalSlot() >= 0 ? LocalSlot() : (IsHost() ? 0 : -1);
  if (me >= 0) {
    Player& p = out[size_t(me)];
    p.here = true;
    p.name = OwnName();
    p.picture = g_own_picture;
    p.ready = IsHost() || g_ready;
    p.in_game = more_players::InPlay();
    if (IsHost()) p.ping_ms = 0;
  }
  // The roster decides who is here (a guest's copy of the state may lag).
  const uint32_t mask = ConnectedMask();
  for (int s = 0; s < 4; ++s) {
    if (s != me && !((mask >> s) & 1)) out[size_t(s)] = Player{};
  }
  return out;
}

std::u16string Game() {
  std::lock_guard lock(g_mutex);
  return g_game;
}

void SetGame(std::u16string description) {
  std::lock_guard lock(g_mutex);
  g_game = std::move(description);
  g_dirty = true;
}

void SetOwnPicture(int picture) {
  std::lock_guard lock(g_mutex);
  if (g_own_picture != picture) {
    g_own_picture = picture;
    g_dirty = true;
  }
}

void SetReady(bool ready) {
  std::lock_guard lock(g_mutex);
  if (g_ready != ready) {
    g_ready = ready;
    g_dirty = true;
    REXLOG_INFO("Online lobby: {}", ready ? "Ready" : "Not Ready");
  }
}

bool Ready() {
  std::lock_guard lock(g_mutex);
  return g_ready;
}

bool AllReady() {
  const auto players = Players();
  for (int s = 1; s < 4; ++s) {
    if (players[size_t(s)].here && !players[size_t(s)].ready) return false;
  }
  return true;
}

int WhoCanJoin() {
  if (Active() && !IsHost()) {
    std::lock_guard lock(g_mutex);
    return g_host_access;
  }
  return steam::Available() ? std::clamp(REXCVAR_GET(online_access), 0, kAccessChoices - 1) : int(kAnyone);
}

std::u16string AccessName(int access) {
  switch (access) {
    // TR: Online session, who can join: only the host's Steam friends.
    case kFriendsOnly: return tr(u"Friends Only");
    // TR: Online session, who can join: Steam friends of any player who is in the lobby.
    case kFriendsOfFriends: return tr(u"Friends of Friends");
    // TR: Online session, who can join: only players invited through Steam.
    case kInviteOnly: return tr(u"Invite Only");
    // TR: Online session, who can join, on Direct IP: anyone who has the host's address.
    default: return tr(u"Anyone");
  }
}

int MaxPlayers() {
  if (Active() && !IsHost()) {
    std::lock_guard lock(g_mutex);
    return g_host_limit;
  }
  return std::clamp(REXCVAR_GET(online_max_players), 1, 4);
}

bool Started() {
  std::lock_guard lock(g_mutex);
  return g_started;
}

void SetStarted(bool started) {
  if (!IsHost()) return;
  std::lock_guard lock(g_mutex);
  if (g_started == started) return;
  g_started = started;
  g_dirty = true;
  REXLOG_INFO("Online lobby: {}", started ? "the game started: nobody else can join"
                                          : "back in the lobby: players can join again");
}

Door CheckAccess(uint64_t steam_id) {
  std::vector<uint8_t> ask;
  Door door = Door::kOpen;
  {
    std::lock_guard lock(g_mutex);
    if (g_started && !REXCVAR_GET(debug_online_late_join)) return Door::kStarted;
    // A direct IP peer: whoever has the address (this host opened UDP alone).
    if (!steam_id) return Door::kOpen;
    const int access = WhoCanJoin();
    if (access == kInviteOnly) {
      // Invited = in the session's private Steam lobby (nobody gets in there
      // without an invite). Their Hello can be quicker than Steam's news that
      // they entered: a moment's patience before the no.
      if (steam::InRoom(steam_id)) return Door::kOpen;
      const auto now = Clock::now();
      auto [it, fresh] = g_vouches.try_emplace(steam_id);
      if (fresh || now - it->second.asked >= kVouchAskAgain) it->second = Vouch{now};
      return now - it->second.asked < kVouchTime ? Door::kWait : Door::kNotInvited;
    }
    if (steam::IsFriend(steam_id)) return Door::kOpen;
    if (access == kFriendsOnly) return Door::kNotFriend;
    // FRIENDS OF FRIENDS: do the guests know them?
    const auto now = Clock::now();
    const uint32_t guests = ConnectedMask() & ~1u;
    auto [it, fresh] = g_vouches.try_emplace(steam_id);
    Vouch& v = it->second;
    if (v.yes) return Door::kOpen;
    if (fresh || (guests & ~v.asked_mask) || now - v.asked >= kVouchAskAgain) {
      v = Vouch{now, guests, 0, false};
      ask.push_back(kMsgVouchAsk);
      PutId(ask, steam_id);
    }
    door = (v.asked_mask & ~v.answered_mask) && now - v.asked < kVouchTime ? Door::kWait : Door::kNotFriend;
  }
  if (!ask.empty()) BroadcastFromHost(ask.data(), ask.size(), /*reliable=*/true);
  return door;
}

// This lobby as our Steam friends see it (steam_api.h Advertise): the host
// says it while anyone but the invited may come; in a "friends of friends"
// lobby the guests pass it on, so THEIR friends see it too. Nothing once the
// game started: it wouldn't let them in.
static void AdvertiseLobby() {
  const int access = WhoCanJoin();
  // Steam's own lobby behind the session: what makes Steam's friends list
  // offer "Invite to Game" (steam_api.h ROOM). The host's stays open while the
  // game runs; in a "friends of friends" session the guests are in it too.
  if (IsHost()) {
    steam::KeepRoom(access == kInviteOnly);
  } else if (access == kFriendsOfFriends && g_host_room && g_host_room != g_room_tried && !steam::RoomId()) {
    g_room_tried = g_host_room;  // (once: Steam may say no)
    steam::EnterRoom(g_host_room);
  }
  const uint64_t host = IsHost() ? steam::MySteamId() : steam::ExpectedHost();
  const bool shown = steam::Available() && host && !Started() &&
                     (access == kFriendsOfFriends || (IsHost() && access == kFriendsOnly));
  if (!shown) {
    steam::Advertise(nullptr);
    return;
  }
  const auto players = Players();
  steam::Lobby lobby;
  lobby.host = host;
  lobby.host_name = players[0].name;
  lobby.game = Utf8(Game());
  lobby.players = 0;
  for (const Player& p : players) lobby.players += p.here ? 1 : 0;
  lobby.limit = MaxPlayers();
  lobby.access = access;
  for (int i = 0; i < kRuleCount; ++i) lobby.rules |= RuleValue(i) ? uint8_t(1u << i) : 0;
  steam::Advertise(&lobby);
}

bool Kick(int slot) {
  if (!IsHost() || slot < 1 || slot > 3) return false;
  uint64_t id;
  std::string name;
  {
    std::lock_guard lock(g_mutex);
    if (!((ConnectedMask() >> slot) & 1)) return false;
    id = g_ids[size_t(slot)];
    name = g_players[size_t(slot)].name;
    if (id) g_kicked.insert(id);
  }
  REXLOG_INFO("Online lobby: player {} ('{}') removed from the session", slot + 1, name);
  HostKickSlot(slot);
  Forget(slot);
  return true;
}

bool Refused(uint64_t client_id) {
  std::lock_guard lock(g_mutex);
  return client_id && g_kicked.count(client_id) != 0;
}

void NoteHello(int slot, uint64_t client_id, const std::string& name) {
  if (slot < 1 || slot > 3) return;
  std::lock_guard lock(g_mutex);
  g_ids[size_t(slot)] = client_id;
  Player& p = g_players[size_t(slot)];
  if (!p.here) p = Player{};
  p.here = true;
  if (!name.empty()) p.name = Clip(name);
  g_dirty = true;
}

void Forget(int slot) {
  if (slot < 0 || slot > 3) return;
  std::lock_guard lock(g_mutex);
  g_players[size_t(slot)] = Player{};
  g_ids[size_t(slot)] = 0;
  g_dirty = true;
}

void Tick(double rtt_ms) {
  if (!Active()) return;
  std::vector<uint8_t> msg;
  {
    std::lock_guard lock(g_mutex);
    const auto now = Clock::now();
    // (In a level or not: a change is news at once, a waiting newcomer sees it.)
    static bool was_in_game = false;
    const bool in_game = more_players::InPlay();
    if (in_game != was_in_game) g_dirty = true;
    // (However the host got into a level: Start, the console, a test's
    // --load_save. The lobby screen opening again is what ends it.)
    if (IsHost() && in_game && !g_started) SetStarted(true);
    // A guest back from a level (its own quit or the host's) is Not Ready
    // again: the next start waits for its A.
    if (was_in_game && !in_game && !IsHost() && g_ready) {
      g_ready = false;
      REXLOG_INFO("Online lobby: back from the level: Not Ready");
    }
    was_in_game = in_game;
    if (!g_dirty && now - g_last_sent < kEvery) return;
    if (!IsHost() && LocalSlot() < 0) return;  // not welcomed yet
    g_dirty = false;
    g_last_sent = now;
    AdvertiseLobby();
    if (IsHost()) {
      msg.push_back(kMsgLobbyState);
      PutName(msg, Utf8(g_game.substr(0, 60)));  // (the game's line: same length rule)
      msg.push_back(OwnBits());
      msg.push_back(uint8_t(WhoCanJoin()));
      msg.push_back(uint8_t(MaxPlayers()));
      msg.push_back(g_started ? 1 : 0);
      PutId(msg, steam::RoomId());
      const std::array<Player, 4> players = [&] {
        std::array<Player, 4> out = g_players;
        out[0] = Player{true, true, g_own_picture, 0, OwnName(), in_game};
        return out;
      }();
      const uint32_t mask = ConnectedMask();
      for (int s = 0; s < 4; ++s) {
        const Player& p = players[size_t(s)];
        const bool here = s == 0 || ((mask >> s) & 1);
        msg.push_back(here ? 1 : 0);
        msg.push_back(p.ready ? 1 : 0);
        msg.push_back(uint8_t(p.picture < 0 ? 0xFF : p.picture));
        const uint16_t ping = uint16_t(std::clamp(p.ping_ms, 0, 65535));
        msg.push_back(uint8_t(ping));
        msg.push_back(uint8_t(ping >> 8));
        PutName(msg, here ? p.name : std::string());
        msg.push_back(here && p.in_game ? 1 : 0);
      }
    } else {
      msg.push_back(kMsgLobbyInfo);
      msg.push_back(g_ready ? 1 : 0);
      msg.push_back(uint8_t(g_own_picture < 0 ? 0xFF : g_own_picture));
      const uint16_t ping = uint16_t(std::clamp(int(rtt_ms + 0.5), 0, 65535));
      msg.push_back(uint8_t(ping));
      msg.push_back(uint8_t(ping >> 8));
      PutName(msg, OwnName());
      msg.push_back(in_game ? 1 : 0);
    }
  }
  if (msg[0] == kMsgLobbyState) {
    BroadcastFromHost(msg.data(), msg.size(), /*reliable=*/true);
  } else {
    SendToHost(msg.data(), msg.size(), /*reliable=*/true);
  }
}

void OnReceive(const uint8_t* d, size_t size, int slot) {
  if (size < 1) return;
  // "Is this your friend?" / the answer (CheckAccess).
  if (d[0] == kMsgVouchAsk && !IsHost()) {
    if (size < 9) return;
    const uint64_t id = GetId(d + 1);
    std::vector<uint8_t> answer = {kMsgVouch};
    PutId(answer, id);
    answer.push_back(steam::IsFriend(id) ? 1 : 0);
    SendToHost(answer.data(), answer.size(), /*reliable=*/true);
    return;
  }
  if (d[0] == kMsgVouch && IsHost()) {
    if (size < 10 || slot < 1 || slot > 3) return;
    std::lock_guard lock(g_mutex);
    const auto it = g_vouches.find(GetId(d + 1));
    if (it == g_vouches.end()) return;
    it->second.answered_mask |= 1u << slot;
    if (d[9]) it->second.yes = true;
    REXLOG_INFO("Online lobby: player {} says the newcomer is {}", slot + 1, d[9] ? "a friend" : "nobody they know");
    return;
  }
  std::lock_guard lock(g_mutex);
  if (d[0] == kMsgLobbyInfo && IsHost()) {
    if (slot < 1 || slot > 3 || size < 6) return;
    Player& p = g_players[size_t(slot)];
    const bool was_ready = p.ready;
    p.here = true;
    p.ready = d[1] != 0;
    p.picture = d[2] == 0xFF ? -1 : int(d[2]);
    p.ping_ms = int(d[3] | d[4] << 8);
    size_t at = 5;
    std::string name;
    if (GetName(d, size, at, &name) && !name.empty()) p.name = name;
    if (at < size) {
      const bool in_game = d[at] != 0;
      if (in_game != p.in_game) g_dirty = true;
      p.in_game = in_game;
    }
    if (was_ready != p.ready) {
      REXLOG_INFO("Online lobby: player {} is {}", slot + 1, p.ready ? "Ready" : "Not Ready");
      g_dirty = true;  // everyone sees it at once
    }
  } else if (d[0] == kMsgLobbyState && !IsHost()) {
    size_t at = 1;
    std::string game;
    if (!GetName(d, size, at, &game)) return;
    g_game = Utf16(game);
    if (at >= size) return;
    g_host_rules = d[at++];
    g_rules_known = true;
    ApplyHostRules(g_host_rules);
    if (at + 11 > size) return;
    g_host_access = std::clamp(int(d[at]), 0, int(kAnyone));
    g_host_limit = std::clamp(int(d[at + 1]), 1, 4);
    g_started = d[at + 2] != 0;
    g_host_room = GetId(d + at + 3);
    at += 11;
    for (int s = 0; s < 4; ++s) {
      if (at + 5 > size) return;
      Player p;
      p.here = d[at] != 0;
      p.ready = d[at + 1] != 0;
      p.picture = d[at + 2] == 0xFF ? -1 : int(d[at + 2]);
      p.ping_ms = int(d[at + 3] | d[at + 4] << 8);
      at += 5;
      if (!GetName(d, size, at, &p.name)) return;
      if (at < size) p.in_game = d[at++] != 0;
      g_players[size_t(s)] = p;
    }
  }
}

void Reset() {
  std::lock_guard lock(g_mutex);
  RestoreOwnRules();
  g_host_rules = 0;
  g_rules_known = false;
  g_players = {};
  g_ids = {};
  g_game.clear();
  g_kicked.clear();
  g_started = false;
  g_host_access = kAnyone;
  g_host_limit = 4;
  g_host_room = g_room_tried = 0;
  g_vouches.clear();
  steam::Advertise(nullptr);
  g_ready = false;
  g_dirty = true;
}

std::vector<uint8_t> HelloTail() {
  std::vector<uint8_t> out;
  const uint64_t id = ClientId();
  for (int i = 0; i < 8; ++i) out.push_back(uint8_t(id >> (8 * i)));
  PutName(out, OwnName());
  return out;
}

bool ReadHelloTail(const uint8_t* d, size_t size, uint64_t* client_id, std::string* name) {
  if (size < 9) return false;
  uint64_t id = 0;
  for (int i = 0; i < 8; ++i) id |= uint64_t(d[i]) << (8 * i);
  *client_id = id;
  size_t at = 8;
  return GetName(d, size, at, name);
}

bool RuleValue(int i) {
  if (i < 0 || i >= kRuleCount) return false;
  std::lock_guard lock(g_mutex);
  if (IsHost() || !g_rules_known) return IsHost() ? Own(i) : (i == kRuleCheats ? CheatsAllowed() : Own(i));
  return (g_host_rules >> i) & 1;
}

}  // namespace net::lobby
