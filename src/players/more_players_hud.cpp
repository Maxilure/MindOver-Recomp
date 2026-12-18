// =============================================================================
// players/more_players_hud.cpp -- a HUD for players 3 and 4 (findings/26 s.18)
// =============================================================================
//
// WHAT: the original HUD has one corner per player: player 1 top left, player
// 2 top right (portrait, health and special bars, mojo count, the combo
// multiplier, and "Join Game" while the player isn't in). With three or four
// local players, player 3 gets the same set bottom left and player 4 bottom
// right. With two players nothing changes (none of this runs).
//
// HOW THE GAME BUILDS IT (found 2026-10-04):
//   * The HUD controller (constructor sub_8226A690, 24 bytes: +8 another
//     element, +12 / +16 the two displays, +20 a 0/1 setting) makes ONE
//     CHealthDisplay per player (vtable 0x8203AFC4, 284 bytes, constructor
//     sub_822678F8(this, player): the player number at +144). Its methods loop
//     over the two displays (virtual slots 0 delete, 1 set up, 2, 3 update with
//     the frame time, 4 draw, 5 show / hide, 6 "wants to draw").
//   * A display's set-up (slot 1, sub_82267B18) finds its parts BY NAME, from
//     two-entry tables of name objects indexed by +144: the "Join Game" page
//     InGame_CoOp_PlayerN (texts Message, Button), and the texts
//     MojoMultiplierPlayerN, MojoMultiplierFXPlayerN, MojoCountPlayerN of the
//     page InGame. Then it sets its BASE POSITION: x at +252 (player 1 left,
//     player 2 right, from the screen width), y at +256 (456, the top: y counts
//     up from the bottom of a 640 x 480 screen) and a mirror factor at +260
//     (+1 player 1, -1 player 2). Everything it draws (bars, portrait, icons)
//     and the texts it moves are placed relative to these three numbers.
//
// WHAT THIS MODULE DOES:
//   1. A data patch (data/data_patcher.h) adds to every in-game menus package
//      (each one holding InGame.prj): copies of player 1's texts named
//      ...Player3 and of player 2's named ...Player4 in the page InGame, the
//      pages InGame_CoOp_Player3 / 4 (copies of 1 / 2, moved down) and those two
//      pages in the screen InGame.scr. Copies keep their sizes: only a digit
//      changes in each name.
//   2. The controller makes displays for players 3-4 and runs every one of its
//      loops over them too (wrappers below).
//   3. Their set-up gets the ...Player3 / 4 names (4 midasm hooks) and a base
//      position at the bottom: player 3 = player 1's x and mirror, player 4 =
//      player 2's, y from the layout below.
//   4. THE LAYOUT: players 3-4's HUD is players 1-2's MIRRORED top to bottom,
//      computed from player 1's base y and the measured shape of the HUD
//      (section "Layout"), not hand-tuned offsets.
// =============================================================================
#include "../debug/ghost_watch.h"
#include "more_players_hud.h"
#include "outfits.h"
#include "../ui/hud_hide.h"
#include "more_players.h"
#include "../ui/hud_scale.h"
#include "../native/widescreen.h"
#include "players_setup.h"
#include "../input/prompt_icons.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "cheats/cheats.h"
#include "data/data_patcher.h"
#include "data/pure3d.h"

extern "C" REX_FUNC(__imp__sub_8227E890);  // the game's operator new (r3 = size)
extern "C" REX_FUNC(__imp__sub_822678F8);  // CHealthDisplay constructor (this, player)
extern "C" REX_FUNC(__imp__sub_8236ACB8);  // name object (r3 = 8 bytes) from a C string (r4)

