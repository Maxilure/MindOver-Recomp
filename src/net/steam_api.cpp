// =============================================================================
// net/steam_api.cpp -- Steam loaded at run time (see steam_api.h)
// =============================================================================
//
// HOW IT TALKS TO STEAM: Steam's library exports a "flat" C version of its C++
// interfaces (SteamAPI_<Interface>_<Method>(self, args...)), the same calls on
// Linux and Windows. We look up only the ones listed in `Api` below by name.
// An interface pointer comes from a versioned accessor
// ("SteamAPI_SteamFriends_v017"); newer Steam libraries rename those as the
// interface grows, so each accessor has a list of names, newest first, and the
// first one the library has wins.
//
// The few Steam structs we touch, written out by hand (Steamworks' own layout,
// stable since SDK 1.48):
//   SteamNetworkingIdentity (136 bytes): never filled by us byte by byte: the
//     library's own SteamNetworkingIdentity_SetSteamID64 / _GetSteamID64 do it.
//   SteamNetworkingMessage_t: +0 void* data, +8 int size, +16 the sender's
//     SteamNetworkingIdentity. Freed with SteamNetworkingMessage_t_Release.
//   SteamNetworkingMessagesSessionRequest_t: the sender's identity at +0.
//
// CALLBACKS BY HAND ("manual dispatch"): Steam's usual callback route is a
// C++ class (CCallback) we can't use from a flat C binding. Instead, when the
// library has it, SteamAPI_ManualDispatch_Init (called right AFTER SteamAPI_Init:
// the library refuses it before)
// turns callbacks into a queue Tick() drains: GetNextCallback gives a
// CallbackMsg_t {int32 user, int32 callback id, uint8* param, int32 size}
// (24 bytes), FreeLastCallback releases it. We read:
//   333  GameLobbyJoinRequested_t {uint64 lobby; uint64 friend}: an invite
//        accepted / "Join Game" clicked (see steam_api.h, ROOM).
//   504  LobbyEnter_t {uint64 lobby; uint32 permissions; bool locked; uint32
//        response at +16}: a room entered (1) or not (anything else); also
//        comes for the room this PC just made.
//   513  LobbyCreated_t {int32 result (1 = made); uint64 lobby}: only its
//        result is read (the id's place differs between systems; 504 has it).
//   1251 SteamNetworkingMessagesSessionRequest_t {identity}: a first message
//        (also set as the networking config callback below: in manual
//        dispatch mode only the queue is sure to deliver it; accepting twice
//        is harmless).
// An old library without manual dispatch = SteamAPI_RunCallbacks as before
// (no invites then).
//
// APP ID: Steam needs an app id at start. We set the SteamAppId / SteamGameId
// environment variables (what Steam itself sets when it launches a game) to
// online_steam_app_id just before SteamAPI_Init. 480 = "Spacewar", the app
// Valve lets every developer test with; both players' games must use the same
// id to see each other.
// =============================================================================
#include "steam_api.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

#include <rex/cvar.h>
#include <fmt/format.h>
#include <rex/logging.h>

// Play Online's "Network" item (net/online_menu.cpp): 0 = Steam (guests pick a
// friend's open lobby), 1 = Direct IP only (Steam never started). Chosen
// before hosting / joining. This is what the player WANTS: when Steam can't
// be used (its file missing, Steam closed) Available() is false and online
// play is Direct IP, and the menu says so.
REXCVAR_DEFINE_INT32(online_network, 0, "CrashMoM",
                     "Online co-op network: 0 = Steam (join friends' lobbies, no port forwarding), 1 = direct IP only");
REXCVAR_DEFINE_INT32(online_steam_app_id, 480, "CrashMoM",
                     "Online co-op: Steam app id (480 = Valve's test app Spacewar; every player must use the same)");

namespace net::steam {
namespace {

// ---- the hand-written slice of Steam's flat API -----------------------------
// Everything is plain C calling convention (x86-64 has only one).
using SteamId = uint64_t;
struct Api {
  // Start / stop / pump. InitFlat (SDK 1.58+) fills a 1024-byte error text
  // and returns 0 for OK; older libraries only have the bool SteamAPI_Init,
  // or (1.56-1.57) only the kept-for-old-games SteamAPI_InitSafe, same job.
  int (*InitFlat)(char* err1024) = nullptr;
  bool (*Init)() = nullptr;
  void (*Shutdown)() = nullptr;
  void (*RunCallbacks)() = nullptr;
  // Manual dispatch (see the header comment). All optional.
  void (*MD_Init)() = nullptr;
  int32_t (*GetPipe)() = nullptr;
  void (*MD_RunFrame)(int32_t pipe) = nullptr;
  bool (*MD_GetNext)(int32_t pipe, void* callback_msg) = nullptr;
  void (*MD_FreeLast)(int32_t pipe) = nullptr;

  // Interface accessors (see kAccessors).
  void* (*User)() = nullptr;
  void* (*Friends)() = nullptr;
  void* (*Messages)() = nullptr;
  void* (*Utils)() = nullptr;
  void* (*Matchmaking)() = nullptr;

  // Steam lobbies ("rooms": steam_api.h). Create / Join answer by callback.
  uint64_t (*Room_Create)(void*, int type, int max_members) = nullptr;
  uint64_t (*Room_Join)(void*, SteamId room) = nullptr;
  void (*Room_Leave)(void*, SteamId room) = nullptr;
  bool (*Room_SetType)(void*, SteamId room, int type) = nullptr;
  bool (*Room_SetData)(void*, SteamId room, const char* key, const char* value) = nullptr;
  const char* (*Room_GetData)(void*, SteamId room, const char* key) = nullptr;
  int (*Room_Members)(void*, SteamId room) = nullptr;
  SteamId (*Room_Member)(void*, SteamId room, int index) = nullptr;

