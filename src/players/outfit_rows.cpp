// =============================================================================
// players/outfit_rows.cpp -- see outfit_rows.h
// =============================================================================
//
// HOW LITTLE THIS DOES. The game's page keeps one number, the shown entry of its
// list (CSkinScreenAction +0x70), and a small function that asks for left and
// right and moves it (sub_820E19F8, from its input function sub_820E15F8, only
// while the page takes input). That function is replaced here: up / down choose
// a row, left / right change it, and the pick's entry is shown with the game's
// own steps (sub_820E1B08: destroy the model, show the entry). From there on
// everything is the original's: the package is loaded ("Loading"), the model
// built and animated, name, description and lock written; A slides the page out,
// asks, and puts the outfit on; B leaves.
//
// The pick isn't kept anywhere: it's read back from the shown entry, so it can't
// disagree with what the game shows (also after "No" to the question, when the
// game opens the page again).
//
// The rows' texts and arrows are elements of the page's own panel layer
// (CrashLayer, data patch), so they slide in and out with the panel.
// =============================================================================
#include "outfit_rows.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../data/data_patcher.h"
#include "../data/pure3d.h"
#include "../guest_memory.h"
#include "../input/keyboard_mouse.h"
#include "../input/mouse_menus.h"
#include "../input/prompt_icons.h"
#include "../language/texts.h"
#include "../language/arabic.h"
#include "../native/widescreen.h"
#include "../ui/game_font.h"
#include "../ui/marquee.h"
#include "../ui/scrooby.h"
#include "outfits.h"

REXCVAR_DEFINE_BOOL(outfit_rows, true, "CrashMoM",
                    "The outfit chest: pick the character, the look and the fur colour in three rows "
                    "(false = the game's one list, without the coloured looks; needs a restart)");

extern "C" REX_FUNC(__imp__sub_820E19F8);  // the page's left / right (r3 = the screen)
extern "C" REX_FUNC(__imp__sub_820E1180);  // the page: its model away
extern "C" REX_FUNC(sub_820E1228);         // the page: show entry r4 (outfits.cpp's wrapper)
extern "C" REX_FUNC(sub_822652B0);         // front end: menu button r4 pressed? (menu_input.cpp: by its owner)

