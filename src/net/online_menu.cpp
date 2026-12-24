// =============================================================================
// net/online_menu.cpp -- the main menu's "Play Online" (see online_menu.h)
// =============================================================================

#include "online_menu.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <iterator>
#include <string>
#include <utility>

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
#include "leave_session.h"
#include "steam_api.h"
#include "transport.h"  // kSteamAddressPrefix
#include "lobby.h"
#include "../data/fight_tree.h"
#include "state_sync.h"
#include "../input_record.h"  // LastRead: B leaves the message screen
#include "../input/keyboard_mouse.h"  // a click on the message screen's word
#include "../input/mouse_menus.h"
#include "../ui/scrooby.h"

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
// never in a lobby or a game (a name changing mid-session can cause issues):
// Play Online's "Name: ..." item. It shows the name, so nobody goes online
// under one they haven't seen. (Until 2026-12-24 the first Host / Join asked
// for it once: the same typing screen as Join Game's address, so "Join Game"
// looked like it changed the name.) On Steam the Steam name is used.

// NETWORK (Play Online's last item; setting online_network): what online play
// REALLY uses now. Steam = it's picked AND usable; everything else is Direct
// IP. (2026-12-24: the item used to show the setting alone. With Steam's file
// gone it said "Steam" next to Direct IP's name item, and Join Game asked for
// Steam names.) The setting stays as picked: Steam is back by itself once it
// can be used (Opened tries again).
bool OnSteam() { return steam::Available(); }

// Why Steam can't be used, in the player's words (the log has Steam's own).
std::u16string SteamProblem() {
  switch (steam::WhatsWrong()) {
    case steam::Problem::kNoLibrary:
#ifdef _WIN32
      // TR: Play Online, Steam can't be used: Steam's file is missing next to the game (keep the file name).
      return tr(u"steam_api64.dll is missing next to the game.");
#else
      // TR: Play Online, Steam can't be used: Steam's file is missing next to the game (keep the file name).
      return tr(u"libsteam_api.so is missing next to the game.");
#endif
    case steam::Problem::kOldLibrary:
      // TR: Play Online, Steam can't be used: the Steam file next to the game is an old version.
      return tr(u"The Steam file next to the game is too old.");
    case steam::Problem::kNotRunning:
      // TR: Play Online, Steam can't be used: the Steam app isn't open or no account is signed in.
      return tr(u"Steam isn't running, or isn't signed in.");
    default:
      // TR: Play Online, Steam can't be used, for another reason.
      return tr(u"Steam didn't start.");
  }
}

// What the menu shows, from the session's state.
enum class Mode { kNone, kChoosing, kHosting, kJoining, kJoined };
Mode CurrentMode() {
  if (!Active()) return g_choosing ? Mode::kChoosing : Mode::kNone;
  if (IsHost()) return Mode::kHosting;
  return LocalSlot() < 0 ? Mode::kJoining : Mode::kJoined;
}

// THE MESSAGE SCREEN: the game's own full-screen message, the one it uses for
// "do not turn off your Xbox 360" and for Load Game's "no game data" (state 263
// NoGameDataScreen: page FE_TRG_Message_Frontend, its "Message" text, the
// purple frame dimmed behind, one button "Continue"; its A = exit 265 -> the
// main menu, 68). EVERYTHING Play Online has to say goes there (2026-12-24;
// a glass card of our own said part of it before): connecting to a host, why
// that failed, a session that ended, Steam that can't be used, a port taken.
// Its way in is exit 262 (ExitLoadMode -> 263): an exit node can be taken from
// any state, as saves/rename_screen.cpp's address route is. Our words go over
// the message; A (the state's own decision) or B closes it. While CONNECTING
// its button says Cancel, and the host's Welcome opens the lobby from there.
// (The message bar's cards only show in a level.)
constexpr int32_t kIntoMessageScreen = 262;  // ExitLoadMode -> 263
constexpr int32_t kMessageScreen = 263;      // NoGameDataScreen
constexpr int32_t kMessageScreenBack = 265;  // its ExitAccept -> 68
// Connecting is often quicker than reading: the message stays at least this
// long, so it can't blink by.
constexpr auto kConnectingAtLeast = std::chrono::milliseconds(700);
struct Message {
  std::u16string text;        // empty = nothing to say
  bool connecting = false;    // waiting for the host
  int item = -1;              // the main menu item the cursor goes back to (-1 = as it is)
  bool open = false;          // the screen is up with it
  std::u16string written;     // what its page shows now
  int frames = 0;             // frames it was up (its track writes the game's own words first)
  bool cancel = false;        // its button says Cancel (put back at the end)
  bool b_down = true;         // B held at entry must be let go first
  Clock::time_point since{};  // when it opened
  Clock::time_point joined{}; // the host let us in: the words fade out, then the lobby
};
Message g_message;
// Back from the message (and the other screens Play Online opens): the item
// the cursor goes to (TakeSelectItem; -1 = none).
std::atomic<int> g_select_item{-1};
bool g_first_list = false;  // a session is over: the main menu's first list (WatchForTheEnd)
Clock::time_point g_join_started{};  // the attempt running (16 s at most: WatchSession)
bool g_entering_room = false;        // ... is still at Steam's door (steam_api.h EnterRoom)

