// =============================================================================
// ui/hud_scale.cpp -- see hud_scale.h
// =============================================================================
#include "hud_scale.h"
#include "../native/native_renderer.h"
#include "../achievements/achievements.h"
#include "../gameplay/talk_skip.h"

#include "../players/split_screen.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <cstring>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../players/more_players.h"
#include "../language/arabic.h"
#include "scrooby.h"
#include "../native/widescreen.h"

// The game's functions the test parts use (ShowTestParts).
extern "C" REX_FUNC(__imp__sub_8236ACB8);  // name key (r3, 8 bytes) from a C string (r4)
extern "C" REX_FUNC(__imp__sub_8225C520);  // collectable counter: add one (counter, name, icon, max, flag)
extern "C" REX_FUNC(__imp__sub_8225C7E8);  // collectable counter: show it (counter, name, r5 1, f1 seconds)
extern "C" REX_FUNC(__imp__sub_8226EC40);  // timer display: start

REXCVAR_DEFINE_INT32(hud_size, 80, "CrashMoM",
                     "HUD size in percent (30-100; default 80; 100 = the original): every HUD part shrinks toward "
                     "its own screen corner")
    .range(30, 100);
REXCVAR_DEFINE_INT32(widescreen_hud, 0, "CrashMoM",
                     "Widescreen HUD (a picture wider than 16:9, native/widescreen.h): 0 = in place (where "
                     "the 16:9 game has it), 1 = screen edges (the corner pieces pushed out to the wide "
                     "picture's corners)")
    .range(0, 1);
REXCVAR_DEFINE_BOOL(hud_smaller_four_players, true, "CrashMoM",
                    "While players 3-4 are in the game, the HUD is at most 80 % (four corners fit); a smaller HUD Size is kept as it is");


