// =============================================================================
// input/prompt_icons.cpp -- see prompt_icons.h
// =============================================================================
#include "prompt_icons.h"
#include "world/trigger_volume_hooks.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/thread/mutex.h>

#include "../ui/font_letters.h"
#include "../data/data_patcher.h"
#include "../data/pure3d.h"
#include "../guest_memory.h"
#include "../pddi/intercept.h"
#include "../gameplay/game_mods.h"
#include "../net/state_sync.h"
#include "../players/marker_names.h"
#include "../players/more_players.h"
#include "../ui/game_font.h"
#include "../ui/scrooby.h"
#include "../ui/marquee.h"
#include "../ui/hud_scale.h"
#include "bindings.h"
#include "keyboard_mouse.h"
#include "players.h"
#include "../players/dummy_players.h"
#include "../players/players_setup.h"
#include "../players/split_screen.h"

// stb_image (from the SDK's source tree), private to this file.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "stb_image.h"

// Scrooby element helpers the side prompt's per-view slide calls
// (SideViewLook; the display's own update sub_8225B750 calls the same).
extern "C" REX_FUNC(__imp__sub_82370A58);  // element: reset its transform
extern "C" REX_FUNC(__imp__sub_82370E98);  // element: move by (r4, r5) pixels
extern "C" REX_FUNC(__imp__sub_82370888);  // element: alpha = f1 (0..1)
extern "C" REX_FUNC(__imp__sub_8225B928);  // announcement display: clear (r4 = 0: whoever shows it)
#include "../language/arabic.h"
#include "../language/texts.h"

REXCVAR_DEFINE_BOOL(coop_spots_for_players_3_4, true, "CrashMoM",
                    "Players 3-4 count in player 1's / player 2's spot checks (the side prompts: a dig spot's "
                    "\"spin here\"...); the levels only made them for players 1-2");
REXCVAR_DEFINE_INT32(button_prompts, 0, "CrashMoM",
                     "Button prompts: 0 = the device used last, 1 = keyboard and mouse keys, "
                     "2 = controller buttons");
REXCVAR_DEFINE_INT32(keyboard_icons, 0, "CrashMoM",
                     "Keyboard and mouse prompt pictures: 0 = light keys, 1 = dark keys");
REXCVAR_DEFINE_INT32(controller_icons, 0, "CrashMoM",
                     "Controller prompt pictures: 0 = automatic (by the controller in use: "
                     "PlayStation 5 / 4, Switch, Xbox One / Series; any other = the game's own), "
                     "1 = the game's own Xbox 360 buttons, 2 = Xbox Series, 3 = DualSense (PlayStation 5), "
                     "4 = DualShock (PlayStation 4), 5 = Joy-Con (Switch)");
REXCVAR_DEFINE_STRING(debug_fake_pad_styles, "", "CrashMoM",
                      "Debug: the button pictures of --debug_fake_pads' controllers 2, 3, 4 (with "
                      "Controller Icons = automatic), comma-separated: xbox-series, ps5, ps4, switch, 360 "
                      "(e.g. \"ps5,switch,xbox-series\": every test player in a look of their own)");

// Point a Scrooby text at a borrowed string (0 = its text bank default);
// ui/scrooby.cpp's wrapper frees an owned copy first.
extern "C" REX_FUNC(sub_823731D0);

// Pure3D's TextureFontLoader::LoadObject (vtable 0x8200E420 slot 5): r4 =
// where to store the font it builds.
extern "C" REX_FUNC(__imp__sub_823C5DA0);

REXCVAR_DECLARE(bool, simple_spinning);  // gameplay/game_mods.cpp
REXCVAR_DECLARE(bool, keep_spinning);