std::string Utf8(const std::u16string& s);  // (below)
void ShowMessage(std::u16string text, int item_after, bool connecting = false) {
  g_message.text = std::move(text);
  g_message.item = item_after;
  g_message.connecting = connecting;
  REXLOG_INFO("Online menu: message screen: {}", Utf8(g_message.text));
}
void ShowConnecting(const std::u16string& host) {
  g_join_started = Clock::now();
  // TR: Joining an online session, full-screen message with a Cancel button. {0} = the host's name or address.
  ShowMessage(host.empty() ? std::u16string(tr(u"Connecting...")) : trf(tr(u"Connecting to {0}..."), {host}),
              options_page::kMainMenuJoinItem, /*connecting=*/true);
}

bool AnyB() {
  constexpr uint16_t kButtonB = 0x2000;  // XINPUT_GAMEPAD_B
  for (uint32_t p = 0; p < 4; ++p) {
    uint8_t pad[12] = {};
    if (input_record::LastRead(p, pad) && (uint16_t(pad[0] << 8 | pad[1]) & kButtonB)) return true;
  }
  return false;
}

constexpr const char* kMessagePage = "FE_TRG_Message_Frontend";

// The message page's button: the text of MessageMenu's one item (a menu item
// holds its text at +140, main_menu_extras.cpp).
uint32_t MessageButton(PPCContext& ctx, uint8_t* base, uint32_t page) {
  const uint32_t menu = scrooby::FindMenu(ctx, base, page, "MessageMenu");
  const uint32_t item = menu ? scrooby::Item(base, menu, 0) : 0;
  if (!item) return 0;
  const uint8_t* p = GuestPtr(base, item + 140);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

// Our words on the page (again whenever they change: connecting -> why not).
void WriteMessage(PPCContext& ctx, uint8_t* base) {
  if (++g_message.frames > 10 && g_message.written == g_message.text) return;
  const uint32_t page = scrooby::FindPage(ctx, base, kMessagePage);
  if (!page) return;
  scrooby::SetText(ctx, base, scrooby::FindTextElement(ctx, base, page, "Message"), g_message.text);
  if (const uint32_t button = MessageButton(ctx, base, page)) {
    if (g_message.connecting) {
      scrooby::SetText(ctx, base, button, tr(u"Cancel"));
    } else if (g_message.cancel) {
      scrooby::ResetText(ctx, base, button);  // "Continue"
    }
    g_message.cancel = g_message.connecting;
  }
  g_message.written = g_message.text;
}

// The words fade in, pulse a little while waiting for the host (something is
// going on), and fade out before the lobby slides in (2026-12-24: the screen
// came and went without any movement).
constexpr float kMessageFade = 0.25f;  // seconds
void FadeMessage(PPCContext& ctx, uint8_t* base, float alpha) {
  const uint32_t page = scrooby::FindPage(ctx, base, kMessagePage);
  if (!page) return;
  const float t = std::chrono::duration<float>(Clock::now() - g_message.since).count();
  const float pulse = g_message.connecting ? 0.8f + 0.2f * std::cos(t * 2 * 3.14159265f / 1.2f) : 1.0f;
  scrooby::SetAlpha(ctx, base, scrooby::FindTextElement(ctx, base, page, "Message"),
                    uint8_t(std::lround(255 * alpha * pulse)));
  if (const uint32_t button = MessageButton(ctx, base, page)) {
    scrooby::SetAlpha(ctx, base, button, uint8_t(std::lround(255 * alpha)));
  }
}

// The message is over: the page's button gets the game's own word back (the
// save screens share the page).
void CloseMessage(PPCContext& ctx, uint8_t* base) {
  const uint32_t page = scrooby::FindPage(ctx, base, kMessagePage);
  g_message.connecting = false;
  FadeMessage(ctx, base, 1.0f);  // (the save screens share the page)
  if (page && g_message.cancel) scrooby::ResetText(ctx, base, MessageButton(ctx, base, page));
  REXLOG_INFO("Online menu: message screen closed");
  g_message = Message{};
}

// The attempt to join ends here (Cancel, a failure).
void StopJoining() {
  g_join_started = {};
  g_entering_room = false;
  if (Active()) Leave();
  steam::LeaveRoom();
}

// A mouse click on the screen's word (Continue, our Cancel) presses A, as one
// on the corner's "Select" prompt does. The game doesn't run this screen's
// one-item menu the way it runs its lists, so the mouse (input/mouse_menus.h)
// found only that prompt (2026-12-24).
void ClickWord(PPCContext& ctx, uint8_t* base) {
  kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get();
  if (!driver || !driver->PeekMenuClick()) return;
  const uint32_t page = scrooby::FindPage(ctx, base, kMessagePage);
  const uint32_t button = page ? MessageButton(ctx, base, page) : 0;
  if (button && mouse_menus::TakeClickOver(base, button, page)) driver->Pulse(rex::input::X_INPUT_GAMEPAD_A);
}

// State 263's decision: the game's own unless the message is ours.
int32_t MessageDecision(PPCContext& ctx, uint8_t* base) {
  ClickWord(ctx, base);
  if (g_message.text.empty()) {  // the game's own message in this state
    __imp__sub_8211AF40(ctx, base);
    return int32_t(ctx.r3.u32);
  }
  if (!g_message.open) {
    g_message.open = true;
    g_message.since = Clock::now();
  }
  WriteMessage(ctx, base);
  {
    const auto since = [](Clock::time_point t) { return std::chrono::duration<float>(Clock::now() - t).count(); };
    float alpha = std::min(1.0f, since(g_message.since) / kMessageFade);
    if (g_message.joined != Clock::time_point{}) alpha = std::max(0.0f, 1.0f - since(g_message.joined) / kMessageFade);
    FadeMessage(ctx, base, alpha);
  }
  __imp__sub_8211AF40(ctx, base);  // A: its own exit (keys and clicks too)
  int32_t exit = int32_t(ctx.r3.u32);
  const bool b = AnyB();
  if (exit < 0 && b && !g_message.b_down) exit = kMessageScreenBack;
  g_message.b_down = b;
  if (exit >= 0) {
    if (g_message.connecting) {
      REXLOG_INFO("Online menu: joining cancelled");
      StopJoining();
    }
    if (!g_first_list) g_select_item = g_message.item;
    CloseMessage(ctx, base);
    return exit;
  }
  // The host let us in: straight into the lobby.
  if (g_message.connecting && CurrentMode() == Mode::kJoined &&
      Clock::now() - g_message.since >= kConnectingAtLeast) {
    if (g_message.joined == Clock::time_point{}) g_message.joined = Clock::now();
    if (std::chrono::duration<float>(Clock::now() - g_message.joined).count() < kMessageFade) return exit;
    g_join_started = {};
    CloseMessage(ctx, base);
    players_setup::OpenNext();
    return kExitOptions;
  }
  return exit;
}

// JOIN GAME ON STEAM: the list of friends' open lobbies is up (the lobby's
// screen, options_menu.cpp; no session yet).
bool g_browsing = false;
// Host Game -> Session Settings picked: the next Options screen shows them.
bool g_open_host_settings = false;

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
// turned away / lost / removed closes its half and the message screen says why.
void WatchSession() {
  if (more_players::InPlay()) return;
  if (const std::u16string refusal = TakeLastRefusal(); !refusal.empty()) {
    StopJoining();  // (the socket closed by itself before this frame)
    ShowMessage(refusal, options_page::kMainMenuJoinItem);
    return;
  }
  // Steam's door first (a Steam invite: the lobby behind it says who hosts).
  if (g_entering_room) {
    uint64_t host = 0;
    const steam::RoomState room = steam::Room(&host);
    if (room == steam::RoomState::kIn) {
      g_entering_room = false;
      REXLOG_INFO("Online menu: joining Steam ID {} (a Steam invite)", host);
      if (!StartJoin(std::string(kSteamAddressPrefix) + std::to_string(host), 0)) {
        StopJoining();
        ShowMessage(tr(u"Couldn't start Steam's networking."), options_page::kMainMenuJoinItem);
      }
      return;
    }
    if (room == steam::RoomState::kFailed) {  // nobody hosts behind that invite any more
      StopJoining();
      ShowMessage(tr(u"The host ended the session."), options_page::kMainMenuJoinItem);
      return;
    }
  }
  const Mode mode = CurrentMode();
  // The transport's silence timer can restart on traffic even when no
  // Welcome arrives. Bound the entire menu attempt independently.
  const bool expired = (mode == Mode::kJoining || g_entering_room) && g_join_started != Clock::time_point{} &&
                       Clock::now() - g_join_started >= std::chrono::seconds(16);
  if (!expired && mode != Mode::kJoining && mode != Mode::kJoined) return;
  const HostLink link = GetHostLink();
  if (link != HostLink::kEnded && link != HostLink::kGone && !expired) return;
  REXLOG_INFO("Online menu: the session is over ({}): leaving it",
              link == HostLink::kEnded ? "ended" : "host gone");
  StopJoining();
  ShowMessage(link == HostLink::kEnded ? tr(u"The host ended the session.") : tr(u"The host isn't responding."),
              options_page::kMainMenuJoinItem);
}

// Joins the host behind a Steam ID (a lobby picked in the list).
void JoinSteam(uint64_t id, const std::string& name) {
  g_choosing = false;
  g_browsing = false;
  if (StartJoin(std::string(kSteamAddressPrefix) + std::to_string(id), 0)) {
    REXLOG_INFO("Online menu: joining Steam ID {} (from the list)", id);
    ShowConnecting(Utf16(name));
  } else {
    ShowMessage(tr(u"Couldn't start Steam's networking."), options_page::kMainMenuJoinItem);
  }
}

// The host's session closed (Stop Hosting, Leave in the lobby): back to the
// start, nothing picked.
void ForgetHostGame() {
  g_game = HostGame{};
  g_choosing = false;
  g_picking = Pick::kNone;
  g_start = Start::kIdle;
}

// A host's session that CLOSED for any reason (the host quit its level, the
// session dropped, Leave) forgets the picked game too. Without this the next
// main-menu visit saw "a game picked, no session" and hosted it again: a quit
// to the title came back to a lobby by itself (2026-12-23 playtest:
// "this player quit ... the session closes", then 3 s later "hosting on UDP").
bool g_was_hosting = false;
void ForgetIfHostSessionEnded() {
  if (Active() && IsHost()) {
    g_was_hosting = true;
    return;
  }
  if (!g_was_hosting || Active()) return;
  g_was_hosting = false;
  if (g_game.kind == Pick::kNone && !g_choosing) return;
  REXLOG_INFO("Online menu: the hosted session ended: the picked game is forgotten (no new lobby)");
  ForgetHostGame();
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
      // TR: Main menu, Play Online: join another player's game (a friend's lobby, or a typed address).
      return tr(u"Join Game");
    case options_page::kMainMenuOnlineThirdItem:
      // TR: Main menu, Play Online, after Host Game: who can join, how many players, the session's rules.
      if (mode == Mode::kChoosing) return tr(u"Session Settings");
      // TR: Main menu, Play Online: the name the other players see; A changes it. {0} = the name.
      return trf(tr(u"Name: {0}"), {Utf16(lobby::OwnName())});
    case options_page::kMainMenuOnlineFourthItem:
      // TR: Main menu, Play Online: which network online play uses; A switches. Steam = through Steam (friends' lobbies, invites).
      if (OnSteam()) return tr(u"Network: Steam");
      // TR: Main menu, Play Online: which network online play uses; A switches. Direct IP = by typing the host's IP address.
      return tr(u"Network: Direct IP");
    default: return u"";
  }
}