  SteamId (*User_GetSteamID)(void*) = nullptr;

  const char* (*Friends_GetPersonaName)(void*) = nullptr;
  int (*Friends_GetFriendCount)(void*, int flags) = nullptr;
  SteamId (*Friends_GetFriendByIndex)(void*, int index, int flags) = nullptr;
  const char* (*Friends_GetFriendPersonaName)(void*, SteamId) = nullptr;
  const char* (*Friends_GetFriendRichPresence)(void*, SteamId, const char* key) = nullptr;
  bool (*Friends_SetRichPresence)(void*, const char* key, const char* value) = nullptr;
  bool (*Friends_HasFriend)(void*, SteamId, int flags) = nullptr;

  // EResult SendMessageToUser(self, identity&, data, size, flags, channel)
  int (*Msg_Send)(void*, const void* identity, const void* data, uint32_t size, int flags,
                  int channel) = nullptr;
  int (*Msg_Receive)(void*, int channel, void** out_messages, int max_messages) = nullptr;
  bool (*Msg_Accept)(void*, const void* identity) = nullptr;
  bool (*Msg_Close)(void*, const void* identity) = nullptr;
  void (*Message_Release)(void* message) = nullptr;

  void (*Identity_Clear)(void*) = nullptr;
  void (*Identity_SetSteamID64)(void*, SteamId) = nullptr;
  SteamId (*Identity_GetSteamID64)(void*) = nullptr;

