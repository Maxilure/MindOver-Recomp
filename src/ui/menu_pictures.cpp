// =============================================================================
// ui/menu_pictures.cpp -- see menu_pictures.h
// =============================================================================
#include "menu_pictures.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>

#include "../data/pure3d.h"

namespace menu_pictures {
namespace {

constexpr uint32_t kSprite = 0x19005, kImage = 0x19001, kImageData = 0x19002;

// A name field: length byte (with the NUL, rounded up to 4) + the bytes, NUL
// padded (as the game's files have it; players/more_players_markers.cpp).
Bytes NameField(std::string_view name) {
  const size_t length = (name.size() + 1 + 3) & ~size_t(3);
  Bytes out = {uint8_t(length)};
  out.insert(out.end(), name.begin(), name.end());
  out.resize(1 + length, 0);
  return out;
}

Bytes MakeChunk(uint32_t id, const Bytes& data, const Bytes& children) {
  Bytes out;
  pure3d::PutLe32(out, id);
  pure3d::PutLe32(out, uint32_t(12 + data.size()));
  pure3d::PutLe32(out, uint32_t(12 + data.size() + children.size()));
  out.insert(out.end(), data.begin(), data.end());
  out.insert(out.end(), children.begin(), children.end());
  return out;
}

}  // namespace

// MEDIAN CUT: every colour in one box; split the box with the widest spread
// (of R, G, B, A) where half its PIXELS fall on each side, until 255 boxes;
// each box's pixel-weighted average is a palette entry. Entry 0 =
// transparent (pixels with alpha < 4).
Bytes PaletteTga(uint32_t width, uint32_t height, const uint8_t* rgba) {
  const size_t pixels = size_t(width) * height;
  struct Colour {
    uint8_t c[4];
    uint32_t count;
  };
  std::unordered_map<uint32_t, uint32_t> counts;
  for (size_t i = 0; i < pixels; ++i) {
    if (rgba[4 * i + 3] < 4) continue;
    uint32_t key;
    std::memcpy(&key, &rgba[4 * i], 4);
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
  struct Box {
    size_t begin, end;
  };
  std::vector<Box> boxes;
  if (!colours.empty()) boxes.push_back({0, colours.size()});
  while (boxes.size() < 255) {
    int pick = -1, pick_channel = 0, pick_spread = 0;
    for (size_t b = 0; b < boxes.size(); ++b) {
      if (boxes[b].end - boxes[b].begin < 2) continue;
      for (int ch = 0; ch < 4; ++ch) {
        uint8_t lo = 255, hi = 0;
        for (size_t i = boxes[b].begin; i < boxes[b].end; ++i) {
          lo = std::min(lo, colours[i].c[ch]);
          hi = std::max(hi, colours[i].c[ch]);
        }
        if (hi - lo > pick_spread) {
          pick_spread = hi - lo;
          pick = int(b);
          pick_channel = ch;
        }
      }
    }
    if (pick < 0) break;  // every colour has a box of its own
    const Box b = boxes[size_t(pick)];
    std::sort(colours.begin() + long(b.begin), colours.begin() + long(b.end),
              [&](const Colour& x, const Colour& y) { return x.c[pick_channel] < y.c[pick_channel]; });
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
  // The palette (R G B A) and each colour's entry.
  std::array<uint8_t, 256 * 4> palette{};
  std::unordered_map<uint32_t, uint8_t> entry;
  for (size_t b = 0; b < boxes.size(); ++b) {
    uint64_t sum[4] = {}, n = 0;
    for (size_t i = boxes[b].begin; i < boxes[b].end; ++i) {
      for (int ch = 0; ch < 4; ++ch) sum[ch] += uint64_t(colours[i].c[ch]) * colours[i].count;
      n += colours[i].count;
      uint32_t key;
      std::memcpy(&key, colours[i].c, 4);
      entry[key] = uint8_t(b + 1);
    }
    for (int ch = 0; ch < 4; ++ch) palette[(b + 1) * 4 + ch] = uint8_t(n ? sum[ch] / n : 0);
  }
  // The TGA: 18-byte header, 256 x B G R A, then one byte per pixel.
  Bytes tga(18, 0);
  tga[1] = 1;      // a colour map
  tga[2] = 1;      // colour-mapped image
  tga[5] = 0x00;   // map length 256 (u16 LE at 5)
  tga[6] = 0x01;
  tga[7] = 32;     // map entry bits
  tga[12] = uint8_t(width), tga[13] = uint8_t(width >> 8);
  tga[14] = uint8_t(height), tga[15] = uint8_t(height >> 8);
  tga[16] = 8;     // bits per pixel
  tga[17] = 0x20;  // rows top to bottom
  for (int i = 0; i < 256; ++i) {
    tga.push_back(palette[i * 4 + 2]);
    tga.push_back(palette[i * 4 + 1]);
    tga.push_back(palette[i * 4 + 0]);
    tga.push_back(palette[i * 4 + 3]);
  }
  for (size_t i = 0; i < pixels; ++i) {
    if (rgba[4 * i + 3] < 4) {
      tga.push_back(0);
      continue;
    }
    uint32_t key;
    std::memcpy(&key, &rgba[4 * i], 4);
    tga.push_back(entry[key]);
  }
  return tga;
}

Bytes Enlarged(uint32_t width, uint32_t height, const uint8_t* rgba, uint32_t new_width, uint32_t new_height) {
  // Lanczos, 3 lobes: across, then down. Colours weighted by alpha, so a
  // see-through pixel's colour doesn't bleed into its neighbours.
  auto weight = [](float x) {
    x = std::fabs(x);
    if (x < 1e-5f) return 1.0f;
    if (x >= 3.0f) return 0.0f;
    const float p = 3.14159265f * x;
    return 3.0f * std::sin(p) * std::sin(p / 3.0f) / (p * p);
  };
  std::vector<float> from(size_t(width) * height * 4);
  for (size_t i = 0; i < size_t(width) * height; ++i) {
    const float a = float(rgba[4 * i + 3]) / 255.0f;
    for (int c = 0; c < 3; ++c) from[4 * i + size_t(c)] = float(rgba[4 * i + size_t(c)]) * a;
    from[4 * i + 3] = float(rgba[4 * i + 3]);
  }
  auto pass = [&](const std::vector<float>& in, uint32_t n_in, uint32_t n_out, uint32_t lines, size_t step, size_t line,
                  size_t out_step, size_t out_line) {
    std::vector<float> out(size_t(n_out) * lines * 4);
    const float ratio = float(n_in) / float(n_out);
    for (uint32_t o = 0; o < n_out; ++o) {
      const float centre = (float(o) + 0.5f) * ratio - 0.5f;
      const int first = int(std::floor(centre)) - 2;
      float w[6], total = 0;
      for (int k = 0; k < 6; ++k) total += w[k] = weight(centre - float(first + k));
      for (uint32_t l = 0; l < lines; ++l) {
        for (size_t c = 0; c < 4; ++c) {
          float sum = 0;
          for (int k = 0; k < 6; ++k) {
            const size_t i = size_t(std::clamp(first + k, 0, int(n_in) - 1));
            sum += w[k] * in[(i * step + l * line) * 4 + c];
          }
          out[(o * out_step + l * out_line) * 4 + c] = sum / total;
        }
      }
    }
    return out;
  };
  const std::vector<float> wide = pass(from, width, new_width, height, 1, width, 1, new_width);
  const std::vector<float> full = pass(wide, height, new_height, new_width, new_width, 1, new_width, 1);
  Bytes out(size_t(new_width) * new_height * 4);
  for (size_t i = 0; i < size_t(new_width) * new_height; ++i) {
    const float a = std::clamp(full[4 * i + 3], 0.0f, 255.0f);
    for (size_t c = 0; c < 3; ++c) {
      out[4 * i + c] = uint8_t(std::clamp(a > 0.5f ? full[4 * i + c] * 255.0f / a : 0.0f, 0.0f, 255.0f) + 0.5f);
    }
    out[4 * i + 3] = uint8_t(a + 0.5f);
  }
  return out;
}

Bytes Framed(uint32_t width, uint32_t height, const uint8_t* rgba, bool grey) {
  constexpr int kSide = int(kFramedSide);
  constexpr float kRadius = 20.0f, kLine = 1.5f, kRim = 5.0f;  // corners, dark line, light rim (pixels)
  Bytes out = Enlarged(width, height, rgba, kFramedSide, kFramedSide);
  for (int y = 0; y < kSide; ++y) {
    for (int x = 0; x < kSide; ++x) {
      uint8_t* p = &out[size_t(y * kSide + x) * 4];
      float c[3] = {float(p[0]), float(p[1]), float(p[2])};
      if (grey) {
        const float light = 0.30f * c[0] + 0.59f * c[1] + 0.11f * c[2];
        for (float& v : c) v = 62.0f + light * 0.52f;
        c[2] += 8.0f;  // (a touch cool, like the glass)
      }
      // How deep inside the rounded square this pixel is.
      const float half = kSide / 2.0f;
      const float qx = std::fabs(float(x) + 0.5f - half) - (half - kRadius);
      const float qy = std::fabs(float(y) + 0.5f - half) - (half - kRadius);
      const float in = kRadius - (std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f));
      auto step = [](float d) { return std::clamp(d + 0.5f, 0.0f, 1.0f); };  // one pixel wide
      const float line = step(kLine - in), rim = step(kRim - in);
      const float light[3] = {grey ? 205.0f : 236.0f, grey ? 214.0f : 253.0f, grey ? 216.0f : 255.0f};
      for (int k = 0; k < 3; ++k) {
        c[k] += (light[k] - c[k]) * rim;
        c[k] += (30.0f + 15.0f * float(k) - c[k]) * line;
        p[k] = uint8_t(std::clamp(c[k], 0.0f, 255.0f) + 0.5f);
      }
      p[3] = uint8_t(255.0f * step(in) * (1.0f - 0.35f * line) + 0.5f);
    }
  }
  return out;
}

Bytes TgaToRgba(const Bytes& tga, uint32_t* width, uint32_t* height) {
  if (tga.size() < 18) return {};
  const uint32_t w = uint32_t(tga[12] | tga[13] << 8), h = uint32_t(tga[14] | tga[15] << 8);
  const bool palettized = tga[2] == 1 && tga[7] == 32 && tga[16] == 8, plain = tga[2] == 2 && tga[16] == 32;
  const size_t colours = 18 + size_t(tga[0]), entries = size_t(tga[5] | tga[6] << 8);
  const size_t pixels = colours + (palettized ? 4 * entries : 0);
  if ((!palettized && !plain) || !w || !h || tga.size() < pixels + size_t(w) * h * (palettized ? 1 : 4)) return {};
  Bytes out(size_t(w) * h * 4);
  for (uint32_t y = 0; y < h; ++y) {
    const uint32_t row = tga[17] & 0x20 ? y : h - 1 - y;
    for (uint32_t x = 0; x < w; ++x) {
      const size_t i = size_t(row) * w + x;
      const size_t at = palettized ? colours + 4 * std::min<size_t>(tga[pixels + i], entries - 1) : pixels + 4 * i;
      uint8_t* p = &out[(size_t(y) * w + x) * 4];
      p[0] = tga[at + 2], p[1] = tga[at + 1], p[2] = tga[at], p[3] = tga[at + 3];
    }
  }
  *width = w, *height = h;
  return out;
}

Bytes MakeSprite(std::string_view name, uint32_t width, uint32_t height, const Bytes& tga) {
  Bytes image_data;
  pure3d::PutLe32(image_data, uint32_t(tga.size()));
  image_data.insert(image_data.end(), tga.begin(), tga.end());
  Bytes image_fields = NameField(name);
  // Version, size, bits per pixel, palettized, 1, 2: read off the TGA's own
  // header (type 1 = colour-mapped 8-bit, as ours; the titans' HUD portraits
  // are type 2 = 32-bit colour, and their image chunks say 32 / 0).
  const bool palettized = tga.size() < 18 || tga[2] == 1;
  const uint32_t bits = tga.size() < 18 ? 8u : uint32_t(tga[16]);
  for (uint32_t v : {0x36B0u, width, height, bits, palettized ? 1u : 0u, 1u, 2u}) pure3d::PutLe32(image_fields, v);
  // name, u32 640, u32 480, u32 0, u32 0, an EMPTY name (one length byte
  // 0: the game's own sprites have it; a first version wrote a u32 there,
  // everything after it slid 3 bytes and the loader read the image count as
  // 64 MB: the allocator crashed), u32 1 (images), u32 0.
  Bytes sprite_fields = NameField(name);
  for (uint32_t v : {640u, 480u, 0u, 0u}) pure3d::PutLe32(sprite_fields, v);
  sprite_fields.push_back(0);
  for (uint32_t v : {1u, 0u}) pure3d::PutLe32(sprite_fields, v);
  return MakeChunk(kSprite, sprite_fields, MakeChunk(kImage, image_fields, MakeChunk(kImageData, image_data, {})));
}

}  // namespace menu_pictures
