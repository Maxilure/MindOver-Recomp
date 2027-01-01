// =============================================================================
// mods/game_pictures.cpp -- see game_pictures.h
// =============================================================================
#include "game_pictures.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../png_writer.h"
#include "../ui/menu_pictures.h"

// stb_image (from the SDK's source tree), private to this file: reads the PNGs.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "stb_image.h"

namespace game_pictures {
namespace {

using pure3d::Node;

constexpr uint32_t kChunkPicture = 0x19001;
constexpr uint32_t kChunkPictureData = 0x19002;

// 0x19001's format field.
constexpr uint32_t kFormatPng = 1;
constexpr uint32_t kFormatTga = 2;

// The fields after a texture's / a picture's name, as u32 numbers.
enum TextureField { kTexWidth = 1, kTexHeight, kTexBits, kTexAlphaBits, kTexSizes, kTexType, kTexFields = 9 };
enum PictureField { kPicWidth = 1, kPicHeight, kPicBits, kPicPalette, kPicAlpha, kPicFormat, kPicFields = 7 };

// Nothing on the disc is larger than 1024; a mod's picture may be, but not absurdly.
constexpr int kLargestSide = 8192;

// ---------------------------------------------------------------------------
// Pictures
// ---------------------------------------------------------------------------

// How much of each source pixel goes into each target pixel, along one side.
// Smaller: the average of the pixels under it. Larger: between the two nearest.
struct Weights {
  struct Part { uint32_t from; float weight; };
  std::vector<std::vector<Part>> of;
};
Weights WeightsFor(uint32_t from, uint32_t to) {
  Weights w;
  w.of.resize(to);
  const double step = double(from) / to;
  for (uint32_t i = 0; i < to; ++i) {
    if (step >= 1.0) {
      const double begin = i * step, end = begin + step;
      for (uint32_t s = uint32_t(begin); s < from && s < end; ++s) {
        const double covered = std::min(end, s + 1.0) - std::max(begin, double(s));
        if (covered > 1e-6) w.of[i].push_back({s, float(covered / step)});
      }
    } else {
      const double at = std::max(0.0, (i + 0.5) * step - 0.5);
      const uint32_t first = std::min(uint32_t(at), from - 1), second = std::min(first + 1, from - 1);
      const float part = float(at - first);
      w.of[i].push_back({first, 1.0f - part});
      w.of[i].push_back({second, part});
    }
  }
  return w;
}

// `width` x `height` pixels from (x, y) on; past the edge the last pixel goes
// on (a sprite's unused margin: nothing dark is blended in at its border).
Picture Cut(const Picture& p, uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
  Picture r{width, height, Bytes(size_t(width) * height * 4)};
  for (uint32_t j = 0; j < height; ++j) {
    for (uint32_t i = 0; i < width; ++i) {
      const size_t from = (size_t(std::min(y + j, p.height - 1)) * p.width + std::min(x + i, p.width - 1)) * 4;
      std::copy_n(&p.rgba[from], 4, &r.rgba[(size_t(j) * width + i) * 4]);
    }
  }
  return r;
}

// A 32-bit TGA like the disc's: no compression, B G R A, rows from the top.
Bytes Tga32(const Picture& p) {
  Bytes out(18);
  out[2] = 2;
  out[12] = uint8_t(p.width);
  out[13] = uint8_t(p.width >> 8);
  out[14] = uint8_t(p.height);
  out[15] = uint8_t(p.height >> 8);
  out[16] = 32;
  out[17] = 0x28;
  out.reserve(18 + p.rgba.size());
  for (size_t i = 0; i < p.rgba.size(); i += 4) {
    out.insert(out.end(), {p.rgba[i + 2], p.rgba[i + 1], p.rgba[i], p.rgba[i + 3]});
  }
  return out;
}

// A DDS picture (DXT1 / DXT3 / DXT5), its first size. Blocks of 4 x 4 pixels:
// 8 bytes of colour (two RGB565 ends + 2 bits a pixel), in DXT3 / 5 after 8
// bytes of see-through (4 bits a pixel / two ends + 3 bits a pixel).
// The disc's DXT pictures are stored BOTTOM ROW FIRST, unlike its PNG and TGA
// ones (seen: the concept art's writing, Crash's face): turned over here, so a
// picture is the right way up everywhere else, and a PNG put in its place too.
bool DecodeDds(std::span<const uint8_t> d, Picture* out) {
  if (d.size() < 128 || std::memcmp(d.data(), "DDS ", 4) != 0) return false;
  const uint32_t height = pure3d::Le32(&d[12]), width = pure3d::Le32(&d[16]);
  const char kind = char(d[87]);  // "DXT1" -> '1'
  if (std::memcmp(&d[84], "DXT", 3) != 0 || (kind != '1' && kind != '3' && kind != '5')) return false;
  if (!width || !height || width > 4096 || height > 4096) return false;
  const size_t block = kind == '1' ? 8 : 16;
  const uint32_t across = (width + 3) / 4, down = (height + 3) / 4;
  if (d.size() < 128 + size_t(across) * down * block) return false;
  *out = {width, height, Bytes(size_t(width) * height * 4)};
  for (uint32_t by = 0; by < down; ++by) {
    for (uint32_t bx = 0; bx < across; ++bx) {
      const uint8_t* p = &d[128 + (size_t(by) * across + bx) * block];
      const uint8_t* c = p + (block - 8);
      const uint32_t c0 = c[0] | c[1] << 8, c1 = c[2] | c[3] << 8, picks = pure3d::Le32(c + 4);
      uint8_t colours[4][4] = {};
      const auto wide = [](uint32_t v, uint8_t* o) {
        const uint32_t r = v >> 11, g = v >> 5 & 63, b = v & 31;
        o[0] = uint8_t(r << 3 | r >> 2);
        o[1] = uint8_t(g << 2 | g >> 4);
        o[2] = uint8_t(b << 3 | b >> 2);
        o[3] = 255;
      };
      wide(c0, colours[0]);
      wide(c1, colours[1]);
      const bool four = c0 > c1 || kind != '1';
      for (int i = 0; i < 3; ++i) {
        const int a = colours[0][i], b = colours[1][i];
        colours[2][i] = uint8_t(four ? (2 * a + b) / 3 : (a + b) / 2);
        colours[3][i] = uint8_t(four ? (a + 2 * b) / 3 : 0);
      }
      colours[2][3] = 255;
      colours[3][3] = four ? 255 : 0;
      uint8_t alphas[8] = {p[0], p[1]};  // DXT5's
      for (int i = 1; i < 7; ++i) {
        if (p[0] > p[1]) alphas[i + 1] = uint8_t(((7 - i) * p[0] + i * p[1]) / 7);
        else alphas[i + 1] = i < 5 ? uint8_t(((5 - i) * p[0] + i * p[1]) / 5) : uint8_t(i == 5 ? 0 : 255);
      }
      uint64_t alpha_picks = 0;
      for (int i = 0; i < 6; ++i) alpha_picks |= uint64_t(p[2 + i]) << (8 * i);
      for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t x = bx * 4 + i % 4, y = by * 4 + i / 4;
        if (x >= width || y >= height) continue;
        uint8_t* o = &out->rgba[(size_t(height - 1 - y) * width + x) * 4];
        std::memcpy(o, colours[picks >> (2 * i) & 3], 4);
        if (kind == '3') o[3] = uint8_t((p[i / 2] >> (i % 2 * 4) & 15) * 17);
        if (kind == '5') o[3] = alphas[alpha_picks >> (3 * i) & 7];
      }
    }
  }
  return true;
}

// Any of the disc's picture files.
bool DecodeAny(std::span<const uint8_t> file, Picture* out) {
  std::string error;
  if (file.size() > 8 && file[0] == 0x89) return DecodePng(file, out, &error);
  if (DecodeDds(file, out)) return true;
  const Bytes tga(file.begin(), file.end());
  out->rgba = menu_pictures::TgaToRgba(tga, &out->width, &out->height);
  return !out->rgba.empty();
}

// ---------------------------------------------------------------------------
// The chunks
// ---------------------------------------------------------------------------

bool Has(const Node& n, uint32_t fields) { return n.data.size() >= pure3d::NameEnd(n) + 4 * size_t(fields); }
uint32_t Field(const Node& n, uint32_t i) { return pure3d::NodeLe32(n, pure3d::NameEnd(n) + 4 * size_t(i)); }
void SetField(Node& n, uint32_t i, uint32_t v) { pure3d::SetNodeLe32(n, pure3d::NameEnd(n) + 4 * size_t(i), v); }

void SetFile(Node& picture, const Bytes& file) {
  Node data;
  data.id = kChunkPictureData;
  pure3d::PutLe32(data.data, uint32_t(file.size()));
  data.data.insert(data.data.end(), file.begin(), file.end());
  picture.children.assign(1, std::move(data));
}

// A 3D texture: one PNG per size.
bool ReplaceTexture(Node& t, const Picture& whole, bool own_size) {
  if (!Has(t, kTexFields) || t.children.empty()) return false;
  for (const Node& c : t.children) {
    if (c.id != kChunkPicture || !Has(c, kPicFields)) return false;
  }
  const uint32_t width = own_size ? whole.width : Field(t, kTexWidth);
  const uint32_t height = own_size ? whole.height : Field(t, kTexHeight);
  if (!width || !height || width > 4096 || height > 4096) return false;
  const bool alpha = Field(t, kTexAlphaBits) != 0;
  // How many sizes: a plain colour texture keeps its number, a palette one its
  // single size (the original's look: findings/17), a DXT one gets them all down
  // to 8 pixels, like the disc's plain ones.
  uint32_t sizes = uint32_t(t.children.size());
  if (Field(t, kTexType) > 1 || own_size) {
    sizes = 1;
    for (uint32_t side = std::min(width, height); side > 8; side /= 2) ++sizes;
  }
  const std::string stem = WithoutExtension(pure3d::NodeName(t));
  Node model = t.children[0];
  Picture now = Resized(whole, width, height);
  std::vector<Node> made;
  for (uint32_t i = 0; i < sizes; ++i) {
    const bool had = i < t.children.size();
    Node p = had ? t.children[i] : model;
    const uint32_t w = had && i && !own_size ? Field(p, kPicWidth) : std::max(1u, width >> i);
    const uint32_t h = had && i && !own_size ? Field(p, kPicHeight) : std::max(1u, height >> i);
    if (!w || !h || w > width || h > height) return false;
    now = Resized(now, w, h);  // each from the one before: half its size
    if (!had) pure3d::SetNodeName(p, stem + "_" + std::to_string(i) + ".png");
    SetField(p, kPicWidth, w);
    SetField(p, kPicHeight, h);
    SetField(p, kPicBits, alpha ? 32 : 24);
    SetField(p, kPicPalette, 0);
    SetField(p, kPicAlpha, alpha ? 1 : 0);
    SetField(p, kPicFormat, kFormatPng);
    SetFile(p, EncodePng(now.rgba.data(), w, h, size_t(w) * 4, alpha));
    made.push_back(std::move(p));
  }
  t.children = std::move(made);
  SetField(t, kTexWidth, width);
  SetField(t, kTexHeight, height);
  SetField(t, kTexBits, alpha ? 32 : 24);
  SetField(t, kTexAlphaBits, alpha ? 8 : 0);
  SetField(t, kTexSizes, sizes);
  SetField(t, kTexType, 0);
  return true;
}

// How a sprite's pieces make its picture.
struct Layout {
  uint32_t width = 0, height = 0;  // the whole picture
  std::vector<uint32_t> w, h;      // each piece
  size_t columns = 0;              // pieces per row
};
bool LayoutOf(const Node& s, Layout* l) {
  const size_t count = s.children.size();
  // After the name: 640, 480, the empty name's single byte, then four numbers.
  const size_t at = pure3d::NameEnd(s) + 9;
  if (!count || s.data.size() < at + 16) return false;
  std::vector<uint32_t>&w = l->w, &h = l->h;
  w.resize(count);
  h.resize(count);
  for (size_t i = 0; i < count; ++i) {
    const Node& c = s.children[i];
    if (c.id != kChunkPicture || !Has(c, kPicFields)) return false;
    w[i] = Field(c, kPicWidth);
    h[i] = Field(c, kPicHeight);
    if (!w[i] || !h[i]) return false;
  }
  uint32_t &width = l->width, &height = l->height;
  width = pure3d::NodeLe32(s, at);
  height = pure3d::NodeLe32(s, at + 4);
  if (!width || !height) {
    if (count != 1) return false;
    width = w[0];
    height = h[0];
  }
  if (width > 4096 || height > 4096) return false;
  // Pieces per row: the smallest number that makes a clean grid at least as big
  // as the picture (every row the same widths, every piece of a row one height).
  size_t& columns = l->columns;
  for (size_t k = 1; k <= count && !columns; ++k) {
    if (count % k) continue;
    uint64_t across = 0, down = 0;
    bool grid = true;
    for (size_t i = 0; i < count; ++i) {
      grid = grid && w[i] == w[i % k] && h[i] == h[i - i % k];
      if (i < k) across += w[i];
      if (i % k == 0) down += h[i];
    }
    if (grid && across >= width && down >= height) columns = k;
  }
  return columns != 0;
}

// A menu / HUD picture: one TGA per piece.
bool ReplaceSprite(Node& s, const Picture& whole) {
  Layout l;
  if (!LayoutOf(s, &l)) return false;
  const Picture sized = Resized(whole, l.width, l.height);
  uint32_t x = 0, y = 0;
  for (size_t i = 0; i < l.w.size(); ++i) {
    if (i && i % l.columns == 0) {
      x = 0;
      y += l.h[i - 1];
    }
    Node& p = s.children[i];
    const Picture piece = Cut(sized, x, y, l.w[i], l.h[i]);
    x += l.w[i];
    const bool palette = Field(p, kPicPalette) != 0;
    SetField(p, kPicBits, palette ? 8 : 32);
    SetField(p, kPicPalette, palette ? 1 : 0);
    SetField(p, kPicAlpha, 1);
    SetField(p, kPicFormat, kFormatTga);
    SetFile(p, palette ? menu_pictures::PaletteTga(piece.width, piece.height, piece.rgba.data()) : Tga32(piece));
  }
  return true;
}

}  // namespace

