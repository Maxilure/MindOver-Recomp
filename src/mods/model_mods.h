// =============================================================================
// mods/model_mods.h -- a mod's 3D models in place of the game's
// =============================================================================
//
//   models/<mesh>.glb     replaces the game's mesh of that name ("CrashShape")
//                         in every file that has one, and the picture its
//                         material shows, if the model brings one
//
// How a model goes in, and what is asked of it: game_models.h. Runs in the
// same step as the mods' textures and before them (texture_mods.cpp), so a mod
// can still give the texture in textures/.
// =============================================================================
#pragma once

#include <string>

#include "../data/pure3d.h"

namespace model_mods {

// Lists the mods' models. True = there are some. Before data_patcher::Install().
bool Register();

// One .p3d file of the game: true + `patched` if a model went in.
bool Patch(const std::string& file_name, const pure3d::Bytes& original, pure3d::Bytes* patched);

}  // namespace model_mods