extern "C" REX_FUNC(sub_82370EE8);  // a menu element: move by (dx, dy) canvas units
namespace prompt_icons {
namespace {

using kbm::Action;
using kbm::Input;
using Clock = std::chrono::steady_clock;

// --- Game addresses (prompt_icons.h, findings/37) ------------------------------

constexpr uint32_t kTextureFontVtable = 0x8200E394;  // pure3d::TextureFont
constexpr uint32_t kFontPageCount = 60;              // u32
constexpr uint32_t kFontPages = 64;                  // -> pure3d::Texture*[count]
constexpr uint32_t kTexturePddi = 24;                // pure3d::Texture -> pddiTexture (xnTexture)
// xnTexture (native/guest.h, namespace texture): its D3D texture, the ring of
// 16 palettes with the index of the one in use, and "8-bit palettized".
constexpr uint32_t kXnD3DTexture = 20, kXnPalettes = 24, kXnPaletteIndex = 88,
                   kXnPaletteMode = 276;
constexpr uint32_t kD3DFetch = 28;  // a D3D texture's GPU fetch constant (6 words)
// A Scrooby text element: +156 = the string it shows (UTF-16 big-endian).
constexpr uint32_t kTextString = 156;

// GPU fetch constant fields (xenos::xe_gpu_texture_fetch_t): word 0 bits
// 22-30 pitch (/32 texels), 31 tiled; word 1 bits 0-5 format, 6-7 endian,
// 12-31 base address (4 KB units); word 2 = width - 1 | (height - 1) << 13.
constexpr uint32_t kFormat8 = 2, kFormat8888 = 6;

uint32_t Load32(uint8_t* base, uint32_t a) {
  const uint8_t* p = GuestPtr(base, a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Store32(uint8_t* base, uint32_t a, uint32_t v) {
  uint8_t* p = GuestPtr(base, a);
  p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}

// --- The prompt characters we redraw -----------------------------------------

enum class Kind : uint8_t {
  kKey,    // one key: `action`'s
  kStick,  // four keys from `action` on (up, down, left, right in Action order)
  kSpin,   // `action`'s key and a circling arrow
  kSlot,   // a KEY SLOT: whatever key KeyGlyph() lent it (the Options rows)
  kPlayerSlot,  // a PLAYER SLOT: one player's picture of a prompt (PlayerGlyph, below)
};
struct Prompt {
  char16_t character;
  // The disc glyph whose picture this one starts as: itself, except for the
  // two MENU glyphs our font patch adds (copies of the A and B pictures).
  char16_t source;
  const char* name;  // the 360 control, for the log
  Kind kind;
  Action action;
  // Added to the small font only (Titans_Small): the font has room for 64
  // pages (below, "64 PAGES"), the large one for fewer of ours.
  bool small_only = false;
};
// The menus' own A, B, X, Y, LB, RB (prompt_icons.h "Menus"): characters of
// the Unicode private use area (no game text contains them), numbered after
// the glyphs they copy.
constexpr char16_t kMenuA = u'\uE0B1', kMenuB = u'\uE0B2', kMenuX = u'\uE0B3',
                   kMenuY = u'\uE0B4', kMenuLB = u'\uE0BE', kMenuRB = u'\uE0B8';
constexpr Prompt kBasePrompts[] = {
    {u'\u00B1', u'\u00B1', "A", Kind::kKey, kbm::kJump},
    {u'\u00B2', u'\u00B2', "B", Kind::kKey, kbm::kJack},
    {u'\u00B3', u'\u00B3', "X", Kind::kKey, kbm::kLightAttack},
    {u'\u00B4', u'\u00B4', "Y", Kind::kKey, kbm::kHeavyAttack},
    {u'\u00B5', u'\u00B5', "Back", Kind::kKey, kbm::kMap},
    {u'\u00B6', u'\u00B6', "Start", Kind::kKey, kbm::kPause},
    {u'\u00B7', u'\u00B7', "RT", Kind::kKey, kbm::kBlock},
    {u'\u00B8', u'\u00B8', "RB", Kind::kKey, kbm::kPocket},
    {u'\u00BD', u'\u00BD', "LT", Kind::kKey, kbm::kTitanSpecial},
    {u'\u00BE', u'\u00BE', "LB", Kind::kKey, kbm::kLeftBumper},
    {u'\u00B9', u'\u00B9', "left stick", Kind::kStick, kbm::kMoveUp},
    {u'\u00A5', u'\u00A5', "right stick", Kind::kStick, kbm::kRightStickUp},
    {u'\u00BC', u'\u00BC', "rotate", Kind::kSpin, kbm::kSpin},
    // Added by our font patch (the last pages of each font, in this order).
    {kMenuA, u'\u00B1', "menu A", Kind::kKey, kbm::kMenuConfirm},
    {kMenuB, u'\u00B2', "menu B", Kind::kKey, kbm::kMenuBack},
    {kMenuX, u'\u00B3', "menu X", Kind::kKey, kbm::kMenuX},
    {kMenuY, u'\u00B4', "menu Y", Kind::kKey, kbm::kMenuY},
    {kMenuLB, u'\u00BE', "menu LB", Kind::kKey, kbm::kMenuTabLeft},
    {kMenuRB, u'\u00B8', "menu RB", Kind::kKey, kbm::kMenuTabRight},
    // KEY SLOTS (2026-10-15): pictures of ANY key, lent out by KeyGlyph() for
    // the Options screen's key rows (copies of the A picture until then).
    {u'\uE100', u'\u00B1', "key slot 0", Kind::kSlot, kbm::kJump},
    {u'\uE101', u'\u00B1', "key slot 1", Kind::kSlot, kbm::kJump},
    {u'\uE102', u'\u00B1', "key slot 2", Kind::kSlot, kbm::kJump},
    {u'\uE103', u'\u00B1', "key slot 3", Kind::kSlot, kbm::kJump},
    {u'\uE104', u'\u00B1', "key slot 4", Kind::kSlot, kbm::kJump},
    {u'\uE105', u'\u00B1', "key slot 5", Kind::kSlot, kbm::kJump},
    {u'\uE106', u'\u00B1', "key slot 6", Kind::kSlot, kbm::kJump},
    {u'\uE107', u'\u00B1', "key slot 7", Kind::kSlot, kbm::kJump},
    {u'\uE108', u'\u00B1', "key slot 8", Kind::kSlot, kbm::kJump},
    {u'\uE109', u'\u00B1', "key slot 9", Kind::kSlot, kbm::kJump},
    {u'\uE10A', u'\u00B1', "key slot 10", Kind::kSlot, kbm::kJump},
    {u'\uE10B', u'\u00B1', "key slot 11", Kind::kSlot, kbm::kJump},
    {u'\uE10C', u'\u00B1', "key slot 12", Kind::kSlot, kbm::kJump},
    {u'\uE10D', u'\u00B1', "key slot 13", Kind::kSlot, kbm::kJump},
    {u'\uE10E', u'\u00B1', "key slot 14", Kind::kSlot, kbm::kJump},
    {u'\uE10F', u'\u00B1', "key slot 15", Kind::kSlot, kbm::kJump},
    // BIG SLOTS (2026-10-15): the same, as copies of the LEFT STICK's picture
    // (its 128 x 128 page): a key drawn there is as big as the stick. For the
    // spin rows' "OR Q" under "stick + arrow" (playtest: an A-sized Q looked
    // small next to the stick).
    {u'\uE110', u'\u00B9', "big key slot 0", Kind::kSlot, kbm::kJump},
    {u'\uE111', u'\u00B9', "big key slot 1", Kind::kSlot, kbm::kJump},
    {u'\uE112', u'\u00B9', "big key slot 2", Kind::kSlot, kbm::kJump},
    {u'\uE113', u'\u00B9', "big key slot 3", Kind::kSlot, kbm::kJump},
    // CARD SLOTS (2026-10-15): copies of the A picture's page (64 x 64, which
    // sits on the text line like a letter), the picture FILLING the page's
    // width (key, button or stick alike): for pictures inside the Options
    // cards' small print, where a stick squeezed into the A's own 49-pixel
    // circle was too small to make out (playtest). (A first version copied
    // the stick's 128 x 96 page: much too big, and it hung below the line.)
    {u'\uE114', u'\u00B1', "card slot 0", Kind::kSlot, kbm::kJump, true},
    {u'\uE115', u'\u00B1', "card slot 1", Kind::kSlot, kbm::kJump, true},
    {u'\uE116', u'\u00B1', "card slot 2", Kind::kSlot, kbm::kJump, true},
    {u'\uE117', u'\u00B1', "card slot 3", Kind::kSlot, kbm::kJump, true},
    {u'\uE118', u'\u00B1', "card slot 4", Kind::kSlot, kbm::kJump, true},
    {u'\uE119', u'\u00B1', "card slot 5", Kind::kSlot, kbm::kJump, true},
    // PLAYER SLOTS (2026-10-17): one player's own picture of a prompt glyph,
    // lent out by PlayerGlyph() (below, "EACH PLAYER'S OWN PICTURES"); copies
    // of the A picture's page. Small font only.
    {u'\uE120', u'\u00B1', "player slot 0", Kind::kPlayerSlot, kbm::kJump, true},
    {u'\uE121', u'\u00B1', "player slot 1", Kind::kPlayerSlot, kbm::kJump, true},
    {u'\uE122', u'\u00B1', "player slot 2", Kind::kPlayerSlot, kbm::kJump, true},
    {u'\uE123', u'\u00B1', "player slot 3", Kind::kPlayerSlot, kbm::kJump, true},
    {u'\uE124', u'\u00B1', "player slot 4", Kind::kPlayerSlot, kbm::kJump, true},
    {u'\uE125', u'\u00B1', "player slot 5", Kind::kPlayerSlot, kbm::kJump, true},
    {u'\uE126', u'\u00B1', "player slot 6", Kind::kPlayerSlot, kbm::kJump, true},
    {u'\uE127', u'\u00B1', "player slot 7", Kind::kPlayerSlot, kbm::kJump, true},
    {u'\uE128', u'\u00B1', "player slot 8", Kind::kPlayerSlot, kbm::kJump, true},
    {u'\uE129', u'\u00B1', "player slot 9", Kind::kPlayerSlot, kbm::kJump, true},
};
constexpr size_t kSmallSlots = 16, kBigSlots = 4, kCardSlots = 6;
constexpr size_t kSlotCount = kSmallSlots + kBigSlots + kCardSlots;
constexpr size_t kFirstBig = kSmallSlots, kFirstCard = kSmallSlots + kBigSlots;  // slot numbers
// A card slot's picture: the page's whole width (a stick, wider than tall,
// gets all 64), at most this many rows, centred where the A's own circle is
// (49 rows): a little larger than the game's buttons, still inside a line.
constexpr int kCardSlotRows = 54;
// How big a big slot's key is, against the stick's picture (playtest: 1.0 =
// too big, the A-sized slot = too small).
constexpr float kBigSlotScale = 0.65f;
constexpr char16_t kFirstSlot = u'\uE100';
constexpr size_t kPlayerSlots = 10;
constexpr char16_t kFirstPlayerSlot = u'\uE120';
constexpr size_t kBaseAdded = 6 + kSlotCount + kPlayerSlots;  // menu glyphs, key slots, player slots
constexpr size_t kDiscPrompts = std::size(kBasePrompts) - kBaseAdded;

// 64 PAGES (2026-10-17): a font's pages can't go past 64. The font's draw
// (sub_823C4FA0 and the glyph batching around 0x823C4324) keeps per-page
// tables in fixed globals of 64 entries each (0x8257E6E0 glyph counts,
// 0x8257E7E0, 0x8257F0E0, 0x8257F1E0 vertex lists: 256 bytes apart), and
// clears / fills them for EVERY page of the font: a 65th page writes into
// the next table. Found when a full copy of the prompt glyphs per player
// (19 x 3 more pages) drew nothing past page 64 (and wrote over those
// tables). The disc's fonts have 22 (Titans_Small) and 36 (Titans_Large)
// pages; ours: Small 22 + 6 menu glyphs + 26 key slots + 10 player slots =
// 64, Large 36 + 6 + 20 key slots (no card slots, no player slots) = 62.
constexpr uint32_t kMaxFontPages = 64;

// The prompts a font gets: the disc's, then the ones our font patch adds (in
// this order, after the disc's pages); the large font skips small_only ones.
std::vector<const Prompt*> PromptsFor(bool large) {
  std::vector<const Prompt*> v;
  for (const Prompt& p : kBasePrompts) {
    if (!(large && p.small_only)) v.push_back(&p);
  }
  return v;
}
size_t AddedPrompts(bool large) { return PromptsFor(large).size() - kDiscPrompts; }
// Which font by its disc page count (Titans_Large 36, Titans_Small 22).
bool IsLargeFont(uint32_t disc_pages) { return disc_pages > 30; }
// The world's B (State::textures_loaded): the B button, Jack on the keyboard.
constexpr Prompt kWorldB{0, u'\u00B2', "world B", Kind::kKey, kbm::kJack};
constexpr std::string_view kWorldPackage = "package\\bca1bc0b.p3d";
constexpr std::string_view kWorldTexture = "FE_360_b_button_64.tga";
// WORLD B: THE BUTTON'S MATERIAL (2026-10-15). The B is drawn on a 12-sided
// coin mesh (THE BUTTON'S SHAPE, below) by the material "HUD_button_circle_m"
// (chunk 0x11000 in the same package): opaque, ALPHA TEST OFF (ATST 0), so
// every pixel is solid and a see-through one is drawn as its colour: black.
// The red ball's dark rim on screen is exactly that (with the B's picture
// emptied, a black 12-gon remained; filled with magenta, a magenta 12-gon).
// The data patch switches the material's alpha test ON (ATST 1; its compare
// ACMP 4 = greater, threshold ACTH 0.5): our pictures keep their transparency
// and their see-through parts are left out.
constexpr std::string_view kWorldMaterial = "HUD_button_circle_m";
constexpr uint32_t kCategoryJoinedAssets = 10;  // data_patcher category of its package
constexpr std::string_view kWorldMesh = "evil_circle_geoShape";  // THE BUTTON'S SHAPE (below)
constexpr uint32_t kChunkMesh = 0x10000, kChunkPrimGroup = 0x10020, kChunkPositions = 0x10005, kChunkUvs = 0x10007;
constexpr uint32_t kChunkShader = 0x11000, kChunkShaderInt = 0x11003;

// --- The pages as the disc has them ------------------------------------------

constexpr std::string_view kPackage = "package\\b4c85fe7.p3d";
constexpr uint32_t kChunkTextureFont = 0x22000, kChunkGlyphs = 0x22001;
constexpr uint32_t kChunkTexture = 0x19000, kChunkImage = 0x19001, kChunkImageData = 0x19002;

struct DiscPage {
  uint32_t width = 0, height = 0;
  std::vector<uint8_t> indices;  // rows top to bottom (as the TGA's descriptor says)
  std::vector<uint8_t> palette;  // B, G, R, A per entry
  uint32_t colours = 0;          // palette entries in the file
};
struct DiscFont {
  std::string name;
  uint32_t page_count = 0;
  std::map<char16_t, uint32_t> page_of;  // disc prompt character -> its page
  std::map<uint32_t, DiscPage> pages;    // only the prompt pages
};

const pure3d::Chunk* ChildWith(const std::vector<pure3d::Chunk>& list, uint32_t id) {
  for (const pure3d::Chunk& c : list) {
    if (c.id == id) return &c;
  }
  return nullptr;
}

// A texture chunk's TGA (game_font.cpp reads the same; here the indices and
// palette themselves, not just the alpha).
bool DecodeTga(const pure3d::Bytes& d, const pure3d::Chunk& texture, DiscPage& out) {
  // (The child lists are kept in locals: ChildWith points into them.)
  const std::vector<pure3d::Chunk> in_texture = pure3d::ChildrenOf(d, texture);
  const pure3d::Chunk* image = ChildWith(in_texture, kChunkImage);
  if (!image) return false;
  const std::vector<pure3d::Chunk> in_image = pure3d::ChildrenOf(d, *image);
  const pure3d::Chunk* data = ChildWith(in_image, kChunkImageData);
  if (!data || data->data_size < 16 + 18) return false;
  const uint8_t* tga = &d[data->offset + 16];
  const size_t size = std::min<size_t>(pure3d::Le32(&d[data->offset + 12]), data->data_size - 16);
  if (size < 18 || tga[1] != 1 || tga[2] != 1 || tga[7] != 32 || tga[16] != 8) return false;
  out.colours = uint32_t(tga[5] | tga[6] << 8);
  out.width = uint32_t(tga[12] | tga[13] << 8);
  out.height = uint32_t(tga[14] | tga[15] << 8);
  const bool top_down = (tga[17] & 0x20) != 0;
  const size_t palette_at = 18 + tga[0];
  const size_t pixels_at = palette_at + 4 * out.colours;
  if (out.colours == 0 || out.colours > 256 ||
      pixels_at + size_t(out.width) * out.height > size) {
    return false;
  }
  out.palette.assign(tga + palette_at, tga + palette_at + 4 * out.colours);
  out.palette.resize(256 * 4, 0);
  out.indices.resize(size_t(out.width) * out.height);
  for (uint32_t y = 0; y < out.height; ++y) {
    const uint32_t row = top_down ? y : out.height - 1 - y;
    std::memcpy(&out.indices[size_t(y) * out.width], tga + pixels_at + size_t(row) * out.width,
                out.width);
  }
  return true;
}

// Both fonts' prompt pages from the player's own disc data (never saved).
std::vector<DiscFont> ReadDiscFonts() {
  std::vector<DiscFont> fonts;
  pure3d::Bytes d;
  std::string error;
  pure3d::Chunk root;
  std::vector<pure3d::Chunk> top;
  if (!data_patcher::ReadArchiveFile(kPackage, &d, &error) || !pure3d::Parse(d, &root, &top)) {
    REXLOG_WARN("Prompt pictures: can't read {} ({})", kPackage, error);
    return fonts;
  }
  for (const pure3d::Chunk& c : top) {
    if (c.id != kChunkTextureFont || c.data_size < 17) continue;
    DiscFont font;
    const size_t length = d[c.offset + 16];
    font.name.assign(reinterpret_cast<const char*>(&d[c.offset + 17]),
                     std::min<size_t>(length, c.data_size - 17));
    font.name = font.name.substr(0, font.name.find('\0'));
    std::vector<const pure3d::Chunk*> textures;
    const std::vector<pure3d::Chunk> parts = pure3d::ChildrenOf(d, c);
    for (const pure3d::Chunk& p : parts) {
      if (p.id == kChunkTexture) textures.push_back(&p);
    }
    font.page_count = uint32_t(textures.size());
    for (const pure3d::Chunk& p : parts) {
      if (p.id != kChunkGlyphs || p.data_size < 16) continue;
      const size_t count = pure3d::Le32(&d[p.offset + 12]);
      for (size_t i = 0; i < count && 16 + 40 * (i + 1) <= p.data_size; ++i) {
        const uint8_t* r = &d[p.offset + 16 + 40 * i];
        const uint32_t page = pure3d::Le32(r), character = pure3d::Le32(r + 36);
        if (!(page & 0x80000000u)) continue;  // a letter, not a picture
        const uint32_t index = page & 0xFFFF;
        for (size_t k = 0; k < kDiscPrompts; ++k) {
          const Prompt& prompt = kBasePrompts[k];
          if (prompt.character != character || index >= textures.size()) continue;
          DiscPage dp;
          if (DecodeTga(d, *textures[index], dp)) {
            font.page_of[prompt.character] = index;
            font.pages[index] = std::move(dp);
          }
        }
      }
    }
    if (!font.pages.empty()) fonts.push_back(std::move(font));
  }
  return fonts;
}

// A texture of the world's B as the disc has it (in kWorldPackage).
// THE BUTTON'S SHAPE (2026-10-15). The B's mesh, "evil_circle_geoShape", is
// a 12-sided coin (radius 0.36, 0.27 thick, the front a shallow dome) whose
// texture coordinates are a flat projection (u = 0.5 + 1.261 x, v = 0.5 -
// 1.261 y): on screen a 12-sided window onto the 64 x 64 picture, radius 0.454
// of it. A key picture is square, so the data patch makes the coin's faces
// SQUARE (each rim corner moved out to the square: those at 0 / 90 / 180 /
// 270 degrees to the edge middles, the pairs at 30 / 60 degrees etc. both to
// their quadrant's corner; texture coordinates by the same projection), and
// bakes the 12-sided window into the game's own B picture instead: its
// pixels outside that window get a see-through palette colour (with the
// material's alpha test on, they're left out), every other colour is made
// opaque (the material drew them all opaque: the dark rim around the ball is
// "see-through" black inside the window). So the game's B looks exactly as
// before, and a key is a whole square key.
constexpr float kCoinWindow = 0.454f;  // the 12-sided window's corner radius, fraction of the picture
// The world B's copies (PatchWorldButton): 0-3 = players 1-4's, 4 = the jack
// symbol's (a stunned titan out of everyone's reach: WHO CAN JACK IT).
constexpr int kJackSymbol = 4;
constexpr float kJackSymbolScale = 1.7f;
// Its size in a top-and-bottom split screen view (2 players): 1.7 x 0.75.
constexpr float kJackSymbolStackedFactor = 0.75f;
// The jack symbol's page is the B's 64 x 64 picture ENLARGED this many times
// (256 x 256, PatchWorldButton): drawn 1.7x a button, the mask's detail
// needs more than 64 pixels (2026-10-30, higher-quality mask).
constexpr uint32_t kJackPageScale = 4;  // the jack symbol's coin, drawn this much bigger (CoinGroup::scale)

// Bakes the window into the game's B: `indices` w x h (either row order: the
// window is symmetric), `palette` BGRA x `colours`. The see-through colour =
// the first palette entry no pixel uses. False if there's none.
bool BakeWorldButton(uint8_t* indices, uint32_t w, uint32_t h, uint8_t* palette, size_t colours) {
  std::array<bool, 256> used{};
  for (size_t i = 0; i < size_t(w) * h; ++i) used[indices[i]] = true;
  size_t clear = colours;
  for (size_t i = 0; i < colours && clear == colours; ++i) {
    if (!used[i]) clear = i;
  }
  if (clear == colours) return false;
  for (size_t i = 0; i < colours; ++i) palette[4 * i + 3] = 255;
  std::fill(palette + 4 * clear, palette + 4 * clear + 4, uint8_t(0));
  // Inside the 12-gon (corners at 0, 30, 60... degrees): within its inner
  // radius along each edge's normal (15, 45, 75... degrees), half a pixel to spare.
  const float r = kCoinWindow * float(w) * std::cos(15.0f * 3.14159265f / 180.0f) + 0.5f;
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      const float dx = x + 0.5f - w / 2.0f, dy = y + 0.5f - h / 2.0f;
      bool inside = true;
      for (int k = 0; k < 6 && inside; ++k) {
        const float a = (15.0f + 30.0f * float(k)) * 3.14159265f / 180.0f;
        inside = std::abs(dx * std::cos(a) + dy * std::sin(a)) <= r;
      }
      if (!inside) indices[size_t(y) * w + x] = uint8_t(clear);
    }
  }
  return true;
}

std::optional<DiscPage> ReadWorldTexture(std::string_view name) {
  pure3d::Bytes d;
  std::string error;
  pure3d::Chunk root;
  std::vector<pure3d::Chunk> top;
  if (!data_patcher::ReadArchiveFile(std::string(kWorldPackage), &d, &error) || !pure3d::Parse(d, &root, &top)) {
    REXLOG_WARN("Prompt pictures: can't read {} ({})", kWorldPackage, error);
    return std::nullopt;
  }
  for (const pure3d::Chunk& c : top) {
    if (c.id != kChunkTexture || pure3d::NameOf(d, c) != name) continue;
    DiscPage dp;
    if (DecodeTga(d, c, dp)) {
      // As the data patch serves it (THE BUTTON'S SHAPE): baked.
      if (dp.palette.size() >= 4 * size_t(dp.colours) && BakeWorldButton(dp.indices.data(), dp.width, dp.height, dp.palette.data(), dp.colours)) {
        return dp;
      }
    }
  }
  REXLOG_WARN("Prompt pictures: no {} in {}", name, kWorldPackage);
  return std::nullopt;
}

// --- Pictures ------------------------------------------------------------------

// RGBA, 8 bits a channel, rows top to bottom, NOT premultiplied.
struct Picture {
  uint32_t width = 0, height = 0;
  std::vector<uint8_t> rgba;
  bool empty() const { return rgba.empty(); }
};

// assets/prompts/<folder>: keyboard-mouse (Light), keyboard-mouse-dark,
// xbox-series, ps5, ps4, switch (assets/prompts/README.md).
std::filesystem::path AssetFolder(const std::string& folder) {
  return rex::filesystem::GetExecutableFolder() / "assets" / "prompts" / folder;
}

// One PNG of an asset folder, decoded once and kept.
const Picture& Asset(const std::string& folder, const std::string& file) {
  static std::map<std::string, Picture> cache;
  auto [it, added] = cache.try_emplace(folder + "/" + file);
  if (added) {
    const std::filesystem::path path = AssetFolder(folder) / file;
    int w = 0, h = 0, n = 0;
    if (stbi_uc* px = stbi_load(path.string().c_str(), &w, &h, &n, 4)) {
      it->second.width = uint32_t(w);
      it->second.height = uint32_t(h);
      it->second.rgba.assign(px, px + size_t(w) * h * 4);
      stbi_image_free(px);
    } else {
      REXLOG_WARN("Prompt pictures: can't read {}", path.string());
    }
  }
  return it->second;
}

// Shrinks (or grows) a picture to w x h: each output pixel = the average of
// the source area under it (premultiplied by alpha, so transparent pixels
// don't darken the edges). Good for the 100 px pictures -> 42-64 px.
Picture Resize(const Picture& src, uint32_t w, uint32_t h) {
  Picture out;
  out.width = w;
  out.height = h;
  out.rgba.assign(size_t(w) * h * 4, 0);
  if (src.empty() || !w || !h) return out;
  const double sx = double(src.width) / w, sy = double(src.height) / h;
  for (uint32_t y = 0; y < h; ++y) {
    const double y0 = y * sy, y1 = (y + 1) * sy;
    for (uint32_t x = 0; x < w; ++x) {
      const double x0 = x * sx, x1 = (x + 1) * sx;
      double acc[4] = {0, 0, 0, 0}, area = 0;
      for (uint32_t yy = uint32_t(y0); yy < src.height && yy < y1; ++yy) {
        const double wy = std::min(y1, yy + 1.0) - std::max(y0, double(yy));
        for (uint32_t xx = uint32_t(x0); xx < src.width && xx < x1; ++xx) {
          const double wx = std::min(x1, xx + 1.0) - std::max(x0, double(xx));
          const double weight = wx * wy;
          const uint8_t* p = &src.rgba[(size_t(yy) * src.width + xx) * 4];
          const double a = p[3] / 255.0;
          acc[0] += p[0] * a * weight;
          acc[1] += p[1] * a * weight;
          acc[2] += p[2] * a * weight;
          acc[3] += p[3] * weight;
          area += weight;
        }
      }
      uint8_t* o = &out.rgba[(size_t(y) * w + x) * 4];
      if (area <= 0 || acc[3] <= 0) continue;
      const double alpha = acc[3] / area;  // 0..255
      for (int c = 0; c < 3; ++c) {
        o[c] = uint8_t(std::clamp(acc[c] / area / (alpha / 255.0) + 0.5, 0.0, 255.0));
      }
      o[3] = uint8_t(std::clamp(alpha + 0.5, 0.0, 255.0));
    }
  }
  return out;
}

// `src` drawn over `dst` at (x, y) ("over" blending).
void Over(Picture& dst, const Picture& src, int x, int y) {
  for (uint32_t sy = 0; sy < src.height; ++sy) {
    const int dy = y + int(sy);
    if (dy < 0 || dy >= int(dst.height)) continue;
    for (uint32_t sx = 0; sx < src.width; ++sx) {
      const int dx = x + int(sx);
      if (dx < 0 || dx >= int(dst.width)) continue;
      const uint8_t* s = &src.rgba[(size_t(sy) * src.width + sx) * 4];
      uint8_t* d = &dst.rgba[(size_t(dy) * dst.width + dx) * 4];
      const float sa = s[3] / 255.0f, da = d[3] / 255.0f;
      const float oa = sa + da * (1 - sa);
      if (oa <= 0) continue;
      for (int c = 0; c < 3; ++c) {
        d[c] = uint8_t(std::clamp((s[c] * sa + d[c] * da * (1 - sa)) / oa + 0.5f, 0.0f, 255.0f));
      }
      d[3] = uint8_t(std::clamp(oa * 255.0f + 0.5f, 0.0f, 255.0f));
    }
  }
}

// The two keyboard sets (--keyboard_icons): Xelu's Light and Dark keys. The
// circling arrow beside the Spin key is the Light folder's in both.
struct KeySet {
  const char* folder;
  const char* suffix;  // "_Key_Light.png"
  const char* blank;   // the empty key, for keys the set has no picture of
  uint8_t letter;      // the grey of Xelu's letters on that blank key
};
constexpr KeySet kLightKeys{"keyboard-mouse", "_Key_Light.png", "Blank_White_Normal.png", 64};
constexpr KeySet kDarkKeys{"keyboard-mouse-dark", "_Key_Dark.png", "Blank_Black_Normal.png", 225};
constexpr const char* kArrowFolder = "keyboard-mouse";

// Xelu's picture of a key (file in the asset folder), or "" if the set has
// none (then a blank key with the key's name is drawn: Labelled()).
// Names = bindings.cpp's config names. Xelu's file names are the CHARACTER on
// the key cap: "Slash" shows "\", "Question" the "/?" key, "Mark_Left/Right"
// the "<" ">" of the comma / period keys, "Tilda" the backtick key.
std::string PictureFile(Input input, const KeySet& set) {
  const std::string name = kbm::InputName(input);
  if (name.size() == 1) return name + set.suffix;  // A-Z, 0-9
  if (name.rfind("Numpad", 0) == 0 && name.size() == 7) {
    return name.substr(6) + set.suffix;  // Numpad0-9 = the digit
  }
  static const std::map<std::string, std::string> kFiles = {
      {"LMB", "Mouse_Left"},          {"RMB", "Mouse_Right"},
      {"MMB", "Mouse_Middle"},        {"WheelUp", "Mouse_Middle"},
      {"WheelDown", "Mouse_Middle"},  {"Space", "Space"},
      {"Return", "Enter"},            {"Escape", "Esc"},
      {"Tab", "Tab"},                 {"Backspace", "Backspace"},
      {"Shift", "Shift"},             {"Control", "Ctrl"},
      {"Alt", "Alt"},                 {"CapsLock", "Caps_Lock"},
      {"Up", "Arrow_Up"},             {"Down", "Arrow_Down"},
      {"Left", "Arrow_Left"},         {"Right", "Arrow_Right"},
      {"Insert", "Insert"},           {"Delete", "Del"},
      {"Home", "Home"},               {"End", "End"},
      {"PageUp", "Page_Up"},          {"PageDown", "Page_Down"},
      {"Backtick", "Tilda"},          {"Minus", "Minus"},
      {"Plus", "Plus"},               {"LBracket", "Bracket_Left"},
      {"RBracket", "Bracket_Right"},  {"Backslash", "Slash"},
      {"Semicolon", "Semicolon"},     {"Quote", "Quote"},
      {"Comma", "Mark_Left"},         {"Period", "Mark_Right"},
      {"Slash", "Question"},          {"NumpadPlus", "Plus"},
      {"NumpadMinus", "Minus"},       {"NumpadStar", "Asterisk"},
      {"NumLock", "Num_Lock"},        {"PrintScreen", "Print_Screen"},
  };
  if (name.size() >= 2 && name[0] == 'F' && std::isdigit(static_cast<unsigned char>(name[1]))) {
    return name + set.suffix;  // F1-F12 (F13+ have no picture: a label)
  }
  const auto it = kFiles.find(name);
  return it != kFiles.end() ? it->second + set.suffix : std::string();
}

// A short name for a blank key: the rest of the keys and the side mouse
// buttons ("Pause", "M4", "Num ." ...).
std::string ShortLabel(Input input) {
  const std::string name = kbm::InputName(input);
  if (name == "Mouse4") return "M4";
  if (name == "Mouse5") return "M5";
  if (name == "NumpadSlash") return "Num/";
  if (name == "NumpadPeriod") return "Num.";
  if (name == "ScrollLock") return "Scrl";
  if (name == "Menu") return "Menu";
  return name.empty() ? "?" : name;
}

// The game's own font (Titans_Small), for the labels of blank keys.
game_font::Font* LabelFont() {
  static game_font::Font font;
  static bool tried = false;
  if (!tried) {
    tried = true;
    font.Load("Titans_Small");
  }
  return font.loaded() ? &font : nullptr;
}

// Xelu's blank key with `text` written on it in the game's font, dark like
// Xelu's letters, size x size.
Picture Labelled(const std::string& text, uint32_t size, const KeySet& set) {
  Picture key = Resize(Asset(set.folder, set.blank), size, size);
  game_font::Font* font = LabelFont();
  if (!font || key.empty()) return key;
  std::u16string line(text.begin(), text.end());
  const float width = font->Measure(line);
  if (width <= 0) return key;
  // The key cap is ~64% of the picture: the text fits 52% wide, its capitals
  // ~28% tall (one letter looks like Xelu's own; long names shrink).
  const float scale = std::min(size * 0.52f / width, size * 0.28f / font->cap_height());
  float pen = (size - width * scale) / 2;
  const float cell = font->cell_height() * scale;
  const float top = (size - cell) / 2 - size * 0.04f;  // Xelu's caps sit a bit high
  for (char16_t c : line) {
    const game_font::Glyph* g = font->Find(c);
    if (!g) continue;
    const game_font::PageLayers& layers = font->Layers(g->page);
    // Each output pixel inside the glyph's box samples the page's fill layer
    // (nearest texel: the text is small, the quantizer blurs little).
    const float x0 = pen + g->left * scale, y0 = top + g->top * scale;
    const float w = g->width * scale, h = g->height * scale;
    for (int y = int(y0); y < int(std::ceil(y0 + h)); ++y) {
      for (int x = int(x0); x < int(std::ceil(x0 + w)); ++x) {
        if (x < 0 || y < 0 || x >= int(size) || y >= int(size)) continue;
        const float u = g->u0 + (g->u1 - g->u0) * ((x + 0.5f - x0) / w);
        const float v = g->v0 + (g->v1 - g->v0) * ((y + 0.5f - y0) / h);
        const uint32_t tx = std::min(layers.width - 1, uint32_t(std::max(0.0f, u * layers.width)));
        const uint32_t ty =
            std::min(layers.height - 1, uint32_t(std::max(0.0f, v * layers.height)));
        const uint8_t a = layers.fill[(size_t(ty) * layers.width + tx) * 4 + 3];
        uint8_t* d = &key.rgba[(size_t(y) * size + x) * 4];
        // Xelu's letter colour (dark grey) over the cap, by the glyph's alpha.
        for (int ch = 0; ch < 3; ++ch) d[ch] = uint8_t(d[ch] + (set.letter - d[ch]) * a / 255);
      }
    }
    pen += g->advance * scale;
  }
  return key;
}

// The middle of a picture, `margin` pixels cut off each side.
Picture Crop(const Picture& src, uint32_t margin) {
  if (src.empty() || 2 * margin >= src.width || 2 * margin >= src.height) return src;
  Picture out;
  out.width = src.width - 2 * margin;
  out.height = src.height - 2 * margin;
  out.rgba.resize(size_t(out.width) * out.height * 4);
  for (uint32_t y = 0; y < out.height; ++y) {
    std::memcpy(&out.rgba[size_t(y) * out.width * 4],
                &src.rgba[(size_t(y + margin) * src.width + margin) * 4], size_t(out.width) * 4);
  }
  return out;
}

// Up to `margin` pixels off each side, but never into the picture: as many
// as its emptiest-side border has (alpha 0). Xelu's letter keys leave ~13 px,
// but the wide keys and some buttons reach the edge (Space 2 px, Shift / Ctrl
// / Backspace / Enter 4, the mouse and LT 4, the Switch sticks 5): a plain
// 6 px cut clipped them (playtest, 2026-10-15). The same cut on every side
// keeps the shape.
Picture Trim(const Picture& src, uint32_t margin) {
  if (src.empty()) return src;
  uint32_t x0 = src.width, y0 = src.height, x1 = 0, y1 = 0;
  for (uint32_t y = 0; y < src.height; ++y) {
    for (uint32_t x = 0; x < src.width; ++x) {
      if (src.rgba[(size_t(y) * src.width + x) * 4 + 3] == 0) continue;
      x0 = std::min(x0, x);
      y0 = std::min(y0, y);
      x1 = std::max(x1, x + 1);
      y1 = std::max(y1, y + 1);
    }
  }
  if (x1 <= x0) return src;  // empty
  margin = std::min({margin, x0, y0, src.width - x1, src.height - y1});
  return Crop(src, margin);
}

constexpr uint32_t kTrimAll = 1000;  // Trim: every empty border

// The picture of one key, its drawn part only (Xelu's 100 px keys leave
// ~13 px of empty border), at `size` % of Xelu's size: Fit places it where
// the original picture is drawn (THE SIZE OF A PICTURE).
Picture KeyPicture(Input input, uint32_t size, const KeySet& set) {
  const std::string file = PictureFile(input, set);
  if (!file.empty() && !Asset(set.folder, file).empty()) {
    const Picture cut = Trim(Asset(set.folder, file), kTrimAll);
    return Resize(cut, uint32_t(cut.width * size / 100), uint32_t(cut.height * size / 100));
  }
  const Picture cut = Trim(Labelled(ShortLabel(input), 100, set), kTrimAll);
  return Resize(cut, uint32_t(cut.width * size / 100), uint32_t(cut.height * size / 100));
}

// --- Controller sets (--controller_icons) ---------------------------------------
// Xelu's buttons for the other controllers, by the 360 button each prompt
// glyph stands for (positions, not letters: the 360's A is the BOTTOM
// button, which is Cross on a PlayStation and B on a Switch). The "rotate"
// arrow keeps the game's own picture (it isn't a button).
enum PadButton { kPadA, kPadB, kPadX, kPadY, kPadBack, kPadStart, kPadRT, kPadRB, kPadLT, kPadLB,
                 kPadLeftStick, kPadRightStick, kPadButtons };
struct PadSet {
  const char* folder;
  const char* name;  // the log's
  const char* files[kPadButtons];
};
// Style numbers: --controller_icons 2..5 = kPadSets[0..3].
constexpr PadSet kPadSets[] = {
    {"xbox-series", "Xbox Series",
     {"XboxSeriesX_A", "XboxSeriesX_B", "XboxSeriesX_X", "XboxSeriesX_Y", "XboxSeriesX_View",
      "XboxSeriesX_Menu", "XboxSeriesX_RT", "XboxSeriesX_RB", "XboxSeriesX_LT", "XboxSeriesX_LB",
      "XboxSeriesX_Left_Stick", "XboxSeriesX_Right_Stick"}},
    {"ps5", "DualSense",
     {"PS5_Cross", "PS5_Circle", "PS5_Square", "PS5_Triangle", "PS5_Share", "PS5_Options", "PS5_R2",
      "PS5_R1", "PS5_L2", "PS5_L1", "PS5_Left_Stick", "PS5_Right_Stick"}},
    {"ps4", "DualShock",
     {"PS4_Cross", "PS4_Circle", "PS4_Square", "PS4_Triangle", "PS4_Share", "PS4_Options", "PS4_R2",
      "PS4_R1", "PS4_L2", "PS4_L1", "PS4_Left_Stick", "PS4_Right_Stick"}},
    {"switch", "Joy-Con",
     {"Switch_B", "Switch_A", "Switch_Y", "Switch_X", "Switch_Minus", "Switch_Plus", "Switch_RT",
      "Switch_RB", "Switch_LT", "Switch_LB", "Switch_Left_Stick", "Switch_Right_Stick"}},
};
constexpr int kOriginalStyle = -1;  // the game's own 360 pictures

// Each button's prompt glyph on the disc (its 360 picture), by PadButton.
constexpr char16_t kButtonGlyphs[kPadButtons] = {u'\u00B1', u'\u00B2', u'\u00B3', u'\u00B4',
                                                u'\u00B5', u'\u00B6', u'\u00B7', u'\u00B8',
                                                u'\u00BD', u'\u00BE', u'\u00B9', u'\u00A5'};

// Which button a prompt glyph (its disc source) shows, -1 = none (rotate).
int PadButtonOf(char16_t source) {
  switch (source) {
    case u'\u00B1': return kPadA;
    case u'\u00B2': return kPadB;
    case u'\u00B3': return kPadX;
    case u'\u00B4': return kPadY;
    case u'\u00B5': return kPadBack;
    case u'\u00B6': return kPadStart;
    case u'\u00B7': return kPadRT;
    case u'\u00B8': return kPadRB;
    case u'\u00BD': return kPadLT;
    case u'\u00BE': return kPadLB;
    case u'\u00B9': return kPadLeftStick;
    case u'\u00A5': return kPadRightStick;
    default: return -1;
  }
}

// AUTOMATIC: the controller's maker and model, from its SDL GUID (the
// players' device key "pad:<32 hex digits>[:n]"): bytes 4-5 = USB vendor,
// 8-9 = product, little-endian. Sony 054C: DualSense 0CE6 / DualSense Edge
// 0DF2 = PS5, the rest (DualShock 4 05C4 / 09CC...) = PS4. Nintendo 057E =
// Switch. Microsoft 045E: the 360 pads (028E, 028F, 0719) = the game's own
// pictures, the rest (Xbox One / Series) = Xbox Series. Anyone else (a
// generic or third-party pad) = the game's own 360 look.
int StyleOfPad(const std::string& key) {
  // A debug fake controller ("debug-pad-2".."4"): the style --debug_fake_pad_styles
  // gives it (tests of per-player pictures with every player in another look).
  if (key.rfind("debug-pad-", 0) == 0 && key.size() == 11) {
    // A dummy that pretends to be a real model (F5 Dummy players): detect from
    // that model's GUID, exactly as for a plugged-in pad.
    if (const std::string pretend = dummy_players::DetectorKey(key.back() - '2'); !pretend.empty()) {
      return StyleOfPad(pretend);
    }
    std::string_view list = REXCVAR_GET(debug_fake_pad_styles);
    for (int n = key.back() - '2'; n > 0 && !list.empty(); --n) {
      const size_t comma = list.find(',');
      list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
    }
    const std::string_view name = list.substr(0, list.find(','));
    for (int i = 0; i < int(std::size(kPadSets)); ++i) {
      if (name == kPadSets[i].folder) return i;
    }
    return kOriginalStyle;  // "360", empty or unknown: the game's own
  }
  if (key.rfind("pad:", 0) != 0 || key.size() < 4 + 20) return kOriginalStyle;
  auto byte = [&](size_t i) { return uint32_t(std::stoul(key.substr(4 + 2 * i, 2), nullptr, 16)); };
  uint32_t vendor = 0, product = 0;
  try {
    vendor = byte(4) | byte(5) << 8;
    product = byte(8) | byte(9) << 8;
  } catch (...) {
    return kOriginalStyle;
  }
  switch (vendor) {
    case 0x054C: return product == 0x0CE6 || product == 0x0DF2 ? 1 : 2;
    case 0x057E: return 3;
    case 0x045E: return product == 0x028E || product == 0x028F || product == 0x0719 ? kOriginalStyle : 0;
    default: return kOriginalStyle;
  }
}

// --- 256 colours ---------------------------------------------------------------
// The page is 8-bit palettized: our picture must fit 256 colours. Xelu's keys
// are a few greys (and the mouse's red), so resized ones have a few hundred
// colours at most. MEDIAN CUT: put every colour in one box, split the box
// with the most spread at its median until there are 255 boxes, take each
// box's average; entry 0 = transparent.

struct Paletted {
  std::vector<uint8_t> indices;  // one per pixel
  std::array<uint8_t, 256 * 4> palette{};  // R, G, B, A
};

Paletted Quantize(const Picture& pic) {
  struct Colour {
    uint8_t c[4];
    uint32_t count;
  };
  std::unordered_map<uint32_t, uint32_t> counts;
  for (size_t i = 0; i < pic.rgba.size(); i += 4) {
    if (pic.rgba[i + 3] < 4) continue;  // = transparent
    uint32_t key;
    std::memcpy(&key, &pic.rgba[i], 4);
    ++counts[key];
  }
  std::vector<Colour> colours;
  colours.reserve(counts.size());
  for (const auto& [key, count] : counts) {
    Colour c;
    std::memcpy(c.c, &key, 4);
    c.count = count;
    colours.push_back(c);
  }
  // Boxes = ranges of `colours`.
  struct Box {
    size_t begin, end;
  };
  std::vector<Box> boxes;
  if (!colours.empty()) boxes.push_back({0, colours.size()});
  auto spread = [&](const Box& b, int& channel) {
    int best = -1;
    for (int ch = 0; ch < 4; ++ch) {
      uint8_t lo = 255, hi = 0;
      for (size_t i = b.begin; i < b.end; ++i) {
        lo = std::min(lo, colours[i].c[ch]);
        hi = std::max(hi, colours[i].c[ch]);
      }
      if (hi - lo > best) {
        best = hi - lo;
        channel = ch;
      }
    }
    return best;
  };
  while (boxes.size() < 255) {
    // The box with the widest spread that can still split.
    int pick = -1, pick_channel = 0, pick_spread = 0;
    for (size_t i = 0; i < boxes.size(); ++i) {
      if (boxes[i].end - boxes[i].begin < 2) continue;
      int channel = 0;
      const int s = spread(boxes[i], channel);
      if (s > pick_spread) {
        pick = int(i);
        pick_spread = s;
        pick_channel = channel;
      }
    }
    if (pick < 0) break;  // every colour has a box of its own
    Box b = boxes[size_t(pick)];
    std::sort(colours.begin() + b.begin, colours.begin() + b.end,
              [&](const Colour& x, const Colour& y) { return x.c[pick_channel] < y.c[pick_channel]; });
    // Split where half the PIXELS (not colours) are on each side.
    uint64_t total = 0, half = 0;
    for (size_t i = b.begin; i < b.end; ++i) total += colours[i].count;
    size_t split = b.begin + 1;
    for (size_t i = b.begin; i < b.end - 1; ++i) {
      half += colours[i].count;
      split = i + 1;
      if (half * 2 >= total) break;
    }
    boxes[size_t(pick)] = {b.begin, split};
    boxes.push_back({split, b.end});
  }
  Paletted out;
  // Entry 0: transparent, the dark grey of Xelu's outlines (what filtering
  // blends the edges toward).
  out.palette[0] = out.palette[1] = out.palette[2] = 48;
  out.palette[3] = 0;
  std::unordered_map<uint32_t, uint8_t> index_of;
  for (size_t b = 0; b < boxes.size(); ++b) {
    double sum[4] = {0, 0, 0, 0}, n = 0;
    for (size_t i = boxes[b].begin; i < boxes[b].end; ++i) {
      for (int ch = 0; ch < 4; ++ch) sum[ch] += double(colours[i].c[ch]) * colours[i].count;
      n += colours[i].count;
    }
    for (int ch = 0; ch < 4; ++ch) out.palette[(b + 1) * 4 + ch] = uint8_t(sum[ch] / n + 0.5);
    for (size_t i = boxes[b].begin; i < boxes[b].end; ++i) {
      uint32_t key;
      std::memcpy(&key, colours[i].c, 4);
      index_of[key] = uint8_t(b + 1);
    }
  }
  out.indices.resize(pic.rgba.size() / 4, 0);
  for (size_t i = 0; i < out.indices.size(); ++i) {
    if (pic.rgba[4 * i + 3] < 4) continue;
    uint32_t key;
    std::memcpy(&key, &pic.rgba[4 * i], 4);
    out.indices[i] = index_of[key];
  }
  return out;
}

// The key slots' keys (KeyGlyph), under g.mutex: the key, when it was last
// asked for (the least recently asked slot is lent out next) and a revision
// (a change = the pages are drawn again).
// A slot holds a key ("K <input>": KeyGlyph) or a controller button
// ("B <PadButton>": ButtonGlyph, drawn in the Controller Icons style).
struct Slot {
  std::string what;
  uint64_t asked = 0;
};
std::array<Slot, kSlotCount> g_slots;
uint64_t g_slot_clock = 0;
uint32_t g_slot_revision = 0, g_slot_drawn = UINT32_MAX;

// What one player's prompts show (LookOf).
struct Look {
  bool keys = false;               // keyboard keys (else the controller's buttons)
  bool dark = false;               // the key set: Xelu's Dark (else Light)
  int pad_style = kOriginalStyle;  // the controller set (kPadSets; -1 = the game's own)
  std::string Name() const { return keys ? (dark ? "D" : "L") : "P" + std::to_string(pad_style); }
};

// The player slots' pictures (PlayerGlyph), under g.mutex: a look and the
// prompt glyph it shows (a disc glyph or a menu one; 0 = not lent yet), when
// it was last asked for (the least recently asked is lent out next).
struct PlayerSlot {
  std::string key;  // Look::Name() + the glyph: what the slot holds
  Look look;
  char16_t glyph = 0;
  bool crossed = false;  // with the game's "no" ring over it (NO MASK NOW)
  uint64_t asked = 0;
};
std::array<PlayerSlot, kPlayerSlots> g_player_slot;

// --- What a page should show -----------------------------------------------------

// The first key of `action` (kNoInput: none). Bindings come from the driver.
Input FirstKey(const kbm::Bindings& b, Action action) {
  for (Input in : b.keys[size_t(action)]) {
    if (in != kbm::kNoInput) return in;
  }
  return kbm::kNoInput;
}

// A description of the picture a page should show, "" = the game's own.
// Equal descriptions = equal pictures (the cache key, with the size).
std::string DescribeKeys(const Prompt& p, const kbm::Bindings& b) {
  switch (p.kind) {
    case Kind::kKey: {
      const Input in = FirstKey(b, p.action);
      return in == kbm::kNoInput ? std::string() : "key " + std::to_string(in);
    }
    case Kind::kStick: {
      std::string d = "stick";
      for (int i = 0; i < 4; ++i) {
        const Input in = FirstKey(b, Action(p.action + i));
        if (in == kbm::kNoInput) return {};  // a direction without a key: the stick picture
        d += " " + std::to_string(in);
      }
      return d;
    }
    case Kind::kSpin:
      // Just the circling arrow (2026-10-15): with the stick picture before it
      // ("¹¼" = WASD + arrow) it says "circle", the original's gesture. The
      // Spin key only spins with Simple Spinning (gameplay/game_mods.h), and
      // then the spin rows get a line of their own with it (SpinRows below).
      return "spin";
    case Kind::kSlot:
    case Kind::kPlayerSlot:
      break;  // (Describe answers for slots itself)
  }
  return {};
}

// BUMPERS AND TRIGGERS SWAPPED (game_mods.h SwapShoulders): the button to show
// for a button the GAME means. Menus keep their bumpers, so do their glyphs.
int ShownButton(int button) {
  if (!game_mods::ShouldersSwapped()) return button;
  switch (button) {
    case kPadLB: return kPadLT;
    case kPadLT: return kPadLB;
    case kPadRB: return kPadRT;
    case kPadRT: return kPadRB;
    default: return button;
  }
}
int ShownButtonOf(const Prompt& p) {
  const int button = PadButtonOf(p.source);
  return p.character == kMenuLB || p.character == kMenuRB ? button : ShownButton(button);
}

// What a page should show for the device in use: "" = the game's own
// picture; keys: "L key 32" / "D key 32" (the set's letter first); a
// controller set: "P <set> <button>".
std::string Describe(const Prompt& p, const kbm::Bindings& b, bool keyboard, bool dark, int pad_style) {
  if (p.kind == Kind::kPlayerSlot) {  // one player's picture of a glyph, in their look
    const PlayerSlot& slot = g_player_slot[size_t(p.character - kFirstPlayerSlot)];
    for (size_t k = 0; slot.glyph && k < kDiscPrompts + 6; ++k) {  // the disc's glyphs + the menu ones
      if (kBasePrompts[k].character != slot.glyph) continue;
      const std::string no = slot.crossed ? "N " : "";
      const std::string d = Describe(kBasePrompts[k], b, slot.look.keys, slot.look.dark, slot.look.pad_style);
      if (!d.empty()) return no + d;
      // "" = the game's own picture, which for a slot (a copy of the A page)
      // would be the A: the game's 360 picture of THIS button instead (the
      // playtest's "A Back / A Select" for a player with a 360-style pad).
      const int button = PadButtonOf(kBasePrompts[k].source);
      return button < 0 ? std::string() : no + "O " + std::to_string(button);
    }
    return {};
  }
  if (p.kind == Kind::kSlot) {  // the Options rows and card, whatever the device in use
    const std::string& what = g_slots[size_t(p.character - kFirstSlot)].what;
    if (what.size() < 3) return {};
    // A big slot: drawn stretched for its narrowed glyph ("W ", see Draw).
    const size_t slot = size_t(p.character - kFirstSlot);
    const std::string wide = slot >= kFirstBig && slot < kFirstCard ? "W " : "";
    if (what[0] == 'K') return wide + (dark ? "D " : "L ") + "key " + what.substr(2);
    if (what[0] == 'S') {  // a button in a CHOSEN style (ButtonGlyphInStyle): "S <setting> <button>"
      int setting = 0, button = 0;
      std::sscanf(what.c_str() + 2, "%d %d", &setting, &button);
      if (setting >= 2 && setting < 2 + int(std::size(kPadSets))) {
        return wide + "P " + std::to_string(setting - 2) + " " + std::to_string(button);
      }
      return wide + "O " + std::to_string(button);  // 1 = the game's own 360 pictures
    }
    // A controller button: the style's picture, or the game's own ("O").
    return wide + (pad_style == kOriginalStyle ? "O " + what.substr(2)
                                               : "P " + std::to_string(pad_style) + " " + what.substr(2));
  }
  if (keyboard) {
    const std::string keys = DescribeKeys(p, b);
    if (keys.empty()) return keys;
    return std::string(&p == &kWorldB ? "C " : "") + (dark ? "D " : "L ") + keys;
  }
  const int button = ShownButtonOf(p);
  if (button < 0) return {};
  if (pad_style == kOriginalStyle) {  // the page's own picture, unless another button is meant now
    return button == PadButtonOf(p.source) ? std::string() : "O " + std::to_string(button);
  }
  return "P " + std::to_string(pad_style) + " " + std::to_string(button);
}

// THE SIZE OF A PICTURE (playtest 2026-10-15: every replacement looked
// bigger than the game's own buttons). Each page's original picture covers
// only part of the page: the 360 face buttons 49 of 64 pixels (x / y 7-55),
// the sticks 93 x 72 of their 128 x 128 page, the world's B nearly all of
// its 64. A replacement is cut to its own drawn part (Trim) and fitted, its
// shape kept, into the box the ORIGINAL covers (GuestPage::ink, measured
// from the disc's page): drawn part to drawn part, so the sizes match.
struct Box {
  int x = 0, y = 0, w = 0, h = 0;  // picture pixels, rows top first
};

// `pic` fitted into `box` (centred, shape kept), drawn over `page`.
void Fit(Picture& page, const Picture& pic, const Box& box) {
  if (pic.empty() || box.w <= 0 || box.h <= 0) return;
  const float k = std::min(float(box.w) / float(pic.width), float(box.h) / float(pic.height));
  const uint32_t w = std::max(1u, uint32_t(std::lround(pic.width * k)));
  const uint32_t h = std::max(1u, uint32_t(std::lround(pic.height * k)));
  Over(page, Resize(pic, w, h), box.x + (box.w - int(w)) / 2, box.y + (box.h - int(h)) / 2);
}

// The fonts as the disc has them (read once fonts are loaded; State below,
// under its mutex: Draw runs inside OnFrameEnd).
const std::vector<DiscFont>& DiscFonts();

// The game's crossed-out B (the co-op corner's "nopack360"), read once, its
// empty border cut off.
const Picture& NoPackPicture() {
  static const Picture picture = [] {
    constexpr const char* kPackage = "package\\7a8185b0.p3d";
    constexpr std::string_view kName = "HUD_360_nopack_icon.tga";
    Picture out;
    pure3d::Bytes d;
    std::string error;
    pure3d::Chunk root;
    std::vector<pure3d::Chunk> top;
    if (data_patcher::ReadArchiveFile(kPackage, &d, &error) && pure3d::Parse(d, &root, &top)) {
      for (const pure3d::Chunk& c : top) {
        DiscPage dp;
        if (c.id != 0x19005 || pure3d::NameOf(d, c) != kName || !DecodeTga(d, c, dp)) continue;
        out.width = dp.width, out.height = dp.height;
        out.rgba.resize(size_t(dp.width) * dp.height * 4);
        for (size_t i = 0; i < size_t(dp.width) * dp.height; ++i) {
          const uint8_t* bgra = &dp.palette[4 * size_t(std::min<uint32_t>(dp.indices[i], dp.colours - 1))];
          out.rgba[4 * i] = bgra[2], out.rgba[4 * i + 1] = bgra[1], out.rgba[4 * i + 2] = bgra[0], out.rgba[4 * i + 3] = bgra[3];
        }
        out = Trim(out, kTrimAll);
        break;
      }
    }
    if (out.empty()) REXLOG_WARN("Prompt pictures: no {} in {} ({})", kName, kPackage, error);
    return out;
  }();
  return picture;
}

// Draws what Describe() described, at the page's size.
Picture Draw(const std::string& described, uint32_t width, uint32_t height, Box ink) {
  Picture page;
  page.width = width;
  page.height = height;
  page.rgba.assign(size_t(width) * height * 4, 0);
  if (described.size() < 2) return page;
  if (described[0] == 'W') {
    // A big key slot: drawn at its shape into kBigSlotScale of the box's
    // width, then stretched across the whole box: the font squeezes this
    // page into kBigSlotScale of the stick's width (its record, narrowed by
    // the font patch), which gives the picture its shape back.
    const Box narrow{ink.x, ink.y, int(float(ink.w) * kBigSlotScale), ink.h};
    const Picture drawn = Draw(described.substr(2), width, height, narrow);
    for (uint32_t y = 0; y < height; ++y) {
      for (int x = ink.x; x < int(width); ++x) {
        const int from = ink.x + int(float(x - ink.x) * kBigSlotScale);
        std::memcpy(&page.rgba[4 * (size_t(y) * width + uint32_t(x))],
                    &drawn.rgba[4 * (size_t(y) * width + uint32_t(from))], 4);
      }
    }
    return page;
  }
  if (described[0] == 'N') {
    // NO MASK NOW: the button crossed out. The 360's B = the game's own
    // picture as it is; any other button or key gets that picture's look: dark,
    // in its red, inside its ring and slash (the pixels of its one ring colour).
    const Picture& no = NoPackPicture();
    const std::string button = described.substr(2);
    if (no.empty()) return Draw(button, width, height, ink);
    if (button == "O " + std::to_string(kPadB)) {
      Fit(page, no, ink);
      return page;
    }
    Picture disc = no, ring = no;
    for (size_t i = 0; i < no.rgba.size(); i += 4) {
      const bool is_ring = no.rgba[i] == 0xD3 && no.rgba[i + 1] == 0 && no.rgba[i + 3] == 0xFF;
      std::memset(&disc.rgba[i], 0, 3);
      if (!is_ring) std::memset(&ring.rgba[i], 0, 4);
    }
    Fit(page, disc, ink);
    const int in = ink.w / 7, down = ink.h / 7;
    Picture inner = Draw(button, width, height, Box{ink.x + in, ink.y + down, ink.w - 2 * in, ink.h - 2 * down});
    for (size_t i = 0; i < inner.rgba.size(); i += 4) {
      // The brightest of its colours: a dark button's blue or green letter counts too.
      const int light = std::max({inner.rgba[i], inner.rgba[i + 1], inner.rgba[i + 2]});
      inner.rgba[i] = uint8_t(30 + light * 7 / 8);
      inner.rgba[i + 1] = inner.rgba[i + 2] = 0;
    }
    Over(page, inner, 0, 0);
    Fit(page, ring, ink);
    return page;
  }
  if (described[0] == 'C') {
    // The world's B with a key: a whole square key over the coin's square
    // face (THE BUTTON'S SHAPE), which shows the picture from 0.046 to 0.954
    // of its width: the key fills that.
    const int margin = int(std::lround((0.5f - kCoinWindow) * float(width)));
    const Box face{margin, margin, int(width) - 2 * margin, int(height) - 2 * margin};
    return Draw(described.substr(2), width, height, face);
  }
  if (described[0] == 'J') {
    // THE JACK SYMBOL (a stunned titan nobody is close enough to jack yet):
    // our own picture over the coin's square face, like a key ('C').
    const int margin = int(std::lround((0.5f - kCoinWindow) * float(width)));
    const Box face{margin, margin, int(width) - 2 * margin, int(height) - 2 * margin};
    // The picture (2026-10-30): a solid YELLOW mask (the community's
    // pick) at 321 x 495, traced from a render of Crash of the Titans' mask
    // model; it goes onto the jack symbol's 256 x 256 page (kJackPageScale).
    const Picture jack = Trim(Asset("../icons", "jack.png"), kTrimAll);
    Fit(page, jack, face);
    return page;
  }
  if (described[0] == 'O') {
    // A controller button as the game draws it (its 360 picture from the
    // disc's font, the page of that button's glyph), fitted to the page with
    // its shape kept (a stick's picture is the top 3/4 of a 128 x 128 page).
    const int button = std::atoi(described.c_str() + 2);
    const std::vector<DiscFont>& disc = DiscFonts();
    if (button < 0 || button >= kPadButtons || disc.empty()) return page;
    const auto at = disc[0].page_of.find(kButtonGlyphs[button]);
    if (at == disc[0].page_of.end()) return page;
    const DiscPage& dp = disc[0].pages.at(at->second);
    const bool stick = button == kPadLeftStick || button == kPadRightStick;
    Picture pic;
    pic.width = dp.width;
    pic.height = stick ? dp.height * 3 / 4 : dp.height;
    pic.rgba.resize(size_t(pic.width) * pic.height * 4);
    for (uint32_t i = 0; i < pic.width * pic.height; ++i) {
      const uint8_t* bgra = &dp.palette[4 * size_t(std::min<uint32_t>(dp.indices[i], dp.colours - 1))];
      pic.rgba[4 * size_t(i) + 0] = bgra[2];
      pic.rgba[4 * size_t(i) + 1] = bgra[1];
      pic.rgba[4 * size_t(i) + 2] = bgra[0];
      pic.rgba[4 * size_t(i) + 3] = bgra[3];
    }
    Fit(page, Trim(pic, kTrimAll), ink);
    return page;
  }
  if (described[0] == 'P') {
    // A controller button: Xelu's picture over the square part of the page
    // (a stick's page is 128 x 128 with 96 rows used), cut like the keys.
    int style = 0, button = 0;
    std::sscanf(described.c_str() + 2, "%d %d", &style, &button);
    if (style < 0 || style >= int(std::size(kPadSets)) || button < 0 || button >= kPadButtons) return page;
    const PadSet& set = kPadSets[style];
    const Picture& pic = Asset(set.folder, std::string(set.files[button]) + ".png");
    if (pic.empty()) return page;
    Fit(page, Trim(pic, kTrimAll), ink);
    return page;
  }
  const KeySet& set = described[0] == 'D' ? kDarkKeys : kLightKeys;
  const std::string what = described.substr(2);
  std::vector<Input> keys;
  const size_t space = what.find(' ');
  const std::string kind = what.substr(0, space);
  for (size_t at = space; at != std::string::npos;) {
    const size_t next = what.find(' ', at + 1);
    keys.push_back(Input(std::stoul(what.substr(at + 1, next - at - 1))));
    at = next;
  }
  if (kind == "key" && keys.size() == 1) {
    // One key where the 360 button picture was.
    Fit(page, KeyPicture(keys[0], 100, set), ink);
  } else if (kind == "stick" && keys.size() == 4) {
    // Up above left / down / right, the usual WASD shape, where the stick
    // picture was.
    const uint32_t size = uint32_t(std::min(ink.w / 3, ink.h / 2));
    const int x0 = ink.x + (ink.w - 3 * int(size)) / 2, y0 = ink.y + (ink.h - 2 * int(size)) / 2;
    // Each key in its cell, a little apart (their empty borders are cut off).
    auto cell = [&](int cx, int cy) {
      const int gap = std::max(1, int(size) / 16);
      return Box{x0 + cx * int(size) + gap, y0 + cy * int(size) + gap, int(size) - 2 * gap, int(size) - 2 * gap};
    };
    Fit(page, KeyPicture(keys[0], 100, set), cell(1, 0));  // up
    Fit(page, KeyPicture(keys[2], 100, set), cell(0, 1));  // left
    Fit(page, KeyPicture(keys[1], 100, set), cell(1, 1));  // down
    Fit(page, KeyPicture(keys[3], 100, set), cell(2, 1));  // right
  } else if (kind == "spin" && keys.empty()) {
    // Xelu's circling arrow alone, STRETCHED to twice its width over the
    // whole "rotate" page (128 x 64): while keys are shown the font draws this
    // page into a square (NarrowRotate below: the round arrow's width, no gap
    // after it), which squeezes it back round (playtest, 2026-10-15: centred
    // at full width it left a big gap).
    const Picture arrow = Trim(Asset(kArrowFolder, "Directional_Arrow_Full_Circle.png"), kTrimAll);
    Picture wide;
    wide.width = arrow.width * 2;
    wide.height = arrow.height;
    wide.rgba.resize(size_t(wide.width) * wide.height * 4);
    for (uint32_t y = 0; y < wide.height; ++y) {
      for (uint32_t x = 0; x < wide.width; ++x) {
        std::memcpy(&wide.rgba[4 * (size_t(y) * wide.width + x)], &arrow.rgba[4 * (size_t(y) * arrow.width + x / 2)], 4);
      }
    }
    Fit(page, wide, ink);
  } else if (kind == "spin" && keys.size() == 1) {
    // The Spin key on the left half, Xelu's circling arrow on the right
    // (the "rotate" picture is 128 x 64: two squares).
    const int half = ink.w / 2;
    Fit(page, KeyPicture(keys[0], 100, set), Box{ink.x, ink.y, half, ink.h});
    Fit(page, Trim(Asset(kArrowFolder, "Directional_Arrow_Full_Circle.png"), kTrimAll),
        Box{ink.x + half + half / 16, ink.y + ink.h / 16, half * 7 / 8, ink.h * 7 / 8});
  }
  return page;
}

// --- The pages in the game's memory -----------------------------------------------

struct GuestPage {
  const Prompt* prompt = nullptr;
  uint32_t font = 0, texture = 0, xn = 0;  // to check it's still the same page
  uint32_t index_fetch1 = 0;               // the D3D texture's fetch word 1 (address)
  uint32_t width = 0, height = 0, used_height = 0;
  Box ink;  // where the original picture is drawn (THE SIZE OF A PICTURE)
  uint32_t index_address = 0, row_pitch = 0;
  uint8_t index_xor = 0;     // the endian swap of single bytes (address ^ this)
  bool flipped = false;      // guest row y = disc row height - 1 - y
  uint32_t palette_address = 0;
  int palette_byte[4] = {};  // where B, G, R, A of an entry sit in its 4 guest bytes
  std::vector<uint8_t> original_rows;     // the guest's index rows (row_pitch x height)
  std::vector<uint8_t> original_palette;  // the guest's 1 KB palette
  std::string shown;                      // Describe() of what's in memory ("" = original)
  std::string name;                       // "Titans_Small A" (log)
  int world_player = -1;                  // a copy of the world's B: whose (0-3), 4 = the jack symbol; -1 = the game's own
};

struct State {
  std::mutex mutex;
  std::vector<uint32_t> fonts_loaded;  // from the loader hook, not checked yet
  // THE WORLD'S B (2026-10-15): the red B button floating over a save totem,
  // a stunned titan, things to use (texture FE_360_b_button_64.tga in
  // package bca1bc0b, a 64 x 64 8-bit palettized picture like the prompt
  // pages). Textures as the texture loader builds them, not checked yet; the
  // disc's picture; the texture's vtable (to notice it was freed).
  std::vector<uint32_t> textures_loaded;
  bool world_read = false;
  std::optional<DiscPage> world_disc;
  uint32_t world_vtable = 0;
  std::vector<DiscFont> disc;
  bool disc_read = false;
  std::vector<GuestPage> pages;
  // Cache: Describe() + size -> the 256-colour picture.
  std::map<std::string, Paletted> drawn;
  // What the pages show (to notice a change cheaply).
  uint32_t revision = UINT32_MAX;
  std::string look;  // player 1's Look::Name() (the game's own glyphs), to notice a change
} g;
std::atomic<bool> g_keys_shown{false};  // KeysShown()
const std::vector<DiscFont>& DiscFonts() { return g.disc; }

// steady_clock ns of the last controller input, per socket (= per player in
// play; outside play every device answers on socket 0 = player 1).
std::array<std::atomic<int64_t>, 4> g_pad_activity{};
// The game's fonts in memory -> their names (mouse_menus.h measures texts).
std::mutex g_font_names_mutex;
std::map<uint32_t, std::string> g_font_names;
// A font with the menu glyphs was found (our font patch served and checked):
// only then may the prompt bar use them (else they'd draw nothing).
std::atomic<bool> g_menu_glyphs{false};
// The small font's player slots were found (PlayerGlyph lends them).
std::atomic<bool> g_player_slots{false};

// PLAYER p's LOOK (0-3): keys or the controller's buttons, and which set.
// p's devices = what answers on socket p (input/players.h): the keyboard if
// it plays as p, p's controller(s); of those, the one used last (the
// keyboard's last key against p's last controller input). Player 1's look =
// the game's own glyphs (shared texts: hints, tutorials, the message bar).
// Outside play every device answers as player 1, so any device counts there.
// Each player's Controller Icons setting (0 Automatic .. 5 Switch, as
// --controller_icons): player 1's = that flag, players 2-4's = controls.toml's
// icons.player2-4 (bindings.h Settings::pad_icons; the Players screen sets
// them), copied out of the driver's bindings whenever those change (a copy
// of all the bindings is too dear for every LookOf).
std::array<std::atomic<int>, 4> g_pad_icons{};
std::atomic<uint32_t> g_pad_icons_revision{UINT32_MAX};
int PadIconsSettingOf(uint32_t p) {
  if (p == 0 || p >= 4) return int(REXCVAR_GET(controller_icons));
  if (const kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get()) {
    const uint32_t revision = driver->bindings_revision();
    if (g_pad_icons_revision.exchange(revision) != revision) {
      const kbm::Bindings b = driver->bindings();
      for (size_t q = 1; q < 4; ++q) g_pad_icons[q] = b.settings.pad_icons[q];
    }
  }
  return g_pad_icons[p].load();
}

// WHOSE LOOK THE SHARED TEXTS HAVE (2026-12-25, playtest: player 1 dropped out,
// player 2 played on alone, and every hint, Skip prompt and tutorial went on
// showing player 1's keys). The game has ONE set of button pictures for
// everything that isn't one player's own text, and it was always player 1's
// look. Now it is the look of the first player still in the game: player 1
// while they play, else the lowest number left; back to player 1 when they
// join again. While nobody plays for a moment (everyone waits to come back, a
// loading screen) the last answer stays. In the main menus every device
// answers as player 1. Online: this PC's own player, always.
// Set every front-end frame on the game's main thread (FrontEndFrame).
std::atomic<int> g_shared_player{0};
void DecideSharedPlayer() {
  int now = g_shared_player.load(std::memory_order_relaxed);
  if (net::Active() && more_players::InPlay()) {
    now = std::clamp(net::LocalSlot(), 0, 3);
  } else if (!more_players::InPlay()) {
    if (!more_players::Loading()) now = 0;
  } else {
    for (int p = 0; p < 4; ++p) {
      if (!menu_input::PlayerPlays(p)) continue;
      now = p;
      break;
    }
  }
  if (g_shared_player.exchange(now) != now) {
    REXLOG_INFO("Prompt pictures: the shared texts now show player {}'s buttons", now + 1);
  }
}
uint32_t SharedPlayer() { return uint32_t(g_shared_player.load(std::memory_order_relaxed)); }

Look LookOf(uint32_t p) {
  Look l;
  const kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get();
  const kbm::PlayerAssignment* assignment = kbm::PlayerAssignment::Get();
  const int32_t setting = REXCVAR_GET(button_prompts);
  l.dark = REXCVAR_GET(keyboard_icons) == 1;
  const bool keyboard = driver && assignment && assignment->KeyboardAnswersFor(p);
  if (driver && setting != 2 && p < g_pad_activity.size()) {
    l.keys = setting == 1 || (keyboard && driver->last_key_down() >= g_pad_activity[p].load());
  }
  // The controller's style: chosen, or (Automatic) the maker and model of p's
  // controller (PadKeyFor socket p).
  // (Online this PC's player has a number of their own, 1-4, but the devices and
  // the setting are this PC's first player's.)
  const bool guest = net::Active() && more_players::InPlay() && int(p) == net::LocalSlot();
  const uint32_t owner = guest ? 0 : p;
  const int32_t pad_setting = PadIconsSettingOf(owner);
  if (pad_setting >= 2 && pad_setting < 2 + int(std::size(kPadSets))) {
    l.pad_style = pad_setting - 2;
  } else if (pad_setting == 0 && assignment) {
    l.pad_style = StyleOfPad(assignment->PadKeyFor(owner));
  }
  return l;
}

// Writes host bytes into guest memory that may be graphics memory: the SDK's
// watchers (the emulated GPU's texture cache, our native renderer's write
// watch) hear about it first, as when the game's own code writes there.
void WriteGuest(uint8_t* base, uint32_t address, const uint8_t* data, uint32_t size) {
  if (auto* memory = rex::system::kernel_memory()) {
    memory->TriggerPhysicalMemoryCallbacks(rex::thread::global_critical_region::AcquireDirect(),
                                           address, size, true, false);
  }
  std::memcpy(GuestPtr(base, address), data, size);
}

// Checks one prompt texture of the game against its disc picture `dp` and
// records where its pixels and palette are (CheckFont, CheckWorldTexture).
// `font` = the font it's a page of (0: a texture of its own). False = not as
// expected (logged; left alone).
bool MakePage(uint8_t* base, uint32_t font, uint32_t texture, const Prompt* prompt, const DiscPage& dp,
              const std::string& name, GuestPage* out, bool quiet = false) {
  GuestPage& gp = *out;
  gp.prompt = prompt;
  gp.name = name;
  gp.font = font;
  gp.texture = texture;
  gp.xn = gp.texture ? Load32(base, gp.texture + kTexturePddi) : 0;
  const uint32_t d3d = gp.xn ? Load32(base, gp.xn + kXnD3DTexture) : 0;
  if (!d3d || Load32(base, gp.xn + kXnPaletteMode) != 1) {
    if (!quiet) REXLOG_WARN("Prompt pictures: {} isn't a palettized texture: left alone", gp.name);
    return false;
  }
  const uint32_t palette =
      Load32(base, gp.xn + kXnPalettes + 4 * (Load32(base, gp.xn + kXnPaletteIndex) & 15));
  uint32_t f[6], pf[6];
  for (int i = 0; i < 6; ++i) {
    f[i] = Load32(base, d3d + kD3DFetch + 4 * i);
    pf[i] = palette ? Load32(base, palette + kD3DFetch + 4 * i) : 0;
  }
  gp.index_fetch1 = f[1];
  gp.width = (f[2] & 0x1FFF) + 1;
  gp.height = ((f[2] >> 13) & 0x1FFF) + 1;
  const bool tiled = (f[0] >> 31) != 0, palette_tiled = (pf[0] >> 31) != 0;
  // An ENLARGED copy (the jack symbol's page, kJackPageScale): every pixel
  // of the disc's picture repeated k x k times. k = 1 for everything else.
  const uint32_t k = dp.width && gp.width % dp.width == 0 ? gp.width / dp.width : 0;
  if ((f[1] & 0x3F) != kFormat8 || tiled || !palette || (pf[1] & 0x3F) != kFormat8888 ||
      palette_tiled || k == 0 || gp.height != dp.height * k || (k != 1 && k != kJackPageScale)) {
    if (!quiet) REXLOG_WARN("Prompt pictures: {} isn't laid out as expected (fetch {:08X} {:08X} {:08X}, "
                "palette {:08X} {:08X}): left alone",
                gp.name, f[0], f[1], f[2], pf[0], pf[1]);
    return false;
  }
  // Linear rows: pitch in 32-texel units, rows padded to 256 bytes.
  gp.row_pitch = ((((f[0] >> 22) & 0x1FF) << 5) + 255) & ~255u;
  gp.index_address = f[1] & 0xFFFFF000u;
  const uint32_t endian = (f[1] >> 6) & 3;  // 0 none, 1 8in16, 2 8in32, 3 16in32
  gp.index_xor = endian == 1 ? 1 : endian == 2 ? 3 : endian == 3 ? 2 : 0;
  gp.palette_address = pf[1] & 0xFFFFF000u;
  // The pixels must be the disc's (either row order).
  auto texel = [&](uint32_t x, uint32_t y) {
    return *GuestPtr(base, (gp.index_address + y * gp.row_pitch + x) ^ gp.index_xor);
  };
  bool match[2] = {true, true};
  for (uint32_t y = 0; y < gp.height; ++y) {
    for (uint32_t x = 0; x < gp.width; ++x) {
      const uint8_t want = dp.indices[size_t(y / k) * dp.width + x / k];
      match[0] = match[0] && texel(x, y) == want;
      match[1] = match[1] && texel(x, gp.height - 1 - y) == want;
    }
  }
  if (!match[0] && !match[1]) {
    if (!quiet) REXLOG_WARN("Prompt pictures: {}'s pixels aren't the disc's: left alone", gp.name);
    return false;
  }
  gp.flipped = !match[0];
  // The palette: find where each of the disc's B, G, R, A sits in the
  // guest's 4 bytes per entry (the GPU's byte order + D3D's swizzle).
  const uint8_t* raw = GuestPtr(base, gp.palette_address);
  bool palette_ok = true;
  for (int c = 0; c < 4 && palette_ok; ++c) {
    gp.palette_byte[c] = -1;
    for (int b = 0; b < 4 && gp.palette_byte[c] < 0; ++b) {
      bool same = true;
      for (uint32_t i = 0; i < dp.colours && same; ++i) {
        same = raw[4 * i + b] == dp.palette[4 * i + c];
      }
      // A byte already taken by another channel can't be this one too.
      for (int k = 0; k < c && same; ++k) same = gp.palette_byte[k] != b;
      if (same) gp.palette_byte[c] = b;
    }
    palette_ok = gp.palette_byte[c] >= 0;
  }
  if (!palette_ok) {
    if (!quiet) REXLOG_WARN("Prompt pictures: {}'s palette isn't the disc's: left alone", gp.name);
    return false;
  }
  // The part of the page the glyph shows: the stick pictures use the
  // top 3/4 (their glyph's v starts at 0.25), every other the whole page.
  gp.used_height = prompt->kind == Kind::kStick ? gp.height * 3 / 4 : gp.height;
  // Where the original picture is drawn (THE SIZE OF A PICTURE): the disc
  // page's opaque part, inside the rows the glyph shows.
  {
    int x0 = int(gp.width), y0 = int(gp.used_height), x1 = -1, y1 = -1;
    for (uint32_t y = 0; y < gp.used_height / k && y < dp.height; ++y) {
      for (uint32_t x = 0; x < gp.width / k && x < dp.width; ++x) {
        const uint8_t index = dp.indices[size_t(y) * dp.width + x];
        if (index >= dp.colours || dp.palette[4 * size_t(index) + 3] <= 16) continue;
        x0 = std::min(x0, int(x));
        y0 = std::min(y0, int(y));
        x1 = std::max(x1, int(x));
        y1 = std::max(y1, int(y));
      }
    }
    gp.ink = x1 < 0 ? Box{0, 0, int(gp.width), int(gp.used_height)}
                    : Box{x0 * int(k), y0 * int(k), (x1 - x0 + 1) * int(k), (y1 - y0 + 1) * int(k)};
    // A BIG key slot (a copy of the stick's page): a key at the full stick
    // size was too big (playtest), an A-sized one too small: kBigSlotScale
    // of the stick's height, centred on it (the stick sits on the line the
    // same way, so the key stays level with its row). The full width stays:
    // the font draws this page into kBigSlotScale of the stick's width (the
    // font patch narrows the record, no gap after the key) and the key is
    // drawn stretched to match ("W" in Describe / Draw).
    const size_t slot = prompt && prompt->kind == Kind::kSlot ? size_t(prompt->character - kFirstSlot) : 0;
    if (prompt && prompt->kind == Kind::kSlot && slot >= kFirstBig && slot < kFirstCard) {
      const int h = int(float(gp.ink.h) * kBigSlotScale);
      gp.ink = Box{gp.ink.x, gp.ink.y + (gp.ink.h - h) / 2, gp.ink.w, h};
    }
    // A CARD slot: the A's box, a little larger: the page's width and
    // kCardSlotRows rows, centred on the A's circle.
    if (prompt && prompt->kind == Kind::kSlot && slot >= kFirstCard) {
      const int rows = std::min(kCardSlotRows, int(gp.used_height));
      const int top = std::clamp(gp.ink.y + gp.ink.h / 2 - rows / 2, 0, int(gp.used_height) - rows);
      gp.ink = Box{0, top, int(gp.width), rows};
    }
  }
  gp.original_rows.resize(size_t(gp.row_pitch) * gp.height);
  for (size_t i = 0; i < gp.original_rows.size(); ++i) {
    gp.original_rows[i] = *GuestPtr(base, gp.index_address + uint32_t(i));
  }
  gp.original_palette.assign(raw, raw + 1024);
  return true;
}

// Checks one font the loader built against the disc's fonts and records its
// prompt pages. False = not ready / not one of ours (dropped either way).
void CheckFont(uint8_t* base, uint32_t font) {
  if (Load32(base, font) != kTextureFontVtable) return;
  const uint32_t page_count = Load32(base, font + kFontPageCount);
  const uint32_t array = Load32(base, font + kFontPages);
  if (!array || page_count == 0 || page_count > 256) return;
  // Which disc font: the one with as many pages (36 Large, 22 Small), or two
  // more when our font patch was served (the menu glyphs' pages, at the end).
  for (const DiscFont& disc : g.disc) {
    const bool large = IsLargeFont(disc.page_count);
    // (+ the page ui/font_letters.cpp may add for the letters Ã ã)
    const bool patched = page_count == disc.page_count + AddedPrompts(large) + font_letters::AddedPages(large);
    if (page_count != disc.page_count && !patched) continue;
    std::vector<GuestPage> found;
    const std::vector<const Prompt*> prompts = PromptsFor(large);
    for (size_t k = 0; k < prompts.size(); ++k) {
      const Prompt* prompt = prompts[k];
      const auto source = disc.page_of.find(prompt->source);
      if (source == disc.page_of.end() || (k >= kDiscPrompts && !patched)) continue;
      // Each page must hold its source's picture (an added page = a copy).
      const DiscPage& dp = disc.pages.at(source->second);
      const uint32_t index =
          k < kDiscPrompts ? source->second : disc.page_count + uint32_t(k - kDiscPrompts);
      GuestPage gp;
      if (!MakePage(base, font, Load32(base, array + 4 * index), prompt, dp, disc.name + " " + prompt->name, &gp)) {
        continue;
      }
      found.push_back(std::move(gp));
    }
    REXLOG_INFO("Prompt pictures: {} found ({} prompt pictures checked against the disc{})",
                disc.name, found.size(), patched ? ", menu glyphs included" : "");
    for (GuestPage& gp : found) g.pages.push_back(std::move(gp));
    if (patched) g_menu_glyphs = true;
    if (patched && !large) g_player_slots = true;
    {
      std::lock_guard<std::mutex> names(g_font_names_mutex);
      g_font_names[font] = disc.name;
    }
    return;
  }
}

// Is the page still the one we checked (the font not unloaded / replaced)?
bool StillThere(uint8_t* base, const GuestPage& gp) {
  if (gp.font) {
    if (Load32(base, gp.font) != kTextureFontVtable) return false;
    const uint32_t array = Load32(base, gp.font + kFontPages);
    bool listed = false;
    for (uint32_t i = 0, n = Load32(base, gp.font + kFontPageCount); i < n && i < 256; ++i) {
      listed = listed || Load32(base, array + 4 * i) == gp.texture;
    }
    if (!listed) return false;
  } else if (Load32(base, gp.texture) != g.world_vtable) {
    return false;  // (a texture of its own: freed / reused for something else)
  }
  if (Load32(base, gp.texture + kTexturePddi) != gp.xn) return false;
  const uint32_t d3d = Load32(base, gp.xn + kXnD3DTexture);
  return d3d && Load32(base, d3d + kD3DFetch + 4) == gp.index_fetch1;
}

// Puts `what` (Describe()) into the page's memory; "" = the game's own picture.
void Show(uint8_t* base, GuestPage& gp, const std::string& what) {
  if (what.empty()) {
    WriteGuest(base, gp.index_address, gp.original_rows.data(), uint32_t(gp.original_rows.size()));
    WriteGuest(base, gp.palette_address, gp.original_palette.data(), 1024);
  } else {
    const std::string key =
        what + " @" + std::to_string(gp.width) + "x" + std::to_string(gp.height) + "/" +
        std::to_string(gp.used_height) + " ink " + std::to_string(gp.ink.x) + "," + std::to_string(gp.ink.y) +
        "," + std::to_string(gp.ink.w) + "," + std::to_string(gp.ink.h);
    auto it = g.drawn.find(key);
    if (it == g.drawn.end()) {
      it = g.drawn.emplace(key, Quantize(Draw(what, gp.width, gp.height, gp.ink))).first;
    }
    const Paletted& p = it->second;
    // Rows into a copy of the guest's storage (padding bytes kept), in the
    // guest's byte order and row order.
    std::vector<uint8_t> rows = gp.original_rows;
    for (uint32_t y = 0; y < gp.height; ++y) {
      const uint32_t gy = gp.flipped ? gp.height - 1 - y : y;
      for (uint32_t x = 0; x < gp.width; ++x) {
        rows[(gy * gp.row_pitch + x) ^ gp.index_xor] = p.indices[size_t(y) * gp.width + x];
      }
    }
    // Palette: our R, G, B, A -> the disc's B, G, R, A order -> guest bytes.
    std::array<uint8_t, 1024> palette{};
    for (int i = 0; i < 256; ++i) {
      const uint8_t bgra[4] = {p.palette[4 * i + 2], p.palette[4 * i + 1], p.palette[4 * i + 0],
                               p.palette[4 * i + 3]};
      for (int c = 0; c < 4; ++c) palette[4 * i + gp.palette_byte[c]] = bgra[c];
    }
    WriteGuest(base, gp.index_address, rows.data(), uint32_t(rows.size()));
    WriteGuest(base, gp.palette_address, palette.data(), 1024);
  }
  gp.shown = what;
}

// A texture the loader built: the world's B? Only a 64 x 64 palettized one
// is looked at closely (MakePage compares every pixel with the disc's),
// quietly: nearly every texture is something else. Once found, it's a page
// like the prompts' (drawn below with the B button's / Jack's picture).
void CheckWorldTexture(uint8_t* base, uint32_t texture) {
  if (!g.world_disc || !texture) return;
  const uint32_t xn = Load32(base, texture + kTexturePddi);
  const uint32_t d3d = xn ? Load32(base, xn + kXnD3DTexture) : 0;
  if (!d3d || Load32(base, xn + kXnPaletteMode) != 1) return;
  const uint32_t size = Load32(base, d3d + kD3DFetch + 8);
  const uint32_t w = (size & 0x1FFF) + 1, h = ((size >> 13) & 0x1FFF) + 1;
  const bool plain = w == g.world_disc->width && h == g.world_disc->height;
  const bool enlarged = w == g.world_disc->width * kJackPageScale && h == g.world_disc->height * kJackPageScale;
  if (!plain && !enlarged) return;
  int world_found = 0;  // world B textures already known (the original first, then the copies)
  for (const GuestPage& gp : g.pages) {
    if (gp.texture == texture) return;  // known already
    if (!gp.font && StillThere(base, gp)) ++world_found;
  }
  GuestPage gp;
  if (!MakePage(base, 0, texture, &kWorldB, *g.world_disc, "world B", &gp, /*quiet=*/true)) return;
  // The palette's byte order: this red ball's palette has identical blue and
  // green columns, so MakePage's check can't tell those two apart (our
  // pictures would come out with blue and green swapped). The font pages
  // are k_8_8_8_8 palettes laid out the same way: their order.
  for (const GuestPage& font_page : g.pages) {
    if (font_page.font) {
      std::copy(std::begin(font_page.palette_byte), std::end(font_page.palette_byte), std::begin(gp.palette_byte));
      break;
    }
  }
  // UPSIDE DOWN: the game DRAWS this texture upside down (a B looks the same
  // either way up, so nobody could tell): an "A" written the disc's way came
  // out as "∀" (playtest photo). So the pictures go in the other way up.
  gp.flipped = !gp.flipped;
  g.world_vtable = Load32(base, texture);
  gp.world_player = world_found - 1;  // the original, players 1-4's copies, the jack symbol (PatchWorldButton)
  if (gp.world_player > kJackSymbol) return;
  if (gp.world_player == kJackSymbol) gp.name = "world jack symbol";
  else if (gp.world_player >= 0) gp.name = "world B player " + std::to_string(gp.world_player + 1);
  REXLOG_INFO("Prompt pictures: the world's B button found (texture {:08X}){}", texture,
              gp.world_player == kJackSymbol ? " = the jack symbol's copy"
              : gp.world_player >= 0         ? " = player " + std::to_string(gp.world_player + 1) + "'s copy"
                                             : "");
  g.pages.push_back(std::move(gp));
  g.revision = UINT32_MAX;  // drawn at once
}

// THE ROTATE GLYPH'S WIDTH (2026-10-15). The "rotate" picture ("¼", after
// the stick in every spin prompt) is 128 x 64: the game's own arrow is that
// wide. The keyboard's version is Xelu's ROUND arrow, drawn in the page's
// left square; at full width the empty right half left a gap before the next
// character. While keys are shown, the font's record for "¼" is made a
// square: width and advance halved (the gap with them). A picture glyph is
// drawn as its WHOLE page into that width (the texture's u range is ignored:
// halving it changed nothing, measured), so the keys' page holds the arrow
// stretched twice as wide. With the controller's buttons the record gets its
// numbers back (the game's own wide arrow). Records: TextureFont
// +72 count, +76 the records (after a 20-byte header; 40 bytes each, as the file's 0x22001 chunk:
// +28 width, +32 advance, +36 character as a u16), big-endian.
constexpr uint32_t kFontGlyphCount = 72, kFontGlyphs = 76, kGlyphSize = 40;
// The records begin 20 bytes after +76's pointer (measured: Titans_Small's
// first record, the newline's, at +20; then one every 40 bytes, in the order
// of the sorted character list at +84).
constexpr uint32_t kGlyphHeader = 20;
constexpr uint32_t kGlyphWidth = 28, kGlyphAdvance = 32, kGlyphChar = 36;
struct RotateGlyph {
  uint32_t record = 0;
  uint32_t width = 0, advance = 0;  // the game's own, as raw words
};
// By font and character (the game's ¼ and players 2-4's copies of it); main
// thread (g.mutex).
std::map<std::pair<uint32_t, char16_t>, RotateGlyph> g_rotate;

float WordFloat(uint32_t w) { float f; std::memcpy(&f, &w, 4); return f; }
uint32_t FloatWord(float f) { uint32_t w; std::memcpy(&w, &f, 4); return w; }

void NarrowRotate(uint8_t* base, uint32_t font, char16_t character, bool narrow) {
  auto it = g_rotate.find({font, character});
  if (it == g_rotate.end()) {
    RotateGlyph r;
    const uint32_t count = Load32(base, font + kFontGlyphCount), records = Load32(base, font + kFontGlyphs);
    for (uint32_t i = 0; records && i < count && i < 1024; ++i) {
      const uint32_t at = records + kGlyphHeader + kGlyphSize * i;
      // The loaded record holds its character as a u16 in the word's top half
      // (measured: "00 20 00 00" for the space).
      if (Load32(base, at + kGlyphChar) >> 16 != character) continue;
      r = {at, Load32(base, at + kGlyphWidth), Load32(base, at + kGlyphAdvance)};
      break;
    }
    if (!r.record) {
      REXLOG_WARN("Prompt pictures: the rotate glyph {:04X} wasn't found in font {:08X}", uint32_t(character), font);
    }
    it = g_rotate.emplace(std::make_pair(font, character), r).first;
  }
  const RotateGlyph& r = it->second;
  if (!r.record) return;
  const float width = WordFloat(r.width), advance = WordFloat(r.advance);
  Store32(base, r.record + kGlyphWidth, narrow ? FloatWord(width / 2) : r.width);
  Store32(base, r.record + kGlyphAdvance, narrow ? FloatWord(advance - width / 2) : r.advance);
}

// THE FLOATING B'S OWNER (2026-10-17). The B over a save totem, a stunned
// titan, a thing to use is ONE texture shared by every such icon, so it can
// only show one player's picture at a time: the player it appeared for.
// The icons are CIconBehaviour (vtable 0x8203248C; +28 its object, +116 its
// drawable, +120 shown), switched by sub_82179130(icon, show). When an icon
// turns ON, the playing player NEAREST to its object (their Crash, or the
// titan they ride) owns it; the B shows the look of the owner of the icon
// shown FIRST among those still up ("whoever comes near first": player 4 on
// an Xbox pad walks up to a totem = Xbox B, even if player 1 on the keyboard
// arrives a moment later). No icon up = player 1's look.
constexpr uint32_t kIconVtable = 0x8203248C;
constexpr uint32_t kIconObject = 28, kIconDrawable = 116, kIconShown = 120;
struct IconOwner {
  uint32_t icon = 0;
  int player = 0;
  // How far its owner stood from its object when it appeared: the game's own
  // range for it, as near as we can tell (side-by-side coins of an icon the
  // game keeps no "who may use it" list for, e.g. a stunned titan's B).
  float range = 0;
};
std::mutex g_icons_mutex;
std::vector<IconOwner> g_icons;  // in the order they were shown

// Player p's body (the titan they ride, else their Crash) position.
bool BodyAt(uint8_t* base, int p, float out[3]) {
  const uint32_t titan = more_players::TitanOfPlayer(p);
  const uint32_t actor = titan ? titan : more_players::CharacterOfPlayer(p);
  if (!actor) return false;
  const uint32_t matrix = Load32(base, actor + 44);  // world matrix, position at +48
  if (matrix < 0x40000000) return false;
  for (int i = 0; i < 3; ++i) {
    const uint32_t w = Load32(base, matrix + 48 + 4 * i);
    std::memcpy(&out[i], &w, 4);
  }
  return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
}

// Who the floating B is for now (OnFrameEnd; drops icons that went away).
int WorldButtonOwner(uint8_t* base) {
  std::lock_guard<std::mutex> lock(g_icons_mutex);
  std::erase_if(g_icons, [base](const IconOwner& o) {
    return Load32(base, o.icon) != kIconVtable || !*GuestPtr(base, o.icon + kIconShown);
  });
  return g_icons.empty() ? int(SharedPlayer()) : g_icons.front().player;
}

void RefreshWorldXn();  // FORGET THE LAST MATERIAL (below)

// Once per game frame (main thread).
void OnFrameEnd(void*) {
  auto* memory = rex::system::kernel_memory();
  if (!memory) return;
  uint8_t* base = memory->virtual_membase();
  kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get();
  std::lock_guard<std::mutex> lock(g.mutex);
  WorldButtonRestore(base);

  if (!g.fonts_loaded.empty()) {
    if (!g.disc_read) {
      g.disc_read = true;
      g.disc = ReadDiscFonts();
    }
    for (uint32_t font : g.fonts_loaded) {
      // A new font at this address: its records are new too.
      std::erase_if(g_rotate, [font](const auto& entry) { return entry.first.first == font; });
      CheckFont(base, font);
    }
    g.fonts_loaded.clear();
    // New pages show the game's own pictures: draw them below even if
    // nothing else changed (the second font arrives a frame or two after the
    // first; without this its pages kept the 360 buttons until the next
    // device switch).
    g.revision = UINT32_MAX;
  }
  if (!g.textures_loaded.empty()) {
    if (!g.world_read) {
      g.world_read = true;
      g.world_disc = ReadWorldTexture(kWorldTexture);
    }
    for (const uint32_t texture : g.textures_loaded) CheckWorldTexture(base, texture);
    g.textures_loaded.clear();
    RefreshWorldXn();
  }
  if (g.pages.empty()) return;

  // The shared look: the game's own glyphs (every shared text; SharedPlayer).
  // The other players' pictures live in the player slots, each with its own look.
  // The Options screen's slots (Kind::kSlot: KeyGlyph 'K' and ButtonGlyph
  // 'B') always draw using l.dark and l.pad_style regardless of whether
  // player 1 is currently using the keyboard (l.keys) or a controller, so
  // both l.dark and l.pad_style must be part of `look` to trigger a repaint
  // when Keyboard Icons or Controller Icons is stepped in Options.
  const Look l = LookOf(SharedPlayer());
  // The game's own B: the look of the first icon's owner (the fallback for
  // a coin that WorldButtonSwap can't match to an icon). Each player's copy
  // is painted below and drawn on the coins that player owns.
  const Look world = LookOf(uint32_t(WorldButtonOwner(base)));
  const uint32_t revision = driver ? driver->bindings_revision() : 0;
  g_keys_shown = l.keys;
  const std::string primary = l.Name() + " " + world.Name();
  std::string look = primary + ":" + (l.dark ? "D" : "L") + ":" + std::to_string(l.pad_style);
  for (uint32_t p = 0; p < 4; ++p) look += " " + LookOf(p).Name();  // the B copies' looks
  if (revision == g.revision && look == g.look && g_slot_drawn == g_slot_revision) return;
  g_slot_drawn = g_slot_revision;
  if (g.look.rfind(primary + ":", 0) != 0 || g.revision == UINT32_MAX) {
    REXLOG_INFO("Prompt pictures: {}", l.keys ? (l.dark ? "keyboard and mouse keys (dark)" : "keyboard and mouse keys")
                                       : l.pad_style == kOriginalStyle ? std::string("controller buttons (the game's own)")
                                       : std::string("controller buttons: ") + kPadSets[l.pad_style].name);
    if (world.Name() != l.Name()) REXLOG_INFO("Prompt pictures: the floating B in another player's look ({})", world.Name());
  } else if (look != g.look) {
    REXLOG_INFO("Prompt pictures: slot style updated (keys {}, buttons {})", l.dark ? "dark" : "light",
                l.pad_style == kOriginalStyle ? "the game's own" : kPadSets[l.pad_style].name);
  }
  g.revision = revision;
  g.look = look;

  const kbm::Bindings bindings = driver ? driver->bindings() : kbm::Bindings{};
  for (size_t i = 0; i < g.pages.size();) {
    GuestPage& gp = g.pages[i];
    if (!StillThere(base, gp)) {
      REXLOG_INFO("Prompt pictures: {} is gone (font unloaded): forgotten", gp.name);
      g.pages.erase(g.pages.begin() + std::ptrdiff_t(i));
      continue;
    }
    // The floating B: its owner's look (THE FLOATING B'S OWNER above).
    const Look own = gp.world_player >= 0 && gp.world_player < kJackSymbol ? LookOf(uint32_t(gp.world_player)) : Look{};
    const Look& use = gp.prompt != &kWorldB ? l : gp.world_player >= 0 ? own : world;
    // The jack symbol's copy: the same picture whatever anyone plays with.
    const std::string want = gp.prompt == &kWorldB && gp.world_player == kJackSymbol
                                 ? std::string("J jack")
                                 : Describe(*gp.prompt, bindings, use.keys, use.dark, use.pad_style);
    if (want != gp.shown) Show(base, gp, want);
    if (gp.font && gp.prompt->kind == Kind::kSpin) NarrowRotate(base, gp.font, gp.prompt->character, l.keys);
    ++i;
  }
  RefreshWorldXn();  // (a page may have gone)
}

// --- The font patch: six more prompt glyphs for the menus, and 16 key slots -------
// (prompt_icons.h "Menus"). In package\b4c85fe7.p3d, for each of the two fonts:
//   * the A, B, X, Y, LB, RB pictures' texture chunks (0x19000) copied,
//     renamed after the next page numbers ("..._texture_36" on), inserted
//     after the last page: the loader numbers pages in file order;
//   * the font's page count (the last u32 of its own data) + 6 (+ 16 key
//     slots since 2026-10-15: copies of the A picture, U+E100..E10F, + 4 big
//     ones, copies of the left stick's, U+E110..E113);
//   * six (+ 16) glyph records (0x22001: u32 count, 40 bytes each) copied from the
//     sources' (kPrompts), with the new page (bit 31 = a picture) and the menu
//     character, inserted
//     IN CHARACTER ORDER: the font looks characters up by binary search over
//     the table as the file has it (0x823C6764), sorted, ending with U+FFFF
//     (first try: appended after U+FFFF = never found, nothing drawn);
//   * the same two characters in the 0x22006 list (u32 count, then u32
//     character + u32 value, one per picture glyph; its value copied), also
//     in order.

// Inserts `record` (`size` bytes, its u32 character at `char_at`) into a
// table of `count` records starting at data offset 4, before the first
// record with a bigger character.
void InsertSorted(pure3d::Node& table, size_t size, size_t char_at, const std::vector<uint8_t>& record) {
  const uint32_t count = pure3d::NodeLe32(table, 0);
  const uint32_t character = pure3d::Le32(&record[char_at]);
  size_t at = 4 + size * count;
  for (uint32_t i = 0; i < count; ++i) {
    if (pure3d::NodeLe32(table, 4 + size * i + char_at) > character) {
      at = 4 + size * i;
      break;
    }
  }
  table.data.insert(table.data.begin() + std::ptrdiff_t(at), record.begin(), record.end());
  pure3d::SetNodeLe32(table, 0, count + 1);
}

// Renames a page's texture chunk (and its image, which carries the same
// name) to `name`. Pure3D names: u8 length + bytes, NUL padded.
void RenamePage(pure3d::Node& texture, std::string_view old_name, std::string_view name) {
  pure3d::SetNodeName(texture, name);
  for (pure3d::Node& child : texture.children) {
    if (pure3d::NodeName(child) == old_name) pure3d::SetNodeName(child, name);
  }
}

bool PatchFont(pure3d::Node& font) {
  std::vector<size_t> pages;
  pure3d::Node* glyphs = nullptr;
  pure3d::Node* pictures = nullptr;
  for (size_t i = 0; i < font.children.size(); ++i) {
    pure3d::Node& c = font.children[i];
    if (c.id == kChunkTexture) pages.push_back(i);
    if (c.id == kChunkGlyphs) glyphs = &c;
    if (c.id == 0x22006) pictures = &c;
  }
  if (pages.empty() || !glyphs || glyphs->data.size() < 4 || font.data.size() < 4) return false;
  const size_t count_at = font.data.size() - 4;
  const uint32_t page_count = pure3d::NodeLe32(font, count_at);
  const uint32_t glyph_count = pure3d::NodeLe32(*glyphs, 0);
  if (page_count != pages.size() || glyphs->data.size() < 4 + 40 * size_t(glyph_count)) return false;
  // ± and ²'s glyph records.
  const bool large = IsLargeFont(page_count);
  const std::vector<const Prompt*> prompts = PromptsFor(large);
  const size_t added_count = AddedPrompts(large);
  if (page_count + added_count > kMaxFontPages) return false;  // "64 PAGES"
  std::vector<std::vector<uint8_t>> records(added_count);
  for (uint32_t i = 0; i < glyph_count; ++i) {
    const uint8_t* r = &glyphs->data[4 + 40 * i];
    for (size_t k = 0; k < added_count; ++k) {
      if (pure3d::Le32(r + 36) == prompts[kDiscPrompts + k]->source) records[k].assign(r, r + 40);
    }
  }
  std::vector<pure3d::Node> added;
  for (size_t k = 0; k < added_count; ++k) {
    if (records[k].empty()) return false;
    const uint32_t source_page = pure3d::Le32(&records[k][0]) & 0xFFFF;
    if (source_page >= pages.size()) return false;
    pure3d::Node copy = font.children[pages[source_page]];
    const std::string old_name(pure3d::NodeName(copy));
    const uint32_t page = page_count + uint32_t(k);
    // "Titans_final_64_texture_8" -> "Titans_final_64_texture_22".
    RenamePage(copy, old_name, old_name.substr(0, old_name.rfind('_') + 1) + std::to_string(page));
    added.push_back(std::move(copy));
    // Its glyph record: the new page and character.
    std::vector<uint8_t>& r = records[k];
    const uint32_t picture_page = page | 0x80000000u, character = prompts[kDiscPrompts + k]->character;
    for (int b = 0; b < 4; ++b) {
      r[b] = uint8_t(picture_page >> (8 * b));
      r[36 + b] = uint8_t(character >> (8 * b));
    }
    // A big key slot draws into kBigSlotScale of the stick's width (and
    // advances by that much less): no empty space after its key.
    if (k >= 6 + kFirstBig && k < 6 + kFirstCard) {
      float width_f, advance_f;
      const uint32_t w = pure3d::Le32(&r[28]), a = pure3d::Le32(&r[32]);
      std::memcpy(&width_f, &w, 4);
      std::memcpy(&advance_f, &a, 4);
      const float narrowed = width_f * kBigSlotScale, advance_n = advance_f - (width_f - narrowed);
      uint32_t wn, an;
      std::memcpy(&wn, &narrowed, 4);
      std::memcpy(&an, &advance_n, 4);
      for (int b = 0; b < 4; ++b) {
        r[28 + b] = uint8_t(wn >> (8 * b));
        r[32 + b] = uint8_t(an >> (8 * b));
      }
    }
    InsertSorted(*glyphs, 40, 36, r);
    // The picture list's entry.
    if (pictures && pictures->data.size() >= 4) {
      const uint32_t n = pure3d::NodeLe32(*pictures, 0);
      for (uint32_t i = 0; i < n && 4 + 8 * size_t(i + 1) <= pictures->data.size(); ++i) {
        if (pure3d::NodeLe32(*pictures, 4 + 8 * i) != prompts[kDiscPrompts + k]->source) continue;
        std::vector<uint8_t> entry(pictures->data.begin() + 4 + 8 * i,
                                   pictures->data.begin() + 4 + 8 * (i + 1));
        for (int b = 0; b < 4; ++b) entry[b] = uint8_t(character >> (8 * b));
        InsertSorted(*pictures, 8, 0, entry);
        break;
      }
    }
  }
  pure3d::SetNodeLe32(font, count_at, page_count + uint32_t(added_count));
  font.children.insert(font.children.begin() + std::ptrdiff_t(pages.back() + 1), added.begin(),
                       added.end());
  return true;
}

// THE BUTTON'S SHAPE: the coin's faces made square (one prim group:
// positions 0x10005 = u32 count + x y z floats, texture coordinates 0x10007
// = u32 count + u32 channel + u v floats). The texture projection is read
// from the coin itself (a rim corner's u / x and v / y).
bool SquareCoin(pure3d::Node& group) {
  pure3d::Node* positions = nullptr;
  pure3d::Node* uvs = nullptr;
  for (pure3d::Node& c : group.children) {
    if (c.id == kChunkPositions) positions = &c;
    if (c.id == kChunkUvs) uvs = &c;
  }
  if (!positions || !uvs || positions->data.size() < 4 || uvs->data.size() < 8) return false;
  const uint32_t n = pure3d::NodeLe32(*positions, 0);
  if (pure3d::NodeLe32(*uvs, 0) != n || positions->data.size() < 4 + 12 * size_t(n) ||
      uvs->data.size() < 8 + 8 * size_t(n)) {
    return false;
  }
  auto get = [](const pure3d::Node& node, size_t at) {
    float f;
    std::memcpy(&f, &node.data[at], 4);
    return f;
  };
  auto put = [](pure3d::Node& node, size_t at, float f) { std::memcpy(&node.data[at], &f, 4); };
  // The projection: from the rim corner furthest along x and along y.
  float ku = 0, kv = 0, radius = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const float x = get(*positions, 4 + 12 * i), y = get(*positions, 8 + 12 * i);
    const float u = get(*uvs, 8 + 8 * i), v = get(*uvs, 12 + 8 * i);
    if (std::abs(x) > 0.1f && std::abs(y) < 1e-3f) ku = (u - 0.5f) / x;
    if (std::abs(y) > 0.1f && std::abs(x) < 1e-3f) kv = (v - 0.5f) / y;
    radius = std::max(radius, std::hypot(x, y));
  }
  if (ku == 0 || kv == 0 || radius < 0.01f) return false;
  for (uint32_t i = 0; i < n; ++i) {
    float x = get(*positions, 4 + 12 * i), y = get(*positions, 8 + 12 * i);
    if (std::hypot(x, y) < 0.5f * radius) continue;  // a face's centre
    // Rim corners: on an axis = an edge's middle (stays); between = the corner.
    if (std::abs(x) > 1e-3f * radius && std::abs(y) > 1e-3f * radius) {
      x = std::copysign(radius, x);
      y = std::copysign(radius, y);
    }
    put(*positions, 4 + 12 * i, x);
    put(*positions, 8 + 12 * i, y);
    put(*uvs, 8 + 8 * i, 0.5f + ku * x);
    put(*uvs, 12 + 8 * i, 0.5f + kv * y);
  }
  return true;
}

// WORLD B: THE BUTTON'S MATERIAL (above): the material's alpha test on;
// THE BUTTON'S SHAPE: the B baked, the coin square. Package bca1bc0b.
// THE JACK SYMBOL'S BIGGER PAGE: a texture chunk (one palettized 8-bit
// image, as the B's) made `k` times as wide and tall, each pixel repeated
// k x k times. Sizes live in three places: the texture (0x19000) and the
// image (0x19001) each have width, height right after the name's version
// word; the image data (0x19002) = u32 size + the TGA (its header's width /
// height at 12 / 14, the indices after the palette). The game loads it as
// any texture; MakePage still recognises the B in it (each k x k block = the
// disc's pixel), and the jack symbol is painted at the full size.
bool EnlargePage(pure3d::Node& texture, uint32_t k) {
  auto set_size = [k](pure3d::Node& n) {
    const size_t at = pure3d::NameEnd(n) + 4;  // after the name and the version
    if (n.data.size() < at + 8) return false;
    pure3d::SetNodeLe32(n, at, pure3d::NodeLe32(n, at) * k);
    pure3d::SetNodeLe32(n, at + 4, pure3d::NodeLe32(n, at + 4) * k);
    return true;
  };
  if (!set_size(texture)) return false;
  bool enlarged = false;
  for (pure3d::Node& image : texture.children) {
    if (image.id != kChunkImage || !set_size(image)) continue;
    for (pure3d::Node& pixels : image.children) {
      if (pixels.id != kChunkImageData || pixels.data.size() < 4 + 18) continue;
      const uint8_t* tga = pixels.data.data() + 4;
      const size_t colours = size_t(tga[5] | tga[6] << 8), at = 18 + tga[0] + 4 * colours;
      const uint32_t w = tga[12] | tga[13] << 8, h = tga[14] | tga[15] << 8;
      if (tga[1] != 1 || tga[16] != 8 || at + size_t(w) * h > pixels.data.size() - 4) continue;
      std::vector<uint8_t> out(tga, tga + at);  // header (+ id) + palette
      const uint32_t W = w * k, H = h * k;
      out[12] = uint8_t(W), out[13] = uint8_t(W >> 8), out[14] = uint8_t(H), out[15] = uint8_t(H >> 8);
      out.resize(at + size_t(W) * H);
      for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) out[at + size_t(y) * W + x] = tga[at + size_t(y / k) * w + x / k];
      }
      pixels.data.resize(4);
      pure3d::SetNodeLe32(pixels, 0, uint32_t(out.size()));
      pixels.data.insert(pixels.data.end(), out.begin(), out.end());
      enlarged = true;
    }
  }
  return enlarged;
}