bool DecodePng(std::span<const uint8_t> png, Picture* out, std::string* error) {
  int w = 0, h = 0, n = 0;
  if (!stbi_info_from_memory(png.data(), int(png.size()), &w, &h, &n)) {
    *error = "isn't a PNG picture that can be read";
    return false;
  }
  if (w < 1 || h < 1 || w > kLargestSide || h > kLargestSide) {
    *error = "is " + std::to_string(w) + " x " + std::to_string(h) + " pixels: more than " +
             std::to_string(kLargestSide) + " isn't supported";
    return false;
  }
  stbi_uc* rgba = stbi_load_from_memory(png.data(), int(png.size()), &w, &h, &n, 4);
  if (!rgba) {
    *error = "is a damaged PNG";
    return false;
  }
  out->width = uint32_t(w);
  out->height = uint32_t(h);
  out->rgba.assign(rgba, rgba + size_t(w) * size_t(h) * 4);
  stbi_image_free(rgba);
  return true;
}

// The picture at another size. A see-through pixel's colour counts little, so
// no hidden black creeps into an outline; it still counts a bit, so a wholly
// see-through area keeps its colour.
Picture Resized(const Picture& p, uint32_t width, uint32_t height) {
  if (p.width == width && p.height == height) return p;
  const Weights across = WeightsFor(p.width, width), down = WeightsFor(p.height, height);
  // Across first, into floats: colour x weight, alpha.
  std::vector<float> rows(size_t(width) * p.height * 4);
  for (uint32_t y = 0; y < p.height; ++y) {
    for (uint32_t x = 0; x < width; ++x) {
      float* out = &rows[(size_t(y) * width + x) * 4];
      for (const auto& part : across.of[x]) {
        const uint8_t* in = &p.rgba[(size_t(y) * p.width + part.from) * 4];
        const float solid = part.weight * (float(in[3]) + 1.0f);
        for (int c = 0; c < 3; ++c) out[c] += solid * in[c];
        out[3] += solid;
      }
    }
  }
  Picture r{width, height, Bytes(size_t(width) * height * 4)};
  for (uint32_t y = 0; y < height; ++y) {
    for (uint32_t x = 0; x < width; ++x) {
      float sum[4] = {};
      for (const auto& part : down.of[y]) {
        const float* in = &rows[(size_t(part.from) * width + x) * 4];
        for (int c = 0; c < 4; ++c) sum[c] += part.weight * in[c];
      }
      uint8_t* out = &r.rgba[(size_t(y) * width + x) * 4];
      for (int c = 0; c < 3; ++c) out[c] = uint8_t(std::clamp(sum[c] / sum[3] + 0.5f, 0.0f, 255.0f));
      out[3] = uint8_t(std::clamp(sum[3] - 1.0f + 0.5f, 0.0f, 255.0f));
    }
  }
  return r;
}

