// =============================================================================
// ui/mirror.cpp -- see mirror.h
// =============================================================================
//
// HOW THE GAME DRAWS A TEXT (read 2026-12-25; findings/75 s.2). Every Scrooby
// text ends in TextureFont::DisplayText (vtable 0x8200E394 slot 12,
// sub_823C5C50) -> sub_823C5788, a loop over the lines:
//   1. sub_823C4B38 (font, string, &width, max width, flags, shadow?) fits as
//      many characters as the box takes, breaks at a space, and leaves the
//      line as a LIST OF GLYPH RECORDS (pointers, 0x8257F1E0; their shadow
//      twins at 0x8257E7E0). Returns the count.
//   2. the line is placed (left / right / centred) by its width;
//   3. sub_823C4FA0 (letters), sub_823C5430 (shadow), sub_823C5230 (a third
//      style) walk that list and write one quad per glyph, page by page.
// So: after 1 the list is put in visual order (a reordered line has the same
// width: nothing else changes), and during 3 every glyph's u is swapped.
// =============================================================================
#include "mirror.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../guest_memory.h"
#include "../input/prompt_icons.h"
#include "../language/arabic.h"
#include "marquee.h"
#include "../native/guest.h"
#include "../native/native_renderer.h"
#include "../native/recorder.h"
#include "scrooby.h"

REXCVAR_DEFINE_BOOL(mirror_ui, false, "CrashMoM",
                    "Test switch: menus laid out right to left in any language (always so in Arabic). "
                    "The world isn't touched. Native renderer only");

// players/menu_input.cpp: a menu has the controls.
namespace menu_input {
bool MenuOnScreen();
bool QuestionShowing();  // the game's Yes / No box is up
}