  // Global config: the session-request callback (value 204) is a function
  // pointer Steam calls from RunCallbacks. Two ways to set it, newer first.
  bool (*Utils_SetGlobalPtr)(void*, int value, void* ptr) = nullptr;
  bool (*Utils_SetConfig)(void*, int value, int scope, intptr_t object, int type,
                          const void* arg) = nullptr;
  void (*Utils_InitRelay)(void*) = nullptr;
};

constexpr int kFriendFlagImmediate = 0x04;  // k_EFriendFlagImmediate: real friends
constexpr int kResultOk = 1;                // k_EResultOK
// k_ESteamNetworkingConfig_Callback_MessagesSessionRequest, global scope (1),
// data type pointer (5).
constexpr int kConfigSessionRequest = 204;
constexpr int kConfigScopeGlobal = 1;
constexpr int kConfigTypePtr = 5;
// Send flags: NoNagle (1: no batching delay), Reliable (8),
// AutoRestartBrokenSession (32: a session Steam gave up on reopens by itself).
constexpr int kSendUnreliable = 1 | 32;
constexpr int kSendReliable = 8 | 1 | 32;
// Our packets all travel on one channel.
constexpr int kChannel = 0;
// Our rich-presence key (friends in the same app read it): an open lobby
// (Advertise): "1;<host id>;<players>;<limit>;<access>;<rules>;<host name>|<game>".
// The leading 1 is the text's own version. Steam's limit is 256 bytes with the
// end mark.
constexpr const char* kLobbyKey = "mor_lobby";
constexpr size_t kMaxPresence = 250;
// A room (Steam lobby): its kinds (ELobbyType), its size (the host decides who
// gets a place in the game, so Steam never turns anyone away for being too
// many), and our word in its data: the host's Steam ID. App 480 is shared by
// every developer's tests: a room without that word isn't ours.
constexpr int kRoomPrivate = 0, kRoomFriends = 1;
constexpr int kRoomSize = 32;
constexpr const char* kRoomHostKey = "mor_host";
constexpr uint32_t kRoomEntered = 1;  // k_EChatRoomEnterResponseSuccess
// Callback ids (friends 300 + 33; matchmaking 500 + 4, + 13; networking messages 1250 + 1).
constexpr int kCallbackLobbyJoinRequested = 333;
constexpr int kCallbackLobbyEnter = 504;
constexpr int kCallbackLobbyCreated = 513;
constexpr int kCallbackSessionRequest = 1251;

struct State {
  // Self-test (StartSelfTest): pending, its marker, when it started, result.
  bool self_test = false;
  std::string self_marker;
  std::chrono::steady_clock::time_point self_started;
  std::string self_result;
  bool tried = false;
  bool up = false;
  Problem problem = Problem::kNone;
  bool hosting = false;
  // What our rich presence says now (Steam is only told of changes).
  std::string said_lobby;
  // A guest's host (ExpectHost): its session requests are always accepted.
  uint64_t expected_host = 0;
  // Manual dispatch on (callbacks read from the queue in Tick), its pipe.
  bool manual = false;
  int32_t pipe = 0;
  // An invite accepted / Join Game clicked: its room and the friend, waiting
  // for Play Online.
  SteamId invite = 0, invite_friend = 0;
  // The room this PC is in (0 = none), its kind (host), its host (guest).
  SteamId room = 0;
  int room_type = kRoomFriends;
  SteamId room_host = 0;
  bool creating = false;                              // HOST: asked Steam for one
  std::chrono::steady_clock::time_point created_at{};  // ... when
  SteamId entering = 0;                               // GUEST: asked to enter it
  RoomState room_state = RoomState::kNone;            // GUEST: how that went
  std::string why = "not started";
  Api api;
  void* user = nullptr;
  void* friends = nullptr;
  void* messages = nullptr;
  void* utils = nullptr;
  void* rooms = nullptr;  // ISteamMatchmaking
};
State g;

// The controllers Steam Input handles, in SDL's form ("0x045e/0x0b12,..."), as
// Steam's library wrote them at start-up ("" = it wrote none).
std::string g_handled_controllers;

// A SteamNetworkingIdentity holding one Steam ID. 136 bytes in Steam; the
// buffer is larger on purpose (a future bigger struct still fits).
struct Identity {
  alignas(8) std::array<uint8_t, 256> bytes{};
  explicit Identity(SteamId id) {
    g.api.Identity_Clear(bytes.data());
    g.api.Identity_SetSteamID64(bytes.data(), id);
  }
};

// ---- loading the library ----------------------------------------------------
#ifdef _WIN32
using Library = HMODULE;
void* Symbol(Library lib, const char* name) { return reinterpret_cast<void*>(GetProcAddress(lib, name)); }
#else
using Library = void*;
void* Symbol(Library lib, const char* name) { return dlsym(lib, name); }
#endif

std::filesystem::path ExeFolder() {
#ifdef _WIN32
  wchar_t buf[MAX_PATH * 4] = {};
  const DWORD n = GetModuleFileNameW(nullptr, buf, DWORD(std::size(buf)));
  return n ? std::filesystem::path(std::wstring(buf, n)).parent_path() : std::filesystem::path();
#else
  std::error_code ec;
  const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
  return ec ? std::filesystem::path() : exe.parent_path();
#endif
}

// Next to the game first (where a playtest build carries it), then wherever
// the system's loader looks.
Library OpenLibrary(std::string& tried) {
#ifdef _WIN32
  const wchar_t* name = L"steam_api64.dll";
  const auto local = ExeFolder() / name;
  // .string() throws on Windows for letters outside the system code page (a
  // folder named in another alphabet): the UTF-8 form never does.
  const auto u8 = local.u8string();
  tried.assign(u8.begin(), u8.end());
  if (Library lib = LoadLibraryW(local.c_str())) return lib;
  return LoadLibraryW(name);
#else
  const char* name = "libsteam_api.so";
  const auto local = ExeFolder() / name;
  tried = local.string();
  if (Library lib = dlopen(local.c_str(), RTLD_NOW | RTLD_LOCAL)) return lib;
  return dlopen(name, RTLD_NOW | RTLD_LOCAL);
#endif
}

template <typename Fn>
bool Find(Library lib, Fn& out, std::initializer_list<const char*> names) {
  for (const char* name : names) {
    if (void* p = Symbol(lib, name)) {
      out = reinterpret_cast<Fn>(p);
      return true;
    }
  }
  return false;
}

void SetEnv(const char* key, const std::string& value) {
#ifdef _WIN32
  _putenv_s(key, value.c_str());
#else
  setenv(key, value.c_str(), 1);
#endif
}

// CONTROLLERS STAY OURS (2026-12-24, Windows half corrected 2026-12-25;
// findings/72 s.26 and s.28). While it starts, Steam's library writes settings
// for SDL (our controller code) into this process's environment, as Steam does
// for a game it launches itself:
//   SDL_GAMECONTROLLER_IGNORE_DEVICES                 every controller Steam
//       Input handles (hundreds, the plugged in ones among them): SDL then
//       acts as if they weren't there
//   SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD=1  accept the virtual pad
//       Steam makes in their place (SDL drops it without this)
//   SteamVirtualGamepadInfo                           a file: which real pad
//       each virtual one stands for (name, maker, model)
//   SDL_GAMECONTROLLER_USE_BUTTON_LABELS, SDL_JOYSTICK_HIDAPI_STEAMXBOX
//                                                     details of the same
//
// WHERE THE VIRTUAL PAD COMES FROM differs per system, so the answer does too:
//   LINUX: a system-wide device, made only for a game started FROM Steam.
//       Started any other way, the real pad was hidden and nothing came in its
//       place: with Steam picked in Play Online no controller worked. (Found
//       with a list of every setenv call: all five come from steamclient.so,
//       inside SteamAPI_Init.) All five are put back to what they were.
//       Started from Steam they were set before: they stay (Steam Deck).
//   WINDOWS: made INSIDE this process. SteamAPI_Init loads Steam's overlay
//       (gameoverlayrenderer64.dll) however the game was started, and the
//       overlay answers the game's controller calls (XInput, DirectInput, ...)
//       itself: the real pad is gone from them, Steam's stands there instead.
//       Putting all five back made SDL drop that one too = no controller at
//       all (a player's two logs of one PC, three minutes apart: pad listed
//       without steam_api64.dll next to the game, none with it). So the two
//       settings that let SDL see and name Steam's pad STAY. The ignore list
//       still goes: a pad Steam does not take over must keep working. Should
//       both a pad and Steam's copy of it show up, the copy is used and the
//       real one skipped (input/native_controllers.cpp SteamDuplicates).
class ControllerEnvironment {
 public:
  ControllerEnvironment() {
    for (size_t i = 0; i < kNames.size(); ++i) before_[i] = Get(kNames[i]);
  }
  // Returns how many had been changed and were put back.
  int Restore() const {
    // Steam's list of the controllers it handles, before it goes.
    if (const auto list = Get(kNames[0])) g_handled_controllers = *list;
    int changed = 0;
    for (size_t i = 0; i < kPutBack; ++i) {
      if (Get(kNames[i]) == before_[i]) continue;
      Put(kNames[i], before_[i]);
      ++changed;
    }
    return changed;
  }

 private:
  static constexpr std::array<const char*, 5> kNames = {
      "SDL_GAMECONTROLLER_IGNORE_DEVICES", "SDL_GAMECONTROLLER_USE_BUTTON_LABELS",
      "SDL_JOYSTICK_HIDAPI_STEAMXBOX",
      // (Windows keeps Steam's value of these two)
      "SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD", "SteamVirtualGamepadInfo"};
#ifdef _WIN32
  static constexpr size_t kPutBack = 3;
#else
  static constexpr size_t kPutBack = kNames.size();
#endif