bool Describe(const Node& t, Info* out) {
  out->name = std::string(pure3d::NodeName(t));
  out->sprite = t.id == pure3d::kChunkSprite;
  if (out->sprite) {
    Layout l;
    if (!LayoutOf(t, &l)) return false;
    out->width = l.width;
    out->height = l.height;
    out->alpha = true;
    out->few_colours = Field(t.children[0], kPicPalette) != 0;
    return true;
  }
  if (t.id != kChunkTexture || !Has(t, kTexFields) || t.children.empty()) return false;
  out->width = Field(t, kTexWidth);
  out->height = Field(t, kTexHeight);
  out->alpha = Field(t, kTexAlphaBits) != 0;
  return out->width && out->height;
}

bool Read(const Node& t, Picture* out) {
  if (t.children.empty()) return false;
  if (t.id != pure3d::kChunkSprite) return DecodeAny(FileOf(t.children[0]), out);
  Layout l;
  if (!LayoutOf(t, &l)) return false;
  *out = {l.width, l.height, Bytes(size_t(l.width) * l.height * 4)};
  uint32_t x = 0, y = 0;
  for (size_t i = 0; i < l.w.size(); ++i) {
    if (i && i % l.columns == 0) {
      x = 0;
      y += l.h[i - 1];
    }
    Picture piece;
    if (!DecodeAny(FileOf(t.children[i]), &piece)) return false;
    for (uint32_t j = 0; j < piece.height && y + j < l.height; ++j) {
      if (x >= l.width) break;
      const size_t row = std::min(piece.width, l.width - x) * size_t(4);
      std::copy_n(&piece.rgba[size_t(j) * piece.width * 4], row, &out->rgba[(size_t(y + j) * l.width + x) * 4]);
    }
    x += l.w[i];
  }
  return true;
}