bool PatchWorldButton(const pure3d::Bytes& original, pure3d::Bytes* patched) {
  pure3d::Chunk root;
  std::vector<pure3d::Chunk> top;
  if (!pure3d::Parse(original, &root, &top)) return false;
  pure3d::Bytes children;
  int done = 0;
  for (const pure3d::Chunk& c : top) {
    const std::string_view name = pure3d::NameOf(original, c);
    if (c.id == kChunkShader && name == kWorldMaterial) {
      pure3d::Node shader = pure3d::ToNode(original, c);
      for (pure3d::Node& param : shader.children) {
        // An int parameter: four-letter name, then a u32 (little-endian).
        if (param.id == kChunkShaderInt && param.data.size() >= 8 &&
            std::string_view(reinterpret_cast<const char*>(param.data.data()), 4) == "ATST") {
          pure3d::SetNodeLe32(param, 4, 1);
          ++done;
        }
      }
      const pure3d::Bytes bytes = pure3d::ToBytes(shader);
      children.insert(children.end(), bytes.begin(), bytes.end());
    } else if (c.id == kChunkTexture && name == kWorldTexture) {
      pure3d::Node texture = pure3d::ToNode(original, c);
      for (pure3d::Node& image : texture.children) {
        for (pure3d::Node& pixels : image.children) {
          if (pixels.id != kChunkImageData || pixels.data.size() < 4 + 18) continue;
          uint8_t* tga = pixels.data.data() + 4;
          const size_t colours = size_t(tga[5] | tga[6] << 8), at = 18 + tga[0];
          const uint32_t w = tga[12] | tga[13] << 8, h = tga[14] | tga[15] << 8;
          if (tga[1] != 1 || tga[7] != 32 || tga[16] != 8 || at + 4 * colours + size_t(w) * h > pixels.data.size() - 4) continue;
          if (BakeWorldButton(tga + at + 4 * colours, w, h, tga + at, colours)) ++done;
        }
      }
      const pure3d::Bytes bytes = pure3d::ToBytes(texture);
      children.insert(children.end(), bytes.begin(), bytes.end());
      // EACH PLAYER'S B (2026-10-17): four copies, "..._p1" to "_p4", right
      // after it. Nothing in the game uses them; the package loads them like
      // any texture, CheckWorldTexture finds them after the original (same
      // pixels) and paints each in its player's look. MEANT for each icon's
      // coin to be drawn with its owner's copy (WorldButtonSwap, through the
      // outfits' per-object texture swap), but that swap never sees the coin
      // yet (OnFrameEnd: drawn by Pure3D's render loop): not visible so far.
      // THE JACK SYMBOL (2026-10-24): a fifth copy, "_p5", painted with our
      // own picture (assets/icons/jack.png): what a stunned titan shows while
      // no player is close enough to jack it (WHO CAN JACK IT, below).
      const std::string base_name(name);
      for (int p = 1; p <= 5; ++p) {
        pure3d::Node copy = texture;
        const std::string dot = base_name.substr(base_name.rfind('.'));
        RenamePage(copy, base_name, base_name.substr(0, base_name.rfind('.')) + "_p" + std::to_string(p) + dot);
        if (p == 5 && EnlargePage(copy, kJackPageScale)) ++done;
        const pure3d::Bytes copy_bytes = pure3d::ToBytes(copy);
        children.insert(children.end(), copy_bytes.begin(), copy_bytes.end());
      }
    } else if (c.id == kChunkMesh && name == kWorldMesh) {
      pure3d::Node mesh = pure3d::ToNode(original, c);
      for (pure3d::Node& group : mesh.children) {
        if (group.id == kChunkPrimGroup && SquareCoin(group)) ++done;
      }
      const pure3d::Bytes bytes = pure3d::ToBytes(mesh);
      children.insert(children.end(), bytes.begin(), bytes.end());
    } else {
      const pure3d::Bytes bytes = pure3d::Copy(original, c);
      children.insert(children.end(), bytes.begin(), bytes.end());
    }
  }
  if (done < 3) {
    REXLOG_WARN("Prompt pictures: {} isn't as expected: the world's B stays as it was", kWorldPackage);
    return false;
  }
  *patched = pure3d::WithChildren(original, root, children);
  return true;
}