namespace outfit_rows {
namespace {

using Bytes = data_patcher::Bytes;
using pure3d::Node;
using Clock = std::chrono::steady_clock;

constexpr uint32_t kGameGlobal = 0x8259B190, kFrontEndOf = 52;
constexpr uint32_t kShownIndex = 0x70;
constexpr uint32_t kMenuUp = 45, kMenuDown = 16, kMenuLeft = 27, kMenuRight = 40;  // (as CMenuAction asks)
constexpr uint32_t kGreen = 0xFF00FF00, kYellow = 0xFFFFF110, kGrey = 0xFFB8C4C8;  // the menus' own; locked

// THE LAYOUT, canvas units (640 x 480, y up): the page's panel is 79-335 x 93-323.
constexpr float kRowU = 207, kRowV = 301, kRowPitch = 29, kRowScale = 0.85f, kSelected = 1.1f;
constexpr float kArrowU = 98, kArrowSize = 28;           // the arrows' distance from the middle, their size
constexpr float kDescLeft = 93, kDescTop = 226, kDescScale = 0.85f;
constexpr int kDescLines = 4;                            // (a longer description scrolls: ui/marquee.h)
constexpr int kTextW = 300, kTextH = 36, kArrowBox = 32, kDescW = 240, kDescH = 150;

// --- The data patch ---------------------------------------------------------------
constexpr std::string_view kPageFile = "GameStart_SkinSelection.pag", kPage = "GameStart_SkinSelection";
constexpr uint32_t kChunkPicture = 0x18022, kChunkText = 0x18023;
std::atomic<bool> g_patched{false};

uint8_t* Guest(uint32_t a) { return rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a); }
uint32_t Read32(uint32_t a) {
  const uint8_t* p = Guest(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Write32(uint32_t a, uint32_t v) {
  uint8_t* p = Guest(a);
  p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}

void SetBox(Node& n, float x, float y, float w, float h) {
  const size_t e = pure3d::NameEnd(n);
  const float v[4] = {x, y, w, h};
  for (size_t i = 0; i < 4; ++i) pure3d::SetNodeLe32(n, e + 4 + 4 * i, uint32_t(int32_t(std::lround(v[i]))));
}

bool PatchPage(Node& page) {
  Node* panel = nullptr;
  const Node *line = nullptr, *arrow = nullptr;
  Node empty;
  for (Node& layer : page.children) {
    if (pure3d::NodeName(layer) == "CrashLayer") panel = &layer;
    for (Node& k : layer.children) {
      const std::string_view name = pure3d::NodeName(k);
      if (k.id == kChunkText && name == "CrashLoading") line = &k;  // a centred one-line text
      if (k.id == kChunkPicture && name == "LeftArrow") arrow = &k;
      if (k.id == kChunkText && name == "CrashMenuText" && !k.children.empty()) empty = k.children[0];
    }
  }
  if (!panel || !line || !arrow || !empty.id) return false;
  std::vector<Node> added;
  for (int row = 0; row < 3; ++row) {
    Node t = *line;
    pure3d::SetNodeName(t, fmt::format("OutfitRow{}", row));
    SetBox(t, kRowU - kTextW / 2.0f, kRowV - kRowPitch * float(row) - kTextH / 2.0f, kTextW, kTextH);
    t.children = {empty};
    added.push_back(std::move(t));
  }
  for (const bool left : {true, false}) {
    Node a = *arrow;
    pure3d::SetNodeName(a, left ? "OutfitArrowL" : "OutfitArrowR");
    SetBox(a, kRowU + (left ? -kArrowU : kArrowU) - kArrowBox / 2.0f, kRowV - kArrowBox / 2.0f, kArrowBox, kArrowBox);
    added.push_back(std::move(a));
  }
  // The description moves under the rows (scaled around its middle at run time).
  for (Node& k : panel->children) {
    if (k.id == kChunkText && pure3d::NodeName(k) == "CrashDescription") {
      SetBox(k, kDescLeft - kDescW * (1 - kDescScale) / 2, kDescTop - kDescH * (1 + kDescScale) / 2, kDescW, kDescH);
    }
  }
  for (Node& n : added) panel->children.push_back(std::move(n));
  return true;
}

bool PatchPackage(const Bytes& original, Bytes* patched) {
  pure3d::Chunk root;
  std::vector<pure3d::Chunk> top;
  if (!pure3d::Parse(original, &root, &top)) return false;
  Bytes body;
  bool edited = false;
  for (const pure3d::Chunk& c : top) {
    Bytes chunk;
    if (c.id == pure3d::kChunkProject && pure3d::NameOf(original, c) == "GameStart.prj") {
      Bytes children;
      for (const pure3d::Chunk& k : pure3d::ChildrenOf(original, c)) {
        Bytes child = pure3d::Copy(original, k);
        if (k.id == pure3d::kChunkPage && pure3d::NameOf(original, k) == kPageFile) {
          Node page = pure3d::ToNode(original, k);
          if (!PatchPage(page)) {
            REXLOG_WARN("Outfit chest: {} isn't laid out as expected: it keeps the game's one list", kPageFile);
            return false;
          }
          child = pure3d::ToBytes(page);
          edited = true;
        }
        children.insert(children.end(), child.begin(), child.end());
      }
      chunk = pure3d::WithChildren(original, c, children);
    } else {
      chunk = pure3d::Copy(original, c);
    }
    body.insert(body.end(), chunk.begin(), chunk.end());
  }
  if (!edited) return false;
  *patched = pure3d::WithChildren(original, root, body);
  g_patched = true;
  return true;
}

// --- What can be picked: a character, one of its looks, a fur colour -----------------
enum Row { kCharacter = 0, kLook = 1, kFur = 2 };
struct Look {
  int outfit;
  const char16_t* name;
};
constexpr Look kCrashLooks[] = {{0, trn(u"Normal")},   {1, trn(u"Greeny")},   {2, trn(u"Bluey")},
                                {3, trn(u"Reddy")},    {4, trn(u"Snipe")},    {5, trn(u"Ratcicle")},
                                {6, trn(u"Magmadon")}, {7, trn(u"Skeleton")}, {8, trn(u"Spike")}};
constexpr Look kCocoLooks[] = {{9, trn(u"Coco")}, {10, trn(u"Old School")}};
// 0 = the look's own fur (orange), the white Carbon, the six gems.
constexpr int kFurs[] = {0, outfits::kCarbon, outfits::kCrashRed, outfits::kCrashYellow, outfits::kCrashGreen,
                         outfits::kCrashBlue, outfits::kCrashPurple, outfits::kCrashPink};

struct Pick {
  bool coco = false;
  int look = 0, fur = 0;
};
int LookCount(const Pick& k) { return k.coco ? int(std::size(kCocoLooks)) : int(std::size(kCrashLooks)); }
const Look& LookOf(const Pick& k) { return k.coco ? kCocoLooks[k.look] : kCrashLooks[k.look]; }
// The looks that show Crash's own fur (not the Skeleton, not Coco's).
bool HasFur(const Pick& k) { return !k.coco && (k.look == 0 || outfits::CanTint(LookOf(k).outfit)); }
int OutfitOfPick(const Pick& k) {
  return HasFur(k) ? outfits::OutfitWithFur(LookOf(k).outfit, kFurs[k.fur]) : LookOf(k).outfit;
}
int LastRow(const Pick& k) { return HasFur(k) ? kFur : kLook; }

int g_row = kLook;  // the selected row
int g_fur = 0;      // the fur colour last seen: kept while passing the Skeleton or Coco

// The pick the page shows (its entry's outfit).
Pick Shown(uint32_t screen) {
  Pick k;
  k.fur = g_fur;
  const int outfit = outfits::ListedOutfit(Read32(screen + kShownIndex));
  const int look = outfits::LookOfOutfit(outfit), fur = outfits::FurColourOf(outfit);
  for (int i = 0; i < int(std::size(kCocoLooks)); ++i) {
    if (kCocoLooks[i].outfit == look) return {true, i, g_fur};
  }
  for (int i = 0; i < int(std::size(kCrashLooks)); ++i) {
    if (kCrashLooks[i].outfit == look) k.look = i;
  }
  if (HasFur(k)) {
    for (int i = 0; i < int(std::size(kFurs)); ++i) {
      if (kFurs[i] == fur) k.fur = i;
    }
    g_fur = k.fur;
  }
  return k;
}

// Shows the entry of `k`, as the page's own left / right does (sub_820E1B08).
void Show(PPCContext& ctx, uint8_t* base, uint32_t screen, const Pick& k) {
  const int index = outfits::ListIndexOf(OutfitOfPick(k));
  if (index < 0) return;
  Write32(screen + kShownIndex, uint32_t(index));
  scrooby::Call(__imp__sub_820E1180, ctx, base, screen);
  scrooby::Call(sub_820E1228, ctx, base, screen, uint32_t(index), 1);
}

void Change(PPCContext& ctx, uint8_t* base, uint32_t screen, int d) {
  Pick k = Shown(screen);
  if (g_row == kCharacter) {
    k.coco = !k.coco;
    k.look = 0;  // (another character starts on its first unlocked look)
    while (!outfits::OutfitAvailable(OutfitOfPick(k)) && k.look + 1 < LookCount(k)) ++k.look;
    if (!outfits::OutfitAvailable(OutfitOfPick(k))) k.look = 0;
  } else if (g_row == kLook) {
    k.look = (k.look + d + LookCount(k)) % LookCount(k);
  } else {
    const int n = int(std::size(kFurs));
    k.fur = g_fur = (k.fur + d + n) % n;
  }
  scrooby::PlayCue(ctx, base, d < 0 ? "down_left" : "up_right");
  Show(ctx, base, screen, k);
}

void SelectRow(PPCContext& ctx, uint8_t* base, const Pick& k, int row) {
  row = std::clamp(row, int(kCharacter), LastRow(k));
  if (row == g_row) return;
  scrooby::PlayCue(ctx, base, row > g_row ? "down_left" : "up_right");
  g_row = row;
}

// A left click on a row's name selects it (the arrows: input/mouse_screens.cpp).
void ClickRows(PPCContext& ctx, uint8_t* base, const Pick& k) {
  auto* driver = kbm::KeyboardMouseDriver::Get();
  float x = 0, y = 0;
  if (!driver || mouse_menus::MouseBlocked() || !driver->PeekMenuClick(&x, &y)) return;
  const float u = widescreen::CanvasX(x), v = widescreen::CanvasY(y);
  if (std::fabs(u - kRowU) > kArrowU - kArrowSize / 2) return;
  for (int row = 0; row <= LastRow(k); ++row) {
    if (std::fabs(v - (kRowV - kRowPitch * float(row))) > kRowPitch / 2) continue;
    driver->TakeMenuClick();
    SelectRow(ctx, base, k, row);
    return;
  }
}

std::u16string RowName(const Pick& k, int row) {
  switch (row) {
    // TR: the heroes' names, as the game writes them in this language.
    case kCharacter: return k.coco ? tr(u"Coco") : tr(u"Crash");
    case kLook: return tr(LookOf(k).name);
    default: return kFurs[k.fur] == 0 ? tr(u"Original") : std::u16string(outfits::FurWord(kFurs[k.fur]));
  }
}

// The width of a text element's words at scale 1, canvas units (0.475 a font
// pixel; its own font, read from the disc).
float WidthOf(uint32_t e, std::u16string_view s) {
  static std::unique_ptr<game_font::Font> font;
  if (!font) {
    font = std::make_unique<game_font::Font>();
    font->Load(prompt_icons::FontNameAt(Read32(e + 144)));
  }
  return font->loaded() ? font->Measure(s) * 0.475f : 0.0f;
}

}  // namespace

void Register() {
  if (REXCVAR_GET(outfit_rows)) {
    data_patcher::Register("outfit chest rows", data_patcher::kCategoryFrontend, "cdd70a8c", PatchPackage);
  }
}
bool Enabled() { return g_patched; }
std::u16string FullName(int outfit) {
  for (const Look& l : kCrashLooks) {
    if (l.outfit == outfits::LookOfOutfit(outfit) && outfits::FurColourOf(outfit) != 0) {
      return outfits::OutfitName(outfit, tr(l.name).c_str());
    }
  }
  return {};
}
void Open() {
  g_row = kLook;
  g_fur = 0;
}

void AfterUpdate(PPCContext& ctx, uint8_t* base, uint32_t screen) {
  if (!Enabled()) return;
  const uint32_t page = scrooby::FindPage(ctx, base, kPage);
  if (!page) return;
  static const Clock::time_point start = Clock::now();
  const double t = std::chrono::duration<double>(Clock::now() - start).count();
  const Pick k = Shown(screen);
  g_row = std::min(g_row, LastRow(k));
  const bool locked = !outfits::OutfitAvailable(OutfitOfPick(k));
  // (The title's own pair belonged to the one list.)
  for (const char* name : {"LeftArrow", "RightArrow"}) {
    if (const uint32_t e = scrooby::FindPicture(ctx, base, page, name)) scrooby::SetVisible(base, e, false);
  }
  for (int row = 0; row < 3; ++row) {
    const uint32_t e = scrooby::FindTextElement(ctx, base, page, fmt::format("OutfitRow{}", row));
    if (!e) continue;
    scrooby::SetVisible(base, e, row <= LastRow(k));
    if (row > LastRow(k)) continue;
    const bool selected = row == g_row;
    const std::u16string name = RowName(k, row);
    // (The selected one breathes a little, as in the game's menus.)
    float scale = kRowScale * (selected ? kSelected * (1.0f + 0.025f * float(1 - std::cos(t * 6.2831853))) : 1.0f);
    const float room = 2 * (kArrowU - kArrowSize / 2) - 6, width = WidthOf(e, name) * scale;
    if (width > room) scale *= room / width;
    static std::u16string shown[3];
    static uint32_t shown_in[3] = {};
    if (shown_in[row] != e || shown[row] != name) {
      shown_in[row] = e;
      shown[row] = name;
      scrooby::SetText(ctx, base, e, name);
    }
    scrooby::SetScale(ctx, base, e, scale);
    scrooby::SetColour(ctx, base, e, selected ? kYellow : locked && row != kCharacter ? kGrey : kGreen);
  }
  for (const bool left : {true, false}) {
    const uint32_t e = scrooby::FindPicture(ctx, base, page, left ? "OutfitArrowL" : "OutfitArrowR");
    if (!e) continue;
    scrooby::SetBox(base, e, kRowU + (left ? -kArrowU : kArrowU) - kArrowBox / 2.0f,
                    kRowV - kRowPitch * float(g_row) - kArrowBox / 2.0f, kArrowBox, kArrowBox);
    scrooby::SetScale(ctx, base, e, kArrowSize / kArrowBox);
    scrooby::Rotate(ctx, base, e, left ? 90.0f : -90.0f);
    scrooby::SetVisible(base, e, true);
  }
  if (const uint32_t e = scrooby::FindTextElement(ctx, base, page, "CrashDescription")) {
    // This page isn't flipped in Arabic (ui/mirror.cpp), so its lines have to
    // start at the right by themselves (+108: 0 left, 1 right).
    if (arabic::Running()) *GuestPtr(base, e + 108) = 1;
    scrooby::SetScale(ctx, base, e, kDescScale);
    marquee::FitLines(e, kDescLines, Read32(screen + kShownIndex));
  }
  // The title is the whole name ("Rose Quartz Magmadon"): smaller when long.
  if (const uint32_t e = scrooby::FindTextElement(ctx, base, page, "CrashMenuText")) {
    const float width = WidthOf(e, FullName(outfits::ListedOutfit(Read32(screen + kShownIndex))));
    scrooby::SetScale(ctx, base, e, width > 262 ? 262 / width : 1.0f);
  }
}

}  // namespace outfit_rows

// The page's left / right: ours with up / down (see the top).
extern "C" REX_FUNC(sub_820E19F8) {
  using namespace outfit_rows;
  if (!Enabled()) {
    __imp__sub_820E19F8(ctx, base);
    return;
  }
  const uint32_t screen = ctx.r3.u32;
  const uint32_t front_end = Read32(Read32(kGameGlobal) + kFrontEndOf);
  auto pressed = [&](uint32_t button) {  // (r5 0, r6 -1 = anyone: menu_input answers for the page's player)
    const PPCContext saved = ctx;
    ctx.r3.u64 = front_end;
    ctx.r4.u64 = button;
    ctx.r5.u64 = 0;
    ctx.r6.s64 = -1;
    ctx.r7.u64 = ctx.r8.u64 = 0;
    sub_822652B0(ctx, base);
    const bool yes = (ctx.r3.u32 & 0xFF) != 0;
    ctx = saved;
    return yes;
  };
  const Pick k = Shown(screen);
  if (pressed(kMenuUp)) SelectRow(ctx, base, k, g_row - 1);
  else if (pressed(kMenuDown)) SelectRow(ctx, base, k, g_row + 1);
  else if (pressed(kMenuLeft)) Change(ctx, base, screen, -1);
  else if (pressed(kMenuRight)) Change(ctx, base, screen, 1);
  else ClickRows(ctx, base, k);
}