bool ItemShown(int index) {
  const Mode mode = CurrentMode();
  if (index == options_page::kMainMenuJoinItem) return mode == Mode::kNone || mode == Mode::kChoosing;
  if (index == options_page::kMainMenuOnlineThirdItem) {
    // Session Settings while picking the game to host; else the name (not on
    // Steam: there it's the Steam name).
    return mode == Mode::kChoosing || (mode == Mode::kNone && !OnSteam());
  }
  if (index == options_page::kMainMenuOnlineFourthItem) return mode == Mode::kNone;  // Network
  return true;
}

bool PassingThrough() {
  return !g_message.text.empty() || g_picking != Pick::kNone || (LobbyOpen() && !quick_load::Pending() && g_start == Start::kIdle) ||
         (g_game.kind != Pick::kNone && !Active() && g_start == Start::kIdle) || g_start == Start::kNewFromMenu;
}

bool StayInOnlineSet() { return Active() || g_browsing || g_choosing || !g_message.text.empty(); }

bool OnBack() {
  if (g_choosing && !Active()) {
    g_choosing = false;
    g_select_item = -1;
    REXLOG_INFO("Online menu: Host Game -> back");
    return true;
  }
  return false;
}

void Opened() {
  // Steam may have been opened, or its file put back, since the last try.
  if (!Active() && steam::Wanted() && !steam::Available()) steam::Init();
}

