// =============================================================================
// mods/model_bones.h -- a mod's character keeps its own proportions
// =============================================================================
//
// THE PROBLEM. The game's animations are made for the game's bodies: long
// arms and short legs for Crash. A model whose skeleton has other lengths
// (game_models.h: its joints have the game's names, wherever they are) would
// be pulled into that shape.
//
// WHAT IS DONE. Every frame the game gives the skinning (decomp/skinning.cpp) one
// matrix per joint, "rest pose -> now". Before a mod's model is bent, those are
// worked out again from the root on:
//   * each joint TURNS exactly as the animation says;
//   * it sits at the end of the MODEL'S bone, not the game's;
//   * what an animation moves on top of that (a bouncing hip, a stretched knee)
//     is kept, in proportion to the two bones' lengths;
//   * the hips stand higher or lower by the ratio of the two hip heights, so
//     the feet stay on the ground.
// Only the picture changes: where the character is, what it hits and what it
// can reach stay the game's.
//
// FACES. The game's characters make faces with their bones; a drawn face can't.
// So the ORIGINAL face is measured in every pose, on the points its jaw and brow
// joints move (game_models.h MarksOf), seen from its head:
//   open    how far the chin has dropped, compared with how far this character
//           opens its mouth when it talks (Coco: a sixth of Crash)
//   raise   how far the eyebrows went up (or down)
//   tilt    how far their inner ends went up more than the outer ones: up =
//           worried, down = angry
// The model carries its drawn faces as objects of the .glb named
//   <group> <expression>          "face angry", "eyes worried", "mouth open"
// and of each group the one whose expression is nearest is shown. The names and
// where they stand are in kExpressions (model_bones.cpp): neutral talk open shout
// annoyed angry worried sad surprised shocked, and blink (now and then, for a
// moment). A group is only compared in what its faces differ in: "mouth" faces
// without a brow word don't care about the brows. The others are folded into a
// single point, which draws nothing.
//
// WHICH MESH IS IT? The skinning sees only points: a mesh is known by their
// number and its first few points, compared bit by bit. model_mods.cpp gives two
// meshes that would look alike (the same model on two skeletons) different numbers.
// =============================================================================
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "../data/pure3d.h"
#include "game_models.h"

namespace model_bones {

// A mesh of a mod with bones of its own lengths, as it is in the game's file.
// `mesh` gets a few unused points if it would look like another one. False:
// the model stands exactly on the game's joints and has no faces, nothing to do.
bool Register(pure3d::Node* mesh, const game_models::Model& model, const game_models::Skeleton& skeleton,
              const game_models::FaceMarks& marks);

// The matrices to bend a mesh with, instead of the game's: null = the game's
// (any mesh of the game's own). `points` = its rest points, `matrices` = 64
// bytes a joint, both as the game has them. Game thread; valid until the next call.
const uint8_t* MatricesFor(uint32_t count, const uint8_t* points, const uint8_t* matrices);
// After it was bent: folds the faces that aren't shown. `out` = its points now.
void HideFaces(uint32_t count, const uint8_t* points, const uint8_t* matrices, uint8_t* out);

}  // namespace model_bones
