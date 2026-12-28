// =============================================================================
// world/load_slices.h -- loading the next area without a dip in the frame rate
// =============================================================================
//
// WHAT THE GAME DOES. Walking into a new area makes the game load the areas
// next to it (models, textures, animations). That work is a cooperative task (a
// fiber, findings/05) run on the MAIN THREAD, a slice in every frame: after
// each piece it reads, the loader (sub_82354C88) looks at the clock and gives
// way once its slice has lasted long enough. How long is a fixed number set by
// sub_8227CDD0: 5000 microseconds in play, 20000 on a loading screen.
//
// WHAT GOES WRONG. 5 ms was 15 % of the console's 33 ms frame. At 270 fps a
// frame needs 3.5 ms, so each frame of the loading takes 9: the frame rate
// drops to about 110 for half a second at every border between two areas
// (findings/77 section 7).
//
// THE FIX. The slice keeps its SHARE of the frame instead of its length: 5 ms
// x (frame time / 33.3 ms). The loading then needs as many seconds as it does
// at the original 30 fps, never more, spread over more frames. At 30 fps and
// below nothing changes. Loading screens, menus, cutscenes and a player standing
// in an area that isn't loaded yet keep the game's own numbers.
//
// Flag: load_slices_by_frame_rate (default on; off = the original's 5 ms).
// =============================================================================
#pragma once

namespace load_slices {
void Install();  // the frame-end listener that measures the frames
}  // namespace load_slices
