// =============================================================================
// players/marker_names.cpp -- the players' names over their heads online
// (what and how: marker_names.h)
// =============================================================================
#include "marker_names.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/thread/mutex.h>

#include "data/data_patcher.h"
#include "data/pure3d.h"
#include "guest_memory.h"
#include "language/texts.h"
#include "native/widescreen.h"
#include "net/lobby.h"
#include "net/online_menu.h"
#include "net/state_sync.h"
#include "ui/font_letters.h"
#include "ui/game_font.h"
#include "ui/scrooby.h"

REXCVAR_DEFINE_BOOL(online_marker_names, true, "CrashMoM",
                    "Online: the players' names over their heads instead of the numbers 1-4 "
                    "(the coloured arrow stays), and in the HUD corner of a player waiting to join back");

extern "C" REX_FUNC(__imp__sub_8236ACB8);  // name key from a string (r3 key, r4 string)
extern "C" REX_FUNC(__imp__sub_820D88D0);  // find loaded data (r3 section 4, r4 &key)
extern "C" REX_FUNC(__imp__sub_820D8860);  // assign a referenced object (r3 &field, r4 it)

extern "C" REX_FUNC(__imp__sub_82370EE8);  // menu element: move by r4, r5 (whole canvas units)

namespace marker_names {
namespace {

using Bytes = data_patcher::Bytes;
using pure3d::Chunk;

// --- the textures ---------------------------------------------------------------
// 512 x 64: the small font's letters are 59 rows high, and sixteen of them
// (the longest name) are around 400 wide, so most names fit at full size.
constexpr int kWidth = 512, kHeight = 64;
constexpr uint32_t kTexture = 0x19000, kImage = 0x19001, kImageData = 0x19002;
const char* const kPlayerOne = "HUD_coop_player_one.tga";  // the package's banner, our model
const char* const kNames[4] = {"HUD_port_name_1.tga", "HUD_port_name_2.tga", "HUD_port_name_3.tga",
                               "HUD_port_name_4.tga"};

// The palette never changes, so a new name only writes pixels: an index is
// two 4-bit numbers, brightness << 4 | opacity (0-15 each, x 17). That's all a
// white letter with a dark edge needs, soft edges included.
constexpr uint8_t Index(int brightness, int opacity) { return uint8_t(brightness << 4 | opacity); }

// What the empty texture holds: see-through (opacity 0) everywhere, but with
// brightnesses that tell the first column, the top half and the bottom half
// apart: the check in FindPixels learns from them how the loader laid the
// picture out (byte order, rows from the top or the bottom).
uint8_t Seed(int x, int y) { return x == 0 ? Index(3, 0) : y < kHeight / 2 ? Index(1, 0) : Index(2, 0); }

Bytes SeedTga() {
  Bytes tga = {0, 1, 1, 0, 0, 0, 1, 32, 0, 0, 0, 0, uint8_t(kWidth & 0xFF), uint8_t(kWidth >> 8), kHeight, 0, 8, 0x20};
  for (int i = 0; i < 256; ++i) {
    const uint8_t grey = uint8_t((i >> 4) * 17), alpha = uint8_t((i & 15) * 17);
    tga.insert(tga.end(), {grey, grey, grey, alpha});
  }
  for (int y = 0; y < kHeight; ++y)
    for (int x = 0; x < kWidth; ++x) tga.push_back(Seed(x, y));
  return tga;
}

// The banner's texture chunk (a node) -> an empty one of ours. The name is a
// length byte + NUL padded text; width and height follow the version word,
// in the texture (0x19000) and in its image (0x19001) alike.
bool MakeOurs(pure3d::Node& n, const std::string& name, const Bytes& tga) {
  auto rename = [&](pure3d::Node& node) {
    const size_t end = pure3d::NameEnd(node);
    if (node.data.size() < end + 12) return false;
    const size_t length = (name.size() + 1 + 3) & ~size_t(3);
    std::vector<uint8_t> data = {uint8_t(length)};
    data.insert(data.end(), name.begin(), name.end());
    data.resize(1 + length, 0);
    data.insert(data.end(), node.data.begin() + long(end), node.data.end());
    node.data = std::move(data);
    const size_t at = pure3d::NameEnd(node) + 4;
    pure3d::SetNodeLe32(node, at, kWidth);
    pure3d::SetNodeLe32(node, at + 4, kHeight);
    return true;
  };
  if (!rename(n) || n.children.size() != 1 || n.children[0].id != kImage) return false;
  pure3d::Node& image = n.children[0];
  if (!rename(image) || image.children.size() != 1 || image.children[0].id != kImageData) return false;
  pure3d::Node& pixels = image.children[0];
  pixels.data.resize(4);
  pure3d::SetNodeLe32(pixels, 0, uint32_t(tga.size()));
  pixels.data.insert(pixels.data.end(), tga.begin(), tga.end());
  return true;
}

// The data patch: right after player 1's banner, the four name textures.
bool PatchPackage(const Bytes& d, Bytes* out) {
  Chunk root;
  std::vector<Chunk> top;
  if (!pure3d::Parse(d, &root, &top)) return false;
  Bytes body;
  bool added = false;
  for (const Chunk& c : top) {
    const Bytes copy = pure3d::Copy(d, c);
    body.insert(body.end(), copy.begin(), copy.end());
    if (added || c.id != kTexture || pure3d::NameOf(d, c) != kPlayerOne) continue;
    const Bytes tga = SeedTga();
    for (const char* name : kNames) {
      pure3d::Node ours = pure3d::ToNode(d, c);
      if (!MakeOurs(ours, name, tga)) {
        REXLOG_WARN("Marker names: the banner's texture isn't laid out as expected: numbers stay");
        return false;
      }
      const Bytes bytes = pure3d::ToBytes(ours);
      body.insert(body.end(), bytes.begin(), bytes.end());
    }
    added = true;
  }
  if (!added) return false;  // (not an in-game menus package)
  *out = pure3d::WithChildren(d, root, body);
  return true;
}

// --- a loaded texture's pixels ----------------------------------------------------
// The way from a Pure3D texture to its memory (as input/prompt_icons.cpp).
constexpr uint32_t kTexturePddi = 24, kXnD3DTexture = 20, kXnPaletteMode = 276, kD3DFetch = 28;

struct Slot {
  uint32_t texture = 0;       // the game's texture these facts are about
  uint32_t address = 0;       // its pixels (0 = not usable)
  uint32_t pitch = 0;         // bytes per row
  uint32_t byte_xor = 0;      // the GPU's byte order, for single bytes
  bool flipped = false;       // rows from the bottom
  std::u16string shown;       // the name in it now
  float used = 0;             // how many of its columns that takes (0 = nothing drawn)
  std::chrono::steady_clock::time_point drawn{};  // when, and how often it was sent again (Ready)
  int touches = 0;
};
std::array<Slot, 4> g_slots;
uint32_t g_guest = 0;  // guest memory of ours: 4 keys, 4 names, then a quad's corners + uvs
constexpr uint32_t kKeys = 0, kTexts = 32, kCorners = kTexts + 4 * 32, kUvs = kCorners + 48, kGuestSize = kUvs + 32;

uint32_t Read32(uint8_t* base, uint32_t a) {
  const uint8_t* p = GuestPtr(base, a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
float ReadF(uint8_t* base, uint32_t a) { return std::bit_cast<float>(Read32(base, a)); }
void WriteF(uint8_t* base, uint32_t a, float v) {
  const uint32_t u = std::bit_cast<uint32_t>(v);
  uint8_t* p = GuestPtr(base, a);
  p[0] = uint8_t(u >> 24), p[1] = uint8_t(u >> 16), p[2] = uint8_t(u >> 8), p[3] = uint8_t(u);
}
uint32_t CallGame(void (*function)(PPCContext&, uint8_t*), PPCContext& ctx, uint8_t* base, uint32_t r3, uint32_t r4) {
  const PPCContext saved = ctx;
  ctx.r3.u64 = r3;
  ctx.r4.u64 = r4;
  function(ctx, base);
  const uint32_t result = ctx.r3.u32;
  ctx = saved;
  return result;
}

// Finds `texture`'s pixels and checks they're the empty picture of the data
// patch; anything unexpected = false, not used (the number stays), logged.
// `known` = where the same texture's pixels were found before (0 = never).
bool FindPixels(uint8_t* base, uint32_t texture, uint32_t known, Slot* slot) {
  *slot = Slot{};
  slot->texture = texture;
  const uint32_t xn = Read32(base, texture + kTexturePddi);
  const uint32_t d3d = xn ? Read32(base, xn + kXnD3DTexture) : 0;
  if (!d3d || Read32(base, xn + kXnPaletteMode) != 1) {
    REXLOG_WARN("Marker names: the name texture isn't palettized: numbers stay");
    return false;
  }
  uint32_t f[3];
  for (uint32_t i = 0; i < 3; ++i) f[i] = Read32(base, d3d + kD3DFetch + 4 * i);
  const uint32_t width = (f[2] & 0x1FFF) + 1, height = ((f[2] >> 13) & 0x1FFF) + 1;
  // Linear k_8 (format 2) rows, as every palettized picture of the menus.
  if ((f[1] & 0x3F) != 2 || (f[0] >> 31) || width != uint32_t(kWidth) || height != uint32_t(kHeight)) {
    REXLOG_WARN("Marker names: the name texture isn't laid out as expected (fetch {:08X} {:08X} {:08X}): numbers stay",
                f[0], f[1], f[2]);
    return false;
  }
  const uint32_t endian = (f[1] >> 6) & 3;  // 0 none, 1 8in16, 2 8in32, 3 16in32
  slot->byte_xor = endian == 1 ? 1 : endian == 2 ? 3 : endian == 3 ? 2 : 0;
  slot->pitch = ((((f[0] >> 22) & 0x1FF) << 5) + 255) & ~255u;
  const uint32_t address = f[1] & 0xFFFFF000u;
  bool same[2] = {true, true};
  for (int y = 0; y < kHeight; ++y) {
    for (int x = 0; x < kWidth; ++x) {
      const uint8_t v = *GuestPtr(base, (address + uint32_t(y) * slot->pitch + uint32_t(x)) ^ slot->byte_xor);
      same[0] = same[0] && v == Seed(x, y);
      same[1] = same[1] && v == Seed(x, kHeight - 1 - y);
    }
  }
  if (!same[0] && !same[1]) {
    if (address == known) return false;  // (a name of ours is in it: AfterSetUp)
    REXLOG_WARN("Marker names: the name texture doesn't hold our empty picture: numbers stay");
    return false;
  }
  slot->flipped = !same[0];
  slot->address = address;
  return true;
}

// --- a name as a picture ------------------------------------------------------------
game_font::Font& Font() {
  static game_font::Font font;
  static bool tried = false;
  if (!tried) {
    tried = true;
    font.Load("Titans_Small");
  }
  return font;
}

// `name` as the game's font can write it: "?" for letters it lacks, empty if
// it has none of them.
std::u16string Printable(const std::u16string& name) {
  game_font::Font& font = Font();
  if (!font.loaded()) return {};
  std::u16string text;
  bool any = false;
  for (char16_t c : name) {
    c = font_letters::ForFont(c);
    if (c != u' ' && !font.Find(c)) c = u'?';
    else if (c != u' ' && c != u'?') any = true;
    text.push_back(c);
  }
  return any ? text : std::u16string();
}

// Draws `name` into `out` (kWidth x kHeight indices, rows from the top).
// Returns the columns it takes, 0 if the font has none of its letters.
float DrawName(const std::u16string& name, std::vector<uint8_t>* out) {
  game_font::Font& font = Font();
  if (!font.loaded()) return 0;
  constexpr float kSpace = 16;  // (a gap, should the font have no space)
  const std::u16string text = Printable(name);
  if (text.empty()) return 0;  // the number says more than a row of "?"
  auto advance = [&](char16_t c) {
    const game_font::Glyph* g = font.Find(c);
    return g && g->advance > 0 ? g->advance : c == u' ' ? kSpace : 0.0f;
  };
  float width = 0;
  for (char16_t c : text) width += advance(c);
  constexpr float kEdge = 3;  // columns kept clear at both ends (filtering)
  const float scale = std::min({1.0f, (kWidth - 2 * kEdge) / std::max(width, 1.0f),
                                (kHeight - 2.0f) / std::max(font.cell_height(), 1.0f)});
  // Two layers, as every text of ours: the letters and, under them, the
  // letters with their baked edge (game_font.h). Neighbours' edges overlap: the
  // stronger one counts.
  std::vector<float> fill(size_t(kWidth) * kHeight), edge(fill.size());
  float pen = kEdge;
  const float top = 1;
  for (char16_t c : text) {
    const game_font::Glyph* g = font.Find(c);
    if (g && g->width > 0) {
      const game_font::PageLayers& page = font.Layers(g->page);
      const float x0 = pen + g->left * scale, y0 = top + g->top * scale;
      const float w = g->width * scale, h = g->height * scale;
      for (int y = std::max(0, int(y0)); y < std::min(kHeight, int(std::ceil(y0 + h))); ++y) {
        for (int x = std::max(0, int(x0)); x < std::min(kWidth, int(std::ceil(x0 + w))); ++x) {
          const float fx = (float(x) + 0.5f - x0) / w, fy = (float(y) + 0.5f - y0) / h;
          if (fx <= 0 || fx >= 1 || fy <= 0 || fy >= 1) continue;
          // The page's picture there, smoothly between its pixels.
          const float px = (g->u0 + (g->u1 - g->u0) * fx) * float(page.width) - 0.5f;
          const float py = (g->v0 + (g->v1 - g->v0) * fy) * float(page.height) - 0.5f;
          const int ix = int(std::floor(px)), iy = int(std::floor(py));
          const float ax = px - float(ix), ay = py - float(iy);
          auto sample = [&](const std::vector<uint8_t>& layer) {
            auto at = [&](int sx, int sy) {
              sx = std::clamp(sx, 0, int(page.width) - 1), sy = std::clamp(sy, 0, int(page.height) - 1);
              return float(layer[4 * (size_t(sy) * page.width + size_t(sx)) + 3]) / 255.0f;
            };
            return (at(ix, iy) * (1 - ax) + at(ix + 1, iy) * ax) * (1 - ay) +
                   (at(ix, iy + 1) * (1 - ax) + at(ix + 1, iy + 1) * ax) * ay;
          };
          const size_t i = size_t(y) * kWidth + size_t(x);
          fill[i] = std::max(fill[i], sample(page.fill));
          edge[i] = std::max(edge[i], sample(page.outline));
        }
      }
    }
    pen += advance(c) * scale;
  }
  out->assign(fill.size(), Index(0, 0));
  constexpr float kEdgeOpacity = 0.85f;
  for (size_t i = 0; i < fill.size(); ++i) {
    // White over black: opacity of both together, brightness = the white's share.
    const float opacity = fill[i] + edge[i] * kEdgeOpacity * (1 - fill[i]);
    if (opacity < 0.03f) continue;
    (*out)[i] = Index(int(std::lround(15 * std::clamp(fill[i] / opacity, 0.0f, 1.0f))),
                      int(std::lround(15 * std::min(opacity, 1.0f))));
  }
  return std::min(float(kWidth), pen + kEdge);
}

// The name into the texture. The write is announced first, as when the game
// writes there: both renderers' texture caches listen (prompt_icons.cpp).
void ShowName(uint8_t* base, Slot& slot, int player, const std::u16string& name) {
  slot.shown = name;
  std::vector<uint8_t> picture;
  slot.used = DrawName(name, &picture);
  if (slot.used <= 0) {
    REXLOG_INFO("Marker names: player {}'s name has no letters of the game's font: the number", player + 1);
    return;
  }
  const uint32_t size = slot.pitch * uint32_t(kHeight);
  if (auto* memory = rex::system::kernel_memory()) {
    memory->TriggerPhysicalMemoryCallbacks(rex::thread::global_critical_region::AcquireDirect(), slot.address, size,
                                           true, false);
  }
  for (int y = 0; y < kHeight; ++y) {
    const uint32_t row = slot.address + uint32_t(slot.flipped ? kHeight - 1 - y : y) * slot.pitch;
    for (int x = 0; x < kWidth; ++x) {
      *GuestPtr(base, (row + uint32_t(x)) ^ slot.byte_xor) = picture[size_t(y) * kWidth + size_t(x)];
    }
  }
  REXLOG_INFO("Marker names: player {}'s name is over their head ({:.0f} px of {})", player + 1, slot.used, kWidth);
}

// The lobby's names, asked twice a second (it locks and copies).
const std::u16string& NameOf(int player) {
  using Clock = std::chrono::steady_clock;
  static std::array<std::u16string, 4> names;
  static Clock::time_point last{};
  const auto now = Clock::now();
  if (now - last > std::chrono::milliseconds(500)) {
    last = now;
    const auto players = net::lobby::Players();
    for (size_t p = 0; p < 4; ++p) {
      names[p] = players[p].here ? net::online_menu::NameForCard(players[p].name) : std::u16string();
      // (Spaces around it would push the name off its arrow.)
      while (!names[p].empty() && names[p].back() == u' ') names[p].pop_back();
      while (!names[p].empty() && names[p].front() == u' ') names[p].erase(0, 1);
    }
  }
  return names[size_t(player)];
}

// Player `player`'s name texture ready to draw? (marker = its marker)
Slot* Ready(uint8_t* base, uint32_t marker, int player) {
  using Clock = std::chrono::steady_clock;
  if (!REXCVAR_GET(online_marker_names) || !net::Active()) return nullptr;
  const uint32_t texture = Read32(base, marker + 16);
  Slot& slot = g_slots[size_t(player)];
  if (!texture || slot.texture != texture || !slot.address) return nullptr;
  const std::u16string& name = NameOf(player);
  static std::array<bool, 4> nameless{};
  if (name.empty() != nameless[size_t(player)]) {
    nameless[size_t(player)] = name.empty();
    REXLOG_INFO("Marker names: player {}: {}", player + 1, name.empty() ? "no name known: the number" : "the name again");
  }
  if (name.empty()) return nullptr;
  if (name != slot.shown) ShowName(base, slot, player, name), slot.drawn = Clock::now(), slot.touches = 0;
  // SHOWN FOR SURE (2026-12-29, report: a host saw no names until after the
  // first cutscene, though the log says both were drawn; not reproduced). What
  // fits: the graphics card kept the empty picture until the texture had been
  // out of use for a while. So one pixel changes twice more, 1 and 5 s later:
  // its colour, at opacity 0, which nobody sees, but the texture is sent again.
  if (slot.touches < 2 && Clock::now() - slot.drawn > std::chrono::seconds(slot.touches ? 5 : 1)) {
    ++slot.touches;
    if (auto* memory = rex::system::kernel_memory()) {
      memory->TriggerPhysicalMemoryCallbacks(rex::thread::global_critical_region::AcquireDirect(), slot.address, 4, true,
                                             false);
    }
    *GuestPtr(base, slot.address ^ slot.byte_xor) = Index(slot.touches, 0);
  }
  return slot.used > 0 ? &slot : nullptr;
}

// ON SCREEN the quad stands in the world, facing the camera. A name is much
// wider than the number was, so one near the picture's side would be cut
// off ("WumpaFrui"): slid along itself until it fits. Only the name moves, the
// arrow stays over the head. `foot` = its bottom middle, `along` = the camera's
// right (the marker is built from the camera's own axes).
void KeepInPicture(uint8_t* base, const float along[3], float half, float foot[3]) {
  // The camera the marker's draw uses: *(*(0x8259B190) + 76) + 444, a
  // VectorCamera: +16 the lens (whole angle across, radians), +216 position,
  // +228 direction.
  const uint32_t game = Read32(base, 0x8259B190);
  const uint32_t view = game ? Read32(base, game + 76) : 0;
  const uint32_t camera = view ? Read32(base, view + 444) : 0;
  if (!camera) return;
  float side = 0, ahead = 0;
  for (uint32_t k = 0; k < 3; ++k) {
    const float d = foot[k] - ReadF(base, camera + 216 + 4 * k);
    side += d * along[k];
    ahead += d * ReadF(base, camera + 228 + 4 * k);
  }
  // Half the picture's width at that distance (a wider picture than 16:9 shows
  // more: widescreen.h), with 2 % kept clear.
  const float reach = 0.98f * ahead * std::tan(0.5f * ReadF(base, camera + 16)) * widescreen::Wide() - half;
  if (!(reach > 0)) return;  // (behind the camera, or a name wider than the picture)
  const float shift = std::clamp(side, -reach, reach) - side;
  for (int k = 0; k < 3; ++k) foot[k] += along[k] * shift;
}

}  // namespace

void Register() {
  data_patcher::Register("name textures for the online markers", data_patcher::kCategoryFrontend, "", PatchPackage);
}

void AfterSetUp(PPCContext& ctx, uint8_t* base, uint32_t marker) {
  const uint32_t player = Read32(base, marker + 8);
  if (player >= 4) return;
  if (!g_guest) {
    g_guest = rex::system::kernel_memory()->SystemHeapAlloc(kGuestSize);
    if (!g_guest) return;
    std::memset(GuestPtr(base, g_guest), 0, kGuestSize);
    for (uint32_t i = 0; i < 4; ++i) {
      const uint32_t text = g_guest + kTexts + 32 * i;
      std::memcpy(GuestPtr(base, text), kNames[i], std::strlen(kNames[i]));
      CallGame(__imp__sub_8236ACB8, ctx, base, g_guest + kKeys + 8 * i, text);
    }
  }
  // +16 = our texture, or nothing: Ready() must never take the other
  // player's number, which the original just put there, for a name.
  const uint32_t texture = CallGame(__imp__sub_820D88D0, ctx, base, 4, g_guest + kKeys + 8 * player);
  CallGame(__imp__sub_820D8860, ctx, base, marker + 16, texture);
  Slot& slot = g_slots[player];
  if (!texture) {  // (the front end's set-up at boot: no level's package yet)
    slot = Slot{};
    return;
  }
  // The marker can be set up again while its package stays loaded: then the
  // texture holds the name drawn before, not the empty picture, and what's
  // known about it still holds.
  Slot fresh;
  const bool known = slot.texture == texture && slot.address;
  if (FindPixels(base, texture, known ? slot.address : 0, &fresh)) slot = std::move(fresh);
  else if (!known) slot = Slot{};
}

void BeforeQuad(PPCContext& ctx, uint8_t* base) {
  constexpr uint32_t kBannerCall = 0x8226D8F8;  // return address of the marker's second quad
  if (uint32_t(ctx.lr) != kBannerCall) return;
  const uint32_t marker = ctx.r3.u32, corners = ctx.r4.u32;
  const uint32_t player = Read32(base, marker + 8);
  if (player >= 4) return;
  const Slot* slot = Ready(base, marker, int(player));
  if (!slot) return;

  // The banner's corners, (uv) 0 (0,0), 1 (0,1), 2 (1,0), 3 (1,1): 0 and 2 on
  // the arrow, 1 and 3 at the far end.
  float v[4][3];
  for (uint32_t i = 0; i < 4; ++i)
    for (uint32_t k = 0; k < 3; ++k) v[i][k] = ReadF(base, corners + 12 * i + 4 * k);
  float foot[3], up[3], along[3];  // the arrow's middle; the way up; the reading direction
  for (int k = 0; k < 3; ++k) {
    foot[k] = (v[0][k] + v[2][k]) * 0.5f;
    up[k] = v[1][k] - v[0][k];
    along[k] = v[2][k] - v[0][k];
  }
  const float tall = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
  const float wide = std::sqrt(along[0] * along[0] + along[1] * along[1] + along[2] * along[2]);
  if (!(tall > 0) || !(wide > 0)) return;
  for (int k = 0; k < 3; ++k) up[k] /= tall, along[k] /= wide;

  // How high the name is, as a share of the banner's height (0.6 at first:
  // too big in play). Long names smaller still: no wider than kWidest banner
  // heights, so four players side by side don't cover each other's names.
  constexpr float kShare = 0.45f, kWidest = 2.2f;
  const float shape = slot->used / float(kHeight);  // width / height of the name
  const float high = tall * std::min(kShare, kWidest / shape), half = high * shape * 0.5f;
  // OFF SCREEN (the draw's own test: any bit of +28 but 2) the quad is in canvas
  // units (640 x 480, y up) and `up` points from the screen's edge
  // inward: the name level, its box pushed inward until it clears the
  // arrow, then kept on the screen.
  if (Read32(base, marker + 28) & ~2u) {
    const float inward[2] = {up[0], up[1]};
    const float reach = std::abs(inward[0]) * half + std::abs(inward[1]) * high * 0.5f;
    const float room = widescreen::GameCanvasWidth() * 0.5f - half, room_y = 240.0f - high * 0.5f;
    const float x = 320.0f + std::clamp(foot[0] + inward[0] * reach - 320.0f, -std::max(room, 0.0f), std::max(room, 0.0f));
    const float y = 240.0f + std::clamp(foot[1] + inward[1] * reach - 240.0f, -std::max(room_y, 0.0f), std::max(room_y, 0.0f));
    along[0] = 1, along[1] = along[2] = 0;
    up[0] = up[2] = 0, up[1] = 1;
    foot[0] = x, foot[1] = y - high * 0.5f;
  } else {
    KeepInPicture(base, along, half, foot);
  }
  const uint32_t out = g_guest + kCorners, uvs = g_guest + kUvs;
  const float right = slot->used / float(kWidth);
  for (uint32_t i = 0; i < 4; ++i) {
    const float side = i < 2 ? -half : half, rise = (i & 1) ? high : 0.0f;
    for (uint32_t k = 0; k < 3; ++k) WriteF(base, out + 12 * i + 4 * k, foot[k] + along[k] * side + up[k] * rise);
    WriteF(base, uvs + 8 * i, i < 2 ? 0.0f : right);
    WriteF(base, uvs + 8 * i + 4, (i & 1) ? 1.0f : 0.0f);
  }
  ctx.r4.u64 = out;
  ctx.r5.u64 = uvs;
  // White, with the marker's fade (the arrow keeps the player's colour).
  ctx.r6.u64 = (ctx.r6.u32 & 0xFF000000u) | 0x00FFFFFFu;
  ctx.r7.u64 = Read32(base, marker + 16);
}

void AfterCorner(PPCContext& ctx, uint8_t* base, uint32_t display) {
  using Clock = std::chrono::steady_clock;
  constexpr uint32_t kCoOpState = 0x8259B11C;  // u32 per player: 0 = not in the game
  constexpr uint32_t kDisplayPlayer = 144, kMessage = 16, kButton = 20, kTextShown = 156;
  if (!display || !net::Active() || !REXCVAR_GET(online_marker_names)) return;
  const uint32_t p = Read32(base, display + kDisplayPlayer);
  if (p >= 4) return;

  // Only players who were in this level come BACK: at its start everyone is
  // out until their first join, which is no news. (The corners aren't updated
  // while a level loads: a gap in these calls = a new start.)
  static Clock::time_point last_call{};
  static std::array<bool, 4> shown{}, been_in{};
  const auto now = Clock::now();
  if (now - last_call > std::chrono::seconds(1)) been_in.fill(false);
  last_call = now;
  const bool here = (net::ConnectedMask() >> p) & 1, in = Read32(base, kCoOpState + 4 * p) != 0;
  if (!here) been_in[p] = false;  // (someone else may take the slot)
  else if (in) been_in[p] = true;

  const bool waiting = int(p) != net::LocalSlot() && here && !in && been_in[p];
  if (waiting != shown[p]) {
    shown[p] = waiting;
    REXLOG_INFO("Marker names: player {}'s corner: {}", p + 1, waiting ? "waiting to join back" : "the game's");
  }
  if (!waiting) return;
  const uint32_t message = Read32(base, display + kMessage), button = Read32(base, display + kButton);
  if (!message) return;

  // TR: A player's HUD corner in an online game after they died: stands in for
  // the name when it has no letters the game can write. {0} = 1-4.
  std::u16string name = Printable(NameOf(int(p)));
  if (name.empty()) name = trf(tr(u"Player {0}"), {std::u16string(1, char16_t(u'1' + p))});
  // TR: A player's HUD corner in an online game, under their name: they died and
  // the others wait for them to come back. Short.
  const std::u16string line = tr(u"Waiting to join back");
  // The corner's own setter wrote the drawn string (+156) just now, as it does
  // every frame: ours goes there the same way, borrowed, nothing to free.
  const uint32_t text = scrooby::GuestUtf16(name + u"\n" + line);
  if (!text) return;
  uint8_t* drawn = GuestPtr(base, message + kTextShown);
  drawn[0] = uint8_t(text >> 24), drawn[1] = uint8_t(text >> 16), drawn[2] = uint8_t(text >> 8), drawn[3] = uint8_t(text);
  // (The game fades "Join Game" out after a while: this stays.)
  scrooby::SetVisible(base, message, true);
  scrooby::SetAlpha(ctx, base, message, 255);
  scrooby::SetScale(ctx, base, message, 0.75f);
  // Out to where the player's portrait goes (empty meanwhile): "Join Game" sits
  // further in, and two lines there ran into the message card. The page is
  // laid out for a 640 wide canvas; the picture shows more of it at the sides
  // (853 at 16:9). (The corner's own update resets the move every frame.)
  const int out = int(23.0f + (widescreen::GameCanvasWidth() - 640.0f) * 0.5f);
  scrooby::Call(__imp__sub_82370EE8, ctx, base, message, uint32_t(p % 2 ? out : -out), 0);
  scrooby::SetVisible(base, button, false);
}

}  // namespace marker_names