bool PatchFonts(const pure3d::Bytes& original, pure3d::Bytes* patched) {
  pure3d::Chunk root;
  std::vector<pure3d::Chunk> top;
  if (!pure3d::Parse(original, &root, &top)) return false;
  pure3d::Bytes children;
  int fonts = 0;
  for (const pure3d::Chunk& c : top) {
    if (c.id == kChunkTextureFont) {
      pure3d::Node font = pure3d::ToNode(original, c);
      if (!PatchFont(font)) {
        REXLOG_WARN("Prompt pictures: a font in {} isn't as expected: menu glyphs not added", kPackage);
        return false;
      }
      const pure3d::Bytes bytes = pure3d::ToBytes(font);
      children.insert(children.end(), bytes.begin(), bytes.end());
      ++fonts;
    } else {
      const pure3d::Bytes bytes = pure3d::Copy(original, c);
      children.insert(children.end(), bytes.begin(), bytes.end());
    }
  }
  if (fonts == 0) return false;
  *patched = pure3d::WithChildren(original, root, children);
  return true;
}

}  // namespace

void Register() {
  data_patcher::Register("menu button glyphs", data_patcher::kCategoryFrontend, "b4c85fe7",
                         &PatchFonts);
  // (bca1bc0b is a "joined_assets" package, type 9 in levels/GlobalPackages
  // .p3d: the path builder's category = type + 1 = 10, not the menus' 6.)
  data_patcher::Register("world button alpha test", kCategoryJoinedAssets, "bca1bc0b", &PatchWorldButton);
}

