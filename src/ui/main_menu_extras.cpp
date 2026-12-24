// =============================================================================
// ui/main_menu_extras.cpp -- see main_menu_extras.h
// =============================================================================
#include "main_menu_extras.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string_view>
#include <unordered_map>

#include <rex/logging.h>

#include <cstring>

#include "../guest_memory.h"
#include "../net/online_menu.h"
#include "../options/options_page.h"
#include "scrooby.h"
#include "../data/fight_tree.h"
#include "../language/texts.h"

namespace main_menu_extras {
namespace {

constexpr uint32_t kGameGlobal = 0x8259B190;  // the game (front end at +52)
constexpr uint32_t kMenuFlags = 8592;         // front end: bit 0x40 = menus take input
constexpr uint8_t kMenusTakeInput = 0x40;
constexpr uint32_t kResultFlags = 8593;       // front end: menu result flags
constexpr uint8_t kFlagCancel = 0x04, kFlagAccept = 0x08;
constexpr uint32_t kItemLook = 140, kTextString = 152;  // menu item: its text; text: its string
constexpr uint32_t kElementX = 92;            // an element's x (canvas units x the constant below)
constexpr uint32_t kElementY = 96;            // ... and its y
constexpr uint32_t kUnitToPosition = 0x8204701C;
// The main menu screen (CMainMenuScreenAction, ui/quit_game.cpp): +36 state,
// 3 open, 4 closing after B, 5 closing after A.
constexpr uint32_t kScreenState = 36;
constexpr uint32_t kStateOpen = 3, kStateBack = 4, kStatePicked = 5;
// Its B (sub_820CEE40: button 12 -> state 4) plays the screen's closing
// "shutter" sound right away (the call at 0x820CEED4): in the Extras set B
// only goes back to the first set, so that one sound is dropped and the
// menu's own move sound plays instead (2026-10-30: it sounded like leaving
// for the title).
constexpr uint32_t kBackSoundReturn = 0x820CEED8;

constexpr std::string_view kMainMenuPage = "GameStart_Start_Xenon";
constexpr int32_t kMainMenuState = 68;  // MainMenuScreen (Frontend.bfig)
constexpr std::string_view kMainMenuMenu = "StartMenu";
constexpr std::u16string_view kExtrasWords = trn(u"Extras");  // shown as tr()

// THE SWAP'S TRANSITION (2026-10-30: the new set just popped in): the set
// coming in slides kSlideUnits in from the side (the right going into Extras,
// the left coming back) and fades in, eased out over kSwapTime; the list
// takes no input meanwhile.
using Clock = std::chrono::steady_clock;
constexpr float kSlideUnits = 60.0f;
constexpr auto kSwapTime = std::chrono::milliseconds(220);

// The set shown: 0 the first items, 1 Extras, 2 Online (options_page.h).
int g_set = 0;
// The Extras item last picked (Players / Credits): back from its screen the
// cursor is there again (the game's menu comes back on its first item).
int g_last_pick = options_page::kMainMenuPlayersItem;
Clock::time_point g_swap_start{};  // {} = no transition running
float g_swap_from = 0;             // +1 = in from the right, -1 = from the left
// A PICK THAT STAYS IN THE LIST (Host Game -> New Game / Load Game / Session
// Settings, Network, Leave Session, B out of those): the words change under a
// press that is still "new" to the game for a few frames (main_menu_extras.h
// SkipScreenUpdate), and under the pointer that clicked. At high frame rates one
// click on Host Game picked New Game, which takes its place (2026-12-24
// playtest). So the list is deaf after EVERY press handled here, as long as
// after a swap, and for kDeafUpdates of its Updates at least (a hitch longer
// than the time must not use it all up).
Clock::time_point g_deaf_until{};  // {} = the list listens
int g_deaf_updates = 0;            // Updates skipped since the press
constexpr int kDeafUpdates = 3;
// THE ONLINE SET'S ITEMS MOVE (2026-12-24 playtest: they jumped): when
// an item comes or goes (Network: the name's item), the others glide to their
// new places and the new one fades in, instead of jumping there.
struct OnlineItem {
  bool shown = false;
  float y = 0;                   // where it's drawn now (position units)
  Clock::time_point since{};     // shown since (its fade-in)
};
OnlineItem g_online_items[options_page::kMainMenuItemCount];
Clock::time_point g_online_frame{};
constexpr float kGlideSeconds = 0.07f;  // (how fast an item closes in on its place)
std::unordered_map<uint32_t, float> g_home_x;  // a text element -> its own x (+92), as the page has it
std::unordered_map<uint32_t, float> g_home_y;  // ... and its own y (+96)

float ReadF(const uint8_t* base, uint32_t address) {
  const uint8_t* p = GuestPtr(base, address);
  const uint32_t bits = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}
void WriteF(uint8_t* base, uint32_t address, float f) {
  uint32_t bits;
  std::memcpy(&bits, &f, 4);
  uint8_t* p = GuestPtr(base, address);
  p[0] = uint8_t(bits >> 24), p[1] = uint8_t(bits >> 16), p[2] = uint8_t(bits >> 8), p[3] = uint8_t(bits);
}
uint32_t Read32(const uint8_t* base, uint32_t address) {
  const uint8_t* p = GuestPtr(base, address);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Write32(uint8_t* base, uint32_t address, uint32_t v) {
  uint8_t* p = GuestPtr(base, address);
  p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
}
uint32_t FrontEnd(const uint8_t* base) {
  const uint32_t game = Read32(base, kGameGlobal);
  return game ? Read32(base, game + 52) : 0;
}
// The main menu's list (0 when that page isn't loaded: in game, boot), and
// only with all ten items (our page).
uint32_t MainMenu(PPCContext& ctx, uint8_t* base) {
  if (!options_page::MainMenuAvailable()) return 0;
  const uint32_t page = scrooby::FindPage(ctx, base, kMainMenuPage);
  const uint32_t menu = page ? scrooby::FindMenu(ctx, base, page, kMainMenuMenu) : 0;
  return menu && scrooby::ItemCount(base, menu) == options_page::kMainMenuItemCount ? menu : 0;
}
// Whether a Text object already says `words` (its string: UTF-16, big-endian).
bool Says(const uint8_t* base, uint32_t text, std::u16string_view words) {
  const uint32_t s = Read32(base, text + kTextString);
  if (!s) return false;
  for (size_t i = 0; i <= words.size(); ++i) {
    const uint8_t* p = GuestPtr(base, s + 2 * uint32_t(i));
    const uint16_t c = uint16_t(p[0] << 8 | p[1]);
    if (c != (i < words.size() ? uint16_t(words[i]) : 0)) return false;
  }
  return true;
}
void Word(PPCContext& ctx, uint8_t* base, uint32_t menu, int index, std::u16string_view words) {
  const uint32_t item = scrooby::Item(base, menu, index);
  const uint32_t text = item ? Read32(base, item + kItemLook) : 0;
  // Written once per page load (the page keeps our string until it's freed).
  if (text && !Says(base, text, words)) scrooby::SetText(ctx, base, text, words);
}
// An item shows when it's in the set shown (and, in the Online set, when
// the session's state has it: net/online_menu.h).
bool InShownSet(int index) {
  if (options_page::MainMenuSetOf(index) != g_set) return false;
  return g_set != 2 || net::online_menu::ItemShown(index);
}
// The shown set's items on, the other set's off; the selection inside the
// set; the transition's step (slide + fade) on the shown set.
void ShowSet(PPCContext& ctx, uint8_t* base, uint32_t menu) {
  float t = 1.0f;
  if (g_swap_start != Clock::time_point{}) {
    t = std::chrono::duration<float>(Clock::now() - g_swap_start).count() /
        std::chrono::duration<float>(kSwapTime).count();
    if (t >= 1.0f) {
      t = 1.0f;
      g_swap_start = {};
      if (const uint32_t fe = FrontEnd(base)) *GuestPtr(base, fe + kMenuFlags) |= kMenusTakeInput;
    }
  }
  // (Only passed through, on to the lobby or a message: no items for that frame.)
  const float ease = net::online_menu::PassingThrough()
                         ? 0.0f
                         : 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);  // fast in, settles gently
  const float unit = ReadF(base, kUnitToPosition);
  // The ONLINE set shows 1-3 of its items (net/online_menu.h): the shown ones
  // are spread evenly around the set's middle (the page places the three for
  // three: its middle item's y is the middle, the first's the step above).
  int online_shown = 0;
  for (int i = options_page::kMainMenuHostItem; i < options_page::kMainMenuItemCount; ++i) {
    online_shown += InShownSet(i) ? 1 : 0;
  }
  int online_row = 0;
  const auto now = Clock::now();
  const float frame = std::clamp(std::chrono::duration<float>(now - g_online_frame).count(), 0.0f, 0.1f);
  g_online_frame = now;
  const float glide = 1.0f - std::exp(-frame / kGlideSeconds);
  float online_middle = 0, online_step = 0;
  {
    const uint32_t first = scrooby::Item(base, menu, options_page::kMainMenuHostItem);
    const uint32_t second = scrooby::Item(base, menu, options_page::kMainMenuJoinItem);
    const uint32_t t1 = first ? Read32(base, first + kItemLook) : 0;
    const uint32_t t2 = second ? Read32(base, second + kItemLook) : 0;
    if (t1 && t2) {
      const float y1 = g_home_y.try_emplace(t1, ReadF(base, t1 + kElementY)).first->second;
      online_middle = g_home_y.try_emplace(t2, ReadF(base, t2 + kElementY)).first->second;
      online_step = y1 - online_middle;
    }
  }
  for (int i = 0; i < options_page::kMainMenuItemCount; ++i) {
    const uint32_t item = scrooby::Item(base, menu, i);
    if (!item) continue;
    const bool shown = InShownSet(i);
    float item_ease = ease;
    if (const uint32_t text = Read32(base, item + kItemLook)) {
      scrooby::SetVisible(base, text, shown);
      // Its own x, kept the first time it's seen (a new page = new elements).
      const auto home = g_home_x.try_emplace(text, ReadF(base, text + kElementX)).first->second;
      const float dx = shown ? g_swap_from * kSlideUnits * (1.0f - ease) : 0.0f;
      if (unit > 0 && std::isfinite(home)) WriteF(base, text + kElementX, home + dx * unit);
      if (shown && options_page::MainMenuSetOf(i) == 2 && online_step != 0 && std::isfinite(online_step)) {
        g_home_y.try_emplace(text, ReadF(base, text + kElementY));
        const float place = online_middle + online_step * (float(online_shown - 1) * 0.5f - float(online_row));
        OnlineItem& o = g_online_items[i];
        if (!o.shown) o.since = now;
        // In its place at once when it wasn't there, or while the whole set
        // slides in; else it glides there.
        if (!o.shown || g_swap_start != Clock::time_point{} || !std::isfinite(o.y)) {
          o.y = place;
        } else {
          o.y += (place - o.y) * glide;
        }
        WriteF(base, text + kElementY, o.y);
        item_ease = std::min(ease, std::chrono::duration<float>(now - o.since).count() /
                                       std::chrono::duration<float>(kSwapTime).count());
        ++online_row;
      }
      if (shown) scrooby::SetAlpha(ctx, base, text, uint8_t(std::lround(255.0f * item_ease)));
    }
    if (options_page::MainMenuSetOf(i) == 2) g_online_items[i].shown = shown;
    scrooby::SetSelectable(base, item, shown);
  }
  if (!InShownSet(scrooby::Selection(base, menu))) {
    scrooby::Select(ctx, base, menu,
                    g_set == 1 ? g_last_pick : options_page::kMainMenuSetFirst[g_set]);
  }
}
// Swap to the other set, the cursor on `select`; the screen open again, the
// transition started (input back at its end).
// `from` = the side the new items come in from (0 = by the set: the first one
// from the left, a second one from the right).
void Swap(PPCContext& ctx, uint8_t* base, uint32_t screen, uint32_t menu, int set, int select, float from = 0) {
  const bool same = g_set == set;  // (Host Game: the Online set with other words)
  g_set = set;
  g_swap_from = from != 0 ? from : set != 0 ? 1.0f : -1.0f;
  g_swap_start = Clock::now();
  scrooby::Select(ctx, base, menu, select);
  ShowSet(ctx, base, menu);
  Write32(base, screen + kScreenState, kStateOpen);
  if (const uint32_t fe = FrontEnd(base)) {
    // (the screen turned the menus' input off with the press: it stays off
    // through the transition, ShowSet turns it on again)
    *GuestPtr(base, fe + kMenuFlags) &= uint8_t(~kMenusTakeInput);
    *GuestPtr(base, fe + kResultFlags) &= uint8_t(~(kFlagAccept | kFlagCancel));
  }
  if (same) return;
  REXLOG_INFO("Main menu: {}", set == 1   ? "Extras (Players, Credits)"
                               : set == 2 ? "Play Online (Host Game, Join Game)"
                                          : "back to the first items");
}

}  // namespace

void FrontEndFrame(PPCContext& ctx, uint8_t* base) {
  const uint32_t menu = MainMenu(ctx, base);
  // The list lives behind the lobby too. Wait until the main menu owns
  // input before restoring Join Game, or its entry resets focus to Host.
  const bool shown = menu && fight_tree::CurrentFrontEnd().state == kMainMenuState;
  net::online_menu::FrontEndFrame(shown);
  if (!menu) {
    if (!g_home_x.empty()) g_home_x.clear();  // (the page is gone: its elements too)
    if (!g_home_y.empty()) g_home_y.clear();
    return;
  }
  Word(ctx, base, menu, options_page::kMainMenuExtrasItem, tr(kExtrasWords));
  for (const int i : {options_page::kMainMenuOnlineItem, options_page::kMainMenuHostItem,
                      options_page::kMainMenuJoinItem, options_page::kMainMenuOnlineThirdItem,
                      options_page::kMainMenuOnlineFourthItem}) {
    Word(ctx, base, menu, i, net::online_menu::ItemWords(i));
  }
  // An open session keeps the menu on the Online set (net/online_menu.h).
  if (shown && !net::online_menu::StayInOnlineSet() && net::online_menu::TakeFirstList()) {
    // Out of a session: the first items (online_menu.cpp WatchForTheEnd).
    if (g_set != 0) {
      g_set = 0;
      g_swap_start = {};
      scrooby::Select(ctx, base, menu, options_page::kMainMenuSetFirst[0]);
      REXLOG_INFO("Main menu: the first items (a session is over)");
    }
  }
  if (net::online_menu::StayInOnlineSet() && g_set != 2) {
    g_set = 2;
    REXLOG_INFO("Main menu: a session is open: the Play Online items");
  }
  ShowSet(ctx, base, menu);
  // The press handled in the list is over: it listens again. (Another screen
  // came meanwhile, an accepted invite for one: the menus' input is its own.)
  if (g_deaf_until != Clock::time_point{} && (!shown || (Clock::now() >= g_deaf_until && g_deaf_updates >= kDeafUpdates))) {
    g_deaf_until = {};
    if (const uint32_t front_end = shown ? FrontEnd(base) : 0) *GuestPtr(base, front_end + kMenuFlags) |= kMenusTakeInput;
  }
  const uint32_t fe = shown && g_set == 2 ? FrontEnd(base) : 0;
  if (fe && (*GuestPtr(base, fe + kMenuFlags) & kMenusTakeInput) &&
      !net::online_menu::LobbyOpen()) {
    if (const int item = net::online_menu::TakeSelectItem(); item >= 0) scrooby::Select(ctx, base, menu, item);
  }
}

bool SkipScreenUpdate() {
  const bool deaf = g_deaf_until != Clock::time_point{};
  if (deaf) ++g_deaf_updates;
  return deaf || g_swap_start != Clock::time_point{};
}

bool DropSound(uint32_t return_address) {
  if (g_set == 0 || return_address != kBackSoundReturn) return false;
  REXLOG_INFO("Main menu: B's closing sound dropped (a second set: B only goes back)");
  return true;
}

// A press handled here (the menu stays): the screen open again, the result
// flags cleared. The menus' input stays OFF (the screen turned it off with
// the press) until the press is over (g_deaf_until; FrontEndFrame turns it
// on): the pointer selects nothing and further clicks are dropped meanwhile.
void TakeBack(uint8_t* base, uint32_t screen) {
  Write32(base, screen + kScreenState, kStateOpen);
  g_deaf_until = Clock::now() + kSwapTime;
  g_deaf_updates = 0;
  if (const uint32_t fe = FrontEnd(base)) {
    *GuestPtr(base, fe + kResultFlags) &= uint8_t(~(kFlagAccept | kFlagCancel));
    *GuestPtr(base, fe + kMenuFlags) &= uint8_t(~kMenusTakeInput);
  }
}

void AfterScreenUpdate(PPCContext& ctx, uint8_t* base, uint32_t screen, uint32_t before) {
  if (before != kStateOpen) return;
  const uint32_t after = Read32(base, screen + kScreenState);
  if (after != kStatePicked && after != kStateBack) return;
  const uint32_t menu = MainMenu(ctx, base);
  if (!menu) return;
  const int picked = scrooby::Selection(base, menu);
  if (after == kStatePicked && (picked == options_page::kMainMenuPlayersItem ||
                                picked == options_page::kMainMenuCreditsItem)) {
    g_last_pick = picked;  // (leaves the menu as before)
  }
  if (after == kStatePicked && picked == options_page::kMainMenuExtrasItem) {
    Swap(ctx, base, screen, menu, 1, options_page::kMainMenuPlayersItem);
  } else if (after == kStatePicked && picked == options_page::kMainMenuOnlineItem) {
    net::online_menu::Opened();  // (Steam tried again before its items show)
    Swap(ctx, base, screen, menu, 2, options_page::kMainMenuHostItem);
  } else if (after == kStatePicked && options_page::MainMenuSetOf(picked) == 2) {
    // Host / Join and their session words (net/online_menu.h): most picks are
    // done right here; Start Game / Join Game leave (the decision's exit).
    if (!net::online_menu::OnPick(ctx, base, picked)) {
      if (picked == options_page::kMainMenuHostItem) {
        // Host Game -> what to host (or Leave Session -> the first items): new
        // words in the same places, sliding in like any other list.
        for (const int i : {options_page::kMainMenuHostItem, options_page::kMainMenuJoinItem,
                            options_page::kMainMenuOnlineThirdItem, options_page::kMainMenuOnlineFourthItem}) {
          Word(ctx, base, menu, i, net::online_menu::ItemWords(i));
        }
        Swap(ctx, base, screen, menu, 2, options_page::kMainMenuHostItem, 1.0f);
      } else {
        TakeBack(base, screen);
      }
    }
  } else if (g_set != 0 && after == kStateBack) {
    if (g_set == 2 && net::online_menu::OnBack()) {
      // Host Game's choice of game closed: Host Game / Join Game again.
      scrooby::PlayMenuSound(ctx, base, scrooby::Sound::kMove);
      for (const int i : {options_page::kMainMenuHostItem, options_page::kMainMenuJoinItem,
                          options_page::kMainMenuOnlineThirdItem, options_page::kMainMenuOnlineFourthItem}) {
        Word(ctx, base, menu, i, net::online_menu::ItemWords(i));
      }
      Swap(ctx, base, screen, menu, 2, options_page::kMainMenuHostItem, -1.0f);
      return;
    }
    if (g_set == 2 && net::online_menu::StayInOnlineSet()) {
      // A session is open: B stays (the other items would start a game of
      // this PC's own). Its closing sound was dropped (DropSound).
      TakeBack(base, screen);
      return;
    }
    // B in a second set: the first set again, on the item that opened it
    // (its closing sound was dropped: DropSound; the menu's move sound instead).
    scrooby::PlayMenuSound(ctx, base, scrooby::Sound::kMove);
    Swap(ctx, base, screen, menu, 0,
         g_set == 2 ? options_page::kMainMenuOnlineItem : options_page::kMainMenuExtrasItem);
  }
}

}  // namespace main_menu_extras