namespace mirror {
namespace {

using native::guest::Load32;

// --- the line lists (see the top) -------------------------------------------
constexpr uint32_t kLineGlyphs = 0x8257F1E0;   // glyph record pointers of the line being drawn
// How many letters of that line are on each font page (u32 each; sub_823C4B38
// adds 1 per letter, at the record's word +20 rotated left by 1, & 0xFC).
constexpr uint32_t kLinePageCounts = 0x8257E6E0;
// The same for the letters' shadows (the record's first word, rotated by 2).
constexpr uint32_t kShadowPageCounts = 0x8257F0E0;
constexpr uint32_t ShadowCountOf(uint32_t record_word) {
  return kShadowPageCounts + (((record_word << 2) | (record_word >> 30)) & 0xFC);
}
constexpr uint32_t PageCountOf(uint32_t record_word) {
  return kLinePageCounts + (((record_word << 1) | (record_word >> 31)) & 0xFC);
}
constexpr uint32_t kLineShadows = 0x8257E7E0;  // the same glyphs' records in the font's shadow table
constexpr int kMaxLine = 512;                  // (longer than any line on a screen)
// TextureFont fields: glyph records (40 bytes each), the shadow table, how
// many, and the characters they stand for (sorted, u16).
constexpr uint32_t kFontRecords = 76, kFontShadows = 80, kFontCount = 72, kFontCharacters = 84;
constexpr uint32_t kRecordSize = 40;

using Clock = std::chrono::steady_clock;
// When a page with its own left / right (kPagesInPlace) was drawn last.
std::atomic<int64_t> g_own_input_page{0};

// Pages (and their layers) being drawn now, and how many of them / of their
// pictures stay as they are (main thread only).
int g_menu_pages = 0, g_in_place = 0;
bool g_letters = false;  // glyph quads are being written (game's main thread only)

// The open immediate batch, when it's one we flip.
// (kLift: button pictures in an Arabic line that isn't flipped.)
enum class What : uint8_t { kNothing, kGlyphs, kSprite, kPanel, kLift };
struct Batch {
  What what = What::kNothing;
  uint32_t vertices = 0, stride = 0, count = 0, prim_type = 0;
  int uv = -1;
  float lift = 0;  // button pictures in an Arabic line: how far up, in shares of their height
} g_batch;
// BUTTON PICTURES LEVEL WITH ARABIC LETTERS (2027-01-01, playtest: keys in a
// description stood too low). They are centred on the Latin capitals; Arabic
// letters stand higher in the same cell. Measured on the fonts' pages (rows from
// the cell's top): capitals 15-48 / 23-73, alef 10-38 / 14-58, digits beside them
// 16-38 / 22-58. So the pictures (64 rows) go up by:
constexpr float kLiftSmall = 5.5f / 64.0f, kLiftLarge = 9.5f / 64.0f;
float g_line_lift = 0;  // ... in the line fitted last (0 = no Arabic in it)

// A picture with writing in it, drawn as one or more tiles: flipped as one
// around its own middle (measured in its last draw, like ui/marquee.h).
struct Sprite {
  bool known = false;
  float lo = 0, hi = 0;
};
std::unordered_map<uint32_t, Sprite> g_sprites;
uint32_t g_sprite = 0;  // the one drawing now
float g_sprite_lo = 0, g_sprite_hi = 0;
bool g_sprite_in_place = false;
int g_follows_panel = 0;  // inside the page KeepPageInPlace named

// A MENU SLIDING IN (2026-12-25, a photo taken mid-slide: the gears apart from
// their panel): the flipped panel comes from the other side, so what stays in
// its place on the same page has to come from there too. How far the slide is =
// how far the glass panel's middle is from the screen's middle (every page
// with gears has a centred panel): measured from the panel's own draw (clip
// x, as the game has it), and the gears moved by twice that, the other way.
constexpr std::string_view kPanels[] = {"GlassPanel", "OptionsMenu_Panel"};
bool g_panel_drawing = false;
float g_panel_lo = 0, g_panel_hi = 0;      // the panel's clip x range, this draw
std::atomic<float> g_panel_middle{0};      // its middle, last draw
std::atomic<int64_t> g_panel_drawn{0};     // when (ns)
float g_panel_matrix[3] = {};              // c4.x, c5.x, c7.x of the batch being drawn

float LoadF(const uint8_t* base, uint32_t a) {
  const uint32_t v = Load32(base, a);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
void Store32(uint8_t* base, uint32_t a, uint32_t v) {
  uint8_t* p = GuestPtr(base, a);
  p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
}
void StoreF(uint8_t* base, uint32_t a, float f) {
  uint32_t v;
  std::memcpy(&v, &f, 4);
  Store32(base, a, v);
}

// Vertices v0..v1: the texture's left and right edge swapped (u' = lowest +
// highest - u), so the picture turns round in its place.
void SwapU(uint8_t* base, const Batch& b, uint32_t v0, uint32_t v1) {
  float lo = 1e30f, hi = -1e30f;
  for (uint32_t v = v0; v < v1; ++v) {
    const float u = LoadF(base, b.vertices + v * b.stride + uint32_t(b.uv));
    if (!std::isfinite(u)) return;
    lo = std::min(lo, u), hi = std::max(hi, u);
  }
  for (uint32_t v = v0; v < v1; ++v) {
    const uint32_t a = b.vertices + v * b.stride + uint32_t(b.uv);
    StoreF(base, a, lo + hi - LoadF(base, a));
  }
}

// A character's glyph record number in a font (-1 = it has none).
int RecordOf(const uint8_t* base, uint32_t font, char16_t c) {
  const uint32_t n = Load32(base, font + kFontCount), chars = Load32(base, font + kFontCharacters);
  if (!chars || n > 4096) return -1;
  int lo = 0, hi = int(n) - 1;
  while (lo <= hi) {
    const int mid = (lo + hi) / 2;
    const uint8_t* p = GuestPtr(base, chars + 2 * uint32_t(mid));
    const char16_t at = char16_t(p[0] << 8 | p[1]);
    if (at == c) return mid;
    if (at < c) lo = mid + 1; else hi = mid - 1;
  }
  return -1;
}

// A GLYPH'S TWO SIDES (2026-12-25, playtest: gaps and overlaps between joined
// letters). A record says how far its picture stays inside (+) or reaches out
// of (-) the letter's own space on the side drawn first (+0) and on the other
// (+4); +8 width, +12 the space itself = their sum. The Arabic records are
// made for a flipped line, where the first side is the letter's RIGHT
// (font_letters.cpp ArabicGlyphs), the game's own for an unflipped one, where
// it is the LEFT. Drawn the other way round (Arabic in the HUD, Latin letters
// and digits in a flipped menu) a glyph needs a copy of its record with the two
// exchanged: else each letter stands off by their difference, up to 8 pixels.
uint32_t SidesExchanged(const uint8_t* base, uint32_t record) {
  const uint32_t first = Load32(base, record), second = Load32(base, record + 4);
  if (first == second || (Load32(base, record + 20) & 1)) return record;  // (bit 0: a button picture)
  uint8_t copy[kRecordSize];
  std::memcpy(copy, GuestPtr(base, record), kRecordSize);
  std::swap_ranges(copy, copy + 4, copy + 4);
  const uint32_t made = scrooby::GuestCopy(copy, kRecordSize);
  return made ? made : record;
}
uint32_t g_text_from = 0;  // the string of the text being drawn, from its first character (TextScope)
// The game hands over a long text line by line, each time the rest of it: had
// the part before `at` Latin letters? (An English text's last line may be a year.)
bool LatinBefore(const uint8_t* base, uint32_t at) {
  if (!g_text_from || at <= g_text_from || at - g_text_from > 4096) return false;
  bool latin = false;
  for (uint32_t from = g_text_from; from < at; from += 2) {
    const uint8_t* p = GuestPtr(base, from);
    const char16_t c = char16_t(p[0] << 8 | p[1]);
    if (!c) return false;  // (another string)
    latin |= (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z');
  }
  return latin;
}
int g_as_typed = 0;  // drawing a text somebody typed (kTypedTexts), or on a page for typing
std::u16string Typed(std::u16string text) {  // the game's own digits and signs, always 0-9
  for (char16_t& c : text) c = arabic::OwnSign(c);
  return text;
}
// The rest of the text from guest string `at`, with those codes, as a guest
// copy; 0 = nothing in it to change (nearly always). The copy is only read while
// the line is fitted, so ONE buffer does (a counter shows thousands of numbers).
uint32_t WithNumberCodes(const uint8_t* base, uint32_t at) {
  if (!at || !arabic::Running()) return 0;
  constexpr uint32_t kMost = 1024;
  static thread_local std::u16string text;
  text.clear();
  bool letters = false, signs = false;
  for (uint32_t i = 0; i < kMost; ++i) {
    const uint8_t* p = GuestPtr(base, at + 2 * i);
    const char16_t c = char16_t(p[0] << 8 | p[1]);
    if (!c) break;
    letters |= (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z');
    signs |= c >= u'!' && c <= u':';
    text += c;
  }
  if (!signs || (!letters && !arabic::OwnDigits() && arabic::HasArabic(text))) return 0;
  // (What was typed by a player stays as typed, wherever it is shown.)
  const std::u16string coded = g_as_typed > 0 && !arabic::HasArabic(text) ? Typed(text) : arabic::OnScreen(text, LatinBefore(base, at));
  if (coded == text) return 0;
  static uint32_t buffer = 0;  // (the game's main thread only)
  if (!buffer) buffer = rex::system::kernel_memory()->SystemHeapAlloc(2 * (kMost + 1));
  if (!buffer) return 0;
  uint8_t* out = GuestPtr(const_cast<uint8_t*>(base), buffer);
  for (const char16_t c : coded) *out++ = uint8_t(c >> 8), *out++ = uint8_t(c);
  out[0] = out[1] = 0;
  return buffer;
}
bool IsArabicForm(char16_t c) { return (c >= 0xFE70 && c <= 0xFEFF) || arabic::IsMarkedLetter(c); }

bool g_line_arabic = false;  // the line fitted last has Arabic letters

}  // namespace

bool WritesArabic() { return g_letters && g_line_arabic; }

bool On() {
  if (!native::MainWindowShowsNative()) return false;
  // (The text language is fixed for the session: asked once it's known.)
  static std::atomic<int> arabic{-1};
  int a = arabic.load(std::memory_order_relaxed);
  if (a < 0) arabic = a = arabic::Running() ? 1 : 0;
  return a == 1 || REXCVAR_GET(mirror_ui);
}

bool FlipsNow() {
  return g_menu_pages > 0 && g_in_place == 0 && On();
}

bool FlipsMenuInput() {
  if (!On() || !menu_input::MenuOnScreen()) return false;
  // The game's QUESTION BOX is always flipped, also over a page that isn't
  // (2026-12-25, playtest: "put on this skin?" at the outfit chest had Yes at
  // the right, but right, D and the pointer chose No: the chest's page, still
  // drawn under it, keeps its own left and right).
  if (menu_input::QuestionShowing()) return true;
  // Not on a screen that isn't flipped (drawn within the last 0.2 s).
  const auto since = Clock::now().time_since_epoch().count() - g_own_input_page.load(std::memory_order_relaxed);
  return since > std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(200)).count();
}

void MirrorDraw(float mvp[16], uint8_t* cull) {
  // Flat = no perspective: clip w is 1 for every vertex (the last row is
  // 0 0 0 1). The world's draws have the camera's depth there.
  constexpr float kTiny = 1e-6f;
  if ((g_sprite_in_place || g_follows_panel > 0) && std::fabs(mvp[15] - 1.0f) <= kTiny) {
    // (A MENU SLIDING IN, above: the gears follow their panel.)
    const int64_t age = Clock::now().time_since_epoch().count() - g_panel_drawn.load(std::memory_order_relaxed);
    const float middle = g_panel_middle.load(std::memory_order_relaxed);
    if (age < std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(100)).count() &&
        std::fabs(middle) > 0.004f) {
      mvp[12] -= 2.0f * middle;
    }
    return;
  }
  if (std::fabs(mvp[3]) > kTiny || std::fabs(mvp[7]) > kTiny || std::fabs(mvp[11]) > kTiny ||
      std::fabs(mvp[15] - 1.0f) > kTiny || !FlipsNow()) {
    return;
  }
  for (int column = 0; column < 4; ++column) mvp[4 * column] = -mvp[4 * column];  // clip x -> -x
  // Flipped triangles turn the other way round: the other side is the front.
  if (*cull == 2) *cull = 6; else if (*cull == 6) *cull = 2;
}

uint16_t FlipButtons(uint16_t buttons) {
  if (!FlipsMenuInput()) return buttons;
  constexpr uint16_t kLeft = 0x0004, kRight = 0x0008;  // XINPUT_GAMEPAD_DPAD_LEFT / _RIGHT
  const uint16_t rest = uint16_t(buttons & ~(kLeft | kRight));
  return uint16_t(rest | (buttons & kLeft ? kRight : 0) | (buttons & kRight ? kLeft : 0));
}

void FlipPad(uint8_t* gamepad) {
  if (!FlipsMenuInput()) return;
  const uint16_t buttons = FlipButtons(uint16_t(gamepad[0] << 8 | gamepad[1]));
  gamepad[0] = uint8_t(buttons >> 8), gamepad[1] = uint8_t(buttons);
  {
    constexpr int at = 4;  // the left stick's x (big-endian int16); -32768 has no opposite
    const int x = int16_t(uint16_t(gamepad[at] << 8 | gamepad[at + 1]));
    const int16_t flipped = int16_t(std::min(-x, 32767));
    gamepad[at] = uint8_t(uint16_t(flipped) >> 8), gamepad[at + 1] = uint8_t(uint16_t(flipped));
  }
}

void OnBeginPrims(uint8_t* base, uint32_t xn_context, uint32_t prim_type, uint32_t material) {
  g_batch.what = What::kNothing;
  if (g_panel_drawing) {
    // (Its corners are its draws' extremes; the matrix: clip x = x c4.x + y c5.x + c7.x.)
    const uint32_t device = Load32(base, xn_context + native::guest::context::kDevice);
    for (int i = 0; i < 3; ++i) {
      constexpr uint32_t kRow[3] = {4, 5, 7};
      g_panel_matrix[i] = device ? LoadF(base, device + native::guest::device::VsConstant(kRow[i])) : 0.0f;
    }
    const uint32_t s = Load32(base, xn_context + native::guest::context::kPrimStream);
    if (s) {
      g_batch = {What::kPanel, Load32(base, s + native::guest::stream::kPosition),
                 Load32(base, s + native::guest::stream::kStride), Load32(base, s + native::guest::stream::kCount),
                 prim_type, -1};
      if (!g_batch.vertices || g_batch.stride < 12 || g_batch.stride > 252 || g_batch.count > 8192) g_batch.what = What::kNothing;
    }
    return;
  }
  const float lift =
      g_letters && g_line_lift > 0 && material &&
              prompt_icons::IsPicturePage(Load32(base, material + native::guest::shader::kSimpleTexture))
          ? g_line_lift
          : 0.0f;
  const bool flips = (g_letters || g_sprite) && FlipsNow();
  if (!flips && lift <= 0) return;
  const What what = !flips ? What::kLift : g_letters ? What::kGlyphs : What::kSprite;
  const uint32_t stream = Load32(base, xn_context + native::guest::context::kPrimStream);
  if (!stream) return;
  const uint32_t vertices = Load32(base, stream + native::guest::stream::kPosition);
  const uint32_t stride = Load32(base, stream + native::guest::stream::kStride);
  const uint32_t count = Load32(base, stream + native::guest::stream::kCount);
  const uint32_t uv = Load32(base, stream + native::guest::stream::kUv);
  if (!vertices || stride < 12 || stride > 252 || !count || count > 8192) return;
  if (what != What::kSprite && (uv <= vertices || uv - vertices >= stride)) return;
  g_batch = {what, vertices, stride, count, prim_type, uv > vertices && uv - vertices < stride ? int(uv - vertices) : -1, lift};
}

// The batch's pictures up by `lift` of their height. Up = where the picture's
// own top is (the font pages' v runs from the bottom: the larger v).
static void Lift(uint8_t* base, const Batch& b) {
  float lo = 1e30f, hi = -1e30f, v_lo = 0, v_hi = 0;
  for (uint32_t i = 0; i < b.count; ++i) {
    const uint32_t a = b.vertices + i * b.stride;
    const float y = LoadF(base, a + 4);
    if (!std::isfinite(y)) return;
    const float v = b.uv >= 0 ? LoadF(base, a + uint32_t(b.uv) + 4) : 0;
    if (y < lo) lo = y, v_lo = v;
    if (y > hi) hi = y, v_hi = v;
  }
  if (!(hi > lo)) return;
  const float by = (v_hi >= v_lo ? 1.0f : -1.0f) * b.lift * (hi - lo);
  for (uint32_t i = 0; i < b.count; ++i) {
    const uint32_t a = b.vertices + i * b.stride + 4;
    StoreF(base, a, LoadF(base, a) + by);
  }
}

void OnEndPrims(uint8_t* base) {
  const Batch b = g_batch;
  g_batch.what = What::kNothing;
  if (b.what != What::kNothing && b.lift > 0) Lift(base, b);
  switch (b.what) {
    case What::kNothing:
    case What::kLift:
      return;
    case What::kPanel:
      for (uint32_t v = 0; v < b.count; ++v) {
        const uint32_t a = b.vertices + v * b.stride;
        const float x = LoadF(base, a) * g_panel_matrix[0] + LoadF(base, a + 4) * g_panel_matrix[1] + g_panel_matrix[2];
        if (std::isfinite(x)) g_panel_lo = std::min(g_panel_lo, x), g_panel_hi = std::max(g_panel_hi, x);
      }
      return;
    case What::kGlyphs: {
      // Two triangles or one 4-vertex strip per glyph. A triangle touches
      // both edges of its glyph, so it can be turned on its own.
      const uint32_t group = b.prim_type == 0 ? 3 : 4;
      for (uint32_t v = 0; v + group <= b.count; v += group) SwapU(base, b, v, v + group);
      return;
    }
    case What::kSprite: {
      float lo = 1e30f, hi = -1e30f;
      for (uint32_t v = 0; v < b.count; ++v) {
        const float x = LoadF(base, b.vertices + v * b.stride);
        if (!std::isfinite(x)) return;
        lo = std::min(lo, x), hi = std::max(hi, x);
      }
      g_sprite_lo = std::min(g_sprite_lo, lo), g_sprite_hi = std::max(g_sprite_hi, hi);
      const Sprite& s = g_sprites[g_sprite];
      const float sum = s.known ? s.lo + s.hi : lo + hi;
      for (uint32_t v = 0; v < b.count; ++v) {
        const uint32_t a = b.vertices + v * b.stride;
        StoreF(base, a, sum - LoadF(base, a));
      }
      return;
    }
  }
}

// ARTWORK STAYS AS IT WAS DRAWN (2026-12-25, from playtests): what is
// READ goes right to left, what is only looked at does not.
// Element and page names: tools/scrooby_dump.py lists them all.
//
// Only what a menu PAGE draws is flipped at all: the world, the HUD's portraits
// and bars, the markers over the players and the reticle aren't pages.
// Whole pages that aren't flipped either (an Arabic text on them still reads
// right to left, in its place):
struct Page {
  std::string_view name;
  bool own_input;  // its left / right stay the player's left / right too
  bool as_typed = false;  // its digits stay 0-9: what is typed there must look as it was typed
};
constexpr Page kPagesInPlace[] = {
    // The HUD (2026-12-25, playtest: it reads better in its usual places).
    {"InGame", false}, {"InGame_Announcement", false}, {"InGame_CoOp_Player1", false},
    {"InGame_CoOp_Player2", false}, {"InGame_CoOp_Player3", false}, {"InGame_CoOp_Player4", false},
    {"InGame_CollectableCounter", false}, {"InGame_MovieSkip", false}, {"InGame_LetterBox", false},
    // (InGame_MessageBar is NOT here: the card of achievements, level-ups, voodoo
    // dolls and messages is read like a menu's, picture first: at the right.
    // It stands in the middle of the screen, so flipping leaves it in its place.)
    // The title's logo; the main menu's N. V. frame with its gears; its door.
    {"GameStart_Title", false}, {"FE_NV_Frame", false}, {"GameStart_NV_Door", false},
    // Screens composed around a picture or a 3D model beside it, off centre.
    {"GameStart_ConceptArt", true}, {"GameStart_MovieSelection", true}, {"GameStart_EnemyInfo", true},
    {"GameStart_SkinSelection", true},
    // The keyboard for names: Latin letters, left to right.
    {"GameStart_NameEntry", true, true}};
// Pictures that stay where they are, on pages that are flipped:
constexpr std::string_view kInPlace[] = {
    // the gears and the hinge that hold a glass panel
    "cog", "cog1", "cog2", "Hinge", "PageHinge", "OptionsMenu_PanelHinge", "PlyHinge", "NVtop", "NVbottom",
    // the Missions screen's marks on the 3D map (the map itself isn't flat)
    "WorldMapArrow", "CrashIndicator", "MissionIndicator0", "MissionIndicator1", "MissionIndicator2",
    "MissionIndicator3", "MissionIndicator4", "MissionIndicator5"};
// TEXTS that stay where they are (2026-12-25, playtest): the tab row over a
// panel. Its two ends are the keys / shoulder buttons that turn it (Q and E,
// LB and RB), and those have a left and a right of their own: Q is the left
// key in every language. So "previous" stays on the left, "next" on the right.
// (Names somebody typed: their digits stay as typed.)
constexpr std::string_view kTypedTexts[] = {"Slot1_Name", "Slot2_Name", "Slot3_Name"};
constexpr std::string_view kTextsInPlace[] = {
    // Options (options_page.cpp) and the online Players screen
    "OptTabPrev", "OptTab", "OptTabNext", "OptTabLB", "OptTabRB", "LobTab0", "LobTab1", "LobTabLB", "LobTabRB"};
std::unordered_map<uint64_t, bool> g_texts_in_place;  // their keys (made at the first text drawn)
std::unordered_map<uint64_t, bool> g_typed_texts;

// The Players screen (2026-12-25, playtest): its four cards stand where the
// players do on a shared screen, player 1 on the left. It borrows the Options'
// page, so the page itself says when (options/options_menu.cpp).
uint32_t g_kept_page = 0;
void KeepPageInPlace(uint32_t page) { g_kept_page = page; }

// Pictures in a row that is read: they change places with it, not their look.
constexpr std::string_view kUpright[] = {
    "Slot1_Art", "Slot2_Art", "Slot3_Art", "BinkLogo", "ProLogic",
    // the port's own: achievement pictures, the Players screen's controllers
    // (AchBar*: the message card's picture, a level-up's face and the disc behind it)
    "AchBarIcon", "AchBarPortrait", "AchBarDisc", "AchCardIcon0", "AchCardIcon1", "AchCardIcon2", "PlyPic0", "PlyPic1", "PlyPic2",
    "PlyPic3", "PlyPairKeys", "PlyPairPad",
    // the Brightness row's grey scale: its squares are numbered (2026-12-26)
    "OptGuide"};
// (Everything else is flipped with the layout: arrows, stars, lines, cards.)

PageScope::PageScope(PPCContext& ctx, uint8_t* base, uint32_t element) {
  if (!element || !On()) return;
  counted_ = true;
  ++g_menu_pages;
  static std::unordered_map<uint64_t, const Page*> pages;
  if (pages.empty()) {
    for (const Page& p : kPagesInPlace) {
      pages[scrooby::KeyOf(ctx, base, p.name)] = &p;  // (the key's name with or without its file ending)
      pages[scrooby::KeyOf(ctx, base, std::string(p.name) + ".pag")] = &p;
    }
  }
  static constexpr Page kKept{"", true};
  const auto it = pages.find(scrooby::KeyAt(base, element));
  const Page* page = element == g_kept_page ? &kKept : it != pages.end() ? it->second : nullptr;
  if (!page) return;
  in_place_ = true;
  ++g_in_place;
  if (page == &kKept) {  // (it follows its glass panel while it slides, as the gears do)
    follows_ = true;
    ++g_follows_panel;
  }
  if (page->as_typed) as_typed_ = true, ++g_as_typed;
  if (page->own_input) g_own_input_page = Clock::now().time_since_epoch().count();
}
PageScope::~PageScope() {
  if (as_typed_) --g_as_typed;
  if (follows_) --g_follows_panel;
  if (in_place_) --g_in_place;
  if (counted_) --g_menu_pages;
}


ModelScope::ModelScope() : flipped_(FlipsNow()) {
  if (flipped_) ++g_in_place;
}
ModelScope::~ModelScope() {
  if (flipped_) --g_in_place;
}

TextScope::TextScope(PPCContext& ctx, uint8_t* base, uint32_t text) {
  if (!text || !On()) return;
  if (g_texts_in_place.empty()) {
    for (const auto name : kTextsInPlace) g_texts_in_place[scrooby::KeyOf(ctx, base, name)] = true;
    for (const auto name : kTypedTexts) g_typed_texts[scrooby::KeyOf(ctx, base, name)] = true;
  }
  g_text_from = Load32(base, text + 156);  // (the string drawn: scrooby.cpp TEXT OWNERSHIP)
  if (g_typed_texts.contains(scrooby::KeyAt(base, text))) typed_ = true, ++g_as_typed;
  if (!TextStaysInPlace(base, text)) return;
  // (As a picture that stays: it follows its panel while a menu slides in.)
  in_place_ = true;
  g_sprite_in_place = true;
  ++g_in_place;
}
TextScope::~TextScope() {
  g_text_from = 0;
  if (typed_) --g_as_typed;
  if (!in_place_) return;
  g_sprite_in_place = false;
  --g_in_place;
}
bool TextStaysInPlace(const uint8_t* base, uint32_t element) {
  return element && On() && g_texts_in_place.contains(scrooby::KeyAt(base, element));
}

void BeginSprite(PPCContext& ctx, uint8_t* base, uint32_t element) {
  if (!element || !On()) return;
  static std::unordered_map<uint64_t, bool> keys;  // key -> in place (else upright)
  static std::unordered_map<uint64_t, bool> panels;
  if (keys.empty()) {
    for (const auto name : kPanels) panels[scrooby::KeyOf(ctx, base, name)] = true;
    for (const auto name : kInPlace) keys[scrooby::KeyOf(ctx, base, name)] = true;
    for (const auto name : kUpright) keys[scrooby::KeyOf(ctx, base, name)] = false;
  }
  const uint64_t key = scrooby::KeyAt(base, element);
  g_panel_drawing = panels.contains(key);
  g_panel_lo = 1e30f, g_panel_hi = -1e30f;
  const auto it = keys.find(key);
  if (it == keys.end()) return;
  if (it->second) {
    g_sprite_in_place = true;
    ++g_in_place;
    return;
  }
  g_sprite = element;
  g_sprite_lo = 1e30f, g_sprite_hi = -1e30f;
}
void EndSprite() {
  if (g_panel_drawing) {
    g_panel_drawing = false;
    if (g_panel_hi > g_panel_lo) {
      g_panel_middle = (g_panel_lo + g_panel_hi) / 2;
      g_panel_drawn = Clock::now().time_since_epoch().count();
    }
  }
  if (g_sprite_in_place) {
    g_sprite_in_place = false;
    --g_in_place;
  }
  if (!g_sprite) return;
  if (g_sprite_hi > g_sprite_lo) g_sprites[g_sprite] = {true, g_sprite_lo, g_sprite_hi};
  g_sprite = 0;
}

}  // namespace mirror

// ---------------------------------------------------------------------------
// The font's functions (game's main thread; see the top)
// ---------------------------------------------------------------------------

// 1. One line fitted: its glyph list into visual order. r3 = font, r4 = the
// string from this line's first character, r8 = the shadow list is made too.
extern "C" REX_FUNC(__imp__sub_823C4B38);
extern "C" REX_FUNC(sub_823C4B38) {
  using namespace mirror;
  const uint32_t font = ctx.r3.u32;
  // In Arabic, a word with Latin letters keeps the game's own digits
  // (arabic.h Numbers): the line is fitted from a copy with their codes in it.
  if (const uint32_t copy = WithNumberCodes(base, ctx.r4.u32)) ctx.r4.u64 = copy;
  const uint32_t string = ctx.r4.u32;
  const bool shadows = (ctx.r8.u32 & 0xFF) != 0;
  g_line_arabic = false;
  g_line_lift = 0;
  __imp__sub_823C4B38(ctx, base);
  const int count = int(ctx.r3.s32);
  if (count < 1 || count > kMaxLine) return;
  static thread_local std::vector<arabic::Placed> order;
  std::array<char16_t, kMaxLine> line;
  std::array<uint32_t, kMaxLine> glyphs, twins{};
  for (int i = 0; i < count; ++i) {
    const uint8_t* p = GuestPtr(base, string + 2 * uint32_t(i));
    line[size_t(i)] = char16_t(p[0] << 8 | p[1]);
    glyphs[size_t(i)] = Load32(base, kLineGlyphs + 4 * uint32_t(i));
    if (shadows) twins[size_t(i)] = Load32(base, kLineShadows + 4 * uint32_t(i));
    g_line_arabic |= IsArabicForm(line[size_t(i)]);
  }
  g_line_lift = !g_line_arabic ? 0.0f
                : prompt_icons::FontNameAt(font).find("Large") != std::string::npos ? kLiftLarge : kLiftSmall;
  const bool flipped = FlipsNow();
  if (flipped) {
    arabic::VisualOrder(line.data(), count, &order);
  } else if (!arabic::VisualOrderUnmirrored(line.data(), count, &order)) {
    return;
  } else if (arabic::Running() && marquee::DrawnJustify() == 1) {
    // Lines ending at the right: the space a line was broken at is part of its
    // width, so at the right end it would push the line in by its own width. To
    // the left end with it.
    int n = count;
    while (n > 0 && line[size_t(order[size_t(n - 1)].from)] == u' ') --n;
    std::rotate(order.begin(), order.begin() + n, order.end());
  }
  const uint32_t records = Load32(base, font + kFontRecords), shadow_records = Load32(base, font + kFontShadows);
  for (int i = 0; i < count; ++i) {
    const arabic::Placed& p = order[size_t(i)];
    uint32_t glyph = glyphs[size_t(p.from)], twin = twins[size_t(p.from)];
    if (p.as != line[size_t(p.from)]) {
      // Another character's picture (a bracket turned round): its record. The
      // game has already counted the line's letters per font page, so the count
      // moves along when the other bracket is on another page. (It used to be
      // turned only on the SAME page: letters added to the font pushed ( and )
      // apart, and every bracket in the menus faced the wrong way, 2027-01-01.)
      const int r = RecordOf(base, font, p.as);
      const uint32_t other = r >= 0 ? records + kRecordSize * uint32_t(r) : 0;
      if (other) {
        const uint32_t was = PageCountOf(Load32(base, glyph + 20)), now = PageCountOf(Load32(base, other + 20));
        if (was != now) {
          Store32(base, was, Load32(base, was) - 1);
          Store32(base, now, Load32(base, now) + 1);
        }
        glyph = other;
        if (shadows) {  // (the shadows' list has counts of its own: sub_823C3E28)
          const uint32_t old = twin;
          twin = shadow_records + kRecordSize * uint32_t(r);
          const uint32_t from = ShadowCountOf(Load32(base, old)), to = ShadowCountOf(Load32(base, twin));
          if (from != to) {
            Store32(base, from, Load32(base, from) - 1);
            Store32(base, to, Load32(base, to) + 1);
          }
        }
      }
    }
    if (IsArabicForm(p.as) != flipped) {  // (made for the other way: see SidesExchanged)
      glyph = SidesExchanged(base, glyph);
      if (shadows) twin = SidesExchanged(base, twin);
    }
    Store32(base, kLineGlyphs + 4 * uint32_t(i), glyph);
    if (shadows) Store32(base, kLineShadows + 4 * uint32_t(i), twin);
  }
}

// 3. The three that write a line's quads: what they draw is letters.
#define MIRROR_LETTERS(address)                    \
  extern "C" REX_FUNC(__imp__sub_##address);       \
  extern "C" REX_FUNC(sub_##address) {             \
    const bool before = mirror::g_letters;         \
    mirror::g_letters = true;                      \
    __imp__sub_##address(ctx, base);               \
    mirror::g_letters = before;                    \
    native::recorder::ReleaseLetters();                 \
  }
MIRROR_LETTERS(823C4FA0)
MIRROR_LETTERS(823C5430)
MIRROR_LETTERS(823C5230)
#undef MIRROR_LETTERS