void Install() { pddi::AddFrameEndListener(&OnFrameEnd, nullptr); }

std::string FontNameAt(uint32_t font) {
  std::lock_guard<std::mutex> lock(g_font_names_mutex);
  const auto it = g_font_names.find(font);
  return it != g_font_names.end() ? it->second : std::string();
}

bool KeysShown() { return g_keys_shown.load(); }
bool IsPicturePage(uint32_t xn_texture) {
  if (!xn_texture) return false;
  std::lock_guard<std::mutex> lock(g.mutex);
  for (const GuestPage& gp : g.pages) {
    if (gp.xn == xn_texture) return true;
  }
  return false;
}
int64_t PadActivity(int p) { return p >= 0 && p < int(g_pad_activity.size()) ? g_pad_activity[size_t(p)].load() : 0; }

namespace {
// Lends a slot to `what` (Slot): the one already holding it, else the least
// recently asked.
char16_t LendSlot(const std::string& what, SlotSize size) {
  std::lock_guard<std::mutex> lock(g.mutex);
  // Small slots 0-15 (A-sized), big ones 16-19 (stick-sized), card ones 20-25.
  const size_t first = size == SlotSize::kBig ? kFirstBig : size == SlotSize::kCard ? kFirstCard : 0;
  const size_t end = size == SlotSize::kBig ? kFirstCard : size == SlotSize::kCard ? kSlotCount : kFirstBig;
  size_t slot = first;
  for (size_t i = first; i < end; ++i) {
    if (g_slots[i].what == what) {
      slot = i;
      break;
    }
    if (g_slots[i].asked < g_slots[slot].asked) slot = i;  // least recently asked
  }
  if (g_slots[slot].what != what) {
    g_slots[slot].what = what;
    ++g_slot_revision;
  }
  g_slots[slot].asked = ++g_slot_clock;
  return char16_t(kFirstSlot + slot);
}
}  // namespace

// EACH PLAYER'S OWN PICTURES (2026-10-17). The game's prompt glyphs are one
// set of pages, so they show one device at a time: with players on
// different devices, whoever pressed something last repainted every prompt
// on screen, everyone's. Now the game's own glyphs follow PLAYER 1's devices
// only (shared texts), and a text that belongs to player 2-4 gets PLAYER
// SLOTS: copies of the A page holding that player's picture of the glyph
// (their keyboard key or their controller's button, in their look). A slot
// is lent per look and glyph, not per player: two players on PlayStation
// pads share their Circle. A player whose look is player 1's needs no slot
// (the game's own glyph shows the same picture). 10 slots (the 64-page
// limit, "64 PAGES"); the least recently asked is lent out next, and the
// texts using slots are rewritten every frame (FrontEndFrame / HudFrame), so
// a slot taken over by another picture is noticed at once.
namespace {
char16_t PlayerGlyph(const Look& look, char16_t glyph, bool crossed = false) {
  std::lock_guard<std::mutex> lock(g.mutex);
  const std::string key = look.Name() + ":" + std::to_string(uint32_t(glyph)) + (crossed ? ":no" : "");
  size_t slot = 0;
  for (size_t i = 0; i < kPlayerSlots; ++i) {
    if (g_player_slot[i].key == key) {
      slot = i;
      break;
    }
    if (g_player_slot[i].asked < g_player_slot[slot].asked) slot = i;
  }
  PlayerSlot& ps = g_player_slot[slot];
  if (ps.key != key) {
    ps.key = key;
    ps.look = look;
    ps.glyph = glyph;
    ps.crossed = crossed;
    ++g_slot_revision;  // drawn at the next frame end
  }
  ps.asked = ++g_slot_clock;
  return char16_t(kFirstPlayerSlot + slot);
}

// A prompt glyph a player slot can show: the disc's (but the rotate arrow,
// whose record the keys narrow) and the menu ones.
bool SlotGlyph(char16_t c) {
  for (size_t k = 0; k < kDiscPrompts + 6; ++k) {
    if (kBasePrompts[k].character == c) return kBasePrompts[k].kind != Kind::kSpin;
  }
  return false;
}

// What a player slot character stands for (its glyph), else `c` itself.
char16_t BaseGlyph(char16_t c) {
  if (c < kFirstPlayerSlot || c >= kFirstPlayerSlot + kPlayerSlots) return c;
  std::lock_guard<std::mutex> lock(g.mutex);
  const char16_t glyph = g_player_slot[c - kFirstPlayerSlot].glyph;
  return glyph ? glyph : c;
}

// A text as player p's (0-3): its prompt glyphs in p's pictures (player
// slots), or the game's own glyphs for a player whose look those have now
// (SharedPlayer) / no slots in the font.
std::u16string InGlyphs(std::u16string text) {  // back in the game's own characters
  for (char16_t& c : text) {
    const size_t slot = size_t(c) - kFirstPlayerSlot;  // (a crossed-out one stays: NO MASK NOW)
    if (slot >= kPlayerSlots || !g_player_slot[slot].crossed) c = BaseGlyph(c);
  }
  return text;
}
std::u16string ForPlayer(std::u16string text, int p) {
  text = InGlyphs(std::move(text));
  if (p < 0 || p > 3 || !g_player_slots.load(std::memory_order_relaxed)) return text;
  const Look look = LookOf(uint32_t(p));
  if (look.Name() == LookOf(SharedPlayer()).Name()) return text;
  for (char16_t& c : text) {
    if (SlotGlyph(c)) c = PlayerGlyph(look, c);
  }
  return text;
}
}  // namespace

char16_t KeyGlyph(Input key, SlotSize size) {
  if (key == kbm::kNoInput || !g_menu_glyphs.load()) return 0;
  return LendSlot("K " + std::to_string(key), size);
}

std::u16string TextForPlayer(std::u16string text, int p) { return ForPlayer(std::move(text), p); }

// --- Prompt pictures for text the port draws itself (PromptPicture, the .h) ---------
namespace {

// The prompt `glyph`'s entry in kBasePrompts (null: not one): a disc prompt,
// or (2026-12-14) one of the port's: a menu glyph or a KEY / BUTTON SLOT
// (KeyGlyph / ButtonGlyph: the Options screen's descriptions, now drawn as
// subtitles, show keys and buttons with those). Player slots are not
// pictures of their own here (their glyph is: BaseGlyph).
const Prompt* DiscPrompt(char16_t glyph) {
  for (size_t k = 0; k < std::size(kBasePrompts); ++k) {
    if (kBasePrompts[k].character != glyph) continue;
    if (glyph >= kFirstPlayerSlot && glyph < kFirstPlayerSlot + kPlayerSlots) return nullptr;
    return &kBasePrompts[k];
  }
  return nullptr;
}

// The game's page of `prompt` in the small font (Titans_Small, the font the
// subtitles use), else in any font; null before the fonts were checked.
// With g.mutex held.
const GuestPage* PageOf(const Prompt* prompt) {
  const GuestPage* any = nullptr;
  for (const GuestPage& gp : g.pages) {
    if (gp.prompt != prompt) continue;
    if (gp.name.rfind("Titans_Small", 0) == 0) return &gp;
    if (!any) any = &gp;
  }
  return any;
}

// What player p's picture of `prompt` shows: Describe() as for the game's
// own pages ("" = the disc's own picture: "disc"). With g.mutex held.
std::string PictureKeyOf(const Prompt* prompt, int p) {
  const kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get();
  const Look look = LookOf(uint32_t(std::clamp(p, 0, 3)));
  std::string d;
  if (driver) {
    d = Describe(*prompt, driver->bindings(), look.keys, look.dark, look.pad_style);
  } else if (!look.keys && look.pad_style != kOriginalStyle && PadButtonOf(prompt->source) >= 0) {
    d = "P " + std::to_string(look.pad_style) + " " + std::to_string(ShownButtonOf(*prompt));
  }
  return d.empty() ? "disc" : d;
}

}  // namespace

bool IsPromptGlyph(char16_t c) { return DiscPrompt(c) != nullptr; }

int SharedLookPlayer() { return int(SharedPlayer()); }

std::string PromptPictureKey(char16_t glyph, int p) {
  const Prompt* prompt = DiscPrompt(glyph);
  if (!prompt) return {};
  std::lock_guard<std::mutex> lock(g.mutex);
  if (!PageOf(prompt)) return {};
  return PictureKeyOf(prompt, p);
}

bool PromptPicture(char16_t glyph, int p, PromptPictureData* out) {
  const Prompt* prompt = DiscPrompt(glyph);
  if (!prompt || !out) return false;
  std::lock_guard<std::mutex> lock(g.mutex);
  const GuestPage* gp = PageOf(prompt);
  if (!gp || !gp->used_height) return false;
  const std::string key = PictureKeyOf(prompt, p);
  Picture page;
  if (key == "disc") {
    // The game's own picture: the disc's page (8-bit + palette) as RGBA, at
    // the size the game's page has (the font may hold it bigger: `k` in MakePage).
    if (g.disc.empty()) return false;
    const auto at = g.disc[0].page_of.find(prompt->source);
    if (at == g.disc[0].page_of.end()) return false;
    const DiscPage& dp = g.disc[0].pages.at(at->second);
    if (!dp.width || !dp.height || !dp.colours) return false;
    Picture disc;
    disc.width = dp.width;
    disc.height = dp.height;
    disc.rgba.resize(size_t(dp.width) * dp.height * 4);
    for (uint32_t i = 0; i < dp.width * dp.height; ++i) {
      const uint8_t* bgra = &dp.palette[4 * size_t(std::min<uint32_t>(dp.indices[i], dp.colours - 1))];
      disc.rgba[4 * size_t(i) + 0] = bgra[2];
      disc.rgba[4 * size_t(i) + 1] = bgra[1];
      disc.rgba[4 * size_t(i) + 2] = bgra[0];
      disc.rgba[4 * size_t(i) + 3] = bgra[3];
    }
    page = disc.width == gp->width && disc.height == gp->height ? std::move(disc)
                                                                : Resize(disc, gp->width, gp->height);
  } else {
    page = Draw(key, gp->width, gp->height, gp->ink);  // as the game's page gets it (Show)
  }
  if (page.empty()) return false;
  // Only the rows the glyph shows (a stick's page: the top 3/4).
  page.height = std::min(page.height, gp->used_height);
  page.rgba.resize(size_t(page.width) * page.height * 4);
  out->key = key;
  out->width = page.width;
  out->height = page.height;
  out->rgba = std::move(page.rgba);
  out->draw_height = float(out->height);
  // The rotate arrow on keys: drawn stretched to 2:1 for the game's font,
  // which then draws the page SQUARE (NarrowRotate): the same here.
  const bool narrowed = prompt->kind == Kind::kSpin && (key[0] == 'L' || key[0] == 'D');
  out->draw_width = narrowed ? float(out->width) / 2 : float(out->width);
  return true;
}

char16_t ButtonGlyph(std::string_view pad, SlotSize size) {
  if (!g_menu_glyphs.load()) return 0;
  // The 360 control names of input/bindings.h (ActionInfo::pad).
  static const std::map<std::string_view, int> kNames = {
      {"A", kPadA},       {"B", kPadB},         {"X", kPadX},          {"Y", kPadY},
      {"Back", kPadBack}, {"Start", kPadStart}, {"RT", kPadRT},        {"RB", kPadRB},
      {"LT", kPadLT},     {"LB", kPadLB},       {"Left stick", kPadLeftStick},
      {"Left stick circles", kPadLeftStick},    {"Right stick", kPadRightStick},
  };
  const auto it = kNames.find(pad);
  return it == kNames.end() ? 0 : LendSlot("B " + std::to_string(ShownButton(it->second)), size);
}

char16_t ButtonGlyphInStyle(char16_t face, int style, SlotSize size) {
  if (!g_menu_glyphs.load()) return 0;
  int button = -1;
  switch (face) {
    case u'A': button = kPadA; break;
    case u'B': button = kPadB; break;
    case u'X': button = kPadX; break;
    case u'Y': button = kPadY; break;
    default: return 0;
  }
  return LendSlot("S " + std::to_string(style) + " " + std::to_string(button), size);
}

char16_t MenuGlyph(char16_t c) {
  if (!g_menu_glyphs.load(std::memory_order_relaxed)) return c;
  for (size_t k = kDiscPrompts; k < kDiscPrompts + 6; ++k) {  // the six menu glyphs
    if (kBasePrompts[k].source == c) return kBasePrompts[k].character;
  }
  return c;
}