bool OnPick(PPCContext& ctx, uint8_t* base, int index) {
  (void)ctx;
  (void)base;
  const Mode mode = CurrentMode();
  if (index == options_page::kMainMenuOnlineThirdItem) {
    if (mode == Mode::kChoosing) return true;  // Session Settings
    return mode == Mode::kNone && rename_screen::AddressAvailable();  // the name
  }
  if (index == options_page::kMainMenuOnlineFourthItem) {
    if (mode != Mode::kNone) return false;
    auto save = [](const char* value) {
      options_settings::SetFlagToSave("online_network", value);
      options_settings::SaveChanged();
    };
    if (OnSteam()) {
      save("1");
      REXLOG_INFO("Online menu: network = direct IP");
      return false;
    }
    // To Steam: started right now, so a problem shows here and not at Host /
    // Join. It can't be used = the message screen says why, and the setting
    // stays what it was (the item goes on saying Direct IP, which is true).
    const bool was_picked = steam::Wanted();
    if (!was_picked) save("0");
    if (steam::Init()) {
      REXLOG_INFO("Online menu: network = Steam");
      return false;
    }
    // TR: Play Online, Network switched to Steam but it can't be used: the message's first line; the reason follows.
    ShowMessage(tr(u"Steam can't be used.") + u"\n" + SteamProblem(), options_page::kMainMenuOnlineFourthItem);
    if (!was_picked) save("1");
    return true;
  }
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
    if (mode != Mode::kNone) return false;
    // Steam: the list of open lobbies (the lobby's screen). Direct IP: the
    // address screen.
    return OnSteam() ? options_page::PlayersCardsAvailable() : rename_screen::AddressAvailable();
  }
  return false;
}

