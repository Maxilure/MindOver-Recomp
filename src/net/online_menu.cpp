// =============================================================================
// net/online_menu.cpp -- the main menu's "Play Online" (see online_menu.h)
// =============================================================================

#include "online_menu.h"

#include <atomic>
#include <chrono>
#include <iterator>
#include <string>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "../achievements/achievements.h"
#include "../guest_memory.h"
#include "../language/texts.h"
#include "../options/options_page.h"
#include "../options/options_settings.h"
#include "../players/more_players.h"
#include "../players/players_setup.h"
#include "../saves/quick_load.h"
#include "../saves/rename_screen.h"
#include "../saves/save_files.h"
#include "join_address.h"
#include "lobby.h"
#include "../data/fight_tree.h"
#include "state_sync.h"

extern "C" REX_FUNC(__imp__sub_8211AF40);  // the front end's decision dispatcher (the game's table)
extern "C" REX_FUNC(__imp__sub_82266150);  // front end: player slot r4 = controller r5
extern "C" REX_FUNC(sub_8227CEA8);         // controller r4 starts playing (players/who_plays.h)

REXCVAR_DEFINE_STRING(online_last_address, "", "CrashMoM",
                      "Online: the host address last typed in Play Online -> Join Game (shown "
                      "there next time)");

namespace net::online_menu {
namespace {

using Clock = std::chrono::steady_clock;

// The main menu's own exits (Frontend.bfig; options_menu.cpp): the host's
// New Game / Load Game take them.
constexpr int32_t kExitNewGame = 86;   // MainMenuScreen's ExitNewGame -> 93 the name screen
constexpr int32_t kExitLoadGame = 87;  // ... ExitLoadGame -> 113 (the scan, then the list)
constexpr int32_t kExitOptions = 77;   // the PS2 menu's ExitOptions -> OptionsScreen 96 (the lobby's screen)
constexpr int32_t kStay = -1;
constexpr int32_t kNoChange = -2;      // MainMenuDecision: the menu decides as usual
// The New Game route (Frontend.bfig): name screen 93 -> its ExitDone 94 ->
// DifficultyScreen 107 -> Mild / Tricky / Bonkers 109-111 (they start the new
// game) -> ... -> its first save -> the level. The name screen's ExitBack 95
// goes to the main menu (68): the way back from a NEW GAME PICK.
constexpr int32_t kNameEntryState = 93, kNameDone = 94, kNameBackToMenu = 95;
constexpr int32_t kDifficultyFirst = 109, kDifficultyLast = 111;

// The name screen's text: one global UTF-16 (big-endian) buffer of 32
// characters (saves/save_library.cpp kNameEntryBuffer).
constexpr uint32_t kNameEntryBuffer = 0x825A06F8;
constexpr size_t kNameEntryChars = 32;

// WHERE THE HOST IS (game thread):
//   choosing  Host Game picked: the Online set offers New Game / Load Game;
//             no session yet.
//   picking   one of those routes is open (the name + difficulty screens /
//             the save list): its end is caught (OnDifficulty /
//             OnHostPickedSave) and the menu comes back here, the game PICKED.
//   the game picked -> the session opens (StartHost) and the lobby with it.
//   starting  Start in the lobby: Load = the save loads (quick_load), New = the
//             New Game route REPLAYED with the picked name and difficulty
//             (MainMenuDecision -> 86, NameDecision -> 94, OnDifficulty ->
//             the picked exit); session_start sends the save as before.
enum class Pick { kNone, kLoad, kNew };
struct HostGame {
  Pick kind = Pick::kNone;
  int number = 0;             // kLoad: the save file
  std::u16string name;        // kNew: the typed name
  int32_t difficulty = 0;     // kNew: 109-111
  std::u16string description; // for the lobby's cards (lobby.h SetGame)
};
bool g_choosing = false;
Pick g_picking = Pick::kNone;
HostGame g_game;
enum class Start { kIdle, kNewFromMenu, kNewName, kNewDifficulty };
Start g_start = Start::kIdle;

// The name screen's own route (rename_screen.h AddressExit) asks either for
// a host's address (Join Game) or for this player's name (Change Name).
enum class Keyboard { kAddress, kName };
Keyboard g_keyboard = Keyboard::kAddress;
// NAMES (design rule, 2026-12-05): chosen only BEFORE hosting / joining,
// never in a lobby or a game (a name changing mid-session can cause issues).
// Play Online's "Change Name" item, and the first Host / Join asks once
// (setting online_name still empty).
bool NameNeeded() { return REXCVAR_GET(online_name).empty(); }

// What the menu shows, from the session's state.
enum class Mode { kNone, kChoosing, kHosting, kJoining, kJoined };
Mode CurrentMode() {
  if (!Active()) return g_choosing ? Mode::kChoosing : Mode::kNone;
  if (IsHost()) return Mode::kHosting;
  return LocalSlot() < 0 ? Mode::kJoining : Mode::kJoined;
}

// The menu owns the card even when no socket opened. The transport
// publishes its result through LocalSlot, GetHostLink and TakeLastRefusal.
std::u16string g_join_target, g_join_error;
Clock::time_point g_join_started{};
bool g_joined = false;  // remains true through a disconnect until Back

// A session's end or a failure the player must hear about (kicked, refused,
// the host gone, a port taken): the game's message bar card (the same card as
// "Player 2 joined the game"). (A status line under the main menu's list came
// first: the playtest found it odd and not needed, 2026-12-05.)
void SayForAWhile(std::u16string text) {
  // TR: The heading of the message bar card for online session news.
  achievements::ShowNotice(tr(u"Online"), std::move(text));
}

std::u16string Utf16(const std::string& s) {
  std::u16string out;
  for (size_t i = 0; i < s.size();) {  // (UTF-8: names may hold accents)
    const uint8_t c = uint8_t(s[i]);
    if (c < 0x80) {
      out.push_back(c), i += 1;
    } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
      out.push_back(char16_t(((c & 0x1F) << 6) | (uint8_t(s[i + 1]) & 0x3F))), i += 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
      out.push_back(char16_t(((c & 0x0F) << 12) | ((uint8_t(s[i + 1]) & 0x3F) << 6) | (uint8_t(s[i + 2]) & 0x3F))),
          i += 3;
    } else {
      out.push_back(u'?'), i += 1;
    }
  }
  return out;
}
std::string Utf8(const std::u16string& s) {
  std::string out;
  for (char16_t c : s) {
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

// The name screen's text buffer, as UTF-16.
std::u16string ReadBuffer(const uint8_t* base) {
  const uint8_t* p = GuestPtr(base, kNameEntryBuffer);
  std::u16string text;
  for (size_t i = 0; i < kNameEntryChars; ++i) {
    const char16_t c = char16_t(p[2 * i] << 8 | p[2 * i + 1]);
    if (!c) break;
    text.push_back(c);
  }
  return text;
}
void WriteBuffer(uint8_t* base, const std::u16string& text) {
  uint8_t* p = GuestPtr(base, kNameEntryBuffer);
  for (size_t i = 0; i < kNameEntryChars; ++i) {
    const char16_t c = i < text.size() ? text[i] : 0;
    p[2 * i] = uint8_t(c >> 8);
    p[2 * i + 1] = uint8_t(c);
  }
}
// What the name screen held before we borrowed it (New Game's name).
std::u16string g_buffer_before;

// THE KEYBOARD'S "." AND ":" (2026-12-05): the name screen's keys come from a
// table of pages of 4 x 11 UTF-16 cells (sub_820D6450: page = character set
// + caps, cell = (page x 4 + row) x 11 + column; 0 = no key there). Its pages
// have letters, digits and accents but no "." -- a controller couldn't type an
// address. While the ADDRESS screen is open, two empty cells of the first two
// pages (lower / upper case) get keys: "." after "z" (row 3, column 9) and
// ":" left of "1" (row 0, column 0; for host:port). The screen draws its key
// labels from the same table when it opens, and the cursor stops on any cell
// that isn't 0. Put back when the screen closes: New Game's keyboard stays
// the original. (Row 3 column 10, also empty, sits under the screen's corner
// hinge: not used.)
constexpr uint32_t kKeyTable = 0x82505558;
struct ExtraKey {
  int row, column;
  char16_t c;
};
constexpr ExtraKey kExtraKeys[] = {{3, 9, u'.'}, {0, 0, u':'}};
constexpr int kExtraKeyPages = 2;  // lower case, upper case
uint16_t g_keys_before[kExtraKeyPages][std::size(kExtraKeys)] = {};
bool g_keys_added = false;

uint32_t KeyCell(int page, int row, int column) {
  return kKeyTable + 2u * uint32_t((page * 4 + row) * 11 + column);
}
void AddKeys(uint8_t* base) {
  if (g_keys_added) return;
  for (int page = 0; page < kExtraKeyPages; ++page) {
    for (size_t k = 0; k < std::size(kExtraKeys); ++k) {
      uint8_t* p = GuestPtr(base, KeyCell(page, kExtraKeys[k].row, kExtraKeys[k].column));
      g_keys_before[page][k] = uint16_t(p[0] << 8 | p[1]);
      if (g_keys_before[page][k] != 0) continue;  // not empty: another release's table, left alone
      p[0] = uint8_t(kExtraKeys[k].c >> 8);
      p[1] = uint8_t(kExtraKeys[k].c);
    }
  }
  g_keys_added = true;
}
void RemoveKeys(uint8_t* base) {
  if (!g_keys_added) return;
  for (int page = 0; page < kExtraKeyPages; ++page) {
    for (size_t k = 0; k < std::size(kExtraKeys); ++k) {
      uint8_t* p = GuestPtr(base, KeyCell(page, kExtraKeys[k].row, kExtraKeys[k].column));
      p[0] = uint8_t(g_keys_before[page][k] >> 8);
      p[1] = uint8_t(g_keys_before[page][k]);
    }
  }
  g_keys_added = false;
}

// Back from the address screen: the cursor on Join Game again (the menu comes
// back on its set's first item, Host Game: one more A hosted, 2026-12-05 test).
std::atomic<bool> g_select_join{false};

// The picked save's description for the lobby: its name, how far, difficulty
// (the save block: +20 name UTF-16 BE x 32, +92 percent, +96 difficulty
// 0-2; saves/save_files.h).
std::u16string DifficultyName(int d) {
  // TR: The game's difficulty levels (as its own New Game screen names them).
  return d == 0 ? tr(u"Mild") : d == 2 ? tr(u"Bonkers") : tr(u"Tricky");
}
std::u16string DescribeSave(int number) {
  uint8_t block[100] = {};
  if (!save_files::ReadBlockStart(number, block, sizeof(block))) return u"";
  std::u16string name;
  for (size_t i = 0; i < 32; ++i) {
    const char16_t c = char16_t(block[20 + 2 * i] << 8 | block[20 + 2 * i + 1]);
    if (!c) break;
    name.push_back(c);
  }
  const uint32_t percent = uint32_t(block[92]) << 24 | block[93] << 16 | block[94] << 8 | block[95];
  const uint32_t difficulty = uint32_t(block[96]) << 24 | block[97] << 16 | block[98] << 8 | block[99];
  return name + u", " + Utf16(std::to_string(percent)) + u"%, " + DifficultyName(int(difficulty));
}

// A session's end seen from the MENUS (in a level the game's own boxes say
// it: players/lost_controller.cpp, net/leave_session.h): a guest the host
// turned away / lost / removed closes its half and the card says why.
void WatchSession() {
  if (more_players::InPlay()) return;
  if (const std::u16string refusal = TakeLastRefusal(); !refusal.empty()) {
    // Refusal closes the socket before this frame. Keep the reason visible.
    g_join_error = refusal;
    return;
  }
  const Mode mode = CurrentMode();
  if (mode != Mode::kJoining && mode != Mode::kJoined) return;
  const HostLink link = GetHostLink();
  // The transport's silence timer can restart on traffic even when no
  // Welcome arrives. Bound the entire menu attempt independently.
  const bool expired = mode == Mode::kJoining && g_join_started != Clock::time_point{} &&
                       Clock::now() - g_join_started >= std::chrono::seconds(16);
  if (link == HostLink::kEnded) {
    g_join_error = tr(u"The host ended the session.");
  } else if (link == HostLink::kGone || expired) {
    g_join_error = tr(u"The host isn't responding.");
  } else {
    if (mode == Mode::kJoined) {
      g_join_started = {};
      g_joined = true;
    }
    return;
  }
  REXLOG_INFO("Online menu: the session is over ({}): leaving it",
              link == HostLink::kEnded ? "ended" : "host gone");
  Leave();
}

// The host's session closed (Stop Hosting, Leave in the lobby): back to the
// start, nothing picked.
void ForgetHostGame() {
  g_game = HostGame{};
  g_choosing = false;
  g_picking = Pick::kNone;
  g_start = Start::kIdle;
}

}  // namespace

std::u16string ItemWords(int index) {
  const Mode mode = CurrentMode();
  switch (index) {
    // TR: Main menu item: opens the online play choices (host / join).
    case options_page::kMainMenuOnlineItem: return tr(u"Play Online");
    case options_page::kMainMenuHostItem:
      // TR: Main menu, Play Online, after Host Game: host a new game (the game's own New Game).
      if (mode == Mode::kChoosing) return tr(u"New Game");
      // TR: Main menu, Play Online, while joined or joining: leave the host's session.
      if (mode == Mode::kJoining || mode == Mode::kJoined) return tr(u"Leave Session");
      // TR: Main menu, Play Online: start hosting a game others can join.
      return tr(u"Host Game");
    case options_page::kMainMenuJoinItem:
      // TR: Main menu, Play Online, after Host Game: host one of this player's saves (the game's own Load Game).
      if (mode == Mode::kChoosing) return tr(u"Load Game");
      // TR: Main menu, Play Online: type a host's address and join their game.
      return tr(u"Join Game");
    case options_page::kMainMenuOnlineThirdItem:
      // TR: Main menu, Play Online: the name the other players see (only before hosting / joining).
      return tr(u"Change Name");
    default: return u"";
  }
}

bool ItemShown(int index) {
  const Mode mode = CurrentMode();
  if (index == options_page::kMainMenuJoinItem) return mode == Mode::kNone || mode == Mode::kChoosing;
  if (index == options_page::kMainMenuOnlineThirdItem) return mode == Mode::kNone;  // Change Name
  return true;
}

bool StayInOnlineSet() { return LobbyOpen() || g_choosing; }

bool OnBack() {
  if (g_choosing && !Active()) {
    g_choosing = false;
    REXLOG_INFO("Online menu: Host Game -> back");
    return true;
  }
  return false;
}

bool OnPick(PPCContext& ctx, uint8_t* base, int index) {
  (void)ctx;
  (void)base;
  const Mode mode = CurrentMode();
  // No name yet: the name screen first (MainMenuExit), then the pick again.
  if (mode == Mode::kNone && NameNeeded() && rename_screen::AddressAvailable() &&
      (index == options_page::kMainMenuHostItem || index == options_page::kMainMenuJoinItem)) {
    return true;
  }
  if (index == options_page::kMainMenuOnlineThirdItem) return mode == Mode::kNone && rename_screen::AddressAvailable();
  if (index == options_page::kMainMenuHostItem) {
    if (mode == Mode::kNone) {
      g_choosing = true;  // New Game / Load Game next
      REXLOG_INFO("Online menu: Host Game -> pick the game");
      return false;
    }
    if (mode == Mode::kChoosing) return true;  // New Game: the game's own route (MainMenuExit)
    REXLOG_INFO("Online menu: Leave Session");
    Leave();
    return false;
  }
  if (index == options_page::kMainMenuJoinItem) {
    if (mode == Mode::kChoosing) return true;  // Load Game: the game's own list
    return mode == Mode::kNone && rename_screen::AddressAvailable();  // the address screen
  }
  return false;
}

int32_t MainMenuExit(PPCContext& ctx, uint8_t* base, int index) {
  (void)ctx;
  const Mode mode = CurrentMode();
  // The player's NAME: Change Name, or the first Host / Join with none yet.
  if (mode == Mode::kNone && rename_screen::AddressAvailable() &&
      (index == options_page::kMainMenuOnlineThirdItem ||
       (NameNeeded() && (index == options_page::kMainMenuHostItem || index == options_page::kMainMenuJoinItem)))) {
    g_keyboard = Keyboard::kName;
    g_buffer_before = ReadBuffer(base);
    WriteBuffer(base, Utf16(lobby::OwnName()));
    REXLOG_INFO("Online menu: the name screen for this player's name");
    return rename_screen::AddressExit();
  }
  if (mode == Mode::kChoosing && index == options_page::kMainMenuHostItem) {
    g_picking = Pick::kNew;
    REXLOG_INFO("Online menu: picking a New Game to host (name, difficulty)");
    return kExitNewGame;
  }
  if (mode == Mode::kChoosing && index == options_page::kMainMenuJoinItem) {
    g_picking = Pick::kLoad;
    REXLOG_INFO("Online menu: picking a save to host (the Load Game list)");
    return kExitLoadGame;
  }
  if (index == options_page::kMainMenuJoinItem && mode == Mode::kNone && rename_screen::AddressAvailable()) {
    // The name screen shows the buffer: the last address instead of New
    // Game's name (put back when the screen closes).
    g_keyboard = Keyboard::kAddress;
    g_buffer_before = ReadBuffer(base);
    WriteBuffer(base, Utf16(REXCVAR_GET(online_last_address)));
    AddKeys(base);
    REXLOG_INFO("Online menu: Join Game -> the address screen");
    return rename_screen::AddressExit();
  }
  return kStay;
}

int32_t MainMenuDecision(PPCContext& ctx, uint8_t* base) {
  (void)ctx;
  // Back from a pick route without a pick (the list's / name screen's Back).
  if (g_picking != Pick::kNone && g_game.kind == Pick::kNone) {
    g_picking = Pick::kNone;
    REXLOG_INFO("Online menu: back without a game picked");
  }
  // The game picked: the session opens, the lobby with it.
  if (g_game.kind != Pick::kNone && !Active() && g_start == Start::kIdle) {
    const uint16_t port = uint16_t(REXCVAR_GET(online_port));
    if (StartHost(port)) {
      lobby::SetGame(g_game.description);
      REXLOG_INFO("Online menu: hosting on UDP {}: {}", port, Utf8(g_game.description));
    } else {
      // TR: Main menu, Play Online: hosting failed (the port is taken, ...). {0} = port number.
      SayForAWhile(trf(tr(u"Couldn't host on port {0}."), {Utf16(std::to_string(port))}));
      REXLOG_WARN("Online menu: hosting on UDP {} failed", port);
      ForgetHostGame();
      return kNoChange;
    }
  }
  if (g_start == Start::kNewFromMenu) {  // Start with a New Game: its route, replayed
    g_start = Start::kNewName;
    REXLOG_INFO("Online menu: starting: New Game '{}'", Utf8(g_game.name));
    return kExitNewGame;
  }
  // In a session at the main menu = the lobby (the Players screen's cards in
  // their online mode: options_menu.cpp), unless the game is starting.
  if (LobbyOpen() && !quick_load::Pending() && g_start == Start::kIdle) {
    players_setup::OpenNext();
    return kExitOptions;
  }
  return kNoChange;
}

int32_t NameDecision(PPCContext& ctx, uint8_t* base, int32_t game_exit) {
  (void)ctx;
  if (g_start != Start::kNewName) return game_exit;
  WriteBuffer(base, g_game.name);
  g_start = Start::kNewDifficulty;
  return kNameDone;
}

int32_t OnDifficulty(uint8_t* base, int32_t game_exit) {
  if (g_start == Start::kNewDifficulty) {  // the replay: the picked difficulty
    g_start = Start::kIdle;
    REXLOG_INFO("Online menu: starting: difficulty exit {}", g_game.difficulty);
    return g_game.difficulty;
  }
  if (g_picking == Pick::kNew && game_exit >= kDifficultyFirst && game_exit <= kDifficultyLast) {
    // A New Game PICKED (not started): its name and difficulty kept, back to
    // the main menu (the session opens there). The difficulty's own exit
    // (which resets the game in progress) never runs now.
    g_game.kind = Pick::kNew;
    g_game.name = ReadBuffer(base);
    g_game.difficulty = game_exit;
    // TR: The online lobby: the game the host will start. {0} = its name, {1} = difficulty.
    g_game.description =
        trf(tr(u"New Game: {0}, {1}"), {g_game.name, DifficultyName(game_exit - kDifficultyFirst)});
    g_picking = Pick::kNone;
    g_choosing = false;
    REXLOG_INFO("Online menu: New Game '{}' picked to host", Utf8(g_game.name));
    return kNameBackToMenu;
  }
  return game_exit;
}

bool HostPickingSave() { return g_picking == Pick::kLoad; }

void OnHostPickedSave(int number) {
  g_game.kind = Pick::kLoad;
  g_game.number = number;
  g_game.description = DescribeSave(number);
  g_picking = Pick::kNone;
  g_choosing = false;
  REXLOG_INFO("Online menu: save {} picked to host ({})", number, Utf8(g_game.description));
}

bool LobbyStart() {
  if (!Active() || !IsHost() || g_game.kind == Pick::kNone || !lobby::AllReady()) return false;
  if (g_game.kind == Pick::kLoad) {
    REXLOG_INFO("Online menu: starting: save {}", g_game.number);
    quick_load::LoadFromMainMenu(g_game.number);  // its LoadGame sends the save (session_start.h)
  } else {
    g_start = Start::kNewFromMenu;
  }
  return true;
}

void LobbyLeave() {
  REXLOG_INFO("Online menu: leaving the lobby ({})", IsHost() ? "the session closes" : "a guest leaves");
  if (!IsHost()) g_select_join = true;
  if (Active()) Leave();
  g_join_started = {};
  g_joined = false;
  g_join_target.clear();
  g_join_error.clear();
  ForgetHostGame();
}

bool LobbyOpen() { return Active() || !g_join_error.empty(); }
bool Connecting() { return CurrentMode() == Mode::kJoining; }
// A normal end after Welcome is different from an unsuccessful attempt.
std::u16string ConnectionTitle() {
  if (g_join_error.empty()) return tr(u"Connecting...");
  if (g_joined) return tr(u"Session ended");
  return tr(u"Connection failed");
}
const std::u16string& JoinError() { return g_join_error; }
const std::u16string& JoinTarget() { return g_join_target; }

bool LobbyClosing() { return !LobbyOpen() || quick_load::Pending() || g_start != Start::kIdle; }

void FrontEndFrame(bool shown) {
  (void)shown;
  WatchSession();
  if (!Active() && g_start != Start::kIdle && !more_players::InPlay()) g_start = Start::kIdle;
}

std::u16string NameForCard(const std::string& name) { return Utf16(name); }

void OnAddressEntered(uint8_t* base, bool done) {
  const std::u16string typed = ReadBuffer(base);
  WriteBuffer(base, g_buffer_before);
  RemoveKeys(base);
  if (g_keyboard == Keyboard::kName) {
    g_keyboard = Keyboard::kAddress;
    if (done && !typed.empty()) {
      options_settings::SetFlagToSave("online_name", Utf8(typed));
      options_settings::SaveChanged();
      REXLOG_INFO("Online menu: name changed");
    }
    return;
  }
  g_select_join = true;
  if (!done) return;
  // Never silently remove characters or fall back to another port. A
  // malformed address must not send a Hello (findings/31 s.14).
  g_join_error.clear();
  g_joined = false;
  g_join_target = typed;
  JoinAddress address;
  switch (ParseJoinAddress(Utf8(typed), REXCVAR_GET(online_port), address)) {
    case AddressError::kHost:
      // TR: Join Game, invalid host. An example of a complete IPv4 address.
      g_join_error = tr(u"Enter a host name or a full IP address like 192.168.1.2.");
      return;
    case AddressError::kPort:
      g_join_error = tr(u"Enter a port from 1 to 65535.");
      return;
    case AddressError::kNone:
      break;
  }
  options_settings::SetFlagToSave("online_last_address", Utf8(typed));
  options_settings::SaveChanged();
  g_join_target = Utf16(fmt::format("{}:{}", address.host, address.port));
  if (StartJoin(address.host, address.port)) {
    g_join_started = Clock::now();
    REXLOG_INFO("Online menu: joining {}:{}", address.host, address.port);
  } else {
    g_join_error = tr(u"Couldn't reach the host. Check the address.");
  }
}

bool TakeSelectJoin() { return g_select_join.exchange(false); }

// The title screen's START for the controller that was playing (game +352,
// the main player's controller; controller 1 when none): player 1's controller
// (sub_82266150(front end, player 0, controller)) and its sign-in
// (sub_8227CEA8(game, controller): the PC's "who plays", players/who_plays.h).
static void PressStartForTitle(PPCContext& ctx, uint8_t* base) {
  constexpr uint32_t kGameGlobal = 0x8259B190, kFrontEnd = 52, kActiveController = 352, kPlayer1Controller = 8524;
  auto read32 = [&](uint32_t a) {
    const uint8_t* p = GuestPtr(base, a);
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  };
  const uint32_t game = read32(kGameGlobal);
  const uint32_t fe = game ? read32(game + kFrontEnd) : 0;
  if (!fe) return;
  // The title's "waiting for START" flag (front end +8594 bit 0x10) down, as
  // after its START: while up, input/title_any_button.h turns ANY new press
  // into START (2026-12-05: in the lobby after a quit, right / B / A all
  // arrived as START).
  constexpr uint32_t kTitleFlags = 8594;
  constexpr uint8_t kTitleWaitsForStart = 0x10;
  *GuestPtr(base, fe + kTitleFlags) &= uint8_t(~kTitleWaitsForStart);
  if (int32_t(read32(fe + kPlayer1Controller)) >= 0) return;
  int32_t controller = int32_t(read32(game + kActiveController));
  if (controller < 0 || controller > 3) controller = 0;
  const PPCContext saved = ctx;
  ctx.r3.u64 = fe;
  ctx.r4.u64 = 0;
  ctx.r5.u64 = uint32_t(controller);
  __imp__sub_82266150(ctx, base);
  ctx = saved;
  ctx.r3.u64 = game;
  ctx.r4.u64 = uint32_t(controller);
  sub_8227CEA8(ctx, base);
  ctx = saved;
  REXLOG_INFO("Online menu: the title's START done here (controller {} plays as player 1)", controller);
}

void Install() {
  // THE TITLE SCREEN IN A SESSION (state 55, "Press Any Button"): skipped
  // (its accept exit 63 -> the main menu, which opens the lobby): a level quit
  // in a session goes back to the lobby (design, 2026-12-05), and the game's own
  // quit route goes through the title.
  constexpr int32_t kTitleState = 55, kTitleAccept = 63;
  fight_tree::SetFrontEndDecision(kTitleState, [](PPCContext& ctx, uint8_t* base) -> int32_t {
    __imp__sub_8211AF40(ctx, base);
    if (Active() && int32_t(ctx.r3.u32) < 0) {
      // The title's START, done here (as quick_load.cpp does): a level quit
      // cleared "player 1 plays on controller N" (front end +8524 = -1) and
      // the title's press is what sets it again; skipped, the menus heard
      // nobody (2026-12-05: the lobby after a quit ignored every button).
      PressStartForTitle(ctx, base);
      // Straight into the lobby (the Options screen's exit, as the main menu
      // takes it): through the main menu, its opening (the metal doors' sound)
      // started and was cut off half a second later (playtest 2026-12-05).
      if (!quick_load::Pending() && g_start == Start::kIdle) {
        players_setup::OpenNext();
        REXLOG_INFO("Online menu: the title screen skipped (in a session): straight into the lobby");
        return kExitOptions;
      }
      REXLOG_INFO("Online menu: the title screen skipped (in a session): to the main menu");
      return kTitleAccept;
    }
    return int32_t(ctx.r3.u32);
  });
  // The name screen (New Game's, state 93): its own decision, except while a
  // started New Game is REPLAYED (NameDecision: the picked name, Done).
  fight_tree::SetFrontEndDecision(kNameEntryState, [](PPCContext& ctx, uint8_t* base) -> int32_t {
    __imp__sub_8211AF40(ctx, base);
    return NameDecision(ctx, base, int32_t(ctx.r3.u32));
  });
}

}  // namespace net::online_menu