// -----------------------------------------------------------------------------
// SPIN ROWS (2026-10-15). The game writes spins as "¹¼" (left stick + rotate
// arrow: circle the stick), in the Tutorials pages (InGame_Tutorial.pag, rows
// Text0-Text3), the hints in play (InGame.pag HintMessage) and the prompt
// beside the HUD (InGame_Announcement.pag AnnouncementText: dig spots). Their strings
// come straight from the text bank (they don't pass through SetString), so
// they're looked at every front-end frame. With Simple Spinning on, such a
// text gets a SECOND LINE that spins with the button: "¹¼" there becomes
// the Spin key (keyboard) or LB (controller), whichever the prompts show;
// the line starts with "OR" and the button is drawn as big as the stick (a
// big key slot); with Keep Spinning on, the Old Skool row (spin, then Light
// attack again and again: "¹¼,³,³,³ . . .") becomes "OR Hold <button>". A
// text with words gets "Or press <button>" (text-sized) instead. Simple Spinning off = the game's text, back as
// it was.
// -----------------------------------------------------------------------------
namespace {

struct SpunText {
  std::u16string original;  // the game's text
  std::u16string shown;     // what we set (original + our line)
};
std::map<uint32_t, SpunText> g_spun;  // by text element; game main thread

std::u16string ReadText(uint8_t* base, uint32_t text) {
  std::u16string value;
  const uint32_t string = text ? Load32(base, text + kTextString) : 0;
  for (uint32_t i = 0; string && i < 256; ++i) {
    const uint8_t* c = GuestPtr(base, string + 2 * i);
    const char16_t ch = char16_t(c[0] << 8 | c[1]);
    if (!ch) break;
    value.push_back(ch);
  }
  return value;
}

// The second line for a text with "¹¼" in it, or "" for none; in player
// `p`'s keys / button (the side prompt's per-player lines; -1 = the shared
// look, SharedPlayer).
std::u16string SpinLine(const std::u16string& text, int p = -1) {
  if (!REXCVAR_GET(simple_spinning)) return {};
  // The button as big as the stick picture it stands for (a big slot) for
  // the picture rows; text-sized in a sentence.
  // (Letters of any alphabet: U+00A5-00BE are the button pictures. Until
  // 2026-12-25 only a-z counted: a Russian or Arabic sentence was taken for a row
  // of pictures and got "OR" + the whole sentence again.)
  const bool words = std::any_of(text.begin(), text.end(), [](char16_t c) {
    return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || (c >= 0x00C0 && c <= 0x06FF) ||
           (c >= 0xFB50 && c <= 0xFEFF) || arabic::IsMarkedLetter(c);
  });
  char16_t button = 0;
  if (p < 0 ? KeysShown() : LookOf(uint32_t(p)).keys) {
    if (const kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get()) {
      const Input key = FirstKey(driver->bindings(), kbm::kSpin);
      if (key != kbm::kNoInput) button = KeyGlyph(key, words ? SlotSize::kText : SlotSize::kBig);
    }
  } else if (p < 0) {
    button = ButtonGlyph("LB", words ? SlotSize::kText : SlotSize::kBig);
  } else {
    button = u'\u00BE';  // the game's own LB: ForPlayer turns it into p's picture
  }
  if (!button) return {};
  // TR: a tutorial's extra line: {0} = the Spin key / LB button's picture.
  if (words) return trf(tr(u"Or press {0}"), {std::u16string(1, button)});
  // "OR" first: the two lines are two ways to do the same move (playtest).
  const std::u16string spin = u"\u00B9\u00BC";
  const bool old_skool = text.find(u"\u00B3,\u00B3,\u00B3") != std::u16string::npos;
  // TR: a tutorial's 2nd line (capitals like the game's tutorials): {0} = the Spin key / LB button's picture.
  if (old_skool && REXCVAR_GET(keep_spinning)) return trf(tr(u"OR Hold {0}"), {std::u16string(1, button)});
  std::u16string line = text;
  for (size_t at = line.find(spin); at != std::u16string::npos; at = line.find(spin, at + 1)) {
    line.replace(at, spin.size(), 1, button);
  }
  // TR: a tutorial's 2nd line (capitals like the game's tutorials): {0} = the game's own line with the Spin key's picture.
  return trf(tr(u"OR {0}"), {line});
}

// One text: its spin line (above) and its prompt characters as player
// `player`'s (0-3; ForPlayer: the texts that belong to one player; -1 = a
// shared text).
void SpinRow(PPCContext& ctx, uint8_t* base, uint32_t text, int player = -1) {
  if (!text) return;
  const std::u16string now = ReadText(base, text);
  auto it = g_spun.find(text);
  // Our own text from last time = its original is still the game's; anything
  // else = the game wrote a new one (in the game's characters; InGlyphs
  // only matters for a text of ours another player's copy wrote).
  const std::u16string original =
      it != g_spun.end() && now == it->second.shown ? it->second.original : InGlyphs(now);
  const bool spin = original.find(u"\u00B9\u00BC") != std::u16string::npos;
  // (A player who looks like the shared texts gets their bigger button.)
  const bool own = player >= 0 && LookOf(uint32_t(player)).Name() != LookOf(SharedPlayer()).Name();
  const std::u16string line = spin ? SpinLine(original, own ? player : -1) : std::u16string();
  const std::u16string wanted = ForPlayer(line.empty() ? original : original + u"\n" + line, player);
  if (wanted != now) scrooby::SetText(ctx, base, text, wanted);
  if (wanted == original) {
    if (it != g_spun.end()) g_spun.erase(it);
  } else {
    g_spun[text] = {original, wanted};
  }
}

// -----------------------------------------------------------------------------
// EACH PLAYER'S BUTTON IN THE SIDE PROMPT (2026-12-15, a player's idea for
// local co-op). The prompt beside the HUD (InGame_Announcement.pag
// AnnouncementText: "press <button>" when a player walks into a spot) is ONE
// text, drawn in player 1's button pictures. With two or more players it now
// gets one line per player standing in the spot, each with that player's
// number and their own pictures:
//     P1: Press (A)        <- player 1's look (keyboard, Xbox...)
//     P2: Press (Cross)    <- player 2's look (PlayStation...)
// WHO "STEPPED IN": these prompts come from the level scripts' objectives,
// whose "player in this trigger volume" check is CRequirementTriggerVolume
// sub_822A6188 (+8 the volume; the volume's own list of actors inside at
// +32..*(+48), read by sub_82175708; players and their titans are listed
// there). That check is wrapped below: the volume of the latest check that
// TURNED true (it was false the call before) is remembered with its time; a
// new prompt text within kTriggerWindowMs of it belongs to that volume, and
// every frame the lines are the players inside it now (someone walking in
// later gets a line too; nobody inside any more = the last lines stay until
// the game takes the text away). A prompt without such a volume (shown by
// something else) gets a line for every player in the game.
// One player in the game, or a text with no button in it = the game's text,
// as before. The big centred hint (InGame.pag HintMessage) stays one text:
// its font (Titans_Large) has no room for per-player pictures (64 pages).
// -----------------------------------------------------------------------------
constexpr uint32_t kTriggerVolumeOfRequirement = 8;
constexpr uint32_t kVolumeInsideBegin = 32, kVolumeInsideEnd = 48;
constexpr int64_t kTriggerWindowMs = 1500;
struct TriggerSeen {
  uint32_t volume = 0;
  int64_t ms = 0;
};
TriggerSeen g_last_trigger;                       // game main thread
// THE SPOT OF A SHOWN PROMPT (2026-12-18): the latest volume that turned
// true when an announcement event SHOWS (sub_82294810), i.e. the one its
// objective just saw a player in. The latest of the frame isn't it: at the
// Wumpa dig spot the prompt's own volume (player 1's / player 2's checks)
// turns true and, later in the same frame, a big "any player" volume around
// it; taking that one made the prompt look busy / empty at the wrong times.
TriggerSeen g_shown_trigger;
TriggerSeen g_last_player_trigger;  // the latest of a player's own check (who +20 = 0..3)
std::unordered_map<uint32_t, bool> g_requirement_was;  // requirement -> its last answer
struct SidePrompt {
  uint32_t volume = 0;   // the spot it belongs to (0 = none known)
  std::u16string text;   // the game's text it was decided for
  unsigned last_mask = 0;
  bool told = false;     // logged once per text
  uint32_t colour = 0;   // the text's own colour (element +80, 0xAARRGGBB) while drawn white
  bool whitened = false;
  // SPLIT SCREEN, each view's own slide (see "EACH VIEW SLIDES IN" below):
  bool view_in[4] = {};        // the player was in the spot last frame
  float view_prog[4] = {};     // 0 = out of their view .. 1 = fully in
  std::u16string view_line[4]; // their line (kept while it slides out)
  int64_t view_ms = 0;         // when the slides last moved
};
constexpr uint32_t kTextColour = 80;  // Scrooby element: its colour (scrooby.h, sub_82370840)
SideViews g_side_views;  // split screen: this frame's per-view prompt (SidePromptViews)
std::map<uint32_t, SidePrompt> g_side_prompts;  // by text element

int64_t SteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

// -----------------------------------------------------------------------------
// THE PROMPT HAS ONE OWNER (2026-12-17, a playtest of the side prompt above).
// The game shows the prompt beside the HUD through CActionDisplayAnnouncement
// objective events (vtable 0x8203F614) and ONE display, CAnnouncementDisplay
// at front end +0x48 (vtable 0x82039D44):
//   slot 1 sub_822947D0  "may I show?" = only while the display shows nothing
//                        (its time +0x10 <= 0, sub_8226A630)
//   slot 2 sub_82294810  show: sub_8225B8B0 sets time (+0x10), text key
//                        (+0x14) and the OWNER (+0x18 = this event), then the
//                        front end plays FE_SFX "back" (the enter sound)
//   slot 8 sub_82294888  stop: sub_8225B928 clears the display only if this
//                        event is its owner
// Every player standing in a spot has an event of their own. The second
// player's event is refused while the first one's shows and asks again every
// frame; when the FIRST player walks away, theirs stops, the display empties,
// and the waiting one shows a frame later: the slide and the enter sound
// again although the prompt never really went away (and the sound "belonged"
// to the second player all along).
// (The leaving player's objective ends with a CActionDisplayAnnouncementKill,
// sub_82294930, which clears the display whoever shows it, and its show
// event is destroyed; found by tracing the three calls.)
// So while someone is still in the prompt's spot (the per-player lines'
// spot, below), the display isn't cleared: a kill is skipped, and an owner
// that stops or is destroyed lets go of it first (owner 0: its own clear then
// finds it isn't the owner). The waiting events go on being refused (the
// display isn't empty): no second slide, no second sound; the leaving
// player's line goes (per-player lines). Once the spot is empty the game's
// next kill / end clears it as before; a display we left without an owner is
// cleared by us when its spot empties (KeepSidePromptTick), in case no kill
// comes. Only with 2+ players and a known spot.
// A waiting event never gives up: its objective sits in the show step until
// the display is free, and only after showing does it look at the volume
// again (and kill the prompt at once if its player left). So after the clear
// the last player's event showed it (with the enter sound) and killed it in
// the same frame (traced: clear, ask -> 1, show, kill); refusing it longer
// only moved the sound later. (The original does it too: player 2 in, out
// first, then player 1 out = the sound once more.) So an event that waited
// for the display and shows the same text into its EMPTY spot shows quietly
// (show + kill in one frame: nothing drawn, no sound); someone standing in
// the spot again = a real show.
// Game main thread.
// -----------------------------------------------------------------------------
constexpr uint32_t kGameGlobal = 0x8259B190;       // *(it) +0x34 = the front end
constexpr uint32_t kFrontEndDisplay = 0x48;        // front end: CAnnouncementDisplay
constexpr uint32_t kDisplayPage = 0x08;            // display: its page (InGame_Announcement)
constexpr uint32_t kDisplayTime = 0x10;            // display: seconds left (f32, > 0 = showing)
constexpr uint32_t kDisplayOwner = 0x18;           // display: the event that showed it
constexpr uint32_t kDisplayFader = 0x1C;           // display: its slide (vtable slot 0 = x offset)
constexpr uint32_t kFaderProgress = 0x10;          // fader: 0 out .. 1 in (f32)
constexpr uint32_t kFaderSpeed = 0x14;             // fader: progress per second (f32)
uint32_t g_side_spot = 0;       // the shown side prompt's spot (trigger volume), 0 = unknown
bool g_side_orphaned = false;   // we took the display's owner away (KeepSidePrompt)
// Show events the game refused (event -> when last refused) and the text the
// game last showed: a waiting event of that text that shows into an empty
// spot runs without its sound (QuietSidePromptShow).
std::unordered_map<uint32_t, int64_t> g_side_waiters;
uint32_t g_side_key = 0;
constexpr uint32_t kDisplayTextKey = 0x14;  // display: the text it shows (bank key)
constexpr uint32_t kEventTextKey = 0x08;    // CActionDisplayAnnouncement: its text

uint32_t AnnouncementDisplay(uint8_t* base) {
  const uint32_t game = Load32(base, kGameGlobal);
  const uint32_t front_end = game ? Load32(base, game + 0x34) : 0;
  return front_end ? front_end + kFrontEndDisplay : 0;
}

// Players (bit p) whose Crash or titan is in the volume's list of actors inside.
unsigned PlayersInVolume(uint8_t* base, uint32_t volume) {
  unsigned mask = 0;
  const uint32_t begin = volume + kVolumeInsideBegin, end = Load32(base, volume + kVolumeInsideEnd);
  if (end < begin || end - begin > 4 * 256) return 0;
  for (int p = 0; p < 4; ++p) {
    if (!menu_input::PlayerPlays(p)) continue;
    const uint32_t crash = more_players::CharacterOfPlayer(p), titan = more_players::TitanOfPlayer(p);
    for (uint32_t a = begin; a < end; a += 4) {
      const uint32_t actor = Load32(base, a);
      if (actor && (actor == crash || actor == titan)) mask |= 1u << p;
    }
  }
  return mask;
}

// ONLINE (2026-12-18 test at the Wumpa dig spot): each PC shows the side
// prompt for ITS OWN player only, the way it shows only its own player's
// floating buttons (IconsNear above). The game's display is started by
// trigger volumes that follow player 1 on BOTH PCs (the camera's focus), so
// before this the guest's screen showed "P1: ..." while its own player stood
// far away, and showed nothing when its own player stood in the spot alone.
// Here "the players in the spot" = this PC's player or nobody; the
// per-player "Pn:" lines stay off (one player per screen: the one-player
// text, in this PC's player's pictures); the display isn't drawn and its
// slide-in sound is muted while this PC's player isn't in its spot
// (SidePromptHiddenHere, OnlineMuteSideShow).
bool OnlineSide() { return net::Active() && net::LocalSlot() >= 0 && net::LocalSlot() < 4; }
unsigned SidePlayersInVolume(uint8_t* base, uint32_t volume) {
  const unsigned mask = PlayersInVolume(base, volume);
  return OnlineSide() ? mask & (1u << net::LocalSlot()) : mask;
}

bool HasButton(const std::u16string& text) {
  for (const char16_t c : text) {
    if (SlotGlyph(c) || (c >= 0x00A5 && c <= 0x00BE)) return true;
  }
  return false;
}

int PlayersPlaying() {
  int playing = 0;
  for (int p = 0; p < 4; ++p) playing += menu_input::PlayerPlays(p) ? 1 : 0;
  return playing;
}

// THE PROMPT HAS ONE OWNER (above): true = the display stays (someone is
// still in its spot). `event` = the owner letting go (0 = a kill).
bool KeepSidePrompt(uint8_t* base, uint32_t event, const char* what) {
  const uint32_t display = AnnouncementDisplay(base);
  if (!display || !g_side_spot || PlayersPlaying() < 2) return false;
  if (!(WordFloat(Load32(base, display + kDisplayTime)) > 0.0f)) return false;  // nothing shows
  if (event && Load32(base, display + kDisplayOwner) != event) return false;   // not the owner: no clear anyway
  const unsigned inside = SidePlayersInVolume(base, g_side_spot);
  if (!inside) return false;
  Store32(base, display + kDisplayOwner, 0);  // ours now (a kill too: its event may never end)
  if (!g_side_orphaned || std::strcmp(what, "kill") == 0) {
    REXLOG_INFO("Prompts: side prompt kept up ({} while players {:04b} are still in its spot)", what, inside);
  }
  g_side_orphaned = true;
  return true;
}

// Every front-end frame: a display we kept up without an owner is cleared
// once its spot is empty (the game's own kill may have come already), the
// way sub_8225B928 clears it (with no owner asked: r4 = 0).
void KeepSidePromptTick(PPCContext& ctx, uint8_t* base) {
  if (!g_side_orphaned) return;
  const uint32_t display = AnnouncementDisplay(base);
  if (!display || !(WordFloat(Load32(base, display + kDisplayTime)) > 0.0f)) {
    g_side_orphaned = false;  // gone: the game's again (a new show resets it too: NoteShownPrompt)
    return;
  }
  if (g_side_spot && SidePlayersInVolume(base, g_side_spot) && PlayersPlaying() >= 2) return;
  g_side_orphaned = false;
  REXLOG_INFO("Prompts: side prompt's spot is empty: cleared");
  scrooby::Call(__imp__sub_8225B928, ctx, base, display, 0);
}

void NoteShownPrompt() {
  g_side_orphaned = false;  // shown by an event: the game's again
  // A player's own check (who 0 / 1) that turned true in the same frame wins
  // over a bigger "any player" volume (see THE SPOT OF A SHOWN PROMPT).
  const bool own = g_last_player_trigger.volume && g_last_player_trigger.ms >= g_last_trigger.ms - 50;
  if (own) {
    g_shown_trigger = g_last_player_trigger;
  } else if (g_last_trigger.volume) {
    g_shown_trigger = g_last_trigger;
  }
  // (Each one slides in with the enter sound: with 2+ players, logged.)
  int playing = 0;
  for (int p = 0; p < 4; ++p) playing += menu_input::PlayerPlays(p) ? 1 : 0;
  if (playing >= 2) REXLOG_INFO("Prompts: the game shows the side prompt (spot {:08X})", g_shown_trigger.volume);
}

// "May I show?" for `event` (the game's answer `yes`): refusals remembered.
void NoteSidePromptAsk(uint32_t event, bool yes) {
  if (!yes) {
    g_side_waiters[event] = SteadyMs();
    if (g_side_waiters.size() > 256) g_side_waiters.clear();  // (levels come and go)
  }
}
// Show for `event`: true = without its sound (see above).
bool QuietSidePromptShow(uint8_t* base, uint32_t event) {
  const auto it = g_side_waiters.find(event);
  if (it == g_side_waiters.end()) return false;
  const bool waited = SteadyMs() - it->second <= 500;  // refused until a moment ago
  g_side_waiters.erase(it);
  if (!waited || PlayersPlaying() < 2 || !g_side_spot) return false;
  if (Load32(base, event + kEventTextKey) != g_side_key) return false;  // another prompt
  if (SidePlayersInVolume(base, g_side_spot)) return false;                  // someone's there: a real show
  REXLOG_INFO("Prompts: a leftover side prompt event shows without its sound (its spot is empty)");
  return true;
}
void NoteShownText(uint8_t* base) {
  if (const uint32_t display = AnnouncementDisplay(base)) g_side_key = Load32(base, display + kDisplayTextKey);
}

}  // namespace (the two below are public: prompt_icons.h)

// Online: the side prompt shows, its spot is known, and this PC's player
// isn't in it = not drawn on this screen (see OnlineSide).
bool SidePromptHiddenHere(uint8_t* base) {
  if (!OnlineSide() || !g_side_spot) return false;
  const uint32_t display = AnnouncementDisplay(base);
  if (!display || !(WordFloat(Load32(base, display + kDisplayTime)) > 0.0f)) return false;
  return SidePlayersInVolume(base, g_side_spot) == 0;
}

// Online, an announcement event about to SHOW: true = its spot (decided as
// NoteShownPrompt does) doesn't hold this PC's player, so the slide-in sound
// is for another PC's player: shown muted (and not drawn here).
bool OnlineMuteSideShow(uint8_t* base) {
  if (!OnlineSide()) return false;
  const int64_t now_ms = SteadyMs();
  const bool own = g_last_player_trigger.volume && g_last_player_trigger.ms >= g_last_trigger.ms - 50;
  const TriggerSeen& seen = own ? g_last_player_trigger : g_last_trigger;
  if (!seen.volume || now_ms - seen.ms > kTriggerWindowMs) return false;  // no spot known: as the game does
  return SidePlayersInVolume(base, seen.volume) == 0;
}

namespace {

// The side prompt with a line per player (see above); false = not the time
// for it (the caller keeps the one-text way).
bool SidePromptPerPlayer(PPCContext& ctx, uint8_t* base, uint32_t text) {
  if (!text) return false;
  const std::u16string now = ReadText(base, text);
  auto it = g_spun.find(text);
  const bool ours = it != g_spun.end() && now == it->second.shown;
  const std::u16string original = ours ? it->second.original : InGlyphs(now);
  // A new text from the game: whose spot? Decided here whatever the player
  // count (a partner joining while it shows must find the spot too).
  SidePrompt& side = g_side_prompts[text];
  // The same text set again while someone is still in its spot (another
  // player's event re-setting it: THE PROMPT HAS ONE OWNER above) = the same
  // prompt: keep its spot, lines and slides.
  const bool same_spot = !ours && side.text == original && side.volume && SidePlayersInVolume(base, side.volume);
  if ((!ours || side.text != original) && !same_spot) {
    const int64_t now_ms = SteadyMs();
    const TriggerSeen& seen = now_ms - g_shown_trigger.ms <= kTriggerWindowMs ? g_shown_trigger : g_last_trigger;
    const int64_t age = now_ms - seen.ms;
    side.volume = seen.volume && age >= 0 && age <= kTriggerWindowMs ? seen.volume : 0;
    side.text = original;
    side.last_mask = 0;
    side.told = false;
    for (int p = 0; p < 4; ++p) {  // a new prompt: the game's own slide brings it in
      side.view_in[p] = false;
      side.view_prog[p] = 0.0f;
      side.view_line[p].clear();
    }
  }
  g_side_spot = side.volume;
  KeepSidePromptTick(ctx, base);
  const int playing = PlayersPlaying();
  if (playing < 2 || OnlineSide() || !g_player_slots.load(std::memory_order_relaxed) || !HasButton(original)) {
    g_side_views = {};
    marquee::TintLabels(text, {});
    marquee::TintLetters(text, 0);
    if (side.whitened) {  // its own colour back (alpha as it is now)
      side.whitened = false;
      const uint32_t now_colour = Load32(base, text + kTextColour);
      scrooby::SetColour(ctx, base, text, (now_colour & 0xFF000000u) | (side.colour & 0x00FFFFFFu));
    }
    return false;
  }
  if (!side.told) {
    side.told = true;
    REXLOG_INFO("Prompts: side prompt per player ({})",
                side.volume ? fmt::format("spot {:08X}", side.volume) : std::string("no spot known: every player"));
  }
  const bool split = split_screen::Active() && split_screen::ViewCount() >= 2;
  unsigned mask = 0;
  if (side.volume) {
    mask = SidePlayersInVolume(base, side.volume);
    if (!mask) mask = side.last_mask;  // (they stepped out: the lines stay while the game shows it)
  }
  if (!mask) {
    for (int p = 0; p < 4; ++p) mask |= menu_input::PlayerPlays(p) ? 1u << p : 0u;
  }
  side.last_mask = mask;
  // Player p's text: the game's, plus its spin row (SPIN ROWS above) in p's
  // own key / button: on a second line (a view of its own) or after it
  // (the joined "P<n>:" lines).
  const bool spin = original.find(u"\u00B9\u00BC") != std::u16string::npos;
  auto line_of = [&](int p, bool joined) {
    std::u16string t = original;
    const std::u16string extra = spin ? SpinLine(original, p) : std::u16string();
    if (!extra.empty()) t += (joined ? u"  " : u"\n") + extra;
    return ForPlayer(t, p);
  };
  // SPLIT SCREEN: each player in the spot sees it in their own view, in their
  // own pictures, no label (SidePromptViews; drawn per view by hud_hide.cpp).
  // The element holds the first one's line between draws.
  // EACH VIEW SLIDES IN (2026-12-17): a player stepping into a spot whose
  // prompt already shows (in a partner's view) gets the game's slide and its
  // enter sound in THEIR view; a player stepping out slides out of theirs.
  // The slide = the display's own fader (its speed, its x offset curve, alpha
  // = progress), run once per view at that view's progress (SideViewLook).
  // A player who's there when the prompt itself appears follows the game's
  // slide (progress 1, the game's fader below it).
  if (split) {
    const uint32_t display = AnnouncementDisplay(base);
    const float game_prog =
        display ? WordFloat(Load32(base, display + kDisplayFader + kFaderProgress)) : 1.0f;
    float speed = display ? WordFloat(Load32(base, display + kDisplayFader + kFaderSpeed)) : 0.0f;
    if (!(speed > 0.1f && speed < 100.0f)) speed = 4.0f;
    const int64_t now_ms = SteadyMs();
    const float dt = side.view_ms ? std::clamp(float(now_ms - side.view_ms) / 1000.0f, 0.0f, 0.1f) : 0.0f;
    side.view_ms = now_ms;
    bool shown_to_someone = false;
    for (int p = 0; p < 4; ++p) shown_to_someone |= side.view_in[p] && side.view_prog[p] > 0.0f;
    g_side_views = {};
    g_side_views.text = text;
    for (int p = 0; p < 4; ++p) {
      const bool in = (mask & (1u << p)) != 0;
      if (in && !side.view_in[p]) {
        if (shown_to_someone && game_prog >= 0.999f) {
          side.view_prog[p] = 0.0f;  // slides in from here, with the enter sound
          scrooby::PlayCue(ctx, base, "back");
          REXLOG_INFO("Prompts: side prompt slides into player {}'s view", p + 1);
        } else {
          side.view_prog[p] = 1.0f;  // arrives with the prompt itself: the game's slide
        }
      }
      side.view_in[p] = in;
      if (in) {
        side.view_line[p] = line_of(p, false);
        side.view_prog[p] = std::min(1.0f, side.view_prog[p] + speed * dt);
      } else {
        side.view_prog[p] = std::max(0.0f, side.view_prog[p] - speed * dt);
      }
      if (side.view_prog[p] <= 0.0f || side.view_line[p].empty()) continue;
      g_side_views.mask |= 1u << p;
      g_side_views.line[p] = side.view_line[p];
      g_side_views.progress[p] = side.view_prog[p];
      if (g_side_views.shown.empty()) g_side_views.shown = g_side_views.line[p];
    }
    if (g_side_views.shown.empty()) g_side_views.shown = line_of(0, false);
    // Drawn WHITE with its letters tinted the text's own colour (vertex
    // colours, like the "P<n>:" lines below): drawn once per view, the
    // game's own colouring (the font page's palette recoloured per text)
    // came out washed out, its black outline grey / dark blue (2026-12-18).
    const uint32_t colour = Load32(base, text + kTextColour);
    if ((colour & 0x00FFFFFF) != 0x00FFFFFF) {
      side.colour = colour;
      side.whitened = true;
      scrooby::SetColour(ctx, base, text, (colour & 0xFF000000u) | 0x00FFFFFFu);
    }
    marquee::TintLabels(text, {});
    marquee::TintLetters(text, side.whitened ? (side.colour | 0xFF000000u) : 0u);
    if (g_side_views.shown != now) scrooby::SetText(ctx, base, text, g_side_views.shown);
    g_spun[text] = {original, g_side_views.shown};
    return true;
  }
  g_side_views = {};
  marquee::TintLetters(text, 0);
  std::u16string wanted;
  // TR: the side prompt in co-op, one line per player: {0} = the player's number, {1} = the game's prompt in their buttons.
  const std::u16string form = tr(u"P{0}: {1}");
  for (int p = 0; p < 4; ++p) {
    if (!(mask & (1u << p))) continue;
    if (!wanted.empty()) wanted += u"\n";
    wanted += trf(form, {std::u16string(1, char16_t(u'1' + p)), line_of(p, true)});
  }
  // The label is what stands before the prompt, whatever its length in this
  // language ("P1:", Arabic "اللاعب 1:").
  std::u16string label = trf(form.substr(0, form.find(u"{1}")), {u"1"});
  while (!label.empty() && label.back() == u' ') label.pop_back();
  if (wanted != now) scrooby::SetText(ctx, base, text, wanted);
  g_spun[text] = {original, wanted};
  // Each "P<n>:" in its player's colour (the Players screen's: red, blue,
  // green, purple), drawn by the game (ui/marquee.h TintLabels).
  // The text is drawn WHITE meanwhile (its letters' colour = the font page's
  // palette, recoloured by the game to the text's colour, times the vertex
  // colour; red on a green palette came out nearly black): the labels get
  // the players' colours and the other letters the text's own colour back,
  // both as vertex colours. Its own colour is put back when this ends.
  const uint32_t colour = Load32(base, text + kTextColour);
  if ((colour & 0x00FFFFFF) != 0x00FFFFFF) {
    side.colour = colour;
    side.whitened = true;
    scrooby::SetColour(ctx, base, text, (colour & 0xFF000000u) | 0x00FFFFFFu);
  }
  std::vector<uint32_t> colours;
  for (int p = 0; p < 4; ++p) {
    if (mask & (1u << p)) colours.push_back(players_setup::kPlayerColour[p]);
  }
  marquee::TintLabels(text, colours, side.whitened ? (side.colour | 0xFF000000u) : 0u, int(label.size()),
                      arabic::Running());
  return true;
}

void SpinRows(PPCContext& ctx, uint8_t* base, int owner) {
  // The Tutorials pages: opened from a pause menu, they belong to its owner.
  if (const uint32_t page = scrooby::FindPage(ctx, base, "InGame_Tutorial")) {
    for (const char* name : {"Text0", "Text1", "Text2", "Text3"}) {
      SpinRow(ctx, base, scrooby::FindTextElement(ctx, base, page, name), owner);
    }
  }
  if (const uint32_t page = scrooby::FindPage(ctx, base, "InGame")) {
    SpinRow(ctx, base, scrooby::FindTextElement(ctx, base, page, "HintMessage"));
  }
  // The prompt beside the HUD (dig spots and the like: "¹¼" under the mojo
  // count) = the announcement page's one text, placed at run time (found at a
  // dig spot: "¹¼", shown; the co-op pages' Button text never held a spin).
  if (const uint32_t page = scrooby::FindPage(ctx, base, "InGame_Announcement")) {
    const uint32_t text = scrooby::FindTextElement(ctx, base, page, "AnnouncementText");
    if (!SidePromptPerPlayer(ctx, base, text)) SpinRow(ctx, base, text, -1);
  }
}

// EACH PLAYER'S TEXTS (2026-10-17): the texts that belong to one player get
// that player's prompt characters (ForPlayer): the co-op corner (pages
// InGame_CoOp_Player1-4, texts Message and Button: "Join Game" and its
// button, the countdown...) and the counter prompt beside each HUD
// (InGame.pag CounterButtonPlayer1-4; players 3-4's pages / texts are
// players/more_players_hud.cpp's copies). Looked at every front-end frame
// AND after every HUD update (HudFrame): while the corners show "Join Game"
// (the first ~10 s of a level), the HUD (sub_8226A998 -> sub_82269480) sets
// their button from the text bank EVERY frame, after the front end's update
// (found with the console's `who` on the text's string word +156).
void PlayerTexts(PPCContext& ctx, uint8_t* base) {
  const uint32_t ingame = scrooby::FindPage(ctx, base, "InGame");
  float widest = 0;
  for (int p = 0; p < 4; ++p) {
    const std::string digit = std::to_string(p + 1);
    const uint32_t page = scrooby::FindPage(ctx, base, ("InGame_CoOp_Player" + digit).c_str());
    if (page) {
      for (const char* name : {"Message", "Button"}) SpinRow(ctx, base, scrooby::FindTextElement(ctx, base, page, name), p);
    }
    if (p >= 2) {  // (players 3-4's "Join Game" reaches the message card in some languages)
      const uint32_t text = page ? scrooby::FindTextElement(ctx, base, page, "Message") : 0;
      if (text && scrooby::Visible(base, page) && scrooby::Visible(base, text)) {
        widest = std::max(widest, scrooby::TextWidth(ReadText(base, text), 1.0f));
      }
    }
    if (ingame) SpinRow(ctx, base, scrooby::FindTextElement(ctx, base, ingame, ("CounterButtonPlayer" + digit).c_str()), p);
  }
  hud_scale::NoteBottomCornerText(widest);
}

// THE COUNTDOWN UNDER OUR PICTURE (2026-10-23). A dead player's corner
// read "Please Wait" + a button picture instead of "Please Wait 5 .. 1". The
// corner (sub_82269480, once per display per frame) shows the countdown by
// formatting the seconds into the display's own buffer (+8) and pointing the
// Button text at it, but ONLY when the text points at nothing yet
// (sub_823721D8 = its +152; 0x822696B0). Otherwise ("Join Game") it points
// the text back to 0 and sets the button from the text bank. PlayerTexts
// above gives the Button text a COPY of its player's picture after every HUD
// update, so when a countdown began the text still held our copy: the game
// skipped its number and our picture stayed. Found with the console's `who`
// on the text's +152 (writes: the corner's reset at 0x822696F4, our copy via
// sub_82373360). Now the corner gets the game's own state back first: our
// copy is dropped (pointed to 0, freed: scrooby.cpp TEXT OWNERSHIP FIX), the
// corner decides as on the 360, then PlayerTexts converts what it chose
// (a number has no prompt characters: left alone).
void GiveBackToGame(PPCContext& ctx, uint8_t* base, uint32_t text) {
  if (!text) return;
  const auto it = g_spun.find(text);
  if (it == g_spun.end()) return;
  // Only our own copy (owned, +179 bit 0x20, still what we set): never the
  // game's number buffer or a string it pointed at since.
  if ((*GuestPtr(base, text + 179) & 0x20) && ReadText(base, text) == it->second.shown) {
    scrooby::Call(sub_823731D0, ctx, base, text, 0);
  }
  g_spun.erase(it);
}

}  // namespace

