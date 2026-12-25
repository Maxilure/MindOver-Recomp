// =============================================================================
// native/guest_picture.h -- a picture of the port's own as a game texture
// =============================================================================
// For the port's own draws in the game's picture (recorder.h AddOwnDraw): the
// renderer's texture cache reads textures from the GAME'S memory, so a picture
// made by the port (the Wii cursor, the subtitles' letters and box) is written
// there once, as an ordinary uncompressed texture.
// =============================================================================
#pragma once

#include <cstdint>

#include "frame.h"

namespace native {

// `rgba`: width x height pixels, R G B A bytes, rows top first, straight alpha.
// The memory is never given back: for pictures made once and kept. False = no
// memory. Main thread.
bool MakeGuestPicture(uint32_t width, uint32_t height, const uint8_t* rgba, GuestTexture* out);

}  // namespace native
