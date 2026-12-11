// decomp/skinning.h -- what the characters' skinning (skinning.cpp,
// sub_823ED688) tells the rest of the port.
//
// MEASURING A CHARACTER'S REAL SIZE (2026-12-11, the level-up card,
// ui/level_up_screen.cpp): every skinning call writes the bounding box of the
// piece it just skinned (r6: min xyz, max xyz, in the character's own space,
// its current pose). Between BeginMeasure and EndMeasure every call's box is
// joined into one = the whole character as drawn. (The CRenderObject3D's
// cached box +0xA8 is a loose draw bound: Crash 1.71 units tall, the
// Ratcicle 2.64, while they stand 1.35 and 3.2.) Game thread only.
#pragma once

namespace skinning {
void BeginMeasure();
// false = nothing was skinned meanwhile.
bool EndMeasure(float min[3], float max[3]);
}  // namespace skinning
