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
// (24 bytes), FreeLastCallback releases it. We read two kinds:
//   337  GameRichPresenceJoinRequested_t {uint64 friend; char connect[256]}:
//        an invite accepted / "Join Game" clicked (see steam_api.h).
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
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iterator>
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

// Play Online's "Network" item (net/online_menu.cpp): 0 = Steam (a host opens
// Steam + direct IP, guests join by a friend's Steam name), 1 = Direct IP only
// (Steam never started). Chosen before hosting / joining.
REXCVAR_DEFINE_INT32(online_network, 0, "CrashMoM",
                     "Online co-op network: 0 = Steam (friends join by Steam name, no port forwarding), 1 = direct IP only");
REXCVAR_DEFINE_INT32(online_steam_app_id, 480, "CrashMoM",
                     "Online co-op: Steam app id (480 = Valve's test app Spacewar; every player must use the same)");
REXCVAR_DEFINE_BOOL(online_steam_friends_only, true, "CrashMoM",
                    "Online co-op: a Steam host accepts only its Steam friends");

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
// Rich-presence key a hosting game sets (friends in the same app read it).
constexpr const char* kHostingKey = "mor_hosting";
// Steam's own key: set = friends list offers "Invite to Game" / "Join Game",
// and the text travels with the invite. Ours: "+mor_join <host Steam ID>".
constexpr const char* kConnectKey = "connect";
constexpr const char* kJoinWord = "+mor_join";
// Callback ids (k_iSteamFriendsCallbacks 300 + 37; networking messages 1250 + 1).
constexpr int kCallbackJoinRequested = 337;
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
  // A guest's host (ExpectHost): its session requests are always accepted.
  uint64_t expected_host = 0;
  // Manual dispatch on (callbacks read from the queue in Tick), its pipe.
  bool manual = false;
  int32_t pipe = 0;
  // An invite accepted / Join Game clicked: the host, waiting for Play Online.
  uint64_t join_request = 0;
  std::string why = "not started";
  Api api;
  void* user = nullptr;
  void* friends = nullptr;
  void* messages = nullptr;
  void* utils = nullptr;
};
State g;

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

// Steam calls this (inside Tick's RunCallbacks) when someone sends us a first
// message. Accepted = their messages are delivered; refused = dropped by Steam.
// The struct holds the sender's SteamNetworkingIdentity at +0.
void OnSessionRequest(void* request) {
  const SteamId from = g.api.Identity_GetSteamID64(request);
  const bool own_host = g.expected_host != 0 && from == g.expected_host;
  bool accept = g.hosting || own_host || (g.self_test && from == MySteamId());
  if (accept && !own_host && from != MySteamId() && REXCVAR_GET(online_steam_friends_only) && g.api.Friends_HasFriend) {
    accept = g.api.Friends_HasFriend(g.friends, from, kFriendFlagImmediate);
  }
  if (accept) {
    g.api.Msg_Accept(g.messages, request);
    // (the queue and the config callback may both report one request)
    static SteamId last_logged = 0;
    if (from != last_logged) REXLOG_INFO("Steam: accepted a session from {}", from);
    last_logged = from;
  } else {
    REXLOG_INFO("Steam: refused a session from {} ({})", from,
                g.hosting ? "not a Steam friend" : "not hosting, and not the host we joined");
  }
}

// GameRichPresenceJoinRequested_t: +0 the friend's Steam ID, +8 the connect
// text (256 bytes) the host set. The host = the ID in "+mor_join <id>" (a
// player could right-click a friend who is only a guest: their connect text
// is empty, so nothing happens), else the friend themself.
void OnJoinRequested(const uint8_t* param, int size) {
  if (size < 8) return;
  SteamId friend_id = 0;
  std::memcpy(&friend_id, param, sizeof(friend_id));
  std::string connect;
  if (size >= 8 + 1) {
    const char* text = reinterpret_cast<const char*>(param + 8);
    connect.assign(text, strnlen(text, size_t(std::min(size - 8, 256))));
  }
  SteamId host = 0;
  const auto at = connect.find(kJoinWord);
  if (at != std::string::npos) host = std::strtoull(connect.c_str() + at + std::strlen(kJoinWord), nullptr, 10);
  if (host == 0) host = friend_id;
  REXLOG_INFO("Steam: join requested through Steam (friend {}, connect \"{}\") -> host {}", friend_id, connect, host);
  if (host == 0 || host == MySteamId()) return;
  g.join_request = host;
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
    if (msg.id == kCallbackJoinRequested && msg.param) {
      OnJoinRequested(msg.param, msg.size);
    } else if (msg.id == kCallbackSessionRequest && msg.param) {
      OnSessionRequest(msg.param);
    }
    // (anything else, call results included, is ours to drop)
    g.api.MD_FreeLast(g.pipe);
  }
}

