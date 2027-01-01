// =============================================================================
// world/far_objects.h -- things too small to see aren't drawn
// =============================================================================
//
// WHY (2026-12-28, findings/77 s.5): the game has no simpler versions of far
// objects (no "level of detail"). Everything in the areas around the camera
// is drawn in full until its own distance limit fades it out, a prop two
// pixels tall like the one next to Crash. On a slow processor every draw
// costs.
//
// WHAT: where the game asks "is this object in view?" (sub_822F2AF8), an object whose box would be
// smaller than a few pixels is answered "no". The game then treats it like
// anything out of view: not drawn, and animated on every fourth frame only.
//
//   far_object_pixels   the limit (pixels of a 720p picture; 0 = off)
//
// Nothing is hidden for good: closer by, or larger, it is back at once.
//
// THE WATER'S MIRROR IMAGE (water_reflections) costs a second drawing of the
// scenery around it. The size rule is no help there: everything in it is
// large (30 pieces, all over 64 pixels, at the spot that was measured). So it
// is a setting: 0 = the game's own way of drawing water that mirrors nothing,
// 1 = drawn every second frame and used twice, 2 = every frame (the original).
// =============================================================================
#pragma once

#include <cstdint>

namespace far_objects {

// Is the size rule (or its census) on at all?
bool Active();

// The box (min xyz, max xyz) at guest address `box` on the current camera:
// too small for the picture? Game main thread, while the world is drawn.
bool TooSmall(uint8_t* base, uint32_t box);

// --debug_far_objects: counts the box if the mirror image is being drawn
// (frustum_test.cpp calls it after every test that said "in view").
void CountInReflection(uint8_t* base, uint32_t box);

// Does the view being drawn have a mirror image of its own? (2027-01-01, from a
// playtest: with reflections off the water looked for a picture to mirror, and
// in split screen player 1's water showed where player 2 was.) The water's
// material always reads ONE texture, the context's copy of the picture
// (sub_8242FED8), which other effects and the other players' views write too.
// Where no mirror image was drawn for this view, whatever was left in it came
// out on the water, standing still on the screen while the camera moved. So
// such water is drawn without a reflection (native/recorder.cpp ReadWaterParams).
// One view with reflections on: always true, as the original.
bool MirrorPicture();

}  // namespace far_objects