bool Replace(Node* t, const Picture& picture, bool own_size) {
  return t->id == kChunkTexture ? ReplaceTexture(*t, picture, own_size) : ReplaceSprite(*t, picture);
}

// The picture FILE inside a texture's / sprite's n-th picture.
std::span<const uint8_t> FileOf(const Node& picture) {
  if (picture.children.empty() || picture.children[0].id != kChunkPictureData) return {};
  const Bytes& d = picture.children[0].data;
  if (d.size() < 4) return {};
  return {d.data() + 4, std::min<size_t>(pure3d::Le32(d.data()), d.size() - 4)};
}
std::string PictureId(std::span<const uint8_t> file) {
  uint64_t h = 0xCBF29CE484222325ull;
  for (const uint8_t b : file) h = (h ^ b) * 0x100000001B3ull;
  char text[20];
  std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(h));
  return text;
}

std::string WithoutExtension(std::string_view name) { return std::string(name.substr(0, name.rfind('.'))); }

void ParseFileName(std::string_view file, std::string* key, std::string* id) {
  *key = std::string(file.substr(file.rfind('/') + 1));  // (npos + 1 = 0: no folder)
  for (char& c : *key) {
    if (c >= 'A' && c <= 'Z') c = char(c + ('a' - 'A'));
  }
  if (key->ends_with(".png")) key->resize(key->size() - 4);
  id->clear();
  // "@" + exactly 16 hex digits; any other @ is part of the name.
  const size_t mark = key->rfind('@');
  if (mark == std::string::npos || key->size() - mark != 17 ||
      key->find_first_not_of("0123456789abcdef", mark + 1) != std::string::npos) {
    return;
  }
  *id = key->substr(mark + 1);
  key->resize(mark);
}

}  // namespace game_pictures