namespace hud_scale {

float ViewHalfHeight() { return 0.5f / widescreen::CurrentAspect(); }
// (4:3 mode: the game's screen is the whole picture: 0.5.)
float ViewHalfWidth() { return 0.5f / widescreen::Wide(); }

namespace {

// The game's 2D helper object: +0 = the PDDI context (xnContext); its
// translate / scale helpers (sub_823812E8 / sub_82381308) multiply the stack
// top. Its address sits in this global (read by the front end's 2D set-up
// at 0x822630DC / 0x82263158).
constexpr uint32_t kHelperGlobal = 0x82571B80;
// The context's matrix-stack slots (vtable 0x82016744): 15 push (copy the top
// one deeper: 0x8243F0C0), 16 pop (0x8243F0F0, marks the transforms dirty).
// The stack type in r4: 0 = the one every 2D part draws with.
// 13 = load identity, 14 load (r5 = 16 floats; copies, marks dirty), 17
// multiply, 18 = the top's address (no side effect).
constexpr int kSlotLoad = 14, kSlotPush = 15, kSlotPop = 16, kSlotGetTop = 18;

// With players 3-4 in: the HUD at most this size. A CEILING, not a factor
// (2026-10-30): whoever already picked a HUD Size at or under it keeps
// exactly that size; above it, the HUD comes down to it.
constexpr float kFourPlayerMaxSize = 0.8f;

// The stack's OUTPUT space, the same for every HUD part: each frame (the
// front end's 2D set-up, every Scrooby page) starts from identity (slot 13)
// and then scales canvas units by 1.5 / 1280 around the canvas centre
// (320, 240): the screen's edges sit at x -+0.5, y -+0.28125 (720 / 1280 / 2).
// Working there, not in a part's own units (Scrooby texts draw in canvas /
// 640 units, the displays in canvas units), one anchor fits every part.
// WIDESCREEN (native/widescreen.h): the game then scales canvas units by
// 1 / (480 x aspect) instead (its display's height is 1 / aspect), so the
// top / bottom edges sit at y -+0.5 / aspect; x -+0.5 is the WIDE picture's
// edges, and the game's 16:9 edges (where the HUD is laid out) at
// -+0.5 x (16 / 9) / aspect. Both = the numbers above at 16:9.
// (ViewHalfHeight / ViewHalfWidth: above, public: hud_scale.h)
// THE ANNOUNCEMENT ("Attack" + its button, a dig spot's prompt; the page
// InGame_Announcement): its set-up sub_8225B5E8 puts the text 50 canvas units
// in from the screen's left edge (x = (W - 640) x -0.5 + 50, W = 853 wide)
// at y 300 (li r5,300 at 0x8225B674), 36 units tall, centred in that box.
// It shrinks toward the left edge at its own middle (canvas y 318), so it
// stays at its height and keeps a smaller margin, like the corners.
constexpr float kAnnouncementCanvasY = 300.0f + 36.0f / 2.0f;
float AnnouncementY() {
  return (kAnnouncementCanvasY - 240.0f) / (480.0f * widescreen::CurrentAspect());
}
uint32_t g_matrix = 0;  // guest scratch: the matrix we load (64 bytes)
// The canvas width the announcement's set-up (sub_8225B5E8, wrapped below)
// placed it for: 50 units in from the visible LEFT edge, x = (W - 640) x -0.5
// + 50, asked once when the level's HUD is built. After a 4:3 <-> 16:9 switch
// in play (2026-12-14: started at 16:9, then 4:3 = "Attack" cut in half at
// the picture's left edge) it moves by -0.5 x the width's change.
// 0 = not set up yet.
float g_announcement_width = 0.0f;
// That move in the stack's output space (canvas units are 1 / (480 x aspect)).
float AnnouncementFix() {
  if (g_announcement_width <= 0.0f) return 0.0f;
  const float d = -0.5f * (widescreen::GameCanvasWidth() - g_announcement_width);
  return d / (480.0f * widescreen::CurrentAspect());
}

// THE COLLECTABLE COUNTER, the same way (2026-12-26, playtest: a level started in 4:3,
// then 16:9 = "1/6" and its wrench 107 units in from the right corner): its set-up
// sub_8225C0B0 puts the numbers at x = (W - 640) x 0.5 + 480 and the icon 70
// further, once. After a switch it moves by +0.5 x the width's change.
float g_collectables_width = 0.0f;
float CollectablesFix() {
  if (g_collectables_width <= 0.0f) return 0.0f;
  return 0.5f * (widescreen::GameCanvasWidth() - g_collectables_width) / (480.0f * widescreen::CurrentAspect());
}

uint32_t Read32(uint8_t* base, uint32_t a) {
  const uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  (void)base;
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

// The context's virtual `slot` with r4 = the stack type 0 (r5 as given);
// returns r3.
uint32_t CallContext(PPCContext& ctx, uint8_t* base, uint32_t context, int slot, uint32_t r5 = 0) {
  const uint32_t target = Read32(base, Read32(base, context) + 4 * slot);
  PPCFunc* function = rex::runtime::ResolveIndirectFunction(target);
  if (!function) return 0;
  const PPCContext saved = ctx;
  ctx.r3.u64 = context;
  ctx.r4.u64 = 0;
  ctx.r5.u64 = r5;
  function(ctx, base);
  const uint32_t result = ctx.r3.u32;
  ctx = saved;
  return result;
}
float ReadFloat(uint32_t a) {
  const uint32_t b = Read32(nullptr, a);
  float f;
  std::memcpy(&f, &b, 4);
  return f;
}
void WriteFloat(uint32_t a, float f) {
  uint32_t b;
  std::memcpy(&b, &f, 4);
  uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  p[0] = uint8_t(b >> 24), p[1] = uint8_t(b >> 16), p[2] = uint8_t(b >> 8), p[3] = uint8_t(b);
}

// Texts noted this frame and last (drawn by the page, not by their owner, so
// the owner's draw may come after them in a frame).
// An entry not noted again for a second is forgotten (a page unloaded with
// its level: that address may be another text now).
using Clock = std::chrono::steady_clock;
struct Noted {
  uint32_t text;
  int where;
  Clock::time_point when;
};
std::array<Noted, 32> g_texts{};
size_t g_text_count = 0;
bool Fresh(const Noted& n, Clock::time_point now) { return now - n.when < std::chrono::seconds(1); }

}  // namespace

float Scale() {
  float s = std::clamp(REXCVAR_GET(hud_size), 30, 100) / 100.0f;
  // The four-player ceiling is for four corners sharing ONE picture; in
  // split screen each player's corner sits in their own view (sized by
  // split_screen::HudScaleFor instead).
  if (REXCVAR_GET(hud_smaller_four_players) && more_players::FourPlayerLayout() &&
      split_screen::ViewCount() < 2) {
    s = std::min(s, kFourPlayerMaxSize);
  }
  return s;
}

bool SkipBesideHud() {
  return talk_skip::InConversation() && more_players::FourPlayerLayout() && split_screen::ViewCount() < 2;
}

namespace {
constexpr float kMessageBarLiftPx = 64.0f;
std::atomic<float> g_text_lift{0};  // 0 = the bar in its place .. 1 = lifted, for a long corner text
}  // namespace

void NoteBottomCornerText(float width) {
  // From the 16:9 screen's edge (canvas units; measured 2026-12-25): the text
  // begins at 181.7 and shrinks into the corner with the HUD size; the card
  // begins at 253.7.
  constexpr float kTextStart = 181.7f, kCardStart = 253.7f, kGap = 6.0f, kMoveSeconds = 0.2f;
  const bool reaches = width > 0 && split_screen::ViewCount() < 2 && Scale() * (kTextStart + width) > kCardStart - kGap;
  static std::chrono::steady_clock::time_point last;
  const auto now = std::chrono::steady_clock::now();
  const float dt = std::min(0.1f, std::chrono::duration<float>(now - last).count());
  last = now;
  float lift = g_text_lift.load(std::memory_order_relaxed);
  if (achievements::BarOnScreen() == achievements::BarLook::kNone) {
    lift = reaches ? 1.0f : 0.0f;  // (nothing to see: the next card comes up in the right place)
  } else if (reaches) {
    lift = std::min(1.0f, lift + dt / kMoveSeconds);
  }  // (the text went first: the card stays where it is until it leaves)
  g_text_lift.store(lift, std::memory_order_relaxed);
}

namespace {
std::atomic<float> g_boss_visible{0};
std::atomic<int64_t> g_boss_seen{0};
constexpr float kBossTop = 104.0f * 1.5f;  // its top, 720p rows above the bottom edge
}  // namespace
void NoteBossBar(float visible) {
  g_boss_visible.store(std::clamp(visible, 0.0f, 1.0f), std::memory_order_relaxed);
  g_boss_seen.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
}
float BossBarTop720(float* visible) {
  using Steady = std::chrono::steady_clock;
  const int64_t age = Steady::now().time_since_epoch().count() - g_boss_seen.load(std::memory_order_relaxed);
  const float v = age < std::chrono::duration_cast<Steady::duration>(std::chrono::milliseconds(250)).count()
                      ? g_boss_visible.load(std::memory_order_relaxed) : 0.0f;
  if (visible) *visible = v;
  return v > 0.0f ? 720.0f - kBossTop * Scale() : 0.0f;
}
namespace {
// The card's bottom (row 688) to just over the boss's bar.
float BossLiftPx() {
  float visible = 0;
  const float top = BossBarTop720(&visible);
  return top > 0 ? std::max(0.0f, 688.0f + 6.0f - top) * visible : 0.0f;
}
}  // namespace

float MessageBarLiftPx() {
  if (const float boss = BossLiftPx(); boss > 0) return boss;
  if (split_screen::ViewCount() >= 2) return 0;
  if (widescreen::Original43() && more_players::FourPlayerLayout()) return kMessageBarLiftPx;
  return kMessageBarLiftPx * g_text_lift.load(std::memory_order_relaxed);
}

bool CornerMove(int where, float* s_out, float* sx_out, float* dx_out, float* dy_out) {
  if (where == kNone) return false;
  if (where == kCollectables) {  // the top right corner's move, after its own
    const float fix = CollectablesFix();
    if (!CornerMove(kTopRight, s_out, sx_out, dx_out, dy_out)) {
      if (fix == 0.0f) return false;
      *s_out = 1.0f, *sx_out = 1.0f, *dx_out = 0.0f, *dy_out = 0.0f;
    }
    *dx_out += *sx_out * fix;
    return true;
  }
  if (where == kSkipCorner) {
    if (SkipBesideHud()) return false;
    // Canvas units (the 16:9 screen 853.3 wide, 480 high): from its text's
    // end at 550 to 47 from the screen's edge, and 17 down: just above the
    // version stamp (version_overlay.h).
    constexpr float kTextEnd = 550.0f, kMargin = 47.0f, kDown = 17.0f, kMiddle = 320.0f;
    const float canvas = widescreen::GameCanvasWidth();  // 640 in the game's 4:3 mode
    float half = canvas / 2, down = kDown;
    // THE CINEMA FRAME (a 3D cutscene on a wide monitor) shows only the part
    // between the black bars, 600 of 720 rows, enlarged: the corner is nearer
    // both ways (18 up puts the prompt at the same height of the screen as
    // elsewhere, above the version stamp).
    if (native::CinemaFrameShown()) half *= 600.0f / 720.0f, down = -18.0f;
    *s_out = 1.0f, *sx_out = 1.0f;
    *dx_out = (kMiddle + half - kMargin - kTextEnd) / canvas * 2.0f * ViewHalfWidth();
    *dy_out = -down / 480.0f * 2.0f * ViewHalfHeight();
    return true;
  }
  if (where == kBottomCentre) {
    const float s = Scale();
    if (s >= 0.999f) return false;
    *s_out = s, *sx_out = s, *dx_out = 0.0f;
    *dy_out = -ViewHalfHeight() * (1.0f - s);
    return true;
  }
  // The stretched kind: x times the picture's width over the game's 16:9
  // (around the screen's centre, x = 0 in the stack's output space).
  const float wide = widescreen::Wide();
  if (where == kStretchWide) {
    if (wide < 1.001f) return false;
    *s_out = 1.0f, *sx_out = wide, *dx_out = 0.0f, *dy_out = 0.0f;
    return true;
  }
  // The message bar in the game's 4:3 mode with players 3-4's corners up
  // (kMessageBarLift, hud_scale.h): moved up by kMessageBarLiftPx of a
  // 720-high picture (the card was 584..688 of 720, their health bars at
  // 650..680; photo 2026-12-14), a little more than the bars' height.
  if (where == kMessageBarLift) {
    // SPLIT SCREEN WITH HALF-HEIGHT VIEWS (2026-12-18, playtest: "cards
    // should be slightly sized down in split screen wide mode, since it
    // covers the screen under by a lot"): Top and Bottom, three players,
    // four players. The bottom view is only half the picture's height, and
    // the card (584..688 of a 720-high picture) took a third of it. Shrunk
    // to kSplitCardSize around its own bottom edge's middle (688 / 720 down,
    // x = 0), so the gap under it stays and it grows no closer to the view's
    // middle. Side by side (full-height halves): untouched.
    constexpr float kSplitCardSize = 0.75f, kCardBottomPx = 688.0f;
    if (split_screen::ViewCount() >= 2 && !(split_screen::ViewCount() == 2 && !split_screen::CurrentLayout().stacked)) {
      const float hh = ViewHalfHeight();
      const float anchor_y = hh - kCardBottomPx / 720.0f * 2.0f * hh;  // output space, y up
      *s_out = kSplitCardSize, *sx_out = kSplitCardSize, *dx_out = 0.0f;
      *dy_out = anchor_y * (1.0f - kSplitCardSize) + BossLiftPx() / 720.0f * 2.0f * hh;
      return true;
    }
    const float lift = MessageBarLiftPx();
    if (lift <= 0 || (split_screen::Active() && BossLiftPx() <= 0)) return false;
    *s_out = 1.0f, *sx_out = 1.0f, *dx_out = 0.0f;
    *dy_out = lift / 720.0f * 2.0f * ViewHalfHeight();
    return true;
  }
  // SPLIT SCREEN, a whole-screen drawing into a player's view (kWholeView).
  if (where >= kWholeView && where <= kWholeView + 3) {
    float vx0, vy0, vx1, vy1;
    if (!split_screen::ViewOfPlayer(where - kWholeView, vx0, vy0, vx1, vy1)) return false;
    const float hh = ViewHalfHeight();
    split_screen::Shape shape = split_screen::Shape::kQuarter;
    split_screen::ShapeOfPlayer(where - kWholeView, shape);
    const float scale = shape == split_screen::Shape::kQuarter ? 0.5f : 1.0f;  // halves and bands are crops
    *s_out = scale, *sx_out = scale;
    *dx_out = (vx0 + vx1) * 0.5f - 0.5f;
    *dy_out = (0.5f - (vy0 + vy1) * 0.5f) * 2.0f * hh;
    return true;
  }
  // SPLIT SCREEN, the side prompt into a player's view (kAnnouncementView):
  // the screen's anchor a = (left edge, the prompt's height) goes to the
  // view's left edge at the same share of the view's height, scaled like
  // that player's corner pieces: x' = S (x - a) + b.
  if (where >= kAnnouncementView && where <= kAnnouncementView + 3) {
    const int p = where - kAnnouncementView;
    float vx0, vy0, vx1, vy1;
    if (!split_screen::ViewOfPlayer(p, vx0, vy0, vx1, vy1)) return false;
    const float hw = ViewHalfWidth(), hh = ViewHalfHeight();
    const float ax = -hw, ay = AnnouncementY();
    const float share_down = (hh - ay) / (2.0f * hh);  // 0 top .. 1 bottom
    const float bx = vx0 - 0.5f;
    const float by = (0.5f - (vy0 + share_down * (vy1 - vy0))) * 2.0f * hh;
    split_screen::Shape shape = split_screen::Shape::kQuarter;
    split_screen::ShapeOfPlayer(p, shape);
    const float total = Scale() * split_screen::HudScaleFor(shape);
    // A little lower than the plain share: the corner pieces above it shrink
    // toward the view's corner, the prompt's own top stays where the share
    // puts it, and in a half-height view the key pictures touched the mojo
    // count (photo 2026-12-15): (1 - size) x 4 % of the picture's height.
    const float lower = (1.0f - total) * 0.04f * 2.0f * hh;
    *s_out = total, *sx_out = total;
    *dx_out = bx - total * ax;
    *dy_out = by - lower - total * ay;
    return true;
  }
  // SPLIT SCREEN, a conversation's "Skip" (kSkipView): its middle stands at
  // 71.5 % across and 88 % down the 16:9 screen (measured on a photo); there
  // in the view too, at the view's HUD size.
  if (where >= kSkipView && where <= kSkipView + 3) {
    const int p = where - kSkipView;
    float vx0, vy0, vx1, vy1;
    if (!split_screen::ViewOfPlayer(p, vx0, vy0, vx1, vy1)) return false;
    const float hw = ViewHalfWidth(), hh = ViewHalfHeight();
    constexpr float kAcross = 0.715f, kDown = 0.88f;
    const float ax = (kAcross - 0.5f) * 2.0f * hw, ay = (0.5f - kDown) * 2.0f * hh;
    // A view in the TOP half ends where the game's big messages stand ("New
    // Mission", 23..77 % across the whole screen): beside them there.
    // (Player 4's own HUD has their view's bottom right corner.) Elsewhere
    // the prompt ends at the view's right margin, like on the whole screen.
    const bool corner = p != 3 && !(vy1 <= 0.6f && vx1 < 0.6f);
    const float across = vy1 > 0.6f ? kAcross : 0.2f;
    // (lower in a corner: the subtitles, across all views, end at 88 %)
    const float by = (0.5f - (vy0 + (corner ? 0.92f : kDown) * (vy1 - vy0))) * 2.0f * hh;
    split_screen::Shape shape = split_screen::Shape::kQuarter;
    split_screen::ShapeOfPlayer(p, shape);
    const float total = split_screen::HudScaleFor(shape);
    // Its text's end: 77 % across the 16:9 screen (x 550), 5.5 points right of its middle.
    constexpr float kMiddleToEnd = 0.055f, kViewMargin = 0.03f;
    const float middle = corner ? vx1 - kViewMargin - total * kMiddleToEnd : vx0 + across * (vx1 - vx0);
    const float bx = middle - 0.5f;
    *s_out = total, *sx_out = total;
    *dx_out = bx - total * ax;
    *dy_out = by - total * ay;
    return true;
  }
  const float s = Scale();
  // SPLIT SCREEN (players/split_screen.h): a player's corner pieces go into
  // THEIR OWN view: shrunk toward the screen corner (HUD Size x the view's
  // share, split_screen::HudScaleFor), then moved to the same corner of the
  // player's view. In the stack's output space: x' = S (x - a) + b, a = the
  // screen corner, b = the view's corner.
  float vx0, vy0, vx1, vy1;
  if (where >= 0 && where <= 3 && split_screen::ViewOfPlayer(where, vx0, vy0, vx1, vy1)) {
    const float hw = ViewHalfWidth(), hh = ViewHalfHeight();
    const float ax = (where & 1) ? hw : -hw, ay = where >= 2 ? -hh : hh;
    // View area (0..1, y down) -> output space (x -0.5 .. 0.5, y up).
    const float bx = ((where & 1) ? vx1 : vx0) - 0.5f;
    const float by = (0.5f - (where >= 2 ? vy1 : vy0)) * 2.0f * hh;
    split_screen::Shape shape = split_screen::Shape::kQuarter;
    split_screen::ShapeOfPlayer(where, shape);
    const float total = s * split_screen::HudScaleFor(shape);
    *s_out = total, *sx_out = total;
    *dx_out = bx - total * ax;
    *dy_out = by - total * ay;
    return true;
  }
  // WIDESCREEN HUD "screen edges": the corner pieces (and the announcement,
  // on the left) move sideways by the room between the game's 16:9 edge and
  // the wide picture's edge; the top-centre ones stay.
  float shift = 0.0f;
  if (REXCVAR_GET(widescreen_hud) == 1 && where != kTopCentre) {
    const float room = 0.5f - ViewHalfWidth();
    shift = where == kAnnouncement ? -room : (where & 1) ? room : -room;
  }
  if (where == kAnnouncement) shift += s * AnnouncementFix();  // placed for another canvas width
  // SPLIT SCREEN, the top centre (the pocketed titan's display, 2026-12-15
  // playtest: "the stored mutant didn't size down"): at the views' HUD size
  // (the top view's shape: a band top and bottom, a half side by side,
  // quarters), like the corner pieces around it. Still toward the screen's
  // top centre (one pocket for everyone).
  float top_s = s;
  if (where == kTopCentre && split_screen::ViewCount() >= 2) {
    const split_screen::Layout& l = split_screen::CurrentLayout();
    top_s = s * split_screen::HudScaleFor(split_screen::ViewShape(split_screen::ViewCount(), 0, l));
  }
  if (where == kTopCentre && top_s < 0.999f) {
    const float ay = ViewHalfHeight();
    *s_out = top_s, *sx_out = top_s;
    *dx_out = 0.0f;
    *dy_out = ay * (1.0f - top_s);
    return true;
  }
  if (s >= 0.999f && shift == 0.0f) return false;
  // The anchor in the stack's OUTPUT space (x -0.5 .. 0.5 across the
  // picture, y -0.28 .. 0.28 bottom to top at 16:9: see ViewHalf*).
  float ax = 0.0f, ay = 0.0f;
  if (where == kTopCentre) {
    ay = ViewHalfHeight();
  } else if (where == kAnnouncement) {
    ax = -ViewHalfWidth(), ay = AnnouncementY();
  } else {
    ax = (where & 1) ? ViewHalfWidth() : -ViewHalfWidth();
    ay = where >= 2 ? -ViewHalfHeight() : ViewHalfHeight();
  }
  *s_out = s, *sx_out = s;
  *dx_out = ax * (1.0f - s) + shift;
  *dy_out = ay * (1.0f - s);
  return true;
}

bool Push(PPCContext& ctx, uint8_t* base, int where) {
  float s, sx, dx, dy;
  if (!CornerMove(where, &s, &sx, &dx, &dy)) return false;
  const uint32_t helper = Read32(base, kHelperGlobal);
  if (!helper) return false;
  const uint32_t context = Read32(base, helper);
  if (!context) return false;
  if (!g_matrix) g_matrix = rex::system::kernel_memory()->SystemHeapAlloc(64);
  if (!g_matrix) return false;
  CallContext(ctx, base, context, kSlotPush);
  // top' = top x C, C = scale (sx, s) then move by (dx, dy) (row vectors,
  // translation in row 3: v' = v . top . C). For an affine top only columns
  // 0-1 change: x sx / s, and row 3 also + the move.
  const uint32_t top = CallContext(ctx, base, context, kSlotGetTop);
  if (!top) return true;  // pushed: still popped
  float m[16];
  for (int i = 0; i < 16; ++i) m[i] = ReadFloat(top + 4 * i);
  for (int row = 0; row < 4; ++row) {
    m[row * 4 + 0] *= sx;
    m[row * 4 + 1] *= s;
  }
  m[12] += dx * m[15];
  m[13] += dy * m[15];
  for (int i = 0; i < 16; ++i) WriteFloat(g_matrix + 4 * i, m[i]);
  CallContext(ctx, base, context, kSlotLoad, g_matrix);  // copies + marks the transforms dirty
  return true;
}

void Pop(PPCContext& ctx, uint8_t* base) {
  const uint32_t helper = Read32(base, kHelperGlobal);
  if (!helper) return;
  if (const uint32_t context = Read32(base, helper)) CallContext(ctx, base, context, kSlotPop);
}

void NoteText(uint32_t text, int player) {
  if (!text) return;
  const auto now = Clock::now();
  Noted* free_slot = nullptr;
  for (size_t i = 0; i < g_text_count; ++i) {
    if (g_texts[i].text == text) {
      g_texts[i] = {text, player, now};
      return;
    }
    if (!free_slot && !Fresh(g_texts[i], now)) free_slot = &g_texts[i];
  }
  if (free_slot) *free_slot = {text, player, now};
  else if (g_text_count < g_texts.size()) g_texts[g_text_count++] = {text, player, now};
}

int WhereOfText(uint32_t text) {
  const auto now = Clock::now();
  for (size_t i = 0; i < g_text_count; ++i) {
    if (g_texts[i].text == text) return Fresh(g_texts[i], now) ? g_texts[i].where : kNone;
  }
  return kNone;
}

void ShowTestParts(PPCContext& ctx, uint8_t* base, int what) {
  const uint32_t uber = Read32(base, 0x8259B190);
  const uint32_t fe = uber ? Read32(base, uber + 52) : 0;
  if (!fe) return;
  if (what & kTestCounter) {
    // A counter named "porttest", icon frame 7 (HUD_Icon_Prop: the purple
    // wrench), 0 of 6; shown for 10 s. Adding twice is harmless (the add
    // looks the name up first).
    static uint32_t name = 0;
    if (!name) name = rex::system::kernel_memory()->SystemHeapAlloc(8);
    if (name) {
      scrooby::Call(__imp__sub_8236ACB8, ctx, base, name, scrooby::GuestAscii("porttest"));
      const PPCContext saved = ctx;
      ctx.r3.u64 = fe + 1628, ctx.r4.u64 = name, ctx.r5.u64 = 7, ctx.r6.u64 = 6, ctx.r7.u64 = 0;
      __imp__sub_8225C520(ctx, base);
      ctx = saved;
      ctx.r3.u64 = fe + 1628, ctx.r4.u64 = name, ctx.r5.u64 = 1, ctx.f1.f64 = 10.0;
      __imp__sub_8225C7E8(ctx, base);
      ctx = saved;
    }
  }
  if (what & kTestTimer) {
    if (const uint32_t timer = Read32(base, fe + 260)) {
      WriteFloat(timer + 12, 30.0f);  // seconds left
      uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(timer + 16);
      p[0] = p[1] = p[2] = p[3] = 0xFF;  // last whole second shown: none (-1)
      scrooby::Call(__imp__sub_8226EC40, ctx, base, timer);
      // Shown (CFrontendElement slot 5 sub_8225F0F0 = set +4 bit 0x40): the
      // update slides it in only then; the objectives normally do this.
      *rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(timer + 4) |= 0x40;
    }
  }
  if (what & kTestAnnouncement) {
    const uint32_t a = fe + 72;
    if (const uint32_t text = Read32(base, a + 12)) {
      // (In Arabic: joined letters, a dot under a neighbour's arm, digits;
      // the words that showed gaps in a playtest, findings/75 s.6.)
      scrooby::SetText(ctx, base, text,
                       arabic::Running() ? arabic::Shape(u"اكتملت المهمة 774") : std::u16string(u"Attack TEST"));
      WriteFloat(a + 16, 8.0f);  // seconds shown
    }
  }
  REXLOG_INFO("HUD: test parts shown ({})", what);
}

}  // namespace hud_scale

// The collectable counter's set-up: the same (g_collectables_width).
extern "C" REX_FUNC(__imp__sub_8225C0B0);
extern "C" REX_FUNC(sub_8225C0B0) {
  __imp__sub_8225C0B0(ctx, base);
  hud_scale::g_collectables_width = widescreen::GameCanvasWidth();
}

// The announcement's set-up (r3 = its object; see g_announcement_width): the
// canvas width it placed the text for.
extern "C" REX_FUNC(__imp__sub_8225B5E8);
extern "C" REX_FUNC(sub_8225B5E8) {
  __imp__sub_8225B5E8(ctx, base);
  hud_scale::g_announcement_width = widescreen::GameCanvasWidth();
}