namespace more_players_hud {
namespace {

constexpr float kTopY = 456.0f;              // players 1-2's base y (sub_82265BB0)
constexpr uint32_t kTopBaseYConstant = 0x82047014;  // the float sub_82265BB0 returns
constexpr float kJoinTextY = 385.0f;         // "Join Game" texts of players 1-2 (pages)
constexpr uint32_t kDisplaySize = 284;       // sub_8226A690 allocates 284 per display
constexpr uint32_t kDisplayPlayer = 144, kDisplayX = 252, kDisplayY = 256, kDisplayMirror = 260;
constexpr uint32_t kControllerDisplays = 12;  // controller +12 / +16

// --- guest memory helpers ------------------------------------------------------
uint8_t* Guest(uint32_t a) { return rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a); }
uint32_t Read32(uint32_t a) {
  const uint8_t* p = Guest(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Write32(uint32_t a, uint32_t v) {
  uint8_t* p = Guest(a);
  p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}
float ReadFloat(uint32_t a) { const uint32_t b = Read32(a); float f; std::memcpy(&f, &b, 4); return f; }
void WriteFloat(uint32_t a, float f) { uint32_t b; std::memcpy(&b, &f, 4); Write32(a, b); }

uint32_t CallGame(void (*function)(PPCContext&, uint8_t*), PPCContext& ctx, uint8_t* base,
                  uint32_t r3, uint32_t r4 = 0, uint32_t r5 = 0) {
  const PPCContext saved = ctx;
  ctx.r3.u64 = r3; ctx.r4.u64 = r4; ctx.r5.u64 = r5;
  function(ctx, base);
  const uint32_t result = ctx.r3.u32;
  ctx = saved;
  return result;
}
// A virtual method of a game object (vtable at +0, slot n), r4 / f1 as given.
uint32_t CallVirtual(PPCContext& ctx, uint8_t* base, uint32_t object, int slot, uint32_t r4 = 0,
                     double f1 = 0) {
  const uint32_t target = Read32(Read32(object) + 4 * slot);
  PPCFunc* function = rex::runtime::ResolveIndirectFunction(target);
  if (!function) return 0;
  const PPCContext saved = ctx;
  ctx.r3.u64 = object; ctx.r4.u64 = r4; ctx.f1.f64 = f1;
  function(ctx, base);
  const uint32_t result = ctx.r3.u32;
  ctx = saved;
  return result;
}

// --- the HUD's corners after a 4:3 <-> 16:9 switch (2026-12-14) ------------------
// The corner helpers (left x sub_82265AE8, right x sub_82265B48) answer from
// the VISIBLE CANVAS WIDTH, sub_820C4D60: 853.3 when xnDisplay +1656 bit 0x40
// ("the TV is widescreen") is set, 640 for the game's own 4:3 TV mode
// (native/widescreen.cpp Aspect Ratio "4:3"). Left x = 0.05 W - 0.5 (W - 640)
// = 320 - 0.45 W (0x8201F41C = 0.05, 0x8201EF7C = 0.5), right = 640 - left.
// The displays' set-up (sub_82267B18) and the counter prompts' (sub_8225E3E8)
// ask them ONCE, when the level's HUD is built: a level started at 16:9 kept
// its corners 96 units out (x -64 instead of 32) after a switch to 4:3, the
// portrait half off the 4:3 picture (playtest 2026-12-14; a test that STARTED
// in 4:3 looked right). Now the corners move by the width's change when it
// flips: left by -0.45 dW, right by +0.45 dW (a corner's side = its x against
// the canvas centre 320).
float CanvasWidth() { return widescreen::GameCanvasWidth(); }
// How far a corner piece at x moves when the canvas goes from `from` to `to` wide.
float CornerShift(float x, float from, float to) {
  const float left = -0.45f * (to - from);
  return x < 320.0f ? left : -left;
}

// --- the names of players 3-4's parts -------------------------------------------
// Kinds, in the order of their hooks in the set-up.
enum Kind { kCoOpPage, kMultiplier, kMultiplierFx, kMojoCount, kCounterButton, kKinds };
constexpr const char* kNameFormat[kKinds] = {"InGame_CoOp_Player%d", "MojoMultiplierPlayer%d",
                                             "MojoMultiplierFXPlayer%d", "MojoCountPlayer%d",
                                             "CounterButtonPlayer%d"};
// Guest memory: per kind and player 3-4 an 8-byte name object, then the strings.
uint32_t g_names = 0;  // 0 = not made yet
bool g_names_made = false;
uint32_t NameObject(int kind, int player) { return g_names + 8 * (2 * kind + (player - 2)); }

void MakeNames(PPCContext& ctx, uint8_t* base) {
  if (g_names_made) return;
  g_names = rex::system::kernel_memory()->SystemHeapAlloc(512);
  if (!g_names) return;
  std::memset(Guest(g_names), 0, 512);
  uint32_t text = g_names + 8 * 2 * kKinds;
  for (int kind = 0; kind < kKinds; ++kind) {
    for (int player = 2; player < 4; ++player) {
      char s[40];
      std::snprintf(s, sizeof(s), kNameFormat[kind], player + 1);
      std::memcpy(Guest(text), s, std::strlen(s) + 1);
      CallGame(__imp__sub_8236ACB8, ctx, base, NameObject(kind, player), text);
      text += uint32_t(std::strlen(s) + 1 + 3) & ~3u;
    }
  }
  g_names_made = true;
}

// --- the displays of players 3-4, per HUD controller ----------------------------
std::map<uint32_t, std::vector<uint32_t>> g_extra;  // controller -> displays of players 3..N
// controller -> the canvas width its displays' corners were set up for
// (CanvasWidth above; FollowCanvasWidth below).
std::map<uint32_t, float> g_corner_width;
uint32_t g_player2_display = 0;                     // for player 4's x (the last controller made)

// --- Layout ----------------------------------------------------------------------
// Players 1-2's HUD hangs from the TOP of the screen: portrait, the bars beside
// its upper half (health, then the titan's special bar under it), the combo
// multiplier over the portrait's lower edge and the mojo count under it.
// Players 3-4 sit at the BOTTOM, so they get the same HUD mirrored top to
// bottom, each part around the PORTRAIT'S CENTRE, keeping its own inside
// order (digits stay upright, icons the right way up):
//   * the portrait as far from the bottom edge as player 1's is from the top;
//   * the bars as far above the portrait's lower edge as player 1's are
//     under its upper edge, the special bar above health;
//   * the count above the portrait, as far from it as player 1's is below,
//     the multiplier over the portrait's upper edge.
// (A first version used fixed shifts with the special bar lifted above
// health: its icon met the health icon, the count sat on the portrait.)
//
// Shapes, measured on 1280 x 720 captures of player 1's HUD (2026-10-05;
// 1 HUD unit = 1.5 px vertically), as distances BELOW the display's base y
// (+256; y counts up from the bottom of a 480-unit screen):
constexpr float kScreenHeight = 480.0f;
constexpr float kPortraitTop = 12.0f, kPortraitBottom = 71.33f;  // the ring, outer edge
// mirroring a part spanning [a, b] below the base around the portrait's
// centre gives [S - b, S - a]: it moves by S - (a + b) (down if positive)
constexpr float kMirrorSum = kPortraitTop + kPortraitBottom;
// the bars WITH their icons (the cross / bolt stick out past the bars; the
// bolt starts where the cross ends):
constexpr float kHealthTop = 9.33f, kHealthBottom = 26.67f;
constexpr float kSpecialTop = 26.67f, kSpecialBottom = 46.67f;
// the texts' glyphs: count 130-151 px; the multiplier's anchor is 25 units
// (115 - 90, the set-up's constants 0x82506C20 / 0x82506C10) above it
constexpr float kCountTop = 86.67f, kCountBottom = 100.67f;
constexpr float kMultiplierTop = kCountTop - 25.0f, kMultiplierBottom = kCountBottom - 25.0f;

// THE COMBO METER (CComboCounter, more_players_frontend.cpp): the game puts
// it at y 200 (the constant at 0x82506B78), mid-screen, far from its player's
// HUD. With 3-4 players it moves next to the HUD: centred this far below
// player 1's base y = the mojo count's lower edge, a small gap, then the
// meter's half size at rest (its draw sub_8225D570: scale +3116 x 1.2
// (0x82020C28) x 32 (0x8201F538) = 38.4; it pops bigger on each hit).
constexpr float kComboGap = 8.0f, kComboHalfSize = 38.4f;
constexpr float kComboBelowBase = kCountBottom + kComboGap + kComboHalfSize;

// Players 1-2's base y: what the set-up stores at +256, i.e. what
// sub_82265BB0 returns, the float at 0x82047014 (456; a constant, read from
// the game rather than assumed).
// NOT player 1's display: the data patch (the "Join Game" pages' text y)
// runs while a level loads, when that display either doesn't exist, isn't
// set up yet (+256 still 0: players 3-4's "Join Game" / "Please Wait" texts
// landed at y 492, off the top of the 480-unit screen, so a dropped-out
// player 3's countdown ran unseen; found 2026-10-06) or was freed with the
// previous level's HUD.
float TopBaseY() {
  const float y = ReadFloat(kTopBaseYConstant);
  return y > 0.0f && y <= kScreenHeight ? y : kTopY;
}
// Players 3-4's base y: player 1's mirrored (the portrait's top gap becomes
// its bottom gap).
float BottomBaseY() { return kScreenHeight - TopBaseY() + kMirrorSum; }
// How far down a part spanning [top, bottom] below the base moves when mirrored.
constexpr float MirrorShift(float top, float bottom) { return kMirrorSum - (top + bottom); }

std::vector<uint32_t>* ExtraOf(uint32_t controller) {
  auto it = g_extra.find(controller);
  return it == g_extra.end() ? nullptr : &it->second;
}

}  // namespace

// Players 1-2 under their HUD; players 3-4 the same mirrored top to bottom
// (the HUD's mirror is y -> 480 - y, see BottomBaseY).
float ComboMeterY(int player) {
  const float top = TopBaseY() - kComboBelowBase;
  return player < 2 ? top : kScreenHeight - top;
}

// =============================================================================
// 1. The data patch
// =============================================================================
namespace {
using pure3d::Bytes;
using pure3d::Chunk;

// A copy of a chunk with the last character of its name changed (names keep
// their length, so every size stays the same).
Bytes Renamed(const Bytes& d, const Chunk& c, char digit) {
  Bytes out = pure3d::Copy(d, c);
  const size_t length = out[12];
  const std::string_view name(reinterpret_cast<const char*>(&out[13]), length);
  const size_t end = name.find('\0') == std::string_view::npos ? length : name.find('\0');
  // the digit sits right before ".pag" for pages, at the end for texts
  size_t at = std::string_view(name.data(), end).rfind(".pag");
  at = at == std::string_view::npos ? end - 1 : at - 1;
  out[13 + at] = uint8_t(digit);
  return out;
}

// A text chunk's y (the third u32 after its name: ?, x, y, w, h), little-endian.
void SetTextY(Bytes& chunk, int32_t y) {
  const size_t at = 12 + 1 + chunk[12] + 8;
  for (int i = 0; i < 4; ++i) chunk[at + i] = uint8_t(uint32_t(y) >> (8 * i));
}

// The page `page` with each child of its first layer passed through `edit`
// (which appends what it wants to `layer_children`).
template <typename Edit>
Bytes EditLayer(const Bytes& d, const Chunk& page, Edit edit) {
  Bytes page_children;
  for (const Chunk& layer : pure3d::ChildrenOf(d, page)) {
    if (layer.id != 0x18020) {
      const Bytes copy = pure3d::Copy(d, layer);
      page_children.insert(page_children.end(), copy.begin(), copy.end());
      continue;
    }
    Bytes layer_children;
    for (const Chunk& element : pure3d::ChildrenOf(d, layer)) edit(element, layer_children);
    const Bytes new_layer = pure3d::WithChildren(d, layer, layer_children);
    page_children.insert(page_children.end(), new_layer.begin(), new_layer.end());
  }
  return pure3d::WithChildren(d, page, page_children);
}

bool PatchHud(const Bytes& host, Bytes* out) {
  Chunk root;
  std::vector<Chunk> top;
  if (!pure3d::Parse(host, &root, &top)) return false;
  const auto project = std::find_if(top.begin(), top.end(), [&](const Chunk& c) {
    return c.id == pure3d::kChunkProject && pure3d::NameOf(host, c) == "InGame.prj";
  });
  if (project == top.end()) return false;
  const float bottom = BottomBaseY();
  const int32_t join_y = int32_t(bottom - (TopBaseY() - kJoinTextY));
  // Copies only for the players there are (digit '3' / '4'). A copy nobody
  // sets up keeps its authored state: with --local_players=3, player 4's
  // CounterButtonPlayer4 (copy of player 2's counter prompt text, the Y of a
  // titan's dodge-counter; font Titans_Small = button glyphs), never set up,
  // stood on screen bottom right with its authored text: a red crossed-out B
  // (found 2026-10-06 from a screenshot; drawn by the front end's page draw).
  const auto wanted = [](char digit) { return digit - '1' < more_players::LocalPlayerCount(); };
  Bytes children;
  bool page_done = false, coop_done = false, screen_done = false;
  for (const Chunk& k : pure3d::ChildrenOf(host, *project)) {
    const std::string_view name = pure3d::NameOf(host, k);
    Bytes chunk;
    if (k.id == pure3d::kChunkPage && name == "InGame.pag") {
      // the texts of players 1-2 + copies for players 3 (of 1's) and 4 (of 2's)
      chunk = EditLayer(host, k, [&](const Chunk& e, Bytes& layer) {
        const Bytes copy = pure3d::Copy(host, e);
        layer.insert(layer.end(), copy.begin(), copy.end());
        const std::string_view text = pure3d::NameOf(host, e);
        for (const char* stem : {"MojoCountPlayer", "MojoMultiplierPlayer", "MojoMultiplierFXPlayer",
                                 "CounterButtonPlayer"}) {
          for (char from : {'1', '2'}) {
            if (text == std::string(stem) + from && wanted(from == '1' ? '3' : '4')) {
              const Bytes extra = Renamed(host, e, from == '1' ? '3' : '4');
              layer.insert(layer.end(), extra.begin(), extra.end());
            }
          }
        }
      });
      page_done = true;
    } else if (k.id == pure3d::kChunkScreen && name == "InGame.scr") {
      // + "InGame_CoOp_Player3.pag", "...4.pag" (count at name field + 4)
      chunk = pure3d::Copy(host, k);
      const size_t count_at = 12 + 1 + chunk[12] + 4;
      uint32_t count = pure3d::Le32(&chunk[count_at]);
      for (char digit : {'3', '4'}) {
        if (!wanted(digit)) continue;
        const std::string page = std::string("InGame_CoOp_Player") + digit + ".pag";
        chunk.push_back(0x18);  // field length 24: the name, NUL padded
        for (size_t i = 0; i < 24; ++i) chunk.push_back(i < page.size() ? uint8_t(page[i]) : 0);
        ++count;
      }
      for (int i = 0; i < 4; ++i) chunk[count_at + i] = uint8_t(count >> (8 * i));
      const uint32_t size = uint32_t(chunk.size());
      for (int i = 0; i < 4; ++i) chunk[4 + i] = chunk[8 + i] = uint8_t(size >> (8 * i));
      screen_done = true;
    } else {
      chunk = pure3d::Copy(host, k);
    }
    children.insert(children.end(), chunk.begin(), chunk.end());
    // after each player 1-2 "Join Game" page: its copy for player 3 / 4, moved down
    for (char from : {'1', '2'}) {
      if (k.id == pure3d::kChunkPage && name == std::string("InGame_CoOp_Player") + from + ".pag" &&
          wanted(from == '1' ? '3' : '4')) {
        Bytes renamed = Renamed(host, k, from == '1' ? '3' : '4');
        Chunk copy_chunk{0, k.id, k.data_size, k.total_size};
        const Bytes moved = EditLayer(renamed, copy_chunk, [&](const Chunk& e, Bytes& layer) {
          Bytes element = pure3d::Copy(renamed, e);
          if (e.id == 0x18023) SetTextY(element, join_y);  // texts Message, Button
          layer.insert(layer.end(), element.begin(), element.end());
        });
        children.insert(children.end(), moved.begin(), moved.end());
        coop_done = true;
      }
    }
  }
  if (!page_done || !coop_done || !screen_done) {
    REXLOG_WARN("More players: the in-game HUD package isn't as expected (page {}, join pages {}, screen {})",
                page_done, coop_done, screen_done);
    return false;
  }
  Bytes body;
  for (const Chunk& c : top) {
    const Bytes chunk = &c == &*project ? pure3d::WithChildren(host, c, children) : pure3d::Copy(host, c);
    body.insert(body.end(), chunk.begin(), chunk.end());
  }
  *out = pure3d::WithChildren(host, root, body);
  return true;
}
}  // namespace

void Register() {
  if (more_players::LocalPlayerCount() <= 2) return;
  data_patcher::Register("HUD for players 3-4", data_patcher::kCategoryFrontend, "", PatchHud);
}

}  // namespace more_players_hud

using namespace more_players_hud;

// =============================================================================
// 2. The controller's displays of players 3-4
// =============================================================================
extern "C" REX_FUNC(__imp__sub_8226A690);
extern "C" REX_FUNC(__imp__sub_8226A770);
extern "C" REX_FUNC(__imp__sub_8226A800);
extern "C" REX_FUNC(__imp__sub_8226A8A8);
extern "C" REX_FUNC(__imp__sub_8226A908);
extern "C" REX_FUNC(__imp__sub_8226A998);
extern "C" REX_FUNC(__imp__sub_8226AA48);
extern "C" REX_FUNC(__imp__sub_8226AC58);
extern "C" REX_FUNC(__imp__sub_82268550);
extern "C" REX_FUNC(__imp__sub_82269450);
extern "C" REX_FUNC(__imp__sub_82269460);
extern "C" REX_FUNC(__imp__sub_82269470);

// Constructor (r3 = controller): the original makes players 1-2's displays.
extern "C" REX_FUNC(sub_8226A690) {
  const uint32_t controller = ctx.r3.u32;
  __imp__sub_8226A690(ctx, base);
  const int n = more_players::LocalPlayerCount();
  if (n <= 2) return;
  MakeNames(ctx, base);
  g_player2_display = Read32(controller + kControllerDisplays + 4);
  std::vector<uint32_t>& extra = g_extra[controller];
  for (int p = 2; p < n; ++p) {
    const uint32_t display = CallGame(__imp__sub_8227E890, ctx, base, kDisplaySize);
    if (!display) break;
    CallGame(__imp__sub_822678F8, ctx, base, display, uint32_t(p));
    extra.push_back(display);
  }
  REXLOG_INFO("More players: HUD for {} more players", extra.size());
  ctx.r3.u64 = controller;
}
// Destructor body: players 3-4's displays go too (slot 0 with "delete" = 1).
extern "C" REX_FUNC(sub_8226A770) {
  const uint32_t controller = ctx.r3.u32;
  if (auto* extra = ExtraOf(controller)) {
    for (uint32_t display : *extra) CallVirtual(ctx, base, display, 0, 1);
    g_extra.erase(controller);
  }
  g_corner_width.erase(controller);
  __imp__sub_8226A770(ctx, base);
}
// Set up (slot 1 of each) + show (slot 5 with 1).
extern "C" REX_FUNC(sub_8226A800) {
  const uint32_t controller = ctx.r3.u32;
  __imp__sub_8226A800(ctx, base);
  g_corner_width[controller] = CanvasWidth();  // what the set-ups just asked
  if (auto* extra = ExtraOf(controller)) {
    for (uint32_t d : *extra) CallVirtual(ctx, base, d, 1);
    for (uint32_t d : *extra) CallVirtual(ctx, base, d, 5, 1);
    more_players_frontend::SetUpInGame(ctx, base);  // their counter prompts (the page is in now)
  }
}
// Slot 2 of each.
extern "C" REX_FUNC(sub_8226A8A8) {
  const uint32_t controller = ctx.r3.u32;
  __imp__sub_8226A8A8(ctx, base);
  if (auto* extra = ExtraOf(controller)) for (uint32_t d : *extra) CallVirtual(ctx, base, d, 2);
}
// A display's state machine (sub_82268660, state at +148): 2 = steady; when its
// bound character (+128) is no longer the player's, 3-4 fade it out, 5 BINDS
// the player's titan or Crash (sub_82268D60: +128 = it, +132 = a pointer to its
// variable 18, the health float), 6, then 1 sweeps it in reading *(+132).
// Players 1-2's characters are back the moment a respawn makes them; players
// 3-4's come with OUR spawn events a few frames later, so state 5 bound
// nothing: +132 = 0 and state 1 read address 0 = crash (2026-10-17: player 1
// switched Carbon Crash -> Coco in the outfit chest = a respawn of everyone,
// with 4 players). Now a display in state 5 WAITS while its player has no
// character and no titan, and one that got bound to nothing anyway goes back
// to 5.
constexpr uint32_t kDisplayState = 148, kDisplayHealth = 132;
bool DisplayWaits(uint32_t d) {
  const uint32_t state = Read32(d + kDisplayState);
  if ((state == 1 || state == 2) && !Read32(d + kDisplayHealth)) Write32(d + kDisplayState, 5);
  if (Read32(d + kDisplayState) != 5) return false;
  const int p = int(Read32(d + kDisplayPlayer));
  return !more_players::CharacterOfPlayer(p) && !more_players::TitanOfPlayer(p);
}

// Update (slot 3 with the frame time f1), while the controller is on (+4 bit 0x80).
extern "C" REX_FUNC(sub_8226A908) {
  const uint32_t controller = ctx.r3.u32;
  const double dt = ctx.f1.f64;
  __imp__sub_8226A908(ctx, base);
  if (!(*Guest(controller + 4) & 0x80)) return;
  if (auto* extra = ExtraOf(controller)) {
    for (uint32_t d : *extra) {
      if (!DisplayWaits(d)) CallVirtual(ctx, base, d, 3, 0, dt);
    }
  }
}
// Draw: slot 4 of each that says yes to slot 6. Nothing while the cheat menu
// hides the HUD (cheats/cheats.h).
namespace more_players_frontend {
uint32_t ObjectOf(int kind, uint32_t front_end, int player);  // more_players_frontend.cpp
}
void UpdateCounterLayout(PPCContext& ctx, uint8_t* base);  // below (counter prompts)
void FollowCounterWidth(PPCContext& ctx, uint8_t* base);   // below (counter prompts)
// The canvas width changed since this controller's set-up (a 4:3 <-> 16:9
// switch in play): every display's base x moves by the corner shift. The
// display draws everything from +252 each frame (bars, portrait, icons, the
// combo meter beside it: sub_8225D798 reads it too).
// THE TEXTS TOO (2026-12-15, playtest: after 4:3 -> 16:9 the mojo count
// stood beside the portrait instead of under it): the display's texts on the
// page InGame (multiplier +36, its effect +48, mojo count +84) are placed ONCE
// by its set-up into their POSITION (+92 x, in HUD units x the constant at
// 0x8204701C; more_players_hud's set-up wrapper below explains why the
// position, not the matrix): moved by the same shift. The count is shown at
// 0.9 around its centre (a scale in its matrix, set by the set-up around the
// OLD place): redone around the new one, as the set-up does it.
extern "C" REX_FUNC(__imp__sub_82370A58);  // Scrooby element: transform matrix = identity
extern "C" REX_FUNC(__imp__sub_82371198);  // Scrooby element: scale f1 around its centre
constexpr uint32_t kTextX = 92;
constexpr uint32_t kTextUnits = 0x8204701C;     // (kHudUnitScale below)
constexpr uint32_t kCountRestSize = 0x8201F594;  // (kCountRestScale below)
void FollowCanvasWidth(PPCContext& ctx, uint8_t* base, uint32_t controller) {
  const auto it = g_corner_width.find(controller);
  if (it == g_corner_width.end()) return;
  const float now = CanvasWidth();
  if (now == it->second) return;
  std::vector<uint32_t> displays = {Read32(controller + kControllerDisplays),
                                    Read32(controller + kControllerDisplays + 4)};
  if (auto* extra = ExtraOf(controller)) displays.insert(displays.end(), extra->begin(), extra->end());
  for (uint32_t d : displays) {
    if (!d) continue;
    const float x = ReadFloat(d + kDisplayX);
    const float shift = CornerShift(x, it->second, now);
    WriteFloat(d + kDisplayX, x + shift);
    for (const uint32_t field : {36u, 48u, 84u}) {
      const uint32_t element = Read32(d + field);
      if (!element) continue;
      WriteFloat(element + kTextX, ReadFloat(element + kTextX) + shift * ReadFloat(kTextUnits));
    }
    if (const uint32_t count = Read32(d + 84)) {
      CallGame(__imp__sub_82370A58, ctx, base, count);
      const PPCContext saved = ctx;
      ctx.r3.u64 = count;
      ctx.f1.f64 = ReadFloat(kCountRestSize);
      __imp__sub_82371198(ctx, base);
      ctx = saved;
    }
  }
  REXLOG_INFO("More players: HUD corners moved for a canvas {:.1f} -> {:.1f} units wide",
              it->second, now);
  it->second = now;
}
// --- every player's HUD face in their fur colour (2026-12-18) -----------------------
// The display's face is its +0x7C, a texture its set-up (sub_82267B18) looks
// up by name key from the player's outfit (Crash, Crash as a mask = Aku Aku,
// Coco, Coco as a mask) and the draw (sub_8226A160) puts in the portrait ring;
// a titan's own face replaces it while riding. Every frame, a display showing
// the game's plain Crash face ("MugshotCrash.tga") or one of ours gets the face
// of its player's fur colour (outfits::FurColourOf: Carbon, Ruby, Topaz, Jade,
// Sapphire, Amethyst, Rose Quartz; the plain one for orange Crash), so a
// chest pick in play shows at once and every other face (titans, Aku Aku,
// Coco) is left alone. The copies are added to the in-game menus packages by
// outfits.cpp (PatchPortraits); a level whose package has none: the plain face.
// Lookups by the game's own name keys (sub_8236ACB8 builds one, sub_820D88D0(4,
// &key) finds loaded data, sub_820D8860 = the set-up's reference-counted assign).
REXCVAR_DEFINE_BOOL(hud_portrait_colours, true, "CrashMoM",
                    "Each player's HUD face (the round Crash portrait) in the fur colour of their outfit "
                    "(Carbon, Ruby, Topaz...); off = the game's orange face for every Crash");
extern "C" REX_FUNC(__imp__sub_8236ACB8);  // name key from a string (r3 key, r4 string)
extern "C" REX_FUNC(__imp__sub_820D88D0);  // find loaded data (r3 section 4, r4 &key)
extern "C" REX_FUNC(__imp__sub_820D8860);  // assign a referenced object (r3 &field, r4 it)
namespace more_players_hud {
namespace {
constexpr uint32_t kDisplayFace = 0x7C;
constexpr int kFaces = 8;  // [0] the game's plain face, [1..7] Carbon then the six colours
uint32_t g_face_keys = 0;  // guest: kFaces x 8-byte keys, then the names (32 bytes each)
int FaceIndexOfFur(int fur) {
  if (fur == outfits::kCarbon) return 1;
  if (fur >= outfits::kFirstColour && fur <= outfits::kLastOutfit) return 2 + (fur - outfits::kFirstColour);
  return 0;
}
int FurOfFaceIndex(int i) { return i == 1 ? outfits::kCarbon : outfits::kFirstColour + (i - 2); }
}  // namespace
void PortraitFrame(PPCContext& ctx, uint8_t* base, uint32_t controller) {
  if (!g_face_keys) {
    g_face_keys = rex::system::kernel_memory()->SystemHeapAlloc(kFaces * (8 + 32));
    if (!g_face_keys) return;
    for (int i = 0; i < kFaces; ++i) {
      const std::string name = i == 0 ? std::string("MugshotCrash.tga") : outfits::PortraitName(FurOfFaceIndex(i));
      const uint32_t text = g_face_keys + kFaces * 8 + 32 * uint32_t(i);
      std::memset(Guest(text), 0, 32);
      std::memcpy(Guest(text), name.data(), std::min<size_t>(name.size(), 31));
      CallGame(__imp__sub_8236ACB8, ctx, base, g_face_keys + 8 * uint32_t(i), text);
    }
  }
  // The faces loaded in this level (0 = not there).
  uint32_t face[kFaces];
  for (int i = 0; i < kFaces; ++i) face[i] = CallGame(__imp__sub_820D88D0, ctx, base, 4, g_face_keys + 8 * uint32_t(i));
  if (!face[0]) return;
  std::vector<uint32_t> displays = {Read32(controller + kControllerDisplays),
                                    Read32(controller + kControllerDisplays + 4)};
  if (auto* extra = ExtraOf(controller)) displays.insert(displays.end(), extra->begin(), extra->end());
  static uint32_t told[4] = {};
  for (uint32_t d : displays) {
    if (!d) continue;
    const uint32_t now = Read32(d + kDisplayFace);
    bool ours = false;
    for (int i = 0; i < kFaces; ++i) ours |= now && now == face[i];
    if (!ours) continue;  // a titan's, Aku Aku's, Coco's: the game's choice
    const int p = int(Read32(d + kDisplayPlayer));
    if (p < 0 || p > 3) continue;
    const int index = REXCVAR_GET(hud_portrait_colours) ? FaceIndexOfFur(outfits::FurColourOf(outfits::OutfitOf(p))) : 0;
    const uint32_t want = face[index] ? face[index] : face[0];
    if (want == now) continue;
    CallGame(__imp__sub_820D8860, ctx, base, d + kDisplayFace, want);
    if (told[p] != want) {
      told[p] = want;
      REXLOG_INFO("HUD: player {}'s face = {}", p + 1,
                  index && face[index] ? outfits::PortraitName(FurOfFaceIndex(index)) : std::string("the game's"));
    }
  }
}
}  // namespace more_players_hud

extern "C" REX_FUNC(sub_8226A998) {
  // (every frame in play, HUD hidden or not: not a HUD job, just a per-frame spot)
  more_players::ReparkHiddenCrashes(ctx, base);
  ghost_watch::Tick();  // debug: a not-joined player's Crash shown (debug/ghost_watch.cpp)
  more_players::SpawnHeldPlayers(ctx, base);  // players 3-4 who got a controller mid-level
  more_players::DigWhenSplitEnds(ctx, base);  // split screen off while someone digs: original rule
  players_setup::PollJoinsInPlay(ctx, base);  // any button on a free controller = a player (players_setup.h)
  hud_hide::Frame(ctx, base);  // the HUD pages hidden with it (ui/hud_hide.h)
  if (cheats::HudHidden()) return;
  const uint32_t controller = ctx.r3.u32;
  FollowCanvasWidth(ctx, base, controller);
  FollowCounterWidth(ctx, base);
  PortraitFrame(ctx, base, controller);  // each player's face in their fur colour (above)
  __imp__sub_8226A998(ctx, base);
  if (auto* extra = ExtraOf(controller)) {
    for (uint32_t d : *extra) {
      if (CallVirtual(ctx, base, d, 6) & 0xFF) CallVirtual(ctx, base, d, 4);
    }
  }
  UpdateCounterLayout(ctx, base);
  // Each player's corner and counter prompt in THEIR button pictures (the
  // update above just set them in the game's shared ones; input/prompt_icons.h).
  prompt_icons::HudFrame(ctx, base);
}
// Show / hide (slot 5 with r4).
extern "C" REX_FUNC(sub_8226AA48) {
  const uint32_t controller = ctx.r3.u32, show = ctx.r4.u32;
  __imp__sub_8226AA48(ctx, base);
  if (auto* extra = ExtraOf(controller)) for (uint32_t d : *extra) CallVirtual(ctx, base, d, 5, show);
}
// sub_82268550 on each.
extern "C" REX_FUNC(sub_8226AC58) {
  const uint32_t controller = ctx.r3.u32;
  __imp__sub_8226AC58(ctx, base);
  if (auto* extra = ExtraOf(controller)) for (uint32_t d : *extra) CallGame(__imp__sub_82268550, ctx, base, d);
}

// The three "flash" methods with a player number (r4; -1 = every display):
// players 3-4 use their own display (more_players.cpp skipped them before).
namespace more_players_hud {
void FlashExtra(uint32_t controller, int32_t player, void (*flash)(PPCContext&, uint8_t*),
                PPCContext& ctx, uint8_t* base) {
  auto* extra = ExtraOf(controller);
  if (!extra) return;
  for (size_t i = 0; i < extra->size(); ++i) {
    if (player == -1 || player == int32_t(i) + 2) CallGame(flash, ctx, base, (*extra)[i]);
  }
}
}  // namespace more_players_hud
extern "C" REX_FUNC(__imp__sub_8226AB18);
extern "C" REX_FUNC(__imp__sub_8226AB78);
extern "C" REX_FUNC(__imp__sub_8226ABD8);
extern "C" REX_FUNC(sub_8226AB18) {
  const uint32_t c = ctx.r3.u32; const int32_t p = int32_t(ctx.r4.u32);
  if (p < 2) __imp__sub_8226AB18(ctx, base);
  if (p == -1 || p >= 2) FlashExtra(c, p, __imp__sub_82269450, ctx, base);
}
extern "C" REX_FUNC(sub_8226AB78) {
  const uint32_t c = ctx.r3.u32; const int32_t p = int32_t(ctx.r4.u32);
  // (The mojo count's pulse = a collected mojo arrived: who took it decides
  // whose character the level-up screen shows, players/outfits.h.)
  if (p >= 0) outfits::NoteMojoCollector(p);
  if (p < 2) __imp__sub_8226AB78(ctx, base);
  if (p == -1 || p >= 2) FlashExtra(c, p, __imp__sub_82269460, ctx, base);
}
extern "C" REX_FUNC(sub_8226ABD8) {
  const uint32_t c = ctx.r3.u32; const int32_t p = int32_t(ctx.r4.u32);
  if (p < 2) __imp__sub_8226ABD8(ctx, base);
  if (p == -1 || p >= 2) FlashExtra(c, p, __imp__sub_82269470, ctx, base);
}

// =============================================================================
// 3. The set-up of players 3-4's displays (midasm hooks in sub_82267B18)
// =============================================================================
// Right before the name object of `kind` is used: r10 = player * 8, r3 = the
// table + player * 8. Players 3-4: our name objects.
static void NameFor(int kind, PPCRegister& offset, PPCRegister& name) {
  const uint32_t player = offset.u32 / 8;
  if (player >= 2 && player < 4 && g_names_made) name.u64 = NameObject(kind, int(player));
}
void MorePlayersHudNameCoOp(PPCRegister& o, PPCRegister& n) { NameFor(kCoOpPage, o, n); }
void MorePlayersHudNameMultiplier(PPCRegister& o, PPCRegister& n) { NameFor(kMultiplier, o, n); }
void MorePlayersHudNameMultiplierFx(PPCRegister& o, PPCRegister& n) { NameFor(kMultiplierFx, o, n); }
void MorePlayersHudNameCount(PPCRegister& o, PPCRegister& n) { NameFor(kMojoCount, o, n); }

// After the base position is set (0x8226802C, r31 = the display), before the
// texts are placed from it: players 3-4 move to the bottom corners.
void MorePlayersHudPosition(PPCRegister& display) {
  const uint32_t d = display.u32;
  const uint32_t player = Read32(d + kDisplayPlayer);
  if (player < 2 || player >= 4) return;
  if (player == 3 && g_player2_display) {  // player 2's x and mirror (player 3 keeps player 1's)
    WriteFloat(d + kDisplayX, ReadFloat(g_player2_display + kDisplayX));
    WriteFloat(d + kDisplayMirror, ReadFloat(g_player2_display + kDisplayMirror));
  }
  WriteFloat(d + kDisplayY, BottomBaseY());
}

// =============================================================================
// 4. Players 3-4's parts mirrored (see "Layout" at the top): the bars drawn
//    lower, the mojo count / multiplier texts above the portrait.
// =============================================================================
extern "C" REX_FUNC(__imp__sub_82267B18);  // CHealthDisplay set-up (slot 1)
extern "C" REX_FUNC(__imp__sub_82370A58);  // Scrooby element: transform matrix = identity
extern "C" REX_FUNC(__imp__sub_82371198);  // Scrooby element: scale f1 around its centre
extern "C" REX_FUNC(__imp__sub_82269940);  // display draw part: the health bar
extern "C" REX_FUNC(__imp__sub_82269DA0);  // display draw part: the special (titan ultimate) bar

namespace more_players_hud {
namespace {
bool IsBottom(uint32_t display) {
  const uint32_t p = Read32(display + kDisplayPlayer);
  return p >= 2 && p < 4;
}
// The bars, mirrored one by one around the portrait's centre: the special
// bar (sub_82269DA0) above, health (sub_82269940) below, each a part's
// shift (its bar with its icon). Health then sits at the same place with or
// without a special bar: nothing moves when a titan is jacked or pocketed.
// (Earlier: the two moved as one block, health still on top, and the block
// depended on whether the player rode a titan, which changes at another
// moment of the jack / pocket animation than the bars: they jumped.)
// The DRAW ORDER is mirrored too: the game draws health, then the special
// bar, so player 1's lower icon (the bolt) lies over the upper one (the
// cross) where they touch; players 3-4 draw the special bar first and
// health after, their lower icon (the cross) on top. Both parts are called
// only from the display's draw (sub_82269480, 0x82269820 / 0x82269828, one
// right after the other): for players 3-4 the health call does nothing and
// the special call draws both.
void DrawPartLowered(void (*part)(PPCContext&, uint8_t*), PPCContext& ctx, uint8_t* base,
                     float top, float bottom) {
  const uint32_t d = ctx.r3.u32;
  const PPCContext saved = ctx;
  const float y = ReadFloat(d + kDisplayY);
  WriteFloat(d + kDisplayY, y - MirrorShift(top, bottom));
  part(ctx, base);
  WriteFloat(d + kDisplayY, y);
  ctx = saved;
}
}  // namespace
}  // namespace more_players_hud

extern "C" REX_FUNC(sub_82269940) {
  if (!IsBottom(ctx.r3.u32)) __imp__sub_82269940(ctx, base);  // players 3-4: from sub_82269DA0
}
extern "C" REX_FUNC(sub_82269DA0) {
  if (!IsBottom(ctx.r3.u32)) {
    __imp__sub_82269DA0(ctx, base);
    return;
  }
  DrawPartLowered(__imp__sub_82269DA0, ctx, base, kSpecialTop, kSpecialBottom);
  DrawPartLowered(__imp__sub_82269940, ctx, base, kHealthTop, kHealthBottom);
}

// THE LEVEL-UP RING upside down. The ring around the portrait that fills up
// toward the next level is drawn by sub_8226A118 (r3 = display): it passes
// the portrait's centre (f1, f2), half sizes (f3, f4), the progress 0-1
// (f5 = display +208) and the texture (+120) to sub_8225F2B8, which draws a
// PIE: a fan of triangles from the centre through the 9 points (centre +-
// size) clockwise from the TOP (y up), cut at the progress. Player 1's combo
// multiplier covers the ring's bottom, the pie's half-way point; mirrored,
// players 3-4's multiplier covers the top, where the pie STARTS, hiding the
// first part of the progress (playtest, 2026-10-05). So their pie is mirrored
// too: a negative vertical half size puts each point below the centre
// instead of above, and the pie fills from the bottom, its half-way point
// under the multiplier as for player 1.
extern "C" REX_FUNC(__imp__sub_8226A118);
extern "C" REX_FUNC(__imp__sub_8225F2B8);
namespace more_players_hud {
namespace {
bool g_mirror_ring = false;  // set around a player 3-4 ring draw (game's main thread)
}  // namespace
}  // namespace more_players_hud
extern "C" REX_FUNC(sub_8226A118) {
  g_mirror_ring = IsBottom(ctx.r3.u32);
  __imp__sub_8226A118(ctx, base);
  g_mirror_ring = false;
}
extern "C" REX_FUNC(sub_8225F2B8) {
  if (g_mirror_ring) ctx.f4.f64 = -ctx.f4.f64;
  __imp__sub_8225F2B8(ctx, base);
}

// Set-up: then players 3-4's texts (multiplier +36, its effect +48, mojo count
// +84) move up above the portrait (y counts up).
//
// The move goes into the element's POSITION (+92 x / +96 y, what the set-up's
// sub_82370E20 writes: HUD units x the constant at 0x8204701C), NOT its
// transform matrix (+16). It used the matrix at first (sub_82370EE8, a
// relative move), but the game RESETS that matrix (sub_82370A58) every time
// it pulses one of these texts: the mojo count when mojo is collected
// (0x822684F4), the multiplier and its effect (0x82269364 / 0x822692F0). So
// the first mojo picked up dropped player 3-4's count back under the
// portrait (a playtest report: "sometimes it doesn't happen"; found
// 2026-10-05 by listing the callers of the reset in CHealthDisplay's code).
// Only the set-up writes the position, so this move stays.
constexpr uint32_t kElementY = 96;
constexpr uint32_t kHudUnitScale = 0x8204701C;  // sub_82370E20's units -> element position
constexpr uint32_t kCountRestScale = 0x8201F594;  // 0.9: the count's size at rest
extern "C" REX_FUNC(sub_82267B18) {
  const uint32_t d = ctx.r3.u32;
  __imp__sub_82267B18(ctx, base);
  if (!IsBottom(d)) return;
  const float multiplier_up = -MirrorShift(kMultiplierTop, kMultiplierBottom);
  const float count_up = -MirrorShift(kCountTop, kCountBottom);
  for (const auto& [field, up] : {std::pair{36u, multiplier_up}, std::pair{48u, multiplier_up},
                                  std::pair{84u, count_up}}) {
    const uint32_t element = Read32(d + field);
    if (element) {
      WriteFloat(element + kElementY, ReadFloat(element + kElementY) + up * ReadFloat(kHudUnitScale));
    }
  }
  // The set-up also shrinks the count to 0.9 around its CENTRE (reset
  // sub_82370A58, then sub_82371198 with the constant at 0x8201F594), and
  // that centre was taken before the move above: the count moved only 0.9 x
  // as far (14 px short) until its first pulse rebuilt the scale around the
  // new place. Done again here, as the set-up does it.
  if (const uint32_t count = Read32(d + 84)) {
    CallGame(__imp__sub_82370A58, ctx, base, count);
    const PPCContext saved = ctx;
    ctx.r3.u64 = count;
    ctx.f1.f64 = ReadFloat(kCountRestScale);
    __imp__sub_82371198(ctx, base);
    ctx = saved;
  }
}

// =============================================================================
// 5. The "counter now" prompt (CCounterOpportunityDisplay; players 3-4's are
//    made by more_players_frontend.cpp): the Y in a red star shown while a
//    titan winds up a heavy attack (Y = dodge + heavy attack). Its set-up
//    (slot 1, sub_8225E3E8) finds its text CounterButtonPlayerN from a
//    two-entry name table (0x825A58A0) by its player (+8), then places itself
//    like the HUD: x +24 (sub_82265AE8 player 1's left / sub_82265B48 player
//    2's right), y +28 (sub_82265BC0: 24, the BOTTOM of the screen), mirror
//    +32 (+1 / -1); both paths meet at 0x8225E4E4. Its text then goes to
//    (x + 50 x mirror, y + 50 + 5) (0x8201FEA8 = 50); the star's centre sits
//    58 units above y (measured on a capture). Without the name, player 3's
//    prompt found no text: null + 0x74 (2026-10-04).
//
//    WITH 3-4 PLAYERS the game's bottom corners are players 3-4's HUD: players
//    1-2's prompts stood on players 3-4's portraits, and players 3-4's (moved
//    like their HUD, 24 - 349) were 325 units below the screen, never seen
//    (2026-10-06, `cheat counter <p>`). Now EVERY player's prompt stands BESIDE
//    ITS OWN HUD, toward the screen's centre: just past the end of the health
//    bar, level with the portrait's centre; players 3-4 mirrored top to bottom
//    like the rest of their HUD, and 0.75 x the size (Y and star). With two
//    players nothing changes (the game's own place and size). Later (a
//    planned step): resize the whole HUD for 4 players.
// =============================================================================
// From the corner x to the star's centre past the health bar, in HUD units
// (1 unit = 1.5 px at 1280 x 720, horizontally too), measured on a capture of
// player 1's: the star's centre at the corner 140 px, the bar's end 402 px
// (262 px = 174.7 units further), then a gap of 5 and the star's half width
// (100 px / 2 = 33.3 units).
// With 3-4 players the prompt is also SMALLER (the four HUDs
// are cramped): its Y text and red star scaled by this (two hooks below).
constexpr float kCounterScale = 0.75f;
// (the star's half width: 35 units at full size, 33.3 measured)
constexpr float kCounterBesideBar = 174.7f + 5.0f + 33.3f * kCounterScale;
// The corner helpers mirror each other: left x (sub_82265AE8) + right x
// (sub_82265B48) = the float at 0x82046F34 (640).
constexpr uint32_t kCornerXSum = 0x82046F34;
constexpr float kCounterCentreAboveY = 58.0f;  // the star's centre above the prompt's y

void MorePlayersHudNameCounter(PPCRegister& o, PPCRegister& n) { NameFor(kCounterButton, o, n); }
// The prompt's size with 3-4 players: the Y text's scale (set-up, before
// sub_82371198) and the red star's half size (its draw). Two players: as is.
// Which layout a prompt uses: players 3-4's always (they exist only in the
// four-player layout), players 1-2's while player 3 or 4 is in the game
// (more_players::FourPlayerLayout; the game's own place otherwise).
bool CounterIsOurs(uint32_t player) {
  return more_players::LocalPlayerCount() > 2 && (player >= 2 || more_players::FourPlayerLayout());
}
void MorePlayersCounterTextScale(PPCRegister& scale, PPCRegister& prompt) {
  if (CounterIsOurs(Read32(prompt.u32 + 8))) scale.f64 *= kCounterScale;
}
void MorePlayersCounterStarSize(PPCRegister& half_size) {
  if (more_players::FourPlayerLayout()) half_size.f64 *= kCounterScale;
}

// A prompt's base place as the game's set-up chose it (x, y, mirror at +24 /
// +28 / +32), kept so the game's own place can come back.
struct CounterBase { float x, y, mirror, width; };  // width = the canvas width x came from
std::map<uint32_t, CounterBase> g_counter_base;

void PlaceCounter(uint32_t d, bool ours) {
  const auto base = g_counter_base.find(d);
  if (base == g_counter_base.end()) return;
  const uint32_t player = Read32(d + 8);
  CounterBase b = base->second;
  if (!ours) {
    WriteFloat(d + 24, b.x);
    WriteFloat(d + 28, b.y);
    WriteFloat(d + 32, b.mirror);
    return;
  }
  if (player == 3) {
    // player 2's side: the set-up gave player 4 the LEFT corner (only player
    // number 1 takes the right path). Not copied from player 2's prompt:
    // players 3-4's prompts are set up BEFORE players 1-2's (2026-10-06: a
    // copy read player 2's x = 0, mirror 1, and player 4's star stood bottom
    // LEFT).
    b.x = ReadFloat(kCornerXSum) - b.x;
    b.mirror = -1.0f;
  }
  WriteFloat(d + 24, b.x + b.mirror * kCounterBesideBar);
  WriteFloat(d + 32, b.mirror);
  // the portrait's centre: players 1-2 under the top, players 3-4 mirrored
  const float top_centre = TopBaseY() - (kPortraitTop + kPortraitBottom) / 2.0f;
  const float centre = player < 2 ? top_centre : kScreenHeight - top_centre;
  WriteFloat(d + 28, centre - kCounterCentreAboveY);
}

void MorePlayersCounterPosition(PPCRegister& prompt) {
  const uint32_t d = prompt.u32;
  const uint32_t player = Read32(d + 8);
  if (player >= 4) return;
  g_counter_base[d] = {ReadFloat(d + 24), ReadFloat(d + 28), ReadFloat(d + 32), CanvasWidth()};
  if (CounterIsOurs(player)) PlaceCounter(d, true);
}

// Every frame (the HUD draw): when the layout flips, every prompt moves to
// its other place and gets its text's other size (the set-up's own call,
// sub_82371198 on the text at +16, scale 1.2 from 0x82020C28).
// THE TEXT MOVES TOO (2026-10-29): the set-up places the Y text ONCE, at
// (x + 50 x mirror, y + 50 + 5) with sub_82371058 (then sub_82370A58), and
// the star is drawn from +24 / +28 every frame. So when players 3-4 joined
// after the level began, players 1-2's stars moved beside their HUDs but
// their Y stayed at the game's own place: on players 3-4's portraits.
// Now the switch re-places the text as the set-up does, both ways (3-4
// joining, and leaving again).
extern "C" REX_FUNC(__imp__sub_82371198);
extern "C" REX_FUNC(__imp__sub_82371058);  // element: place at (r4, r5) (ints)
extern "C" REX_FUNC(__imp__sub_82370A58);  // element: its transform rebuilt
// A prompt's Y text placed from its star's place (+24 / +28 / +32) as the
// set-up does (see above), at the layout's size.
void PlaceCounterText(PPCContext& ctx, uint8_t* base, uint32_t d, bool ours) {
  const uint32_t text = Read32(d + 16);
  if (!text) return;
  const PPCContext saved = ctx;
  const float x = ReadFloat(d + 24), y = ReadFloat(d + 28), mirror = ReadFloat(d + 32);
  ctx.r3.u64 = text;
  ctx.r4.u64 = uint64_t(int64_t(int32_t(mirror * 50.0f + x)));
  ctx.r5.u64 = uint64_t(int64_t(int32_t(uint32_t(y + 50.0f)) + 5));
  __imp__sub_82371058(ctx, base);
  ctx = saved;
  ctx.r3.u64 = text;
  __imp__sub_82370A58(ctx, base);
  ctx = saved;
  ctx.r3.u64 = text;
  ctx.f1.f64 = double(ReadFloat(0x82020C28)) * (ours ? kCounterScale : 1.0f);
  __imp__sub_82371198(ctx, base);
  ctx = saved;
}

void UpdateCounterLayout(PPCContext& ctx, uint8_t* base) {
  static int last = -1;
  const int now = more_players::FourPlayerLayout() ? 1 : 0;
  if (now == last) return;
  const bool first = last < 0;
  last = now;
  if (first) return;  // the set-ups already chose
  const uint32_t game = Read32(0x8259B190);
  const uint32_t fe = game ? Read32(game + 52) : 0;
  for (int p = 0; p < 2; ++p) {  // players 3-4's keep our layout
    const uint32_t d = more_players_frontend::ObjectOf(2 /*kCounter*/, fe, p);
    if (!d) continue;
    PlaceCounter(d, now == 1);
    PlaceCounterText(ctx, base, d, now == 1);
  }
}

// The canvas width changed since a prompt's set-up (4:3 <-> 16:9 in play;
// see CanvasWidth): its base x moves like the HUD's corners, then the prompt
// is placed again (star + Y text) in whichever layout it uses now.
void FollowCounterWidth(PPCContext& ctx, uint8_t* base) {
  const float now = CanvasWidth();
  const uint32_t game = Read32(0x8259B190);
  const uint32_t fe = game ? Read32(game + 52) : 0;
  if (!fe) return;
  for (int p = 0; p < 4; ++p) {
    const uint32_t d = more_players_frontend::ObjectOf(2 /*kCounter*/, fe, p);
    if (!d) continue;
    const auto it = g_counter_base.find(d);
    if (it == g_counter_base.end() || it->second.width == now) continue;
    it->second.x += CornerShift(it->second.x, it->second.width, now);
    it->second.width = now;
    const bool ours = CounterIsOurs(uint32_t(p));
    PlaceCounter(d, ours);
    PlaceCounterText(ctx, base, d, ours);
  }
}

// =============================================================================
// A collected mojo's flight to its player's portrait (2026-10-22)
// =============================================================================
// The collectable's update (sub_82198738, state 5 "fly to the HUD") steers
// the mojo to a point 4 units in front of the camera: forward + 0.25 x up +
// 0.5 x sign x (forward x up), sign +1 for player 1 (the top-left portrait)
// and -1 for ANY other player (top right). Players 3-4's mojo flew to player
// 2's portrait. Now: the side by player & 1 (players 1 / 3 left, 2 / 4 right,
// like their HUDs) and players 3-4 aim DOWN (their portraits sit in the
// bottom corners, as far from the bottom edge as players 1-2's are from the
// top: the up share mirrored, -0.25). Found from a playtest note; `who` on a
// spawned mojo's matrix led to the collectable's update, whose state 5 picks
// the sign from sub_8226FCD8 (the collector's player, kept in r25).
void MorePlayersMojoFlightSide(PPCRegister& r25, PPCRegister& f13) {
  const int32_t p = int32_t(r25.u32);
  if (p >= 2 && p < 4) f13.f64 = (p & 1) ? -1.0 : 1.0;
}
void MorePlayersMojoFlightHeight(PPCRegister& r25, PPCRegister& f0) {
  const int32_t p = int32_t(r25.u32);
  if (p >= 2 && p < 4) f0.f64 = -std::fabs(f0.f64);
}
// THE AIM MOVED WITH ITS PORTRAIT (2026-11-07): the offset (f11 f12 f13,
// world units, before x 4) points from the camera at where the ORIGINAL
// draws this player's portrait. Its screen position in the 2D stack's output
// space (hud_scale.h CornerMove): side share b over forward share times
// tan(fov / 2) (the camera's own 16:9 view, +16) = x across the game's 16:9
// half width; up share a likewise with the vertical tan. The portrait is
// moved x' = sx x + dx, y' = s y + dy; the aim's side and up shares are
// scaled by the same ratio (x' / x, y' / y), so no handedness of the side
// vector is assumed. Forward = +228, up = +240, side = forward x up.
void MorePlayersMojoFlightToHud(PPCRegister& r25, PPCRegister& r27, PPCRegister& f11,
                                PPCRegister& f12, PPCRegister& f13) {
  const int32_t p = int32_t(r25.u32);
  // (0x30000000+: split screen's copy of the camera lives in the system heap,
  // split_screen.cpp SplitScreenMojoFlightCamera.)
  if (p < 0 || p >= 4 || r27.u32 < 0x30000000u) return;
  float s, sx, dx, dy;
  if (!hud_scale::CornerMove(p, &s, &sx, &dx, &dy)) return;
  const uint32_t camera = r27.u32;
  auto rd = [&](uint32_t off) {
    const uint8_t* q = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(camera + off);
    const uint32_t w = uint32_t(q[0]) << 24 | uint32_t(q[1]) << 16 | uint32_t(q[2]) << 8 | q[3];
    float f;
    std::memcpy(&f, &w, 4);
    return f;
  };
  const float fov = rd(16);
  if (!(fov > 0.05f && fov < 3.0f)) return;
  const float F[3] = {rd(228), rd(232), rd(236)}, U[3] = {rd(240), rd(244), rd(248)};
  const float R[3] = {F[1] * U[2] - F[2] * U[1], F[2] * U[0] - F[0] * U[2], F[0] * U[1] - F[1] * U[0]};
  const float d[3] = {float(f11.f64), float(f12.f64), float(f13.f64)};
  const float fwd = d[0] * F[0] + d[1] * F[1] + d[2] * F[2];
  const float up = d[0] * U[0] + d[1] * U[1] + d[2] * U[2];
  const float side = d[0] * R[0] + d[1] * R[1] + d[2] * R[2];
  if (fwd < 0.1f) return;
  const float tan_x = std::tan(0.5f * fov), tan_y = tan_x / (16.0f / 9.0f);
  // On screen (output space): which side by the player's corner (even = left).
  const float x = ((p & 1) ? 1.0f : -1.0f) * std::fabs(side) / (fwd * tan_x) * hud_scale::ViewHalfWidth();
  const float y = up / (fwd * tan_y) * hud_scale::ViewHalfHeight();
  // Where the portrait is drawn now, in the whole screen's output space.
  float tx = sx * x + dx, ty = s * y + dy;
  // SPLIT SCREEN (2026-11-22, playtest: other players' mojo flew to player
  // 1): r27 is then the collector's OWN view camera (split_screen.cpp
  // SplitScreenMojoFlightCamera), and the aim must be where the portrait
  // sits IN THAT VIEW's picture: the whole-screen spot taken back through
  // the view's placement (hud_scale kWholeView: picture x scale + move).
  float vs, vsx, vdx, vdy;
  if (hud_scale::CornerMove(hud_scale::kWholeView + p, &vs, &vsx, &vdx, &vdy) && vs > 0.0f && vsx > 0.0f) {
    tx = (tx - vdx) / vsx;
    ty = (ty - vdy) / vs;
  }
  const float kx = std::fabs(x) > 1e-4f ? tx / x : 1.0f;
  const float ky = std::fabs(y) > 1e-4f ? ty / y : 1.0f;
  const float add_side = side * (kx - 1.0f), add_up = up * (ky - 1.0f);
  f11.f64 = d[0] + add_side * R[0] + add_up * U[0];
  f12.f64 = d[1] + add_side * R[1] + add_up * U[1];
  f13.f64 = d[2] + add_side * R[2] + add_up * U[2];
}