  static std::optional<std::string> Get(const char* name) {
#ifdef _WIN32
    // The process's own table, not this C library's copy of it: Steam's
    // library has a copy of its own, and SDL reads the table.
    const DWORD size = GetEnvironmentVariableA(name, nullptr, 0);
    if (size == 0) return std::nullopt;
    std::string value(size, '\0');
    value.resize(GetEnvironmentVariableA(name, value.data(), size));
    return value;
#else
    const char* value = std::getenv(name);
    return value ? std::optional<std::string>(value) : std::nullopt;
#endif
  }
  static void Put(const char* name, const std::optional<std::string>& value) {
#ifdef _WIN32
    SetEnvironmentVariableA(name, value ? value->c_str() : nullptr);  // nullptr = gone
    _putenv_s(name, value ? value->c_str() : "");                     // ("" = gone)
#else
    if (value) setenv(name, value->c_str(), 1);
    else unsetenv(name);
#endif
  }

  std::array<std::optional<std::string>, kNames.size()> before_;
};

// Steam calls this (inside Tick's RunCallbacks) when someone sends us a first
// message. Accepted = their messages are delivered; refused = dropped by Steam.
// The struct holds the sender's SteamNetworkingIdentity at +0.
void OnSessionRequest(void* request) {
  const SteamId from = g.api.Identity_GetSteamID64(request);
  const bool own_host = g.expected_host != 0 && from == g.expected_host;
  // A host hears everyone: a refusal ("the host has started the session",
  // "invite only") can only be told over an accepted connection. Who gets a
  // place is the session's decision (net/lobby.h CheckAccess at the Hello);
  // until then nothing else a stranger sends is looked at (state_sync.cpp).
  const bool accept = g.hosting || own_host || (g.self_test && from == MySteamId());
  if (accept) {
    g.api.Msg_Accept(g.messages, request);
    // (the queue and the config callback may both report one request)
    static SteamId last_logged = 0;
    if (from != last_logged) REXLOG_INFO("Steam: accepted a connection from {}", from);
    last_logged = from;
  } else {
    REXLOG_INFO("Steam: refused a connection from {} (not hosting, and not the host we joined)", from);
  }
}

// GameLobbyJoinRequested_t: +0 the room, +8 the friend it came through (who
// sent the invite, or whose "Join Game" was clicked).
void OnLobbyJoinRequested(const uint8_t* param, int size) {
  if (size < 16) return;
  SteamId room = 0, from = 0;
  std::memcpy(&room, param, sizeof(room));
  std::memcpy(&from, param + 8, sizeof(from));
  if (!room || room == g.room) return;
  REXLOG_INFO("Steam: join requested through Steam (friend {}, room {})", from, room);
  g.invite = room;
  g.invite_friend = from;
}

bool Member(SteamId room, SteamId who) {
  if (!room || !who) return false;
  const int n = g.api.Room_Members(g.rooms, room);
  for (int i = 0; i < n; ++i) {
    if (g.api.Room_Member(g.rooms, room, i) == who) return true;
  }
  return false;
}

// LobbyEnter_t: the room we made, or the one behind an invite.
void OnLobbyEnter(const uint8_t* param, int size) {
  if (size < 20) return;
  SteamId room = 0;
  uint32_t response = 0;
  std::memcpy(&room, param, sizeof(room));
  std::memcpy(&response, param + 16, sizeof(response));
  if (room == g.entering && room) {
    g.entering = 0;
    g.room_state = RoomState::kFailed;
    if (response != kRoomEntered) {
      REXLOG_INFO("Steam: couldn't enter room {} (answer {})", room, response);
      return;
    }
    // Whose session? (The room outlives its host while a guest is still in it:
    // a host who left = no session behind it any more.)
    const char* word = g.api.Room_GetData(g.rooms, room, kRoomHostKey);
    const SteamId host = word ? std::strtoull(word, nullptr, 10) : 0;
    if (!Member(room, host)) {
      REXLOG_INFO("Steam: room {} has no host of this port in it: left", room);
      g.api.Room_Leave(g.rooms, room);
      return;
    }
    g.room = room;
    g.room_host = host;
    g.room_state = RoomState::kIn;
    REXLOG_INFO("Steam: in room {} of host {}", room, host);
    return;
  }
  if (response != kRoomEntered || room == g.room) return;
  if (g.creating && g.hosting) {  // the one we made
    g.creating = false;
    g.room = room;
    g.api.Room_SetData(g.rooms, room, kRoomHostKey, std::to_string(MySteamId()).c_str());
    REXLOG_INFO("Steam: room {} open ({}): friends can be invited from Steam", room,
                g.room_type == kRoomPrivate ? "invite only" : "friends");
    return;
  }
  g.api.Room_Leave(g.rooms, room);  // (asked for, but the session closed meanwhile)
}

// Drains the manual-dispatch queue (see the header comment).
void DrainCallbacks() {
  // CallbackMsg_t: +0 int32 user, +4 int32 id, +8 uint8* param, +16 int32 size.
  struct alignas(8) Msg {
    int32_t user;
    int32_t id;
    uint8_t* param;
    int32_t size;
  } msg{};
  g.api.MD_RunFrame(g.pipe);
  for (int n = 0; n < 256 && g.api.MD_GetNext(g.pipe, &msg); ++n) {
    if (msg.id == kCallbackLobbyJoinRequested && msg.param) {
      OnLobbyJoinRequested(msg.param, msg.size);
    } else if (msg.id == kCallbackLobbyEnter && msg.param) {
      OnLobbyEnter(msg.param, msg.size);
    } else if (msg.id == kCallbackLobbyCreated && msg.param && msg.size >= 4) {
      int32_t result = 0;
      std::memcpy(&result, msg.param, sizeof(result));
      if (result != kResultOk) REXLOG_WARN("Steam: no room for the session (result {}): no invites for now", result);
    } else if (msg.id == kCallbackSessionRequest && msg.param) {
      OnSessionRequest(msg.param);
    }
    // (anything else, call results included, is ours to drop)
    g.api.MD_FreeLast(g.pipe);
  }
}

// Sets one rich-presence key when it changed ("" removes it).
void Say(const char* key, std::string& said, const std::string& value) {
  if (said == value) return;
  said = value;
  g.api.Friends_SetRichPresence(g.friends, key, value.c_str());
}

// The most whole UTF-8 characters of `text` that fit `room` bytes.
std::string Cut(const std::string& text, size_t room) {
  if (text.size() <= room) return text;
  size_t n = room;
  while (n > 0 && (uint8_t(text[n]) & 0xC0) == 0x80) --n;
  return text.substr(0, n);
}

// mor_lobby's text (see kLobbyKey). A name can't hold the separator.
std::string LobbyText(const Lobby& l) {
  std::string name = l.host_name;
  std::replace(name.begin(), name.end(), '|', '/');
  const std::string head = fmt::format("1;{};{};{};{};{};{}|", l.host, l.players, l.limit, l.access, l.rules, name);
  return head + Cut(l.game, kMaxPresence > head.size() ? kMaxPresence - head.size() : 0);
}
bool ParseLobby(const char* text, Lobby& out) {
  if (!text) return false;
  const std::string s = text;
  if (s.compare(0, 2, "1;") != 0) return false;  // none, or a newer build's text
  size_t at = 2;
  uint64_t numbers[5] = {};
  for (uint64_t& n : numbers) {
    const size_t end = s.find(';', at);
    if (end == std::string::npos) return false;
    n = std::strtoull(s.substr(at, end - at).c_str(), nullptr, 10);
    at = end + 1;
  }
  const size_t bar = s.find('|', at);
  if (bar == std::string::npos || numbers[0] == 0) return false;
  out.host = numbers[0];
  out.players = int(std::clamp<uint64_t>(numbers[1], 1, 4));
  out.limit = int(std::clamp<uint64_t>(numbers[2], 1, 4));
  out.access = int(std::min<uint64_t>(numbers[3], 3));
  out.rules = uint8_t(numbers[4]);
  out.host_name = s.substr(at, bar - at);
  out.game = s.substr(bar + 1);
  return true;
}

// Every real friend's id.
std::vector<SteamId> AllFriends() {
  std::vector<SteamId> out;
  const int n = g.api.Friends_GetFriendCount(g.friends, kFriendFlagImmediate);
  for (int i = 0; i < n; ++i) out.push_back(g.api.Friends_GetFriendByIndex(g.friends, i, kFriendFlagImmediate));
  return out;
}

}  // namespace

bool Init() {
  // Direct IP picked: Steam stays untouched (and the player isn't shown as
  // "playing Spacewar"). Not counted as a try: picking Steam later starts it.
  if (!Wanted()) return false;
  // A failed start is tried again on the next ask (Host, Join, picking Steam
  // in Play Online): the player may have started Steam meanwhile. Only those
  // asks call this, never every frame.
  if (g.up) return true;
  g.tried = true;
  std::string tried;
  Library lib = OpenLibrary(tried);
  if (!lib) {
#ifdef _WIN32
    g.why = "steam_api64.dll is not next to the game";
#else
    g.why = "libsteam_api.so is not next to the game";
#endif
    g.problem = Problem::kNoLibrary;
    REXLOG_INFO("Steam: not used: {} (looked for {})", g.why, tried);
    return false;
  }
  Api& a = g.api;
  Find(lib, a.InitFlat, {"SteamAPI_InitFlat"});
  Find(lib, a.Init, {"SteamAPI_Init", "SteamAPI_InitSafe"});
  bool ok = (a.InitFlat || a.Init);
  ok &= Find(lib, a.Shutdown, {"SteamAPI_Shutdown"});
  ok &= Find(lib, a.RunCallbacks, {"SteamAPI_RunCallbacks"});
  Find(lib, a.MD_Init, {"SteamAPI_ManualDispatch_Init"});
  Find(lib, a.GetPipe, {"SteamAPI_GetHSteamPipe"});
  Find(lib, a.MD_RunFrame, {"SteamAPI_ManualDispatch_RunFrame"});
  Find(lib, a.MD_GetNext, {"SteamAPI_ManualDispatch_GetNextCallback"});
  Find(lib, a.MD_FreeLast, {"SteamAPI_ManualDispatch_FreeLastCallback"});
  ok &= Find(lib, a.User, {"SteamAPI_SteamUser_v023", "SteamAPI_SteamUser_v022", "SteamAPI_SteamUser_v021",
                           "SteamAPI_SteamUser_v020"});
  ok &= Find(lib, a.Friends, {"SteamAPI_SteamFriends_v018", "SteamAPI_SteamFriends_v017"});
  ok &= Find(lib, a.Messages, {"SteamAPI_SteamNetworkingMessages_SteamAPI_v002"});
  ok &= Find(lib, a.Utils, {"SteamAPI_SteamNetworkingUtils_SteamAPI_v004"});
  ok &= Find(lib, a.User_GetSteamID, {"SteamAPI_ISteamUser_GetSteamID"});
  ok &= Find(lib, a.Friends_GetPersonaName, {"SteamAPI_ISteamFriends_GetPersonaName"});
  ok &= Find(lib, a.Friends_GetFriendCount, {"SteamAPI_ISteamFriends_GetFriendCount"});
  ok &= Find(lib, a.Friends_GetFriendByIndex, {"SteamAPI_ISteamFriends_GetFriendByIndex"});
  ok &= Find(lib, a.Friends_GetFriendPersonaName, {"SteamAPI_ISteamFriends_GetFriendPersonaName"});
  ok &= Find(lib, a.Friends_GetFriendRichPresence, {"SteamAPI_ISteamFriends_GetFriendRichPresence"});
  ok &= Find(lib, a.Friends_SetRichPresence, {"SteamAPI_ISteamFriends_SetRichPresence"});
  // (Needed since the host decides itself who may join: every library with the
  // networking above has them.)
  ok &= Find(lib, a.Friends_HasFriend, {"SteamAPI_ISteamFriends_HasFriend"});
  ok &= Find(lib, a.Matchmaking, {"SteamAPI_SteamMatchmaking_v009"});
  ok &= Find(lib, a.Room_Create, {"SteamAPI_ISteamMatchmaking_CreateLobby"});
  ok &= Find(lib, a.Room_Join, {"SteamAPI_ISteamMatchmaking_JoinLobby"});
  ok &= Find(lib, a.Room_Leave, {"SteamAPI_ISteamMatchmaking_LeaveLobby"});
  ok &= Find(lib, a.Room_SetType, {"SteamAPI_ISteamMatchmaking_SetLobbyType"});
  ok &= Find(lib, a.Room_SetData, {"SteamAPI_ISteamMatchmaking_SetLobbyData"});
  ok &= Find(lib, a.Room_GetData, {"SteamAPI_ISteamMatchmaking_GetLobbyData"});
  ok &= Find(lib, a.Room_Members, {"SteamAPI_ISteamMatchmaking_GetNumLobbyMembers"});
  ok &= Find(lib, a.Room_Member, {"SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex"});
  ok &= Find(lib, a.Msg_Send, {"SteamAPI_ISteamNetworkingMessages_SendMessageToUser"});
  ok &= Find(lib, a.Msg_Receive, {"SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel"});
  ok &= Find(lib, a.Msg_Accept, {"SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser"});
  ok &= Find(lib, a.Msg_Close, {"SteamAPI_ISteamNetworkingMessages_CloseSessionWithUser"});
  ok &= Find(lib, a.Message_Release, {"SteamAPI_SteamNetworkingMessage_t_Release"});
  ok &= Find(lib, a.Identity_Clear, {"SteamAPI_SteamNetworkingIdentity_Clear"});
  ok &= Find(lib, a.Identity_SetSteamID64, {"SteamAPI_SteamNetworkingIdentity_SetSteamID64"});
  ok &= Find(lib, a.Identity_GetSteamID64, {"SteamAPI_SteamNetworkingIdentity_GetSteamID64"});
  Find(lib, a.Utils_SetGlobalPtr, {"SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValuePtr"});
  Find(lib, a.Utils_SetConfig, {"SteamAPI_ISteamNetworkingUtils_SetConfigValue"});
  Find(lib, a.Utils_InitRelay, {"SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess"});
  ok &= (a.Utils_SetGlobalPtr || a.Utils_SetConfig);
  if (!ok) {
    g.why = "this Steam library is too old (a function is missing)";
    g.problem = Problem::kOldLibrary;
    REXLOG_WARN("Steam: not used: {} ({})", g.why, tried);
    return false;
  }

  const std::string app = std::to_string(REXCVAR_GET(online_steam_app_id));
  SetEnv("SteamAppId", app);
  SetEnv("SteamGameId", app);
  const ControllerEnvironment controllers;  // before Steam writes into it
  bool started = false;
  if (a.InitFlat) {
    char err[1024] = {};
    started = a.InitFlat(err) == 0;
    if (!started) g.why = err[0] ? err : "Steam didn't start";
  } else {
    started = a.Init();
    if (!started) g.why = "Steam isn't running, or isn't signed in";
  }
  if (const int changed = controllers.Restore()) {
    REXLOG_INFO("Steam: {} controller settings it made put back (the game reads the controllers itself)", changed);
  }
#ifdef _WIN32
  REXLOG_INFO("Steam: its overlay is {} (it answers the game's controller calls when it is)",
              GetModuleHandleW(L"gameoverlayrenderer64.dll") ? "in the game" : "not in the game");
#endif
  if (!started) {
    g.problem = Problem::kNotRunning;
    REXLOG_INFO("Steam: not used: {}", g.why);
    return false;
  }

  // Manual dispatch is switched on right AFTER Steam starts: the library
  // refuses it before ("Cannot be used yet, must init library first", seen
  // 2026-12-23 with the Steam client's current library), and then every
  // callback, session requests included, would be lost.
  g.manual = a.MD_Init && a.GetPipe && a.MD_RunFrame && a.MD_GetNext && a.MD_FreeLast;
  if (g.manual) {
    a.MD_Init();
    g.pipe = a.GetPipe();
  }
  g.user = a.User();
  g.friends = a.Friends();
  g.messages = a.Messages();
  g.utils = a.Utils();
  g.rooms = a.Matchmaking();
  if (!g.user || !g.friends || !g.messages || !g.utils || !g.rooms) {
    g.why = "Steam started without its networking";
    g.problem = Problem::kOther;
    REXLOG_WARN("Steam: not used: {}", g.why);
    a.Shutdown();
    return false;
  }
  // Session requests reach OnSessionRequest.
  void* callback = reinterpret_cast<void*>(&OnSessionRequest);
  const bool set = a.Utils_SetGlobalPtr
                       ? a.Utils_SetGlobalPtr(g.utils, kConfigSessionRequest, callback)
                       : a.Utils_SetConfig(g.utils, kConfigSessionRequest, kConfigScopeGlobal, 0,
                                           kConfigTypePtr, &callback);
  if (!set) REXLOG_WARN("Steam: couldn't set the session callback: hosting over Steam won't work");
  // Ask for the relay network now: the first connection is then quick.
  if (a.Utils_InitRelay) a.Utils_InitRelay(g.utils);
  g.up = true;
  g.why.clear();
  g.problem = Problem::kNone;
  REXLOG_INFO("Steam: ready, app {} (signed in, Steam ID {}){}", app, MySteamId(),
              g.manual ? "" : "; this Steam library can't deliver invites (no manual dispatch)");
  return true;
}

// Started AND still picked (Steam stays started after a switch to Direct IP,
// unused: Steam's library can't be stopped and started again in one run).
bool Available() { return g.up && Wanted(); }
Problem WhatsWrong() { return !Wanted() ? Problem::kNotPicked : g.up ? Problem::kNone : g.problem; }
bool Wanted() { return REXCVAR_GET(online_network) == 0; }
const std::string& WhyNotAvailable() {
  static const std::string not_picked = "Direct IP is picked (Play Online -> Network)";
  return Wanted() ? g.why : not_picked;
}

void Tick() {
  if (!g.up) return;
  if (g.manual) DrainCallbacks();
  else g.api.RunCallbacks();
  if (!g.self_test) return;
  // The self-test owns the channel while it runs (no session is open then).
  Receive([](const Packet& p) {
    const std::string got(reinterpret_cast<const char*>(p.data), p.size);
    if (got == g.self_marker && p.from == MySteamId()) {
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - g.self_started).count();
      g.self_result = fmt::format("PASS: {} bytes came back from Steam ID {} in {} ms", p.size, p.from, ms);
    } else {
      g.self_result = fmt::format("FAIL: got {} bytes from {} that don't match", p.size, p.from);
    }
    g.self_test = false;
  });
  if (g.self_test && std::chrono::steady_clock::now() - g.self_started > std::chrono::seconds(10)) {
    g.self_result = "FAIL: nothing came back within 10 s";
    g.self_test = false;
  }
  if (!g.self_test) {
    CloseSession(MySteamId());
    REXLOG_INFO("Steam: self-test {}", g.self_result);
  }
}

