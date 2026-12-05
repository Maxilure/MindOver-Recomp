// =============================================================================
// net/online_menu.cpp -- the main menu's "Play Online" (see online_menu.h)
// =============================================================================

#include "online_menu.h"

#include <atomic>
#include <bit>
#include <cstdlib>
#include <iterator>
#include <chrono>
#include <mutex>
#include <string>

#include <fmt/format.h>
#include <rex/logging.h>

#include "../fps_overlay.h"
#include "../guest_memory.h"
#include "../language/texts.h"
#include "../options/options_page.h"
#include "../options/options_settings.h"
#include "../saves/rename_screen.h"
#include "state_sync.h"

REXCVAR_DEFINE_STRING(online_last_address, "", "CrashMoM",
                      "Online: the host address last typed in Play Online -> Join Game (shown "
                      "there next time)");

namespace net::online_menu {
namespace {

using Clock = std::chrono::steady_clock;

// The main menu's own exits (Frontend.bfig; options_menu.cpp): the host's
// New Game / Load Game take them.
constexpr int32_t kExitNewGame = 86;   // MainMenuScreen's ExitNewGame -> 93 the name screen
constexpr int32_t kExitLoadGame = 87;
constexpr int32_t kStay = -1;

// The name screen's text: one global UTF-16 (big-endian) buffer of 32
// characters (saves/save_library.cpp kNameEntryBuffer).
constexpr uint32_t kNameEntryBuffer = 0x825A06F8;
constexpr size_t kNameEntryChars = 32;

// What the menu shows, from the session's state.
enum class Mode { kNone, kHosting, kJoining, kJoined };
Mode CurrentMode() {
  if (!Active()) return Mode::kNone;
  if (IsHost()) return Mode::kHosting;
  return LocalSlot() < 0 ? Mode::kJoining : Mode::kJoined;
}

// The last word about a session that has ended (a refusal, the host gone):
// stays on the status line a while after the session is closed.
std::mutex g_mutex;
std::u16string g_last_word;
Clock::time_point g_last_word_until{};
std::string g_address;  // the address being joined (for the status line)

void SayForAWhile(std::u16string text) {
  std::lock_guard lock(g_mutex);
  g_last_word = std::move(text);
  g_last_word_until = Clock::now() + std::chrono::seconds(10);
}

std::u16string Utf16(const std::string& s) { return std::u16string(s.begin(), s.end()); }

int PlayersHere() { return std::popcount(ConnectedMask()); }

// The line under the list.
std::u16string StatusLine() {
  switch (CurrentMode()) {
    case Mode::kHosting:
      // TR: Main menu, Play Online, under the list while hosting. {0} = port number, {1} = players connected (host included).
      return trf(tr(u"Hosting on port {0}: {1} of 4 players here."),
                 {Utf16(std::to_string(REXCVAR_GET(online_port))), Utf16(std::to_string(PlayersHere()))});
    case Mode::kJoining: {
      std::lock_guard lock(g_mutex);
      // TR: Main menu, Play Online, under the list while connecting. {0} = the host's address.
      return trf(tr(u"Connecting to {0}..."), {Utf16(g_address)});
    }
    case Mode::kJoined:
      // TR: Main menu, Play Online, under the list once connected. {0} = this player's number (2-4).
      return trf(tr(u"Connected as player {0}. Waiting for the host to start the game."),
                 {Utf16(std::to_string(LocalSlot() + 1))});
    case Mode::kNone:
      break;
  }
  std::lock_guard lock(g_mutex);
  if (Clock::now() < g_last_word_until) return g_last_word;
  return u"";
}

void WriteBuffer(uint8_t* base, const std::string& text) {
  uint8_t* p = GuestPtr(base, kNameEntryBuffer);
  for (size_t i = 0; i < kNameEntryChars; ++i) {
    const char16_t c = i < text.size() ? char16_t(uint8_t(text[i])) : 0;
    p[2 * i] = uint8_t(c >> 8);
    p[2 * i + 1] = uint8_t(c);
  }
}
std::string ReadBuffer(const uint8_t* base) {
  const uint8_t* p = GuestPtr(base, kNameEntryBuffer);
  std::string text;
  for (size_t i = 0; i < kNameEntryChars; ++i) {
    const char16_t c = char16_t(p[2 * i] << 8 | p[2 * i + 1]);
    if (!c) break;
    text.push_back(c < 0x80 ? char(c) : '?');
  }
  return text;
}
// What the name screen held before we borrowed it (New Game's name).
std::string g_buffer_before;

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

// Watches the session from the menu: a guest the host turned away / lost
// closes its half of the session (it's only a menu here: no level to leave).
void WatchSession() {
  if (CurrentMode() != Mode::kJoining && CurrentMode() != Mode::kJoined) return;
  const HostLink link = GetHostLink();
  if (link == HostLink::kRefused) {
    // TR: Main menu, Play Online: the host refused this player. {0} = the reason (English, from the network code).
    const std::u16string reason = RefusedReason();
    SayForAWhile(trf(tr(u"Couldn't join: {0}"), {reason}));
  } else if (link == HostLink::kGone) {
    // TR: Main menu, Play Online: no answer from the host.
    SayForAWhile(tr(u"The host isn't responding."));
  } else if (link == HostLink::kEnded) {
    // TR: Main menu, Play Online: the host closed the session.
    SayForAWhile(tr(u"The host ended the session."));
  } else {
    return;
  }
  REXLOG_INFO("Online menu: the session is over ({}): leaving it",
              link == HostLink::kRefused ? "refused" : link == HostLink::kGone ? "host gone" : "ended");
  Leave();
}

}  // namespace

std::u16string ItemWords(int index) {
  const Mode mode = CurrentMode();
  switch (index) {
    // TR: Main menu item: opens the online play choices (host / join).
    case options_page::kMainMenuOnlineItem: return tr(u"Play Online");
    case options_page::kMainMenuHostItem:
      // TR: Main menu, Play Online: start hosting a game others can join.
      if (mode == Mode::kNone) return tr(u"Host Game");
      // TR: Main menu, Play Online, while hosting: start a new game for everyone (the game's own New Game).
      if (mode == Mode::kHosting) return tr(u"New Game");
      // TR: Main menu, Play Online, while joined or joining: leave the host's session.
      return tr(u"Leave Session");
    case options_page::kMainMenuJoinItem:
      // TR: Main menu, Play Online, while hosting: pick one of the host's saves for everyone (the game's own Load Game).
      if (mode == Mode::kHosting) return tr(u"Load Game");
      // TR: Main menu, Play Online: type a host's address and join their game.
      return tr(u"Join Game");
    case options_page::kMainMenuOnlineThirdItem:
      // TR: Main menu, Play Online, while hosting: close the session.
      return tr(u"Stop Hosting");
    default: return u"";
  }
}

bool ItemShown(int index) {
  const Mode mode = CurrentMode();
  if (index == options_page::kMainMenuJoinItem) return mode == Mode::kNone || mode == Mode::kHosting;
  if (index == options_page::kMainMenuOnlineThirdItem) return mode == Mode::kHosting;
  return true;
}

bool StayInOnlineSet() { return Active(); }

bool OnPick(PPCContext& ctx, uint8_t* base, int index) {
  (void)ctx;
  (void)base;
  const Mode mode = CurrentMode();
  if (index == options_page::kMainMenuHostItem) {
    if (mode == Mode::kNone) {
      const uint16_t port = uint16_t(REXCVAR_GET(online_port));
      if (StartHost(port)) {
        REXLOG_INFO("Online menu: hosting on UDP {}", port);
      } else {
        // TR: Main menu, Play Online: hosting failed (the port is taken, ...). {0} = port number.
        SayForAWhile(trf(tr(u"Couldn't host on port {0}."), {Utf16(std::to_string(port))}));
        REXLOG_WARN("Online menu: hosting on UDP {} failed", port);
      }
      return false;
    }
    if (mode == Mode::kHosting) return true;  // New Game: the game's own (name, difficulty)
    REXLOG_INFO("Online menu: Leave Session");
    Leave();
    // TR: Main menu, Play Online: this player left the session.
    SayForAWhile(tr(u"You left the session."));
    return false;
  }
  if (index == options_page::kMainMenuJoinItem) {
    if (mode == Mode::kHosting) return true;  // Load Game: the game's own list
    return mode == Mode::kNone && rename_screen::AddressAvailable();  // the address screen
  }
  if (index == options_page::kMainMenuOnlineThirdItem && mode == Mode::kHosting) {
    REXLOG_INFO("Online menu: Stop Hosting");
    Leave();
    // TR: Main menu, Play Online: the host closed their session.
    SayForAWhile(tr(u"The session is closed."));
  }
  return false;
}

int32_t MainMenuExit(PPCContext& ctx, uint8_t* base, int index) {
  (void)ctx;
  const Mode mode = CurrentMode();
  if (mode == Mode::kHosting && index == options_page::kMainMenuHostItem) {
    // The game's New Game: name, difficulty, then it writes the new game's
    // first save (save library: no slot list) -- that save goes to the guests
    // (net/session_start.h OnFrontEndExit) and they load it.
    REXLOG_INFO("Online menu: New Game for everyone");
    return kExitNewGame;
  }
  if (mode == Mode::kHosting && index == options_page::kMainMenuJoinItem) {
    REXLOG_INFO("Online menu: Load Game for everyone -> the Load Game list");
    return kExitLoadGame;
  }
  if (index == options_page::kMainMenuJoinItem && mode == Mode::kNone && rename_screen::AddressAvailable()) {
    // The name screen shows the buffer: the last address instead of New
    // Game's name (put back when the screen closes).
    g_buffer_before = ReadBuffer(base);
    WriteBuffer(base, REXCVAR_GET(online_last_address));
    AddKeys(base);
    REXLOG_INFO("Online menu: Join Game -> the address screen");
    return rename_screen::AddressExit();
  }
  return kStay;
}

void FrontEndFrame(bool shown) {
  WatchSession();
  fps_overlay::SetStatusLine(shown ? StatusLine() : u"");
}

void OnAddressEntered(uint8_t* base, bool done) {
  const std::string typed = ReadBuffer(base);
  WriteBuffer(base, g_buffer_before);
  RemoveKeys(base);
  g_select_join = true;
  if (!done) return;
  // Only what an address can hold (the keyboard also has a space): spaces
  // dropped. "host:port" picks the port; else online_port.
  std::string address;
  for (char c : typed) {
    if (c != ' ') address.push_back(c);
  }
  if (address.empty()) return;
  options_settings::SetFlagToSave("online_last_address", address);
  options_settings::SaveChanged();
  uint16_t port = uint16_t(REXCVAR_GET(online_port));
  if (const size_t colon = address.rfind(':'); colon != std::string::npos) {
    const int typed_port = std::atoi(address.c_str() + colon + 1);
    if (typed_port > 0 && typed_port < 65536) port = uint16_t(typed_port);
    address.resize(colon);
  }
  {
    std::lock_guard lock(g_mutex);
    g_address = address;
  }
  if (!address.empty() && StartJoin(address, port)) {
    REXLOG_INFO("Online menu: joining {}:{}", address, port);
  } else {
    // TR: Main menu, Play Online: the typed address can't be used. {0} = the address.
    SayForAWhile(trf(tr(u"Couldn't reach {0}."), {Utf16(address)}));
    REXLOG_WARN("Online menu: joining {}:{} failed at once", address, port);
  }
}

bool TakeSelectJoin() { return g_select_join.exchange(false); }

}  // namespace net::online_menu
