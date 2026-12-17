// glass_depth_pass.cpp: see-through character parts (the Stinky's glass
// helmet) drawn as ONE clean surface on every character, not only on the
// titan the player rides. A bug of the original game (findings/61 s.5).
//
// WHAT WAS WRONG
// A Stinky's helmet is a two-sided, alpha-blended dome that also writes depth.
// Drawn in one pass, whether a pixel shows the dome's front, its back, or both
// depends on the ORDER of its triangles: the result is the dome broken into
// triangle patches, the back half smeared over the face inside. Worst in
// cutscenes (close-ups of the Stinky actors), "random" in play.
//
// HOW PURE3D AVOIDS IT, AND WHY ONLY FOR THE PLAYER
// See-through pieces are queued in the TranslucentTraversal (vtable
// 0x8200D658, entry add slot 6 sub_823AD538) together with the context's
// CULL MODE at that moment (entry +92 top 2 bits, from context slot 57). The
// traversal's draw (around 0x823AD370) does a DEPTH-ONLY pass first (colour
// writes off, context slot 58) when that mode is 3, or when the entry's fade
// (+89 / 64) is between 0 and 1. Then the real pass only shows the nearest
// surface: a clean dome.
// The character draw CCharacterObject slot 6 (sub_822AFE80, vtable
// 0x82041734) sets cull mode 3 around its pieces only when the character's
// float +5648 is not 0. That float is written by CCharacterRenderBehaviour's
// Update (sub_821858C0 -> setter sub_822AFC30) from the behaviour's +228/+236:
// the jacked look, 1 on the titan the player rides, 0 on enemies and cutscene
// actors. So the player's Stinky had a clean helmet and every other one did
// not.
//
// HOW WE FOUND IT
// A PDDI trace of one frame: the ridden Stinky's helmet (972 indices, lit
// simple material) was drawn twice (colour write off, then on), the enemy's
// once. TranslucentSort's dump (with +89/+92/+96 added) showed the ridden
// helmet's entry with +92 = C0000000, the enemy's with 0. SetCullMode(3)
// calls came only from 0x822AFF0C.
//
// THE FIX
// Midasm hook CrashMomGlassDepthPass at 0x822AFEE4: r29 holds "+5648 == 0"
// (1 = skip the mode-3 set); we clear it, so every character's see-through
// pieces get the depth-only pass, exactly as the ridden titan's already do.
// --fix_glass_depth_pass=false = the original.

#include <rex/cvar.h>
#include <rex/ppc/context.h>

REXCVAR_DEFINE_BOOL(fix_glass_depth_pass, true, "CrashMoM",
                    "See-through character parts (the Stinky's glass helmet) drawn as one clean surface on "
                    "every character, not only the ridden titan; off = the original");

// 0x822AFEE4 (clrlwi r9,r29,24 / bne -> skip SetCullMode(3)): r29 = 1 when
// the character's +5648 blend is exactly 0.
void CrashMomGlassDepthPass(PPCRegister& r29) {
  if (REXCVAR_GET(fix_glass_depth_pass)) r29.u64 = 0;
}