int32_t MainMenuExit(PPCContext& ctx, uint8_t* base, int index) {
  (void)ctx;
  const Mode mode = CurrentMode();
  if (mode == Mode::kNone && index == options_page::kMainMenuOnlineThirdItem && rename_screen::AddressAvailable()) {
    g_keyboard = Keyboard::kName;
    g_buffer_before = ReadBuffer(base);
    WriteBuffer(base, Utf16(lobby::OwnName()));
    REXLOG_INFO("Online menu: the name screen for this player's name");
    return rename_screen::AddressExit();
  }
  if (!g_message.text.empty()) return kIntoMessageScreen;  // Network: Steam can't be used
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
  if (mode == Mode::kChoosing && index == options_page::kMainMenuOnlineThirdItem) {
    g_open_host_settings = true;  // (TakeOpenHostSettings: the Options screen shows them)
    REXLOG_INFO("Online menu: Host Game -> Session Settings");
    return kExitOptions;
  }
  if (index == options_page::kMainMenuJoinItem && mode == Mode::kNone && OnSteam()) {
    g_browsing = true;
    players_setup::OpenNext();
    REXLOG_INFO("Online menu: Join Game -> friends' open lobbies ({} now)", steam::OpenLobbies().size());
    return kExitOptions;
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
  ForgetIfHostSessionEnded();
  // Something to say (the message screen), or an attempt to join that nobody
  // announced (--online_join, the console).
  if (g_message.text.empty() && CurrentMode() == Mode::kJoining && !quick_load::Pending()) ShowConnecting(u"");
  if (!g_message.text.empty()) return kIntoMessageScreen;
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
      if (OnSteam()) {
        REXLOG_INFO("Online menu: hosting on Steam: {}", Utf8(g_game.description));
      } else {
        REXLOG_INFO("Online menu: hosting on UDP {}: {}", port, Utf8(g_game.description));
      }
    } else {
      // TR: Main menu, Play Online: hosting failed (the port is taken, ...). {0} = port number.
      ShowMessage(trf(tr(u"Couldn't host on port {0}."), {Utf16(std::to_string(port))}),
                  options_page::kMainMenuHostItem);
      REXLOG_WARN("Online menu: hosting on UDP {} failed", port);
      ForgetHostGame();
      return kIntoMessageScreen;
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
    // (A start that didn't happen, a load that failed: players can join again.)
    if (IsHost()) lobby::SetStarted(false);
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
  lobby::SetStarted(true);  // the door closes (lobby.h STARTED)
  return true;
}

void LobbyLeave() {
  REXLOG_INFO("Online menu: leaving the lobby ({})", IsHost() ? "the session closes" : "a guest leaves");
  if (!IsHost()) g_select_item = options_page::kMainMenuJoinItem;
  g_browsing = false;
  StopJoining();
  ForgetHostGame();
}

bool LobbyOpen() { return g_browsing || (Active() && CurrentMode() != Mode::kJoining); }
int32_t LobbyScreenExit(int32_t game_exit) {
  return game_exit >= 0 && !g_message.text.empty() ? kIntoMessageScreen : game_exit;
}
bool Browsing() { return g_browsing && !Active(); }
void JoinLobby(uint64_t host, const std::string& name) {
  if (Browsing()) JoinSteam(host, name);
}
bool TakeOpenHostSettings() {
  const bool open = g_open_host_settings;
  g_open_host_settings = false;
  if (open) g_select_item = options_page::kMainMenuOnlineThirdItem;  // (back: the cursor on it again)
  return open;
}
bool LobbyClosing() {
  // (Something to say, "Connecting to..." first of all: its screen is next.)
  return !g_message.text.empty() || !LobbyOpen() || quick_load::Pending() || g_start != Start::kIdle;
}

// A STEAM INVITE accepted, or "Join Game" clicked on a hosting friend in
// Steam's friends list (net/steam_api.h TakeInvite): it waits here until the
// main menu has input and no session is open, then the Steam lobby behind it is
// entered (WatchSession goes on from there: its host is joined). Join Game's
// list being open counts too. In a level: one bar card says where to go.
uint64_t g_steam_invite = 0;
std::string g_steam_invite_name;
void TakeSteamInvite(bool shown) {
  std::string name;
  if (const uint64_t room = steam::TakeInvite(&name)) {
    if (Active() || g_entering_room) {
      REXLOG_INFO("Online menu: Steam invite from \"{}\" ignored: already in a session", name);
      // TR: bar card heading: a Steam invite arrived while already in an online session.
      achievements::ShowNotice(tr(u"Steam Invite"), tr(u"Leave this session first to join another."));
      return;
    }
    g_steam_invite = room;
    g_steam_invite_name = name;
    REXLOG_INFO("Online menu: Steam invite from \"{}\": joins at the main menu", name);
    if (!shown && more_players::InPlay()) {
      // TR: bar card for a Steam invite received during play; {0} = the friend's Steam name.
      achievements::ShowNotice(tr(u"Steam Invite"),
                               trf(tr(u"Quit to the main menu to join {0}."), {Utf16(name)}));
    }
  }
  if (!g_steam_invite || !(shown || Browsing()) || Active() || quick_load::Pending() || g_start != Start::kIdle) return;
  const uint64_t room = g_steam_invite;
  g_steam_invite = 0;
  g_choosing = false;
  g_browsing = false;
  if (steam::EnterRoom(room)) {
    g_entering_room = true;
    ShowConnecting(Utf16(g_steam_invite_name));
  } else {
    ShowMessage(tr(u"Couldn't start Steam's networking."), options_page::kMainMenuJoinItem);
  }
}

// OUT OF A SESSION = THE FIRST THING IN THE MAIN MENU (2026-12-24). After
// being removed, leaving or losing the host, a player landed on the Host Game /
// Join Game list instead. The main menu remembers which list it showed (Play
// Online's, where the session was opened) and came back on it after the level,
// the title and the message. So: whoever WAS in a session (hosting, or let in
// by a host) and isn't any more gets the first list, the cursor on its first
// item, however it ended. An attempt to join that never got in stays in Play
// Online, where it was made.
bool g_was_in_session = false;
void WatchForTheEnd() {
  const bool in = Active() && (IsHost() || LocalSlot() >= 0);
  if (g_was_in_session && !in) {
    g_first_list = true;
    g_select_item = -1;
    g_message.item = -1;
    REXLOG_INFO("Online menu: out of the session: the main menu opens on its first items");
  }
  if (in) g_first_list = false;
  g_was_in_session = in;
}
bool TakeFirstList() { return std::exchange(g_first_list, false); }

void FrontEndFrame(bool shown) {
  WatchForTheEnd();
  ForgetIfHostSessionEnded();
  TakeSteamInvite(shown);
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
    g_select_item = options_page::kMainMenuOnlineThirdItem;
    return;
  }
  g_select_item = options_page::kMainMenuJoinItem;
  if (!done) return;
  // Never silently remove characters or fall back to another port. A
  // malformed address must not send a Hello (findings/31 s.14).
  const std::string text = Utf8(typed);
  JoinAddress address;
  switch (ParseJoinAddress(text, REXCVAR_GET(online_port), address)) {
    case AddressError::kHost:
      // TR: Join Game, invalid host. An example of a complete IPv4 address.
      ShowMessage(tr(u"Enter a host name or a full IP address like 192.168.1.2."), options_page::kMainMenuJoinItem);
      return;
    case AddressError::kPort:
      ShowMessage(tr(u"Enter a port from 1 to 65535."), options_page::kMainMenuJoinItem);
      return;
    case AddressError::kNone:
      break;
  }
  options_settings::SetFlagToSave("online_last_address", Utf8(typed));
  options_settings::SaveChanged();
  if (StartJoin(address.host, address.port)) {
    REXLOG_INFO("Online menu: joining {}:{}", address.host, address.port);
    ShowConnecting(Utf16(fmt::format("{}:{}", address.host, address.port)));
  } else {
    ShowMessage(tr(u"Couldn't reach the host. Check the address."), options_page::kMainMenuJoinItem);
  }
}

