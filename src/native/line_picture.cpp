// =============================================================================
// native/line_picture.cpp -- see line_picture.h
// =============================================================================
#include "line_picture.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

#include <rex/graphics/xenos.h>
#include <rex/hash.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../guest_memory.h"
#include "guest.h"

namespace native::line_picture {
namespace {

using rex::graphics::xenos::xe_gpu_texture_fetch_t;

float F(uint32_t word) {
  float f;
  std::memcpy(&f, &word, 4);
  return f;
}
uint32_t W(float f) {
  uint32_t w;
  std::memcpy(&w, &f, 4);
  return w;
}
xe_gpu_texture_fetch_t Fetch(const GuestTexture& t) {
  xe_gpu_texture_fetch_t f{};
  f.dword_0 = t.fetch[0], f.dword_1 = t.fetch[1], f.dword_2 = t.fetch[2];
  f.dword_3 = t.fetch[3], f.dword_4 = t.fetch[4], f.dword_5 = t.fetch[5];
  return f;
}

// One letter: where it is on its page, and where in the line.
struct Letter {
  uint32_t draw;              // which of the line's draws (= font page)
  int page_x, page_y;         // its first texel (that of its lowest x / y corner)
  int step_x, step_y;         // +1, or -1 when it's drawn turned round (ui/mirror.h)
  int width, height;          // texels
  float x, y;                 // that corner, in the line's units
  int at_x = 0, at_y = 0;     // the same in texels from the line's corner
};

// The finished lines, each in memory of its own the renderer reads as a
// texture. A place is used again for another line of its size once the first
// hasn't been drawn for a while; its number (GuestTexture::revision) then
// tells the renderer to load it anew.
struct Place {
  uint32_t address = 0, width = 0, height = 0;
  uint64_t key = 0, last_frame = 0;
  uint32_t revision = 0;
};
std::vector<Place> g_places;
std::unordered_map<uint64_t, size_t> g_by_key;
size_t g_bytes = 0;
uint32_t g_revisions = 0;
constexpr size_t kMostBytes = 6 * 1024 * 1024;
constexpr uint64_t kRest = 4;  // frames a place must be unused before another line may have it

Place* PlaceFor(uint32_t width, uint32_t height, uint64_t frame_number) {
  Place* oldest = nullptr;
  for (Place& p : g_places) {
    if (p.width == width && p.height == height && p.last_frame + kRest < frame_number &&
        (!oldest || p.last_frame < oldest->last_frame)) {
      oldest = &p;
    }
  }
  // (Rather a new one than one drawn in the last ~10 s, while there's room.)
  if ((!oldest || oldest->last_frame + 600 > frame_number) && g_bytes + width * height <= kMostBytes) {
    auto* memory = rex::system::kernel_memory();
    if (const uint32_t address = memory ? memory->SystemHeapAlloc(width * height, 0x1000) : 0) {
      g_bytes += width * height;
      g_places.push_back({address, width, height});
      return &g_places.back();
    }
  }
  return oldest;
}

// A font page's pixels (one byte each, rows top first). Null = not readable.
struct Page {
  const uint8_t* data = nullptr;
  uint32_t row = 0;
  uint32_t order = 0;  // the GPU's byte order within a word: 8 in 16 or 8 in 32 bits
  uint8_t at(int x, int y) const { return data[size_t(y) * row + (uint32_t(x) ^ order)]; }
};
Page PageOf(const GuestTexture& texture) {
  using rex::graphics::xenos::Endian;
  const xe_gpu_texture_fetch_t f = Fetch(texture);
  Page p;
  p.row = ((uint32_t(f.pitch) << 5) + 255) & ~255u;
  p.data = guest::TranslateReadable(uint32_t(f.base_address) << 12, p.row * (f.size_2d.height + 1));
  p.order = f.endianness == Endian::k8in16 ? 1 : f.endianness == Endian::k8in32 ? 3 : 0;
  return p;
}
bool Empty(const Letter& l, const GuestTexture& texture, const Ramp& ramp) {
  const Page page = PageOf(texture);
  if (!page.data) return false;
  for (int y = 0; y < l.height; ++y)
    for (int x = 0; x < l.width; ++x)
      if (ramp.strength[page.at(l.page_x + x * l.step_x, l.page_y + y * l.step_y)]) return false;
  return true;
}

bool Near(float v, float* whole) {
  *whole = std::round(v);
  return std::fabs(v - *whole) < 0.1f;
}

}  // namespace

namespace {
bool WorkOutRamp(const uint8_t* palette, Ramp* out) {
  std::memcpy(out->outline.data(), palette + 4 * 32, 4);
  std::memcpy(out->letter.data(), palette + 4 * 255, 4);
  // A FADING TEXT ("Loading", menus coming and going): the game scales every
  // entry's opacity by the text's. The letters' own entry says how much; the
  // rest is worked out as if it were solid. (Until 2026-12-25 such a palette
  // was refused: the line was drawn letter by letter while it faded, and every
  // overlap of two joined letters showed as a darker line.)
  const int solid = out->letter[0];
  if (palette[0] != 0 || solid < 4) return false;
  out->opacity = uint8_t(solid >= 250 ? 255 : solid);
  auto alpha = [&](int i) {
    return solid >= 250 ? int(palette[4 * i]) : std::min(255, (palette[4 * i] * 255 + solid / 2) / solid);
  };
  out->letter[0] = 255;
  out->outline[0] = uint8_t(alpha(32));
  if ((out->outline[0] == 0 && solid >= 32) || out->outline[0] == 255) return false;
  // How far a rounded opacity can be off, once scaled back up.
  const int rough = solid >= 250 ? 0 : 255 / solid + 1;
  float way[3], length = 0;
  for (int c = 0; c < 3; ++c) {
    way[c] = float(out->letter[size_t(c + 1)]) - float(out->outline[size_t(c + 1)]);
    length += way[c] * way[c];
  }
  if (length < 16.0f) return false;
  int before = 0;
  for (int i = 0; i < 256; ++i) {
    const uint8_t* p = palette + 4 * i;
    float along = 0;
    for (int c = 0; c < 3; ++c) along += (float(p[1 + c]) - float(out->outline[size_t(c + 1)])) * way[c];
    const float t = std::clamp(along / length, 0.0f, 1.0f);
    if (p[0]) {  // (a colour that shows must lie between the two)
      for (int c = 0; c < 3; ++c) {
        if (std::fabs(float(out->outline[size_t(c + 1)]) + t * way[c] - float(p[1 + c])) > 4.0f) return false;
      }
    }
    const int a = alpha(i);
    if (a + rough < 250 && t * std::sqrt(length) > 4.0f) return false;  // half see-through and already the letter's
    const int strength = a < 250 - rough ? a * 128 / 255 : 128 + int(t * 127.0f + 0.5f);
    if (strength + 2 + rough < before) return false;  // (only ever stronger)
    before = std::max(before, strength);
    out->strength[size_t(i)] = uint8_t(strength);
  }
  // Every text's palette has the same steps (measured), only the colours and
  // the opacity differ. A fading one has them rounded, down to a handful: a
  // solid one's are used instead once one has been seen, so the picture put
  // together (and kept) during a fade is as good as any.
  static std::array<uint8_t, 256> steps;
  static bool steps_known = false;
  if (!rough) {
    steps = out->strength, steps_known = true;
  } else if (steps_known) {
    out->strength = steps;
  }
  return true;
}

}  // namespace

// (A line asks for the same few palettes once per font page, every frame: the
// last ones are remembered. Main thread only.)
bool ReadRamp(const uint8_t* palette, Ramp* out) {
  struct Known {
    std::array<uint8_t, kPaletteBytes> palette;
    Ramp ramp;
    bool is_ramp = false, filled = false;
  };
  static std::array<Known, 16> known;
  static size_t next = 0, latest = 0;
  for (size_t i = 0; i < known.size(); ++i) {
    const size_t at = (latest + i) % known.size();
    const Known& k = known[at];
    if (!k.filled || std::memcmp(k.palette.data(), palette, kPaletteBytes) != 0) continue;
    latest = at;
    if (k.is_ramp) *out = k.ramp;
    return k.is_ramp;
  }
  Known& k = known[next];
  latest = next;
  next = (next + 1) % known.size();
  std::memcpy(k.palette.data(), palette, kPaletteBytes);
  k.is_ramp = WorkOutRamp(palette, &k.ramp);
  k.filled = true;
  if (k.is_ramp) *out = k.ramp;
  return k.is_ramp;
}

bool Join(const std::vector<DrawCommand>& draws, const Frame& frame, uint64_t frame_number, DrawCommand* out,
          std::vector<uint32_t>* vertices, std::array<uint8_t, kPaletteBytes>* palette) {
  static std::vector<Letter> letters;
  letters.clear();
  if (draws.empty() || draws.size() > 64) return false;
  const DrawCommand& first = draws.front();
  const uint32_t words = first.layout.stride / 4, uv = first.layout.uv / 4;
  if (first.layout.uv == VertexLayout::kAbsent || first.layout.uv + 8 > first.layout.stride) return false;
  const bool coloured = first.layout.colour != VertexLayout::kAbsent;
  const uint32_t* corner = &frame.vertex_data[first.vertex_offset / 4];
  const uint32_t colour = coloured ? corner[first.layout.colour / 4] : 0;
  Ramp ramp;
  // The line's units per texel. Two: the game draws a cell of 59 or 89 rows a
  // row higher than it is, whatever the letter.
  float unit = 0, unit_y = 0;
  const uint32_t* model = nullptr;  // a letter's 6 vertices: the rectangle copies their order

  // 1. The letters, back from their vertices.
  for (uint32_t n = 0; n < draws.size(); ++n) {
    const DrawCommand& d = draws[n];
    if (d.topology != Topology::kTriangleList || d.index_count || d.mesh || d.vertex_count % 6 || d.fade != first.fade ||
        d.layout.stride != first.layout.stride || d.layout.uv != first.layout.uv ||
        d.layout.colour != first.layout.colour || std::memcmp(d.mvp, first.mvp, sizeof d.mvp) != 0 ||
        std::memcmp(d.tint, first.tint, sizeof d.tint) != 0) {
      return false;
    }
    // (One text = one pair of colours, whatever page.)
    Ramp r;
    if (!ReadRamp(&frame.snapshots[d.palette.snapshot - 1], &r)) return false;
    if (n == 0) ramp = r;
    else if (r.outline != ramp.outline || r.letter != ramp.letter || r.opacity != ramp.opacity) return false;
    const xe_gpu_texture_fetch_t f = Fetch(d.texture);
    if (f.format != rex::graphics::xenos::TextureFormat::k_8 || f.tiled) return false;
    const float page_w = float(f.size_2d.width + 1), page_h = float(f.size_2d.height + 1);
    for (uint32_t q = 0; q < d.vertex_count; q += 6) {
      const uint32_t* v = &frame.vertex_data[d.vertex_offset / 4 + size_t(q) * words];
      float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
      for (int i = 0; i < 6; ++i) {
        const float x = F(v[i * words]), y = F(v[i * words + 1]);
        if (!std::isfinite(x) || !std::isfinite(y)) return false;
        x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
        if (coloured && v[i * words + first.layout.colour / 4] != colour) return false;
      }
      if (x1 - x0 < 1e-3f || y1 - y0 < 1e-3f) continue;
      float u0 = 0, u1 = 0, v0 = 0, v1 = 0;
      for (int i = 0; i < 6; ++i) {
        const float x = F(v[i * words]), y = F(v[i * words + 1]);
        (x - x0 < x1 - x ? u0 : u1) = F(v[i * words + uv]) * page_w;
        (y - y0 < y1 - y ? v0 : v1) = F(v[i * words + uv + 1]) * page_h;
      }
      float a, b, w, h;
      if (!Near(u0, &a) || !Near(v0, &b) || !Near(std::fabs(u1 - u0), &w) || !Near(std::fabs(v1 - v0), &h)) return false;
      if (w < 1 || h < 1 || std::min(a, a + (u1 - u0)) < -0.5f || std::max(a, a + (u1 - u0)) > page_w + 0.5f ||
          std::min(b, b + (v1 - v0)) < -0.5f || std::max(b, b + (v1 - v0)) > page_h + 0.5f) {
        return false;
      }
      // A SPACE is a letter too: a 4-texel empty cell, stretched to whatever
      // width. Nothing to draw, and no measure of anything.
      const bool right = u1 > u0, up = v1 > v0;
      const Letter l{n, int(a) - (right ? 0 : 1), int(b) - (up ? 0 : 1), right ? 1 : -1, up ? 1 : -1, int(w), int(h), x0, y0};
      if (w <= 4 && Empty(l, d.texture, r)) continue;
      const float k = (x1 - x0) / w, ky = (y1 - y0) / h;
      if (unit == 0) unit = k, unit_y = ky, model = v;
      if (std::fabs(k - unit) > 0.004f * unit || std::fabs(ky - unit_y) > 0.004f * unit_y) return false;
      letters.push_back(l);
    }
  }
  if (letters.empty()) return false;

  // 2. Their places in the line, in whole texels (the letters' widths and
  // sides are whole numbers), with one free texel all round.
  float left = 1e30f, low = 1e30f;
  for (const Letter& l : letters) left = std::min(left, l.x), low = std::min(low, l.y);
  int width = 0, height = 0;
  uint64_t key = 0;
  for (Letter& l : letters) {
    float x, y;
    if (!Near((l.x - left) / unit, &x) || !Near((l.y - low) / unit_y, &y)) return false;
    l.at_x = int(x) + 1, l.at_y = int(y) + 1;
    width = std::max(width, l.at_x + l.width + 1), height = std::max(height, l.at_y + l.height + 1);
    const uint32_t what[8] = {draws[l.draw].texture.fetch[1], uint32_t(l.page_x), uint32_t(l.page_y),
                              uint32_t(l.step_x * 2 + l.step_y), uint32_t(l.width), uint32_t(l.height),
                              uint32_t(l.at_x), uint32_t(l.at_y)};
    key = XXH3_64bits_withSeed(what, sizeof what, key);
  }
  if (width > 2048 || height > 128) return false;

  // 3. The picture, unless it's there already.
  Place* place = nullptr;
  if (const auto it = g_by_key.find(key); it != g_by_key.end()) {
    place = &g_places[it->second];
  } else {
    uint32_t w = 256;  // (few sizes, so places can be used again)
    while (w < uint32_t(width)) w *= 2;
    place = PlaceFor(w, height <= 64 ? 64 : height <= 96 ? 96 : 128, frame_number);
    if (!place) return false;
    static std::vector<uint8_t> pixels;
    pixels.assign(size_t(place->width) * place->height, 0);
    for (const Letter& l : letters) {
      const Page page = PageOf(draws[l.draw].texture);
      if (!page.data) return false;
      Ramp r;
      ReadRamp(&frame.snapshots[draws[l.draw].palette.snapshot - 1], &r);
      for (int y = 0; y < l.height; ++y) {
        uint8_t* to = &pixels[size_t(l.at_y + y) * place->width + size_t(l.at_x)];
        for (int x = 0; x < l.width; ++x) {
          to[x] = std::max(to[x], r.strength[page.at(l.page_x + x * l.step_x, l.page_y + y * l.step_y)]);
        }
      }
    }
    std::memcpy(GuestPtr(rex::system::kernel_memory()->virtual_membase(), place->address), pixels.data(), pixels.size());
    if (place->key) g_by_key.erase(place->key);
    place->key = key;
    place->revision = ++g_revisions;
    g_by_key[key] = size_t(place - g_places.data());
  }
  place->last_frame = frame_number;

  // 4. The one draw.
  *out = first;
  xe_gpu_texture_fetch_t f = Fetch(first.texture);
  f.pitch = place->width >> 5;
  f.base_address = place->address >> 12;
  f.endianness = rex::graphics::xenos::Endian::kNone;
  f.size_2d.width = place->width - 1;
  f.size_2d.height = place->height - 1;
  f.mip_min_level = f.mip_max_level = 0;
  f.mip_address = 0;
  f.packed_mips = 0;
  out->texture.fetch = {f.dword_0, f.dword_1, f.dword_2, f.dword_3, f.dword_4, f.dword_5};
  out->texture.revision = place->revision;
  out->vertex_count = 6;
  vertices->assign(model, model + size_t(words) * 6);
  const float x0 = left - unit, x1 = x0 + float(width) * unit, y0 = low - unit_y, y1 = y0 + float(height) * unit_y;
  float mx = 0, my = 0;  // the model letter's middle: which corner each vertex is
  {
    float lx = 1e30f, hx = -1e30f, ly = 1e30f, hy = -1e30f;
    for (int i = 0; i < 6; ++i) {
      const float x = F(model[i * words]), y = F(model[i * words + 1]);
      lx = std::min(lx, x), hx = std::max(hx, x), ly = std::min(ly, y), hy = std::max(hy, y);
    }
    mx = (lx + hx) / 2, my = (ly + hy) / 2;
  }
  for (int i = 0; i < 6; ++i) {
    uint32_t* v = vertices->data() + size_t(i) * words;
    const bool right = F(v[0]) > mx, up = F(v[1]) > my;
    v[0] = W(right ? x1 : x0), v[1] = W(up ? y1 : y0);
    v[uv] = W(right ? float(width) / float(place->width) : 0.0f);
    v[uv + 1] = W(up ? float(height) / float(place->height) : 0.0f);
  }
  for (int i = 0; i < 256; ++i) {
    uint8_t* p = palette->data() + 4 * i;
    const float t = i <= 128 ? 0.0f : float(i - 128) / 127.0f;
    p[0] = uint8_t((i >= 128 ? 255 : i * 255 / 128) * ramp.opacity / 255);
    for (size_t c = 1; c < 4; ++c) {
      p[c] = uint8_t(float(ramp.outline[c]) + t * (float(ramp.letter[c]) - float(ramp.outline[c])) + 0.5f);
    }
  }
  return true;
}

}  // namespace native::line_picture