const std::string& HandledControllers() { return g_handled_controllers; }

std::string WindowsControllerSlots() {
#ifdef _WIN32
  // XInput's unnamed function 108 = XInputGetCapabilitiesEx, which also says
  // the maker and model (SDL asks the same one). SDL has the library loaded.
  const HMODULE xinput = GetModuleHandleW(L"XInput1_4.dll");
  using GetCapabilitiesEx = DWORD(WINAPI*)(DWORD one, DWORD slot, DWORD flags, void* out);
  const auto ask = xinput ? reinterpret_cast<GetCapabilitiesEx>(GetProcAddress(xinput, MAKEINTRESOURCEA(108)))
                          : nullptr;
  if (!ask) return "XInput not loaded";
  std::string out;
  for (DWORD slot = 0; slot < 4; ++slot) {
    // The plain capabilities (20 bytes), then maker, model, version (16 bits
    // each) and two unknown fields; the buffer is larger on purpose.
    alignas(8) std::array<uint8_t, 128> caps{};
    if (ask(1, slot, 0, caps.data()) != ERROR_SUCCESS) continue;
    uint16_t vendor = 0, product = 0;
    std::memcpy(&vendor, caps.data() + 20, 2);
    std::memcpy(&product, caps.data() + 22, 2);
    out += fmt::format("{}slot {} = {:04x}:{:04x}", out.empty() ? "" : ", ", slot + 1, vendor, product);
  }
  return out.empty() ? "all empty" : out;
#else
  return {};
#endif
}

