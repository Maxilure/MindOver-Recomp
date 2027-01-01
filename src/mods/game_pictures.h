// =============================================================================
// mods/game_pictures.h -- the game's textures: reading one, putting another in
// =============================================================================
//
// Shared by the game (texture_mods.cpp: a mod's pictures while it runs) and
// the Mod Kit (tools/mod_kit: showing the originals, checking a mod), so what
// the kit says is what the game does. No game, no SDK needed here: bytes in,
// bytes out.
//
// HOW THE GAME KEEPS ITS TEXTURES (measured over all 1,102 packages, .p3d =
// Pure3D chunks, data/pure3d.h). Only at the top level of a file, or in fonts:
//   0x19000 texture (the 3D world, characters, effects)
//       name, u32 version 14000, width, height, bits per pixel, alpha bits,
//       number of sizes, type (0 colour, 1 palette, 4... DXT), 0, 0
//     0x19001 picture, one per size: full, half, quarter ... 8 pixels
//         name ("crate_1.png"), u32 14000, width, height, bits, palette?,
//         alpha?, format (1 PNG, 2 TGA, 6 / 8 / 10 DXT1 / 3 / 5)
//       0x19002 u32 size + the whole picture FILE
//   0x19005 sprite (menus and HUD)
//       name, u32 640, 480, an empty name (one 0 byte), u32 the picture's real
//       width, height, number of pieces, u32 1 (width, height 0 = one piece
//       used whole)
//     0x19001 picture, one per PIECE: the console wants power-of-two sizes, so
//       a 404 x 52 picture is a row of 256 + 128 + 32 x 64 pieces; rows from
//       the top, the unused right and bottom edges are left over
//
// WHAT GOES IN: the mod's picture resized to the ORIGINAL's size (the console's
// 512 MB stay enough, and the game's own code needs no change), its smaller
// sizes made here, as the file format the game reads best:
//   textures: PNG, like four fifths of the disc's. Palette and DXT originals
//     become plain colour too.
//   sprites: TGA, 256 colours or 32 bits as the original.
// A texture without see-through parts stays without: its material wouldn't
// draw them. Fonts (0x22000) are left alone: the port builds letters and button
// pictures into them (ui/font_letters.h, input/prompt_icons.h).
// =============================================================================
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "../data/pure3d.h"

namespace game_pictures {

using pure3d::Bytes;

constexpr uint32_t kChunkTexture = 0x19000;  // (a sprite: pure3d::kChunkSprite)

struct Picture {
  uint32_t width = 0, height = 0;
  Bytes rgba;  // rows from the top
};

// A mod's PNG; false + `error` ("is a damaged PNG").
bool DecodePng(std::span<const uint8_t> png, Picture* out, std::string* error);
// At another size (texture_mods.h: a mod's picture is brought to the original's).
Picture Resized(const Picture& p, uint32_t width, uint32_t height);

// A texture's or sprite's facts and its picture at full size, a sprite's pieces
// put together. False = built in a way not known.
struct Info {
  bool sprite = false;
  std::string name;               // "sp_crateBounce.tga"
  uint32_t width = 0, height = 0;
  bool alpha = false;             // it has see-through parts
  bool few_colours = false;       // stays a 256-colour picture (menus, HUD)
};
bool Describe(const pure3d::Node& texture, Info* out);
bool Read(const pure3d::Node& texture, Picture* out);

// The mod's picture into a texture / sprite; false = it stays as it was.
// `own_size` = a texture takes the picture's size (a model's picture: its sides
// must be 8, 16 ... 1024), else the picture is brought to the original's.
bool Replace(pure3d::Node* texture, const Picture& picture, bool own_size = false);

// The picture FILE inside a texture's / sprite's n-th picture chunk.
std::span<const uint8_t> FileOf(const pure3d::Node& picture);
// The id of a picture file's bytes (FNV-1a, 64 bits), 16 hex digits. A
// texture's id = its FIRST picture file's.
std::string PictureId(std::span<const uint8_t> file);

// "textures/crates/Crate@0123456789abcdef.png" -> "crate" + the id ("" = none).
void ParseFileName(std::string_view file, std::string* key, std::string* id);
std::string WithoutExtension(std::string_view name);

}  // namespace game_pictures