// NO MASK NOW (the .h). In the co-op corner (sub_82269480, r3 = the display:
// +20 its Button text, +24 the game's crossed-out picture, +144 its player),
// right after the game's own look at it, which hides both every frame. Also
// when the game itself shows its picture (sub-state 2: a mask that can't get
// out here): in the player's own look.
REXCVAR_DEFINE_INT32(debug_show_no_mask, 0, "CrashMoM", "Test: 1-4 = that player's crossed-out mask button, all the time")
    .range(0, 4);
namespace {
std::array<std::chrono::steady_clock::time_point, 4> g_no_mask_until{};
constexpr int32_t kNoMaskLift = 44;  // canvas units
std::array<uint32_t, 4> g_lifted{};
void NoMaskCorner(PPCContext& ctx, uint8_t* base, uint32_t display) {
  const uint32_t p = display ? Load32(base, display + 144) : 4;
  if (p < 4 && g_lifted[p]) {
    // (the text back at its own size and place for the game's "Join Game" and countdown)
    if (g_lifted[p] == Load32(base, display + 20)) scrooby::SetScale(ctx, base, g_lifted[p], 1.0f);
    g_lifted[p] = 0;
  }
  if (p >= 4 || !g_player_slots.load(std::memory_order_relaxed)) return;
  const uint32_t button = Load32(base, display + 20), picture = Load32(base, display + 24);
  if (!button || !picture) return;
  const bool games = (*GuestPtr(base, picture + 110) & 0x80) != 0;
  if (!games && std::chrono::steady_clock::now() > g_no_mask_until[p] && REXCVAR_GET(debug_show_no_mask) != int(p) + 1) return;
  const uint32_t text = scrooby::GuestUtf16(std::u16string(1, PlayerGlyph(LookOf(p), u'\u00B2', true)));
  if (!text) return;
  scrooby::SetVisible(base, picture, false);
  uint8_t* drawn = GuestPtr(base, button + 156);  // the drawn string, borrowed (marker_names.cpp AfterCorner)
  drawn[0] = uint8_t(text >> 24), drawn[1] = uint8_t(text >> 16), drawn[2] = uint8_t(text >> 8), drawn[3] = uint8_t(text);
  scrooby::SetVisible(base, button, true);
  scrooby::SetAlpha(ctx, base, button, 255);
  // The game's own picture is 64 units wide, this text's character about 27.
  scrooby::SetScale(ctx, base, button, 1.5f);
  // Players 3-4's corner is at the bottom, where this text's line is their
  // health bar's: lifted above it for this draw (put back the next frame).
  if (p >= 2) scrooby::Call(sub_82370EE8, ctx, base, button, 0, uint32_t(kNoMaskLift));
  g_lifted[p] = button;
}
}  // namespace
void ShowNoMask(PPCContext& ctx, uint8_t* base, int p) {
  if (p < 0 || p > 3) return;
  const auto now = std::chrono::steady_clock::now();
  if (now > g_no_mask_until[p]) {  // (one sound per showing)
    scrooby::PlayCue(ctx, base, "backpackNONONO");
    REXLOG_INFO("Prompt pictures: player {} can't turn into a mask here (a fight's walls)", p + 1);
  }
  g_no_mask_until[p] = now + std::chrono::milliseconds(1500);
}

// While the HUD is up it comes last in the frame and sets the texts again, so
// the look after its update is the one that counts: the front end's own look
// (FrontEndFrame) is only for frames without a HUD. (Both, every frame, were
// 2 % of the main thread, most of it finding ~30 texts by name.)
bool g_hud_looked = false;

void HudFrame(PPCContext& ctx, uint8_t* base) {
  if (!g_menu_glyphs.load(std::memory_order_relaxed)) return;
  PlayerTexts(ctx, base);
  g_hud_looked = true;
}

void FrontEndFrame(PPCContext& ctx, uint8_t* base) {
  DecideSharedPlayer();
  // Whose menu is up (who paused...; menu_input.cpp): its prompts are theirs.
  const int owner =
      g_menu_glyphs.load(std::memory_order_relaxed) && menu_input::MenuOnScreen()
          ? menu_input::CurrentMenuOwner(ctx, base)  // (-1 = anyone's: the shared look)
          : -1;
  SpinRows(ctx, base, owner);
  if (!g_menu_glyphs.load(std::memory_order_relaxed)) return;
  if (!std::exchange(g_hud_looked, false)) PlayerTexts(ctx, base);
  // The menus' prompt bar: page FE_Buttons (always loaded, in the front end
  // and in game), whose BUTTON texts hold just the glyph ("±"), apart from
  // their labels ("Select"): their play glyphs become the menu ones, in the
  // menu OWNER's pictures (player slots: player 2 paused = player 2's). Found
  // every frame (four lookups by name): pages come and go with the packages.
  const uint32_t page = scrooby::FindPage(ctx, base, "FE_Buttons");
  if (!page) return;
  static constexpr const char* kButtons[] = {"LowerLeftButton", "LowerRightButton",
                                             "UpperLeftButton", "UpperRightButton"};
  for (const char* name : kButtons) {
    const uint32_t text = scrooby::FindTextElement(ctx, base, page, name);
    const uint32_t string = text ? Load32(base, text + kTextString) : 0;
    if (!string) continue;
    std::u16string now, value;
    for (uint32_t i = 0; i < 64; ++i) {
      const uint8_t* c = GuestPtr(base, string + 2 * i);
      const char16_t ch = char16_t(c[0] << 8 | c[1]);
      if (!ch) break;
      now.push_back(ch);
      value.push_back(MenuGlyph(BaseGlyph(ch)));
    }
    // The menu owner's pictures (player 2-4 paused: their buttons).
    value = ForPlayer(value, owner);
    if (value != now) scrooby::SetText(ctx, base, text, value);
  }
}

void SeePad(uint32_t user, const uint8_t* gamepad, uint16_t ours) {
  // Guest X_INPUT_GAMEPAD: u16 buttons, u8 LT, u8 RT, s16 LX, LY, RX, RY (big-endian).
  const uint16_t buttons = uint16_t(gamepad[0] << 8 | gamepad[1]);
  auto stick = [&](int i) { return int16_t(uint16_t(gamepad[4 + 2 * i] << 8 | gamepad[5 + 2 * i])); };
  // Take away what the keyboard pressed (it's merged into its player's
  // state): what's left came from a controller. Sticks count only while the
  // keyboard leaves them alone, well past XInput's dead zone (7,849), so a
  // drifting stick doesn't count.
  // Our own filters' buttons (the START a key press becomes on the title or
  // for a movie's Skip prompt) aren't a controller either.
  uint16_t kb_buttons = ours;
  bool kb_sticks = false, kb_triggers = false;
  if (kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get()) {
    const rex::input::X_INPUT_GAMEPAD kb = driver->last_pad();
    kb_buttons |= kb.buttons;
    kb_sticks = kb.thumb_lx != 0 || kb.thumb_ly != 0 || kb.thumb_rx != 0 || kb.thumb_ry != 0;
    kb_triggers = kb.left_trigger != 0 || kb.right_trigger != 0;
  }
  bool pad = (buttons & ~kb_buttons) != 0;
  if (!kb_triggers && (gamepad[2] > 64 || gamepad[3] > 64)) pad = true;
  if (!kb_sticks) {
    for (int i = 0; i < 4; ++i) pad = pad || std::abs(int(stick(i))) > 12000;
  }
  if (pad) {
    if (user < g_pad_activity.size()) g_pad_activity[user] = Clock::now().time_since_epoch().count();
  }
}

}  // namespace prompt_icons

// TextureLoader::LoadObject (vtable 0x8200D710 slot 5): every texture as
// it's built, through r4 like the font loader below; the frame end looks for
// the world's B among them (prompt_icons State::textures_loaded).
extern "C" REX_FUNC(__imp__sub_823AFB00);
namespace prompt_icons {
// A floating button's coin is being set up (outfits.cpp HairSetupDraw: r3 =
// its xnSimpleShader, `xn_context` = the mesh draw's context). Which texture
// does it get, and how many coins are there?
//
// The game's one B texture is shared by every icon, but the draw's world
// matrix (VS c12-c15, already set when the material's set-up runs) is exactly
// the icon's own matrix (icon +32, translation at +80), so the nearest SHOWN
// icon is the one being drawn. Its coins: every player who may use it (the
// game's own list, WHO MAY USE IT below; plus the owner), one coin per DIFFERENT
// look: a keyboard player and a controller player at the same totem get a
// key and a B side by side; players sharing a look share one coin. Each
// coin's texture is its look's player's copy of the B (PatchWorldButton).
// The shader gets the first coin's now (set-up reads it; the native renderer
// reads +92 at the draw, so it stays until the frame ends, WorldButtonRestore);
// the native renderer draws the others (CurrentCoinGroup, recorder.cpp).
// Returns false if `shader` isn't the world B's material.
namespace {
CoinGroup g_coins;
uint32_t g_coin_shader = 0, g_coin_original = 0;
constexpr float kCoinRange = 12.0f;  // world units from the icon's object (last resort)
}  // namespace

// WHO MAY USE IT (2026-10-22). A player gets a coin only while the GAME
// would let them use the thing: the interactable on the icon's object keeps
// its own list of the bodies close enough. CInteractableBehaviour (vtable
// 0x8202EA6C, object at +28 like every behaviour): +32 an inline list of up
// to 4 entries (8 bytes: the body (an ObjPtr: the actor), a countdown f32),
// +64 the list's end. sub_82149C60 adds or refreshes a body each time its
// interactor reports in (message 18 / 2); the Update (sub_82149808) counts
// the countdowns down and drops the expired ones. So "in the list" = in
// range right now, by the game's own rule. Found 2026-10-22: a player far
// across the lawn still got a coin at a totem from the 12-unit guess.
// The interactables are remembered as their Update runs (main thread).
constexpr uint32_t kInteractableVtable = 0x8202EA6C;
std::mutex g_interactables_mutex;
std::vector<uint32_t> g_interactables;

void NoteInteractable(uint32_t it) {
  std::lock_guard<std::mutex> lock(g_interactables_mutex);
  if (std::find(g_interactables.begin(), g_interactables.end(), it) == g_interactables.end()) {
    g_interactables.push_back(it);
  }
}

// The interactable on `object` (0 = none), forgetting the ones that went away.
uint32_t InteractableOf(uint8_t* base, uint32_t object) {
  std::lock_guard<std::mutex> lock(g_interactables_mutex);
  std::erase_if(g_interactables, [base](uint32_t it) { return Load32(base, it) != kInteractableVtable; });
  for (uint32_t it : g_interactables) {
    if (Load32(base, it + 28) == object) return it;
  }
  return 0;
}

bool SidePromptViews(SideViews& out) {
  if (!g_side_views.text || !g_side_views.mask) return false;
  out = g_side_views;
  return true;
}

// One view's look of the side prompt's page (SideViews::progress; < 0 or
// anything at / past the game's own progress = the game's own look). Runs
// what the display's update sub_8225B750 does with its fader: reset the
// page's transform (sub_82370A58), move it by the fader's x offset at that
// progress (fader vtable slot 0; sub_82370E98) and fade it (sub_82370888,
// f1 = progress). Called around each view's draw; SideViewLook(-1) after the
// last puts the game's look back.
void SideViewLook(PPCContext& ctx, uint8_t* base, float progress) {
  const uint32_t display = AnnouncementDisplay(base);
  const uint32_t page = display ? Load32(base, display + kDisplayPage) : 0;
  if (!page) return;
  const uint32_t fader = display + kDisplayFader;
  const uint32_t game_word = Load32(base, fader + kFaderProgress);
  const float game = WordFloat(game_word);
  const bool own = progress >= 0.0f && progress < game;  // this view mid-slide
  // Only while a view slides, and once after it to put the game's look
  // back: re-applying the look every draw (alpha = progress, its children's
  // cached colours recomputed) washed the prompt's WORDS out in split
  // screen (2026-12-18 playtest: "OR" faded, its black outline grey), the
  // button pictures not.
  static bool g_changed = false;
  if (!own && !g_changed) return;
  g_changed = own;
  const float q = own ? progress : game;
  PPCFunc* value = rex::runtime::ResolveIndirectFunction(Load32(base, Load32(base, fader)));
  if (!value) return;
  const PPCContext saved = ctx;
  Store32(base, fader + kFaderProgress, FloatWord(q));
  ctx.r3.u64 = fader;
  value(ctx, base);
  const double x = ctx.f1.f64;
  Store32(base, fader + kFaderProgress, game_word);
  ctx = saved;
  scrooby::Call(__imp__sub_82370A58, ctx, base, page);
  scrooby::Call(__imp__sub_82370E98, ctx, base, page, uint32_t(int32_t(x)), 0);
  scrooby::CallF(__imp__sub_82370888, ctx, base, page, double(q));
}

std::vector<uint32_t> KnownInteractables() {
  std::lock_guard<std::mutex> lock(g_interactables_mutex);
  return g_interactables;
}

// Is player p's body (their Crash, or the titan they ride) in the list?
bool InInteractableList(uint8_t* base, uint32_t it, int p) {
  const uint32_t crash = more_players::CharacterOfPlayer(p), titan = more_players::TitanOfPlayer(p);
  const uint32_t end = Load32(base, it + 64);
  if (end < it + 32 || end > it + 32 + 4 * 8) return false;
  for (uint32_t e = it + 32; e < end; e += 8) {
    const uint32_t body = Load32(base, e);
    if (body && (body == crash || body == titan)) return true;
  }
  return false;
}

// WHICH TITAN B WOULD JACK (2026-10-24, redone 2026-10-30). A stunned titan
// has no interactable list: its floating B means "this titan can be jacked"
// and shows from any distance (it went up 72.8 units from the nearest player
// in a playtest). The first version gave a player their button over EVERY
// stunned titan within jacking range, so two titans side by side both showed
// it while B jacks only one of them. Now the port answers the question the
// game itself answers on the Jack button: which titan would it take? Read
// from the game (findings/37 s.7, Ghidra + Crash's fight-tree script):
//   * a stunned titan OPENS AN OPPORTUNITY (COpportunityBehaviour, vtable
//     0x8202F904; message 24, subtype 0 = open sub_82156128, 1 = close,
//     2 = check sub_82157058) named after its fight tree: StrongJackable,
//     BearJackable, ...;
//   * the open opportunities live in one table at 0x825A5418: a binary tree
//     (root = the word at the table, sentinel = table + 4; node +0 left, +4
//     right, +8 parent, +0x10 the name's hash (h * 31 + c), +0x14 a list:
//     entry +0 next, +8 the COpportunity: +0xC the actor offering it, +0x10
//     the one actor it is for, 0 = anyone);
//   * on the Jack button, Crash's fight tree (Crashlua.blua, the function at
//     line 7306) calls CheckOpportunity(name, range) for Boss 8.5, Captain
//     8.5, Bear 6.5, Strong 6.0, Projectile 6.0, turret 8.0, IN THAT ORDER,
//     and jacks with the FIRST name that finds anything;
//   * CheckOpportunity (sub_82157058) walks that name's list and hands every
//     offer within range (across the ground (x, z) AND up or down (|y|),
//     Crash to the offering actor) to sub_82156320 with the weight
//     1 / distance^2; that keeps, in Crash's own COpportunityBehaviour (+0x20:
//     a tree like the table's, node +0x10 name hash, +0x14 / +0x18 a vector
//     of 12-byte entries: +0 COpportunity, +4 weight, +8 hold count), a list
//     SORTED BY WEIGHT, heaviest (nearest) first; an equal weight goes after
//     the ones already there;
//   * HoldOpportunity (sub_82156520) and GetOpportunityActor (sub_82156ED0)
//     both take that list's FIRST entry; the behaviour's Update (slot 4,
//     sub_82156690) drops every entry nobody holds, so the ranking is made
//     afresh each time.
// So the titan B would jack for player p = the first name in the script's
// order with an offer in range, and among that name's offers the nearest
// (the first in the table's list on a tie). That is all read-only here: the
// game's own check is never called (it would add entries to Crash's list).
// A titan the player is jacking already (an entry they HOLD, or the titan
// they ride) stays theirs too: the opportunity can stay open during the
// jack, and the B flipped to the jack symbol for ~1 s there before.
constexpr uint32_t kOpportunityTable = 0x825A5418;
constexpr uint32_t kOpportunityBehaviourVtable = 0x8202F904;
constexpr uint32_t kCoOpState = 0x8259B11C;  // u32 per player: 2 = in the game (more_players.h)

constexpr uint32_t NameHash(std::string_view name) {
  uint32_t h = 0;
  for (const char c : name) h = h * 31 + uint8_t(c);
  return h;
}
struct JackCheck {
  uint32_t key;
  float range;
};
// ON FOOT: Crash's script (Crashlua.blua line 7306), in its order, with its
// ranges.
constexpr JackCheck kJackChecks[] = {
    {NameHash("BossJackable"), 8.5f},       {NameHash("CaptainJackable"), 8.5f},
    {NameHash("BearJackable"), 6.5f},       {NameHash("StrongJackable"), 6.0f},
    {NameHash("ProjectileJackable"), 6.0f}, {NameHash("JackableTurretJackableByCrash"), 8.0f},
};
// RIDING A TITAN (2026-10-30): B is answered by the RIDDEN titan's fight tree
// (its B-press function, e.g. Stronglua.blua line 17959) through
// CheckOpportunitySlave = the same check (sub_82157058, via message 24) on
// the RIDER's own COpportunityBehaviour: measured from Crash, ranked in
// Crash's list. Seen with a probe: a Ratcicle rider's B ran Boss 8.5,
// Captain 8.0, Bear 7.0, Strong 6.5 on Crash's behaviour; Strong found one.
// Same order as on foot, no turret, each titan type its own ranges. The
// titan's type = the name it offered while it was down (g_offered).
constexpr JackCheck kFromStrong[] = {  // Strong + Projectile trees
    {NameHash("BossJackable"), 8.5f},   {NameHash("CaptainJackable"), 8.0f},    {NameHash("BearJackable"), 7.0f},
    {NameHash("StrongJackable"), 6.5f}, {NameHash("ProjectileJackable"), 6.5f},
};
constexpr JackCheck kFromBear[] = {
    {NameHash("BossJackable"), 8.5f},   {NameHash("CaptainJackable"), 8.0f},    {NameHash("BearJackable"), 7.5f},
    {NameHash("StrongJackable"), 7.0f}, {NameHash("ProjectileJackable"), 7.0f},
};
constexpr JackCheck kFromBig[] = {  // Captain + the bosses (Cortex, Crunch)
    {NameHash("BossJackable"), 9.0f},   {NameHash("CaptainJackable"), 8.75f},   {NameHash("BearJackable"), 8.0f},
    {NameHash("StrongJackable"), 8.0f}, {NameHash("ProjectileJackable"), 8.0f},
};
struct JackChecks {
  const JackCheck* checks;
  size_t count;
};
template <size_t N>
constexpr JackChecks ChecksOf(const JackCheck (&c)[N]) {
  return {c, N};
}

// Titan -> the name it offered while down (= its fight tree's type).
std::mutex g_offered_mutex;
std::map<uint32_t, uint32_t> g_offered;

JackChecks RiderChecks(uint32_t titan) {
  uint32_t key = 0;
  {
    std::lock_guard<std::mutex> lock(g_offered_mutex);
    if (const auto it = g_offered.find(titan); it != g_offered.end()) key = it->second;
  }
  if (key == NameHash("BearJackable")) return ChecksOf(kFromBear);
  if (key == NameHash("CaptainJackable") || key == NameHash("BossJackable")) return ChecksOf(kFromBig);
  return ChecksOf(kFromStrong);  // Strong, Projectile, or never seen down (the commonest set)
}

// The list of the opportunities open under `key` (0 = none): a walk down the
// tree like the game's lookup (keys compared as unsigned numbers).
uint32_t OpportunityList(uint8_t* base, uint32_t key) {
  const uint32_t sentinel = kOpportunityTable + 4;
  uint32_t node = Load32(base, kOpportunityTable);
  for (int depth = 0; depth < 64 && node != sentinel && node >= 0x40000000u; ++depth) {
    const uint32_t at = Load32(base, node + 0x10);
    if (key == at) return Load32(base, node + 0x14);
    node = Load32(base, node + (key < at ? 0 : 4));
  }
  return 0;
}

// Body position (an actor's world matrix: +44, translation at +48).
bool ActorAt(uint8_t* base, uint32_t actor, float out[3]) {
  const uint32_t matrix = actor ? Load32(base, actor + 44) : 0;
  if (matrix < 0x40000000u) return false;
  for (int i = 0; i < 3; ++i) {
    const uint32_t w = Load32(base, matrix + 48 + 4 * i);
    std::memcpy(&out[i], &w, 4);
  }
  return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
}

// Each Crash's COpportunityBehaviour (its actor = behaviour +0x1C), noted
// from the behaviour's Update (the REX_FUNC at the end of this file): the
// list it holds is how we tell "player p is jacking this titan".
std::mutex g_opportunity_mutex;
std::map<uint32_t, uint32_t> g_opportunity_behaviours;  // actor -> behaviour

void NoteOpportunityBehaviour(uint8_t* base, uint32_t behaviour) {
  const uint32_t actor = behaviour ? Load32(base, behaviour + 0x1C) : 0;
  if (actor < 0x40000000u) return;
  std::lock_guard<std::mutex> lock(g_opportunity_mutex);
  if (g_opportunity_behaviours.size() > 256) g_opportunity_behaviours.clear();
  g_opportunity_behaviours[actor] = behaviour;
}

uint32_t OpportunityBehaviourOf(uint8_t* base, uint32_t actor) {
  std::lock_guard<std::mutex> lock(g_opportunity_mutex);
  const auto it = g_opportunity_behaviours.find(actor);
  if (it == g_opportunity_behaviours.end()) return 0;
  // Still that actor's (a freed behaviour's memory is used again).
  if (Load32(base, it->second) != kOpportunityBehaviourVtable || Load32(base, it->second + 0x1C) != actor) {
    g_opportunity_behaviours.erase(it);
    return 0;
  }
  return it->second;
}

// The actor of an opportunity `crash` HOLDS (hold count +8 > 0, like
// GetHeldOpportunityActor sub_82156FB0), if it is `titan`.
bool HoldsOpportunityOf(uint8_t* base, uint32_t crash, uint32_t titan) {
  const uint32_t behaviour = OpportunityBehaviourOf(base, crash);
  if (!behaviour) return false;
  const uint32_t map = behaviour + 0x20, sentinel = map + 4;
  // Every node of the tree (a small one: one node per name checked).
  uint32_t stack[64];
  int depth = 0, visited = 0;
  if (const uint32_t root = Load32(base, map); root != sentinel && root >= 0x40000000u) stack[depth++] = root;
  while (depth > 0 && visited++ < 64) {
    const uint32_t node = stack[--depth];
    const uint32_t begin = Load32(base, node + 0x14), end = Load32(base, node + 0x18);
    if (begin >= 0x40000000u && end >= begin && end - begin <= 12 * 64) {
      for (uint32_t e = begin; e < end; e += 12) {
        const uint32_t opportunity = Load32(base, e);
        if (int32_t(Load32(base, e + 8)) > 0 && opportunity >= 0x40000000u &&
            Load32(base, opportunity + 0xC) == titan) {
          return true;
        }
      }
    }
    for (const uint32_t side : {0u, 4u}) {
      const uint32_t child = Load32(base, node + side);
      if (child != sentinel && child >= 0x40000000u && depth < 64) stack[depth++] = child;
    }
  }
  return false;
}

// Does `titan` offer a jack at all (it is down, waiting for a rider)? Also
// remembers under which name (RiderChecks, once someone rides it).
bool OffersJack(uint8_t* base, uint32_t titan) {
  for (const JackCheck& check : kJackChecks) {
    uint32_t entry = OpportunityList(base, check.key);
    for (int n = 0; n < 64 && entry >= 0x40000000u; ++n, entry = Load32(base, entry)) {
      const uint32_t offer = Load32(base, entry + 8);
      if (offer >= 0x40000000u && Load32(base, offer + 0xC) == titan) {
        std::lock_guard<std::mutex> lock(g_offered_mutex);
        if (g_offered.size() > 256) g_offered.clear();
        g_offered[titan] = check.key;
        return true;
      }
    }
  }
  return false;
}

// The titan player p's B would jack right now (0 = none): the B-press script
// of whoever answers it (Crash's on foot, the ridden titan's while riding),
// check by check, with the check's own ranking (nearest first).
uint32_t JackTarget(uint8_t* base, int p) {
  // In the game as a character (not a mask, not joining).
  if (!menu_input::PlayerPlays(p) || Load32(base, kCoOpState + 4 * uint32_t(p)) != 2) return 0;
  const uint32_t crash = more_players::CharacterOfPlayer(p), ridden = more_players::TitanOfPlayer(p);
  float body[3];  // Crash's position even when riding: the check measures from its behaviour's actor
  if (!crash || !ActorAt(base, crash, body)) return 0;
  const JackChecks set = ridden ? RiderChecks(ridden) : ChecksOf(kJackChecks);
  for (size_t c = 0; c < set.count; ++c) {
    const JackCheck& check = set.checks[c];
    uint32_t best = 0;
    float best_d2 = 0;
    uint32_t entry = OpportunityList(base, check.key);
    for (int n = 0; n < 64 && entry >= 0x40000000u; ++n, entry = Load32(base, entry)) {
      const uint32_t offer = Load32(base, entry + 8);
      if (offer < 0x40000000u) continue;
      const uint32_t actor = Load32(base, offer + 0xC), only_for = Load32(base, offer + 0x10);
      float at[3];
      if (actor == ridden || (only_for && only_for != crash) || !ActorAt(base, actor, at)) continue;
      const float dx = at[0] - body[0], dy = at[1] - body[1], dz = at[2] - body[2];
      const float d2 = dx * dx + dz * dz;
      if (std::fabs(dy) > check.range || d2 > check.range * check.range) continue;
      if (!best || d2 < best_d2) best = actor, best_d2 = d2;  // a tie keeps the first (sub_82156320)
    }
    if (best) return best;  // the first name with anything in range: the script stops there
  }
  return 0;
}

// Bit p set = player p's B would jack `titan` now, or p is jacking it.
// *jackable = the titan offers a jack at all.
uint32_t JackersOf(uint8_t* base, uint32_t titan, bool* jackable) {
  *jackable = OffersJack(base, titan);
  uint32_t who = 0;
  for (int p = 0; p < 4; ++p) {
    if (!menu_input::PlayerPlays(p)) continue;
    const uint32_t crash = more_players::CharacterOfPlayer(p);
    const bool mine = (*jackable && JackTarget(base, p) == titan) ||
                      (more_players::TitanOfPlayer(p) == titan) ||
                      (crash && HoldsOpportunityOf(base, crash, titan));
    if (mine) who |= 1u << p;
  }
  return who;
}

const CoinGroup& CurrentCoinGroup() { return g_coins; }

// FORGET THE LAST MATERIAL (2026-10-23). Two floating buttons up at once
// (two players at two things in Crash's house: the chest and the tiki face)
// showed ONE player's picture on both. xnContext::DrawPrimBuffer (0x82430878)
// applies a material's pass through 0x8243C0D0 / 0x8243C198, which compare the
// material's key (+12) with the last one applied (global 0x824EE830): the
// same material again = its set-up (vtable slot 14, where WorldButtonSwap
// picks the coin's texture) is SKIPPED for a one-pass material. Every coin
// shares the one B material and the game draws them back to back, so the
// second coin kept the first's texture (and the native renderer its coin
// group). Found from the log: one "floating button ... players near" line
// per frame for two icons up. The fix: before a coin's DrawPrimBuffer the
// global is set to -1, as the game's own reset does (0x8243C250), so each
// coin gets its own set-up (and its owner's picture) in BOTH renderers.
constexpr uint32_t kLastMaterialKey = 0x824EE830;
namespace {
// The game's B + players 1-4's copies + the jack symbol's (0 = none).
std::array<std::atomic<uint32_t>, kJackSymbol + 2> g_world_xn{};

void RefreshWorldXn() {  // with g.mutex held
  uint32_t xn[kJackSymbol + 2] = {};
  for (const GuestPage& gp : g.pages) {
    if (gp.font || gp.prompt != &kWorldB || gp.world_player > kJackSymbol) continue;
    xn[gp.world_player + 1] = gp.xn;
  }
  for (int i = 0; i < kJackSymbol + 2; ++i) g_world_xn[i].store(xn[i], std::memory_order_relaxed);
}
}  // namespace

bool IsCoinMaterial(uint8_t* base, uint32_t material) {
  if (!material || !g_world_xn[0].load(std::memory_order_relaxed)) return false;
  if (Load32(base, material) != 0x82017E64u) return false;  // xnSimpleShader's vtable
  const uint32_t texture = Load32(base, material + 92);
  for (const auto& xn : g_world_xn) {
    if (texture && xn.load(std::memory_order_relaxed) == texture) {
      Store32(base, kLastMaterialKey, 0xFFFFFFFFu);
      return true;
    }
  }
  return false;
}

bool WorldButtonSwap(uint8_t* base, uint32_t shader, uint32_t xn_context, uint32_t& from_xn,
                     uint32_t& to_xn) {
  if (!xn_context) return false;
  const uint32_t current = Load32(base, shader + 92);
  const uint32_t dev = Load32(base, xn_context + 400);  // xnContext +400 = the D3D device
  if (dev < 0x40000000) return false;
  float at[3];
  for (int i = 0; i < 3; ++i) {
    const uint32_t w = Load32(base, dev + 1920 + 16 * 15 + 4 * i);  // VS c15 = world translation
    std::memcpy(&at[i], &w, 4);
  }
  std::lock_guard<std::mutex> lock(g.mutex);
  const GuestPage* original = nullptr;
  uint32_t copy[4] = {}, jack_copy = 0;
  for (const GuestPage& gp : g.pages) {
    if (gp.font || gp.prompt != &kWorldB) continue;
    if (gp.world_player < 0) original = &gp;
    else if (gp.world_player < 4) copy[gp.world_player] = gp.xn;
    else if (gp.world_player == kJackSymbol) jack_copy = gp.xn;
  }
  if (!original) return false;
  // Every coin shares ONE material: the coin before this one left ITS
  // picture in the material (put back only at the frame's end), so any of
  // our copies counts as the B. The jack symbol's copy was missing here
  // (2026-10-30): after one titan's symbol, every later coin of the frame
  // (another titan, a save totem) was "not ours", left alone, and drew the
  // symbol too.
  bool ours = original->xn == current || (jack_copy && jack_copy == current);
  for (uint32_t c : copy) ours = ours || (c && c == current);
  if (!ours) return false;
  from_xn = current;
  to_xn = original->xn;
  g_coins = CoinGroup{};
  g_coin_shader = shader;
  g_coin_original = original->xn;
  // The nearest shown icon: this coin's.
  int owner = -1;
  uint32_t icon_object = 0;
  float icon_range = 0;
  float best = 0.25f;  // squared distance in world units: the same matrix to the last digit
  {
    std::lock_guard<std::mutex> icons(g_icons_mutex);
    for (const IconOwner& o : g_icons) {
      float d2 = 0;
      for (int i = 0; i < 3; ++i) {
        const uint32_t w = Load32(base, o.icon + 32 + 48 + 4 * i);
        float v;
        std::memcpy(&v, &w, 4);
        d2 += (v - at[i]) * (v - at[i]);
      }
      if (d2 < best) {
        best = d2, owner = o.player, icon_range = o.range;
        icon_object = Load32(base, o.icon + kIconObject);
      }
    }
  }
  if (owner < 0) return true;  // not an icon we know: the game's own B
  // Who stands near it.
  float centre[3] = {at[0], at[1], at[2]};
  if (icon_object) {
    if (const uint32_t m = Load32(base, icon_object + 44); m > 0x40000000) {
      for (int i = 0; i < 3; ++i) {
        const uint32_t w = Load32(base, m + 48 + 4 * i);
        std::memcpy(&centre[i], &w, 4);
      }
    }
  }
  const uint32_t interactable = icon_object ? InteractableOf(base, icon_object) : 0;
  if (!interactable) {
    // Once per object (two such buttons up at once alternated one "last
    // logged" value = this line every frame: 2026-10-24 log).
    static std::set<uint32_t> logged;
    if (logged.size() > 256) logged.clear();
    if (logged.insert(icon_object).second) {
      REXLOG_INFO("Prompt pictures: a floating button ({:08X}) without an interactable: coins within {:.2f}",
                  icon_object, icon_range);
    }
  }
  // A stunned titan: the game's own pick (WHICH TITAN B WOULD JACK).
  bool jackable = false;
  const uint32_t jackers = !interactable && icon_object ? JackersOf(base, icon_object, &jackable) : 0;
  std::string seen[4];
  int count = 0;
  uint32_t players_near = 0;  // bit p: player p may use it (for the log)
  // SPLIT SCREEN (players/split_screen.h, 2026-11-22 playtest: both players'
  // coins showed in each half): a view shows only its own player's coin, as
  // if they played alone.
  const int view_player = split_screen::DrawingPlayer();
  for (int p = 0; p < 4 && count < 4; ++p) {
    float body[3];
    // (not "near": Windows' headers define near and far as empty macros)
    bool can_use = false;
    if (net::Active() && p != net::LocalSlot()) {
      // ONLINE (2026-11-27): each PC shows the buttons of ITS OWN player only.
      // Another player walking up to a titan, a totem, a chest or an NPC is
      // that player's business: no B on this screen for it.
    } else if (view_player >= 0 && p != view_player) {
    } else if (!menu_input::PlayerPlays(p)) {
    } else if (interactable) {
      can_use = InInteractableList(base, interactable, p);
    } else if (jackable || jackers) {
      can_use = (jackers >> p) & 1;  // only where B would jack THIS titan
    } else {
      // No list: within the range the game showed it at (its owner's
      // distance then, 15% to spare for steps and turns).
      const float range = icon_range > 0 ? icon_range * 1.15f : kCoinRange;
      can_use = BodyAt(base, p, body) &&
             (body[0] - centre[0]) * (body[0] - centre[0]) + (body[1] - centre[1]) * (body[1] - centre[1]) +
                     (body[2] - centre[2]) * (body[2] - centre[2]) <=
                 range * range;
    }
    if (!can_use) continue;  // the owner too: they may have walked off while another stays
    players_near |= 1u << p;
    const std::string look = LookOf(uint32_t(p)).Name();
    bool known = false;
    for (int i = 0; i < count; ++i) known = known || seen[i] == look;
    if (known || !copy[p]) continue;
    seen[count] = look;
    g_coins.xn[count++] = copy[p];
  }
  if (count == 0) {
    // Nobody close enough to jack a stunned titan: the jack symbol ("this
    // one can be jacked", from anywhere, as the original's B meant). Else
    // (nobody in an interactable's list for a frame): the owner's, as before.
    const uint32_t jack = g_world_xn[kJackSymbol + 1].load(std::memory_order_relaxed);
    if (jackable && jack) {
      g_coins.xn[count++] = jack;
      g_coins.scale = kJackSymbolScale;
      // Two players split TOP AND BOTTOM: each view is a wide, low band, where
      // the 1.7x symbol looked too big for its view; a bit smaller there.
      if (split_screen::Active() && split_screen::ViewCount() == 2 && split_screen::CurrentLayout().stacked) {
        g_coins.scale = kJackSymbolScale * kJackSymbolStackedFactor;
      }
      g_coins.flat = true;
    } else if (view_player >= 0 && copy[owner]) {
      // Split screen, this view's player can't use it: no coin in their view
      // (drawn at size 0 by the native renderer, recorder.cpp CommitCoins).
      g_coins.xn[count++] = copy[owner];
      g_coins.scale = 0.0f;
    }
    else if (net::Active()) {
      // Online, nobody on THIS PC may use it (another PC's player stands there):
      // the coin is drawn at scale 0 = nothing (native renderer).
      g_coins.xn[count++] = original->xn;
      g_coins.scale = 0.0f;
    }
    else if (copy[owner]) g_coins.xn[count++] = copy[owner];
  }
  g_coins.count = count;
  if (count > 0) to_xn = g_coins.xn[0];
  if (view_player >= 0) {  // (split screen: a short trace, the per-icon log below is skipped there)
    static int told = 0;
    if (told < 20) {
      ++told;
      REXLOG_INFO("Prompt pictures: split view of player {}: floating button {:08X}, {} coin(s){}", view_player + 1,
                  icon_object, count, g_coins.scale == 0.0f ? " (hidden: not theirs to use)" : "");
    }
  }
  if (view_player < 0) {  // who may use it: logged when that changes (not per split view: they differ)
    static std::map<uint32_t, uint32_t> last_near;  // per icon object (several can be up at once)
    if (last_near.size() > 64) last_near.clear();
    auto [it, fresh] = last_near.try_emplace(icon_object, players_near);
    if (fresh || it->second != players_near) {
      it->second = players_near;
      std::string who;
      for (int p = 0; p < 4; ++p) {
        if (players_near & (1u << p)) who += fmt::format("{}{}", who.empty() ? "" : " ", p + 1);
      }
      REXLOG_INFO("Prompt pictures: floating button {:08X}: players near [{}], {} coin(s){}", icon_object, who,
                  count, jackable || jackers ? (players_near ? " (titan: B jacks this one)" : " (titan: jack symbol)") : "");
    }
  }
  return true;
}

// The frame's end: the world B's material gets its own texture back (it holds
// a reference: what's there when the material goes must be its own).
void WorldButtonRestore(uint8_t* base) {
  g_coins = CoinGroup{};
  if (!g_coin_shader) return;
  if (Load32(base, g_coin_shader) == 0x82017E64u && Load32(base, g_coin_shader + 92) != g_coin_original) {
    Store32(base, g_coin_shader + 92, g_coin_original);
  }
  g_coin_shader = 0;
}
// SPLIT SCREEN (players/split_screen.cpp, "FLOATING BUTTONS PER VIEW"): the
// floating buttons shown now, and whether player p alone would see one: in
// its interactable's list, in jack reach of a stunned titan (a titan's B or
// "can be jacked" symbol shows from anywhere: yes), else within the range it
// appeared at (+15%), the same rules as the coins above.
std::vector<uint32_t> ShownIcons(uint8_t* base) {
  std::vector<uint32_t> out;
  std::lock_guard<std::mutex> lock(g_icons_mutex);
  for (const IconOwner& o : g_icons) {
    if (Load32(base, o.icon) == kIconVtable && *GuestPtr(base, o.icon + kIconShown)) out.push_back(o.icon);
  }
  return out;
}
bool IconShownFor(uint8_t* base, uint32_t icon, int p) {
  float range = 0;
  {
    std::lock_guard<std::mutex> lock(g_icons_mutex);
    for (const IconOwner& o : g_icons) {
      if (o.icon == icon) range = o.range;
    }
  }
  const uint32_t object = Load32(base, icon + kIconObject);
  if (object < 0x40000000) return true;
  if (const uint32_t interactable = InteractableOf(base, object)) return InInteractableList(base, interactable, p);
  bool jackable = false;
  if (JackersOf(base, object, &jackable) || jackable) return true;
  const uint32_t m = Load32(base, object + 44);
  float body[3];
  if (m < 0x40000000 || !BodyAt(base, p, body)) return false;
  float d2 = 0;
  for (int i = 0; i < 3; ++i) {
    const uint32_t w = Load32(base, m + 48 + 4 * i);
    float c;
    std::memcpy(&c, &w, 4);
    d2 += (body[i] - c) * (body[i] - c);
  }
  const float r = range > 0 ? range * 1.15f : kCoinRange;
  return d2 <= r * r;
}

// ONLINE: THE BUTTON IS PERSONAL, THE REACTION IS SHARED (design rule,
// 2026-11-28). Every player counts as "near" on every PC, so a totem wakes up
// (paw stone, glowing eyes) and a villager notices whoever walks up, on every
// screen. The floating button over it is only for the player who is near:
// WorldButtonSwap already draws no coin for other PCs' players, but the
// button's GLOW (a green star drawn with the same icon matrix) still showed.
// Called right after the icon's update (CIconBehaviour slot 4 sub_82178ED8,
// reduce_motion.cpp): an icon shown here but not for THIS PC's player gets
// its matrix's 3x3 (+32, rows 16 bytes) zeroed, so the coin and everything
// drawn with it shrink to nothing this frame. Its next update rebuilds it.
// Position (+80) untouched: the coin matching above still finds it.
void HideOthersButton(uint8_t* base, uint32_t icon) {
  if (!net::Active() || !icon || Load32(base, icon) != kIconVtable) return;
  if (!*GuestPtr(base, icon + kIconShown)) return;
  const int local = net::LocalSlot();
  if (local < 0 || IconShownFor(base, icon, local)) return;
  for (uint32_t row = 0; row < 3; ++row) {
    for (uint32_t col = 0; col < 3; ++col) Store32(base, icon + 32 + 16 * row + 4 * col, 0);
  }
}

bool KeysLookFor(int p) { return p >= 0 && p < 4 && LookOf(uint32_t(p)).keys; }
int PadIconsSetting(int p) { return p >= 0 && p < 4 ? PadIconsSettingOf(uint32_t(p)) : 0; }

int DetectedPadStyle(const std::string& key) {
  const int style = StyleOfPad(key);
  return style == kOriginalStyle ? 1 : style + 2;
}

}  // namespace prompt_icons