uint64_t MySteamId() { return g.up ? g.api.User_GetSteamID(g.user) : 0; }

std::string MyName() {
  if (!g.up) return {};
  const char* n = g.api.Friends_GetPersonaName(g.friends);
  return n ? n : "";
}

void SetHosting(bool hosting) {
  if (!g.up || g.hosting == hosting) return;
  g.hosting = hosting;
  if (!hosting) Advertise(nullptr);
  REXLOG_INFO("Steam: {}", hosting ? "hosting" : "no longer hosting");
}

void Advertise(const Lobby* lobby) {
  if (!g.up) return;
  const std::string text = lobby ? LobbyText(*lobby) : std::string();
  if (text.empty() != g.said_lobby.empty()) {
    REXLOG_INFO("Steam: {}", lobby ? "our friends can see this lobby" : "our friends no longer see a lobby");
  }
  Say(kLobbyKey, g.said_lobby, text);
}

bool Hosting() { return g.hosting; }

uint64_t TakeInvite(std::string* friend_name) {
  const uint64_t room = g.invite;
  g.invite = 0;
  if (!room) return 0;
  if (!Available()) {  // (Direct IP picked meanwhile)
    REXLOG_INFO("Steam: invite ignored: {}", WhyNotAvailable());
    return 0;
  }
  if (friend_name) *friend_name = NameOf(g.invite_friend);
  return room;
}

