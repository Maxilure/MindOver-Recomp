// =============================================================================
// mods/game_models.h -- the game's 3D models: reading one, putting another in
// =============================================================================
//
// Shared by the game (model_mods.cpp) and the Mod Kit, like game_pictures.h:
// bytes in, bytes out, no SDK.
//
// HOW THE GAME KEEPS A MODEL (measured over every package: 11,229 fixed ones,
// 139 with bones; Pure3D chunks, data/pure3d.h):
//   0x10000 mesh / 0x10001 mesh with bones
//       name ("CrashShape"), u32 0 / 3, (bones: the skeleton's name), u32 parts
//     0x10020 part = one material: u32 0, the shader's name, then u32: 0 (a
//         list of triangles), format, points, corners, bones, 0, 1, 0, 0
//       0x10005 points, 0x10006 normals, 0x10015 / 0x10016 tangents (along
//           the texture) / binormals, for normal maps: u32 count + 3 floats each
//       0x10007 texture positions: u32 count, u32 channel, 2 floats each
//       0x10008 colours: u32 count, B G R A bytes (the LIGHT on props and
//           scenery: baked in, the game doesn't light them)
//       0x10010 each normal again as one byte
//       0x1000A corners: u32 count + u32 each, three a triangle
//       0x1000B bones: u32 count, 4 bytes a point: places in the PART's bone
//           list, the most important LAST; 0x1000C weights: 3 floats, for the
//           LAST three bytes from the end on; the first byte gets what is left
//       0x1000D the part's bone list
//       0x10003 / 0x10004 box / ball around it
//     0x10003 / 0x10004 the same for all of it
//     0x121305 shapes: one 0x121306 each > 0x10F00: u32 0, "POS\0", u32 count,
//         then u32 point + 3 floats (how far it moves). Water has them (waves),
//         and of all characters only Aku Aku: his smile, frown, angry brows...
//   0x11000 shader: its "TEX" child names the texture.
//
// WHAT GOES IN: a .glb file (binary glTF 2.0, which every 3D program writes):
// shape, normals, texture positions, colours and pictures in one file. Several
// materials become one picture with a field for each. Bones, two ways:
//   * the model's own skeleton, when its joints have the game skeleton's names
//     ("Shoulder_L", "Head"...; the weights are used, the pose must be the
//     original's);
//   * none: each new point takes the bones of the original's nearest point, so
//     a model in the same pose as the original moves like it.
//
// MIRRORED: the game's space is left-handed (its models look towards -Z with
// their left hand at +X), glTF's right-handed (towards +Z): z changes sign on
// the way in and out, and every triangle turns round.
// =============================================================================
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "../data/pure3d.h"
#include "game_pictures.h"

namespace game_models {

using pure3d::Bytes;

constexpr uint32_t kChunkMesh = 0x10000;
constexpr uint32_t kChunkSkinnedMesh = 0x10001;
constexpr uint32_t kChunkShader = 0x11000;

struct Vec3 {
  float x = 0, y = 0, z = 0;
};
struct Point {
  Vec3 position, normal;
  float u = 0, v = 0;
  uint32_t colour = 0xFFFFFFFF;  // 0xAARRGGBB
  int joint[4] = {-1, -1, -1, -1};  // places in Model::joints, -1 = none
  float weight[4] = {};
};
// One object of the file, by its name: a face drawn for one expression is an
// object of its own, and only the fitting one is shown (model_bones.h).
struct Piece {
  std::string name;
  uint32_t first = 0, count = 0;  // its points
};
// A shape key of the file: how far it moves each point it moves. Aku Aku's face
// is made of these (see SHAPES in game_models.cpp), not of bones.
struct Shape {
  std::string name;
  std::vector<std::pair<uint32_t, Vec3>> moves;  // point, how far
};
struct Model {
  std::vector<Piece> pieces;
  std::vector<Shape> shapes;
  std::vector<Point> points;
  std::vector<uint32_t> corners;    // three a triangle
  bool has_colours = false;         // the file had colours of its own
  std::vector<std::string> joints;  // its skeleton's joints, empty = none
  std::vector<Vec3> places;         // where each one is (model_bones.h)
  game_pictures::Picture picture;   // empty = the file had none
};

// A .glb file; false + `error`.
bool ReadGlb(std::span<const uint8_t> file, Model* out, std::string* error);

// What the replacement did, for the log.
struct Report {
  bool fitted = false;  // another size or place: brought to the original's
  float scale = 1;
  bool own_bones = false;     // the model's own skeleton is used
  std::string missing_joint;  // why not: the game's skeleton has no joint of this name
  std::string shader;   // the material it uses now (its texture = the model's picture)
};
// The model into a mesh chunk (its biggest part; the others become empty).
// `joints` = the names in the mesh's skeleton, in order (empty: no bones).
bool Replace(pure3d::Node* mesh, const Model& model, const std::vector<std::string>& joints, Report* report,
             std::string* error);

// A mesh's skeleton ("crash"; "" = none), and a skeleton chunk's joints.
constexpr uint32_t kChunkSkeleton = 0x23000;
std::string SkeletonOf(const pure3d::Node& mesh);
struct Skeleton {
  std::vector<std::string> names;
  std::vector<int> parents;                   // the first joint is its own
  std::vector<std::array<float, 16>> rest;    // in the character's space, points are rows
};
Skeleton SkeletonFrom(const pure3d::Node& skeleton);

// Places on the ORIGINAL character's face that tell its expression: the ends of
// its eyebrows (the points its joints Brow_L / Brow_R move) and its lower lip or chin (Jaw).
// Read before the mesh is replaced. found = it has them.
struct FaceMarks {
  bool found = false;
  Vec3 brow_in[2], brow_out[2], chin;  // brows: left, right
};
FaceMarks MarksOf(const pure3d::Node& mesh, const std::vector<std::string>& joints);

// For model_bones.h: how many points a mesh's biggest part has and the first `points`
// of them as the running game has them (big-endian); one more point, unused.
bool MeshKey(const pure3d::Node& mesh, size_t points, uint32_t* count, uint8_t* key);
void AddUnusedPoint(pure3d::Node* mesh);

// A texture a shader chunk uses ("" = none): "TEX", or "BUMP" = its normal map.
std::string TextureOf(const pure3d::Node& shader, const char* what = "TEX");

// A game mesh as a .glb, to look at or to start from. `pictures[i]` = part i's
// texture as a PNG file (empty = none).
bool WriteGlb(const pure3d::Node& mesh, const std::vector<Bytes>& pictures, Bytes* out);
// Its parts' shader names.
std::vector<std::string> ShadersOf(const pure3d::Node& mesh);

}  // namespace game_models
