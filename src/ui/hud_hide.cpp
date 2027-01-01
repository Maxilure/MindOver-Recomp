// =============================================================================
// ui/hud_hide.cpp -- see hud_hide.h
// =============================================================================
#include "hud_hide.h"

#include <cstring>
#include <array>
#include <atomic>
#include <chrono>
#include <string>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../achievements/achievements.h"
#include "../cheats/cheats.h"
#include "../saves/save_screen_waits.h"
#include "hud_scale.h"
#include "../gameplay/talk_skip.h"
#include "../input/prompt_icons.h"
#include "../players/split_screen.h"
#include "slide_fade.h"
#include "scrooby.h"
#include "mirror.h"
#include "../language/texts.h"

namespace hud_hide {
namespace {

// The HUD screen's pages (findings/30 s.6), plus the port's players 3-4
// corners (players/more_players_hud.cpp). NOT InGame_MessageBar: it says the
// HUD is hidden, and the game's messages keep showing there.
constexpr const char* kPages[] = {"InGame",
                                  "InGame_Announcement",
                                  "InGame_CoOp_Player1",
                                  "InGame_CoOp_Player2",
                                  "InGame_CoOp_Player3",
                                  "InGame_CoOp_Player4",
                                  "InGame_CollectableCounter"};
constexpr size_t kPageCount = sizeof(kPages) / sizeof(kPages[0]);
// Found pages (0 = none), read by the page draw on the same (game) thread.
std::array<std::atomic<uint32_t>, kPageCount> g_pages{};
std::chrono::steady_clock::time_point g_last_find{};

// WIDESCREEN: the cutscenes' black bars (page InGame_LetterBox: two black
// quads x -110..750 = exactly the 16:9 screen) stretched to the wide picture
// (hud_scale kStretchWide). Not a HUD page: they stay when the HUD is hidden.
std::atomic<uint32_t> g_letterbox{0};
// THE GAME'S 4:3 MODE: the message bar's page, lifted above players 3-4's
// corners there (hud_scale kMessageBarLift). Also not a HUD page.
std::atomic<uint32_t> g_message_bar{0};

// "Skip" (hud_scale kSkipCorner). Looked up from the page draws themselves, a
// few times a second: the HUD's own frame hook rests during movies and
// cutscenes, the very times it shows.
uint32_t g_skip_page = 0;  // main thread
void FindSkipPage(PPCContext& ctx, uint8_t* base) {
  static std::chrono::steady_clock::time_point last{};
  const auto now = std::chrono::steady_clock::now();
  if (now - last < std::chrono::milliseconds(200)) return;
  last = now;
  const PPCContext saved = ctx;
  g_skip_page = scrooby::FindPage(ctx, base, "InGame_MovieSkip");
  ctx = saved;
}

bool IsHudPage(uint32_t page) {
  for (const auto& p : g_pages) {
    if (p.load(std::memory_order_relaxed) == page) return true;
  }
  return false;
}

}  // namespace

// The HUD size (hud_scale.h): "Join Game" pages = their player's corner, the
// collectable counter = the top RIGHT corner (it sits under player 2's
// corner; toward the top centre it drifted to the middle of the right half),
// the announcement = the left edge at its height, InGame untouched (its
// per-player texts are scaled one by one).
int WhereOfPage(uint32_t page) {
  for (size_t i = 0; i < kPageCount; ++i) {
    if (g_pages[i].load(std::memory_order_relaxed) != page) continue;
    if (i >= 2 && i <= 5) return int(i) - 2;          // InGame_CoOp_Player1-4
    if (i == 6) return hud_scale::kCollectables;      // InGame_CollectableCounter
    if (i == 1) return hud_scale::kAnnouncement;      // InGame_Announcement
    return hud_scale::kNone;
  }
  return hud_scale::kNone;
}

void Toggle() {
  const bool hide = !cheats::HudHidden();
  cheats::SetHudHidden(hide);  // the switch only: no cheat is enabled by this
  if (hide) {
    // The key the bind has now (F2 unless changed in settings.toml).
    std::string key = rex::cvar::GetFlagByName("bind_hide_hud");
    if (key.empty()) key = "F2";
    // TR: {0} = the key that shows the HUD again ("F2").
    achievements::ShowNotice(tr(u"HUD Hidden"), trf(tr(u"Press {0} to show it again"), {std::u16string(key.begin(), key.end())}));
  } else {
    achievements::DropWaitingNotice(tr(u"HUD Hidden"));  // not shown yet: no longer true
  }
  REXLOG_INFO("HUD: {} (key, not a cheat)", hide ? "hidden" : "shown");
}

void Frame(PPCContext& ctx, uint8_t* base) {
  const auto now = std::chrono::steady_clock::now();
  if (now - g_last_find < std::chrono::seconds(1)) return;
  g_last_find = now;
  for (size_t i = 0; i < kPageCount; ++i) g_pages[i] = scrooby::FindPage(ctx, base, kPages[i]);
  g_letterbox = scrooby::FindPage(ctx, base, "InGame_LetterBox");
  g_message_bar = scrooby::FindPage(ctx, base, "InGame_MessageBar");
}

}  // namespace hud_hide