// COpportunityBehaviour Update (vtable 0x8202F904 slot 4; a branch to
// sub_82156690, which drops the entries nobody holds): each Crash's behaviour
// noted for WHICH TITAN B WOULD JACK (a held entry = jacking that titan).
extern "C" REX_FUNC(__imp__sub_82155F60);
extern "C" REX_FUNC(sub_82155F60) {
  prompt_icons::NoteOpportunityBehaviour(base, ctx.r3.u32);
  __imp__sub_82155F60(ctx, base);
}

// CInteractableBehaviour Update (vtable slot 4): remembered for WHO MAY USE IT.
extern "C" REX_FUNC(__imp__sub_82149808);
extern "C" REX_FUNC(sub_82149808) {
  prompt_icons::NoteInteractable(ctx.r3.u32);
  __imp__sub_82149808(ctx, base);
}

// CIconBehaviour: show / hide (r4) its floating button (THE FLOATING B'S
// OWNER): an icon that turns on gets the nearest playing player as owner.
extern "C" REX_FUNC(__imp__sub_82179130);
extern "C" REX_FUNC(sub_82179130) {
  using namespace prompt_icons;
  const uint32_t icon = ctx.r3.u32;
  const bool was = icon && *GuestPtr(base, icon + kIconShown);
  __imp__sub_82179130(ctx, base);
  if (!icon || was || !*GuestPtr(base, icon + kIconShown)) return;
  const uint32_t object = Load32(base, icon + kIconObject);
  const uint32_t matrix = object ? Load32(base, object + 44) : 0;
  if (matrix < 0x40000000) return;
  float at[3];
  for (int i = 0; i < 3; ++i) {
    const uint32_t w = Load32(base, matrix + 48 + 4 * i);
    std::memcpy(&at[i], &w, 4);
  }
  int owner = 0;
  float best = INFINITY;
  for (int p = 0; p < more_players::LocalPlayerCount(); ++p) {
    float body[3];
    if (!menu_input::PlayerPlays(p) || !BodyAt(base, p, body)) continue;
    const float dx = body[0] - at[0], dy = body[1] - at[1], dz = body[2] - at[2];
    const float d = dx * dx + dy * dy + dz * dz;
    if (d < best) best = d, owner = p;
  }
  std::lock_guard<std::mutex> lock(g_icons_mutex);
  g_icons.push_back({icon, owner, std::isfinite(best) ? std::sqrt(best) : 0.0f});
  REXLOG_INFO("Prompt pictures: a floating button appeared ({:08X}), for player {} ({:.2f} away)", icon,
              owner + 1, g_icons.back().range);
}

extern "C" REX_FUNC(sub_823AFB00) {
  const uint32_t out = ctx.r4.u32;
  __imp__sub_823AFB00(ctx, base);
  const uint32_t texture = out ? prompt_icons::Load32(base, out) : 0;
  if (texture) {
    std::lock_guard<std::mutex> lock(prompt_icons::g.mutex);
    if (prompt_icons::g.textures_loaded.size() < 4096) prompt_icons::g.textures_loaded.push_back(texture);
  }
}

// TextureFontLoader::LoadObject: the game's fonts, as they're loaded.
extern "C" REX_FUNC(sub_823C5DA0) {
  const uint32_t out = ctx.r4.u32;
  __imp__sub_823C5DA0(ctx, base);
  const uint32_t font = out ? prompt_icons::Load32(base, out) : 0;
  if (font) {
    std::lock_guard<std::mutex> lock(prompt_icons::g.mutex);
    prompt_icons::g.fonts_loaded.push_back(font);
  }
}

// The HUD display's co-op corner ("Join Game" / "Please Wait N", r3 = the
// display; +20 its Button text): THE COUNTDOWN UNDER OUR PICTURE.
extern "C" REX_FUNC(__imp__sub_82269480);
extern "C" REX_FUNC(sub_82269480) {
  const uint32_t display = ctx.r3.u32;
  if (prompt_icons::g_menu_glyphs.load(std::memory_order_relaxed) && display) {
    prompt_icons::GiveBackToGame(ctx, base, prompt_icons::Load32(base, display + 20));
  }
  __imp__sub_82269480(ctx, base);
  // "JOIN GAME" ONLY FOR PLAYERS WITH A CONTROLLER (2026-10-29): the corner
  // offered every player not in the game "Join Game", controller or not
  // (with players 3-4 too). Players 2-4 without one (players_setup.h
  // HasController) get no corner: its Message (+16) and Button (+20) texts
  // hidden right after the game set them (it sets their shown bit, +110
  // bit 0x80, every frame, so nothing needs putting back). A player in the
  // game (co-op state != 0) keeps theirs (the countdown after a death...).
  // Any button on a free controller gives it a player (PollJoinsInPlay):
  // their corner appears, in their own button.
  if (display) {
    const int32_t p = int32_t(prompt_icons::Load32(base, display + 0x90));
    if (p >= 1 && p < 4 && prompt_icons::Load32(base, 0x8259B11C + 4 * uint32_t(p)) == 0 &&
        !players_setup::HasController(p)) {
      for (const uint32_t field : {16u, 20u}) {
        if (const uint32_t text = prompt_icons::Load32(base, display + field)) scrooby::SetVisible(base, text, false);
      }
    }
  }
  prompt_icons::NoMaskCorner(ctx, base, display);
  marker_names::AfterCorner(ctx, base, display);  // (online: "<name> / Waiting to join back")
}

// CRequirementTriggerVolume's check (sub_822A6188; r3 = the requirement):
// remembers the volume whose check just turned true (see "EACH PLAYER'S
// BUTTON IN THE SIDE PROMPT" above). Game main thread.
// The override itself lives in world/trigger_volume_hooks.cpp (one owner for
// every feature: online co-op listens too); this is a WATCH listener (it sees
// the final answer, after any listener that changes it).
namespace {
void WatchTriggerVolume(PPCContext& ctx, uint8_t* base, uint32_t requirement) {
  using namespace prompt_icons;
  const bool yes = (ctx.r3.u32 & 0xFF) != 0;
  bool& was = g_requirement_was[requirement];
  if (yes && !was) {
    const uint32_t volume = Load32(base, requirement + kTriggerVolumeOfRequirement);
    if (volume) g_last_trigger = {volume, SteadyMs()};
    const int32_t who = int32_t(Load32(base, requirement + 20));
    if (volume && who >= 0 && who <= 3) g_last_player_trigger = g_last_trigger;
  }
  was = yes;
  if (g_requirement_was.size() > 4096) g_requirement_was.clear();  // (levels come and go)
}
const trigger_volume_hooks::Register kWatchTriggerVolume(&trigger_volume_hooks::AfterCheckWatch,
                                                         &WatchTriggerVolume);

// PLAYERS 3-4 IN PLAYER 1-2 SPOTS (2026-12-18). The levels' per-player
// objectives (the side prompts: a dig spot's "spin here", ...) exist for
// player 1 (the requirement's who +20 = 0) and player 2 (who = 1) only: players
// 3-4 standing in such a spot got no prompt at all (the original has 2
// players). A who-0 check now also counts player 3 inside, a who-1 check
// player 4 (the same pairing as the HUD corners' sides), so their own lines
// appear (per-player lines above) and the objective's prompt stays up while
// one of them is still there. The volume's list of actors inside holds every
// player's Crash / titan. Switch: coop_spots_for_players_3_4.
void AnswerSpotsForPlayers34(PPCContext& ctx, uint8_t* base, uint32_t requirement) {
  using namespace prompt_icons;
  if ((ctx.r3.u32 & 0xFF) != 0 || !REXCVAR_GET(coop_spots_for_players_3_4)) return;
  const int32_t who = int32_t(Load32(base, requirement + 20));
  if (who != 0 && who != 1) return;
  const uint32_t volume = Load32(base, requirement + kTriggerVolumeOfRequirement);
  if (!volume) return;
  if (PlayersInVolume(base, volume) & (1u << (who + 2))) ctx.r3.u64 = 1;
}
const trigger_volume_hooks::Register kAnswerSpotsForPlayers34(&trigger_volume_hooks::AfterCheckAnswer,
                                                              &AnswerSpotsForPlayers34);
}  // namespace

// THE PROMPT HAS ONE OWNER (see the side prompt section above): the events'
// stop (slot 8), destructor (slot 0) and CActionDisplayAnnouncementKill's run
// (vtable 0x8203F640 slot 2). r3 = the event. Game main thread.
extern "C" REX_FUNC(__imp__sub_82294888);
extern "C" REX_FUNC(__imp__sub_82294728);
extern "C" REX_FUNC(__imp__sub_82294930);
// Stop: kept up (owner let go) while the spot isn't empty.
extern "C" REX_FUNC(sub_82294888) {
  if (prompt_icons::KeepSidePrompt(base, ctx.r3.u32, "stop")) return;
  __imp__sub_82294888(ctx, base);
}
// Destructor (its body sub_82294778 clears the display if this is the owner):
// the owner let go first, so that check fails and the display stays.
extern "C" REX_FUNC(sub_82294728) {
  prompt_icons::KeepSidePrompt(base, ctx.r3.u32, "end");
  __imp__sub_82294728(ctx, base);
}
// Kill (clears whatever shows): skipped while the spot isn't empty.
extern "C" REX_FUNC(sub_82294930) {
  if (prompt_icons::KeepSidePrompt(base, 0, "kill")) return;
  __imp__sub_82294930(ctx, base);
}

// "May I show?" (slot 1): see NoteSidePromptAsk.
extern "C" REX_FUNC(__imp__sub_822947D0);
extern "C" REX_FUNC(sub_822947D0) {
  const uint32_t event = ctx.r3.u32;
  __imp__sub_822947D0(ctx, base);
  prompt_icons::NoteSidePromptAsk(event, (ctx.r3.u32 & 0xFF) != 0);
}
// Show (slot 2): the spot is the trigger volume that turned true just before
// (the objective's own "player in the volume" check; see SpotOfShownPrompt).
extern "C" REX_FUNC(__imp__sub_82294810);
extern "C" REX_FUNC(sub_82294810) {
  if (prompt_icons::OnlineMuteSideShow(base)) {
    prompt_icons::NoteShownPrompt();  // its spot is still noted (SidePromptHiddenHere reads it)
    const bool muted = scrooby::SoundsMuted();
    scrooby::SetSoundsMuted(true);
    __imp__sub_82294810(ctx, base);
    scrooby::SetSoundsMuted(muted);
    prompt_icons::NoteShownText(base);
    static int told = 0;
    if (told++ < 10) REXLOG_INFO("Prompts: side prompt for another PC's player: not shown on this screen");
    return;
  }
  if (prompt_icons::QuietSidePromptShow(base, ctx.r3.u32)) {
    const bool muted = scrooby::SoundsMuted();
    scrooby::SetSoundsMuted(true);
    __imp__sub_82294810(ctx, base);
    scrooby::SetSoundsMuted(muted);
    return;
  }
  prompt_icons::NoteShownPrompt();
  __imp__sub_82294810(ctx, base);
  prompt_icons::NoteShownText(base);
}