void ShowSessionEnded(std::u16string why) { ShowMessage(std::move(why), options_page::kMainMenuJoinItem); }

int TakeSelectItem() { return g_select_item.exchange(-1); }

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
  // On the way into the message screen its words go invisible: the screen is
  // drawn once with the game's own ("No Crash: Mind Over Mutant save data
  // present.") before our first WriteMessage (one frame, seen in a capture).
  fight_tree::AddFrontEndExitListener([](PPCContext& ctx, uint8_t* base, int32_t, int32_t exit) {
    if (exit == kIntoMessageScreen && !g_message.text.empty()) FadeMessage(ctx, base, 0.0f);
  });
  fight_tree::SetFrontEndDecision(kMessageScreen, MessageDecision);  // the message screen (above)
  // THE TITLE SCREEN IN A SESSION (state 55, "Press Any Button"): skipped
  // (its accept exit 63 -> the main menu, which opens the lobby): a level quit
  // in a session goes back to the lobby (design, 2026-12-05), and the game's own
  // quit route goes through the title.
  constexpr int32_t kTitleState = 55, kTitleAccept = 63;
  fight_tree::SetFrontEndDecision(kTitleState, [](PPCContext& ctx, uint8_t* base) -> int32_t {
    __imp__sub_8211AF40(ctx, base);
    // A LEVEL LEFT BECAUSE THE SESSION ENDED (net/leave_session.h): not the
    // title but the message that says why; its Continue opens the main menu.
    if (!g_message.text.empty() && int32_t(ctx.r3.u32) < 0) {
      PressStartForTitle(ctx, base);
      leave_session::FadeBackIn();
      REXLOG_INFO("Online menu: the title screen skipped (the session ended): the message screen");
      return kIntoMessageScreen;
    }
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