namespace {
// A big-endian guest word (TranslateVirtual: right on every system).
uint32_t Read32(uint32_t a) {
  const uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<const uint8_t*>(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
}  // namespace

// --- The draws skipped while the HUD is hidden (hud_hide.h) -------------------

// Parent@frontend slot 6 (pages, groups, layers): only the HUD's pages.
extern "C" REX_FUNC(__imp__sub_82371270);
extern "C" REX_FUNC(sub_82371270) {
  const uint32_t page = ctx.r3.u32;
  if (cheats::HudHidden() && hud_hide::IsHudPage(ctx.r3.u32)) return;
  mirror::PageScope reading_way(ctx, base, page);  // (Arabic: menu pages right to left, ui/mirror.h)
  // A save screen's message held back a moment (saves/save_screen_waits.h).
  if (save_screen_waits::HidingPage(page)) return;
  const int skip_view = talk_skip::PromptView(page);  // a conversation's "Skip" in split screen
  hud_hide::FindSkipPage(ctx, base);
  const int where = skip_view >= 0                         ? hud_scale::kSkipView + skip_view
                    : page && page == hud_hide::g_skip_page  ? hud_scale::kSkipCorner
                    : page == 0                              ? hud_scale::kNone
                    : page == hud_hide::g_letterbox.load() ? hud_scale::kStretchWide
                    : page == hud_hide::g_message_bar.load() ? hud_scale::kMessageBarLift
                                                             : hud_hide::WhereOfPage(page);
  // SPLIT SCREEN: the side prompt once per view, for the players in its
  // spot, each in their own pictures (input/prompt_icons.h SideViews).
  if (where == hud_scale::kAnnouncement) {
    if (prompt_icons::SidePromptHiddenHere(base)) return;  // online: another PC's player's prompt
    prompt_icons::SideViews views;
    if (prompt_icons::SidePromptViews(views)) {
      const PPCContext saved = ctx;
      for (int p = 0; p < 4; ++p) {
        if (!(views.mask & (1u << p))) continue;
        scrooby::SetText(ctx, base, views.text, views.line[p]);
        ctx = saved;
        prompt_icons::SideViewLook(ctx, base, views.progress[p]);  // their own slide
        ctx = saved;
        hud_scale::Scope scale(ctx, base, hud_scale::kAnnouncementView + p);
        __imp__sub_82371270(ctx, base);
        ctx = saved;
      }
      prompt_icons::SideViewLook(ctx, base, -1.0f);  // the game's look back
      ctx = saved;
      scrooby::SetText(ctx, base, views.text, views.shown);
      ctx = saved;
      return;
    }
  }
  hud_scale::Scope scale(ctx, base, where);
  // A menu sliding sideways fades on a wide picture (ui/slide_fade.h).
  slide_fade::Scope fade(ctx, base, page);
  __imp__sub_82371270(ctx, base);
}
// CComboCounter / CCounterOpportunityDisplay / CPlayerIdentifierArrow draw (slot 4).
extern "C" REX_FUNC(__imp__sub_8225CF30);
extern "C" REX_FUNC(sub_8225CF30) {
  if (cheats::HudHidden()) return;
  // HUD size: the combo meter's player at +3148.
  hud_scale::Scope scale(ctx, base, int32_t(Read32(ctx.r3.u32 + 3148)));
  __imp__sub_8225CF30(ctx, base);
}
extern "C" REX_FUNC(__imp__sub_8225E658);
extern "C" REX_FUNC(sub_8225E658) {
  if (cheats::HudHidden()) return;
  // HUD size: the prompt's player at +8; its Y (a text on the page InGame,
  // drawn by the page) at +16.
  const int player = int32_t(Read32(ctx.r3.u32 + 8));
  hud_scale::NoteText(Read32(ctx.r3.u32 + 16), player);
  hud_scale::Scope scale(ctx, base, player);
  __imp__sub_8225E658(ctx, base);
}
extern "C" REX_FUNC(__imp__sub_8226D358);
extern "C" REX_FUNC(sub_8226D358) {
  if (cheats::HudHidden()) return;
  // SPLIT SCREEN: these tags and arrows are placed for ONE full-screen view
  // (they'd land in the wrong view or the black space); every player sees
  // themself in their own view anyway.
  if (split_screen::ViewCount() > 0) return;
  __imp__sub_8226D358(ctx, base);
}
// CStoredActorDisplay draw (slot 4, sub_8226E688): the POCKETED mutant's
// portrait and bars (the titan kept for later with RB), placed apart from the
// players' HUD: still on screen with the first version of this (2026-10-29,
// screenshot from play). CTimerDisplay draw (slot 4, sub_8226EBF8: a tail
// call into sub_8226ECE0) = a timed challenge's clock. CHealthDisplay draw
// (slot 4, sub_822685F0): normally only called by the HUD controller's draw
// (already skipped); covered too in case anything else draws one.
extern "C" REX_FUNC(__imp__sub_8226E688);
extern "C" REX_FUNC(sub_8226E688) {
  if (cheats::HudHidden()) return;
  hud_scale::Scope scale(ctx, base, hud_scale::kTopCentre);
  __imp__sub_8226E688(ctx, base);
}
extern "C" REX_FUNC(__imp__sub_8226EBF8);
extern "C" REX_FUNC(sub_8226EBF8) {
  if (cheats::HudHidden()) return;
  // The clock sits right under the collectable counter, right-aligned with
  // it (both as far from the right edge as player 1's portrait is from the
  // left): the same top-right corner. Toward the top centre (the first
  // version) it drifted to the middle of the screen at small sizes.
  hud_scale::Scope scale(ctx, base, hud_scale::kTopRight);
  __imp__sub_8226EBF8(ctx, base);
}
extern "C" REX_FUNC(__imp__sub_822685F0);
extern "C" REX_FUNC(sub_822685F0) {
  if (cheats::HudHidden()) return;
  // HUD size: the display's player at +144; its texts on the page InGame
  // (multiplier +36, its effect +48, mojo count +84) go with it.
  const uint32_t d = ctx.r3.u32;
  const int player = int32_t(Read32(d + 144));
  for (uint32_t field : {36u, 48u, 84u}) hud_scale::NoteText(Read32(d + field), player);
  hud_scale::Scope scale(ctx, base, player);
  __imp__sub_822685F0(ctx, base);
}

// A boss's health bar (hud_scale.h kBottomCentre): r3 = the CBossFightBehaviour.
extern "C" REX_FUNC(__imp__sub_821296F8);
extern "C" REX_FUNC(sub_821296F8) {
  if (cheats::HudHidden()) return;
  const uint32_t bits = Read32(ctx.r3.u32 + 88);
  float visible;
  std::memcpy(&visible, &bits, 4);
  hud_scale::NoteBossBar(visible / 255.0f);
  hud_scale::Scope scale(ctx, base, hud_scale::kBottomCentre);
  __imp__sub_821296F8(ctx, base);
}