// Letters and digits only, lower case: "Max Ilure!" -> "maxilure". The game's
// name screen can't type every character a Steam name may hold.
std::string Plain(std::string_view s) {
  std::string out;
  for (unsigned char c : s) {
    if (std::isalnum(c)) out.push_back(char(std::tolower(c)));
  }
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
  Find(lib, a.Friends_HasFriend, {"SteamAPI_ISteamFriends_HasFriend"});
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
  bool started = false;
  if (a.InitFlat) {
    char err[1024] = {};
    started = a.InitFlat(err) == 0;
    if (!started) g.why = err[0] ? err : "Steam didn't start";
  } else {
    started = a.Init();
    if (!started) g.why = "Steam isn't running, or isn't signed in";
  }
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
  if (!g.user || !g.friends || !g.messages || !g.utils) {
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

uint64_t MySteamId() { return g.up ? g.api.User_GetSteamID(g.user) : 0; }

std::string MyName() {
  if (!g.up) return {};
  const char* n = g.api.Friends_GetPersonaName(g.friends);
  return n ? n : "";
}

void SetHosting(bool hosting) {
  if (!g.up || g.hosting == hosting) return;
  g.hosting = hosting;
  // "" removes the key.
  g.api.Friends_SetRichPresence(g.friends, kHostingKey, hosting ? "1" : "");
  // Steam's "Invite to Game" / "Join Game" (see steam_api.h).
  const std::string connect = hosting ? fmt::format("{} {}", kJoinWord, MySteamId()) : std::string();
  g.api.Friends_SetRichPresence(g.friends, kConnectKey, connect.c_str());
  REXLOG_INFO("Steam: {}", hosting ? "hosting (friends can join by your Steam name)" : "no longer hosting");
}

bool Hosting() { return g.hosting; }

uint64_t TakeJoinRequest(std::string* host_name) {
  const uint64_t id = g.join_request;
  g.join_request = 0;
  if (id && host_name && g.up) {
    const char* n = g.api.Friends_GetFriendPersonaName(g.friends, id);
    *host_name = n ? n : "";
  }
  return id;
}

std::vector<Friend> HostingFriends() {
  std::vector<Friend> out;
  if (!g.up) return out;
  const int n = g.api.Friends_GetFriendCount(g.friends, kFriendFlagImmediate);
  for (int i = 0; i < n; ++i) {
    const SteamId id = g.api.Friends_GetFriendByIndex(g.friends, i, kFriendFlagImmediate);
    const char* rp = g.api.Friends_GetFriendRichPresence(g.friends, id, kHostingKey);
    if (!rp || std::strcmp(rp, "1") != 0) continue;
    const char* name = g.api.Friends_GetFriendPersonaName(g.friends, id);
    out.push_back({id, name ? name : ""});
  }
  return out;
}

FindResult FindHost(std::string_view text, uint64_t& id, std::string* matched_name) {
  id = 0;
  // A Steam ID typed whole: 17 digits starting 7656 (individual accounts).
  if (text.size() == 17 && text.substr(0, 4) == "7656" &&
      std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; })) {
    id = std::strtoull(std::string(text).c_str(), nullptr, 10);
    if (matched_name) *matched_name = std::string(text);
    return FindResult::kFound;
  }
  const auto hosts = HostingFriends();
  if (hosts.empty()) return FindResult::kNoFriendHosting;
  const std::string want = Plain(text);
  if (want.empty() || want == "steam") {
    if (hosts.size() != 1) return FindResult::kSeveral;
    id = hosts[0].id;
    if (matched_name) *matched_name = hosts[0].name;
    return FindResult::kFound;
  }
  // An exact name beats a name that only starts the same.
  const Friend* exact = nullptr;
  std::vector<const Friend*> starts;
  for (const Friend& f : hosts) {
    const std::string plain = Plain(f.name);
    if (plain == want) exact = &f;
    else if (plain.rfind(want, 0) == 0) starts.push_back(&f);
  }
  const Friend* pick = exact ? exact : (starts.size() == 1 ? starts[0] : nullptr);
  if (!pick) return starts.empty() ? FindResult::kNoMatch : FindResult::kSeveral;
  id = pick->id;
  if (matched_name) *matched_name = pick->name;
  return FindResult::kFound;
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
  const auto hosts = HostingFriends();
  out += fmt::format("Steam friends hosting: {}\n", hosts.size());
  for (const Friend& f : hosts) out += fmt::format("  {} ({})\n", f.name, f.id);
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