void KeepRoom(bool invite_only) {
  if (!g.up || !g.manual || !g.hosting) return;  // (no manual dispatch: its answer would be lost)
  const int type = invite_only ? kRoomPrivate : kRoomFriends;
  if (g.room) {
    if (g.room_type == type) return;
    g.room_type = type;
    g.api.Room_SetType(g.rooms, g.room, type);
    REXLOG_INFO("Steam: the room is now {}", invite_only ? "invite only" : "open to friends");
    return;
  }
  // Asked already? Steam answers within a second or two; after 10 s ask again.
  const auto now = std::chrono::steady_clock::now();
  if (g.creating && now - g.created_at < std::chrono::seconds(10)) return;
  g.creating = true;
  g.created_at = now;
  g.room_type = type;
  g.api.Room_Create(g.rooms, type, kRoomSize);
}

bool EnterRoom(uint64_t room) {
  if (!Available() || !g.manual || !room) return false;
  if (room == g.room) return true;
  LeaveRoom();
  g.entering = room;
  g.room_state = RoomState::kEntering;
  g.api.Room_Join(g.rooms, room);
  return true;
}

RoomState Room(uint64_t* host) {
  if (host) *host = g.room_state == RoomState::kIn ? g.room_host : 0;
  return g.room_state;
}

void LeaveRoom() {
  if (g.room) {
    g.api.Room_Leave(g.rooms, g.room);
    REXLOG_INFO("Steam: left room {}", g.room);
  }
  g.room = g.room_host = g.entering = 0;  // (one still being entered is left when Steam answers)
  g.creating = false;
  g.room_state = RoomState::kNone;
}

uint64_t RoomId() { return g.room; }
bool InRoom(uint64_t steam_id) { return g.up && Member(g.room, steam_id); }

std::vector<Lobby> OpenLobbies() {
  std::vector<Lobby> out;
  if (!Available()) return out;
  for (const SteamId id : AllFriends()) {
    Lobby lobby;
    if (!ParseLobby(g.api.Friends_GetFriendRichPresence(g.friends, id, kLobbyKey), lobby)) continue;
    if (lobby.host == MySteamId()) continue;
    if (id != lobby.host) lobby.via = NameOf(id);
    // One entry per host; the host's own word beats a guest's (a guest's copy
    // is a moment older).
    auto same = std::find_if(out.begin(), out.end(), [&](const Lobby& l) { return l.host == lobby.host; });
    if (same == out.end()) {
      out.push_back(lobby);
    } else if (lobby.via.empty()) {
      *same = lobby;
    }
  }
  // A steady order (Steam's own changes as friends come and go).
  std::sort(out.begin(), out.end(), [](const Lobby& a, const Lobby& b) {
    return a.host_name != b.host_name ? a.host_name < b.host_name : a.host < b.host;
  });
  return out;
}

bool IsFriend(uint64_t id) { return g.up && id && g.api.Friends_HasFriend(g.friends, id, kFriendFlagImmediate); }

std::string NameOf(uint64_t id) {
  const char* n = g.up && id ? g.api.Friends_GetFriendPersonaName(g.friends, id) : nullptr;
  return n ? n : "";
}

bool SendTo(uint64_t id, const uint8_t* data, size_t size, bool reliable) {
  if (!g.up) return false;
  const Identity to(id);
  return g.api.Msg_Send(g.messages, to.bytes.data(), data, uint32_t(size),
                        reliable ? kSendReliable : kSendUnreliable, kChannel) == kResultOk;
}

void Receive(const std::function<void(const Packet&)>& cb) {
  if (!g.up) return;
  std::array<void*, 64> batch{};
  for (int rounds = 0; rounds < 16; ++rounds) {
    const int n = g.api.Msg_Receive(g.messages, kChannel, batch.data(), int(batch.size()));
    for (int i = 0; i < n; ++i) {
      auto* m = static_cast<uint8_t*>(batch[size_t(i)]);
      Packet p;
      std::memcpy(&p.data, m + 0, sizeof(void*));       // +0 m_pData
      int32_t size = 0;
      std::memcpy(&size, m + 8, sizeof(size));          // +8 m_cbSize
      p.size = size > 0 ? size_t(size) : 0;
      p.from = g.api.Identity_GetSteamID64(m + 16);     // +16 m_identityPeer
      if (cb) cb(p);
      g.api.Message_Release(m);
    }
    if (n < int(batch.size())) break;
  }
}

void ExpectHost(uint64_t id) { g.expected_host = id; }
uint64_t ExpectedHost() { return g.expected_host; }

void CloseSession(uint64_t id) {
  if (!g.up) return;
  const Identity who(id);
  g.api.Msg_Close(g.messages, who.bytes.data());
}

std::string DebugStatus() {
  if (!Available()) return "Steam: not available: " + WhyNotAvailable() + "\n";
  std::string out = fmt::format("Steam: ready, app {}, signed in as \"{}\" ({}), {}, invites {}\n",
                                REXCVAR_GET(online_steam_app_id), MyName(), MySteamId(),
                                g.hosting ? "hosting" : "not hosting",
                                g.manual ? "on" : "off (old Steam library)");
  out += fmt::format("Our ad: {}\n", g.said_lobby.empty() ? "none" : g.said_lobby);
  const auto lobbies = OpenLobbies();
  out += fmt::format("Open lobbies: {}\n", lobbies.size());
  for (const Lobby& l : lobbies) {
    out += fmt::format("  {} ({}) {}/{} access {} rules {} \"{}\"{}\n", l.host_name, l.host, l.players, l.limit,
                       l.access, l.rules, l.game, l.via.empty() ? "" : " via " + l.via);
  }
  if (g.room) {
    const int members = g.api.Room_Members(g.rooms, g.room);
    out += fmt::format("Room (Steam lobby): {}, {} in it{}\n", g.room, members,
                       g.hosting ? (g.room_type == kRoomPrivate ? ", invite only" : ", friends") : "");
  } else {
    out += "Room (Steam lobby): none\n";
  }
  if (!g.self_result.empty()) out += "Last self-test: " + g.self_result + "\n";
  return out;
}

std::string StartSelfTest() {
  if (!Available()) return "Steam: not available: " + WhyNotAvailable() + "\n";
  if (g.self_test) return "self-test already running\n";
  g.self_marker = fmt::format("mor-selftest-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  g.self_started = std::chrono::steady_clock::now();
  g.self_result.clear();
  g.self_test = true;
  const bool sent = SendTo(MySteamId(), reinterpret_cast<const uint8_t*>(g.self_marker.data()),
                           g.self_marker.size(), /*reliable=*/true);
  if (!sent) {
    g.self_test = false;
    g.self_result = "FAIL: Steam refused to send";
    return g.self_result + "\n";
  }
  return "self-test sent; `steam` shows the result in a moment\n";
}

}  // namespace net::steam
