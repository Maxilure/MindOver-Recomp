// =============================================================================
// native/line_picture.h -- a line of text drawn as ONE picture
// =============================================================================
// Used for lines with Arabic in them (recorder.cpp HoldLetters; findings/75
// s.7). The game draws a line as one small picture per letter. That is fine
// while letters stand apart, but Arabic letters join, and where two pictures
// meet in the middle of a stroke something always shows: a hairline where
// neither quite covers a pixel, a darker patch where two half see-through
// outlines lie over each other.
//
// So the letters are put together first, pixel by pixel as they are on the
// font's pages, and the whole line is drawn as one rectangle. Where two
// letters' pixels fall on each other the STRONGER one wins (letter over
// outline, outline over nothing): the line gets one outline around all of it.
// Finished lines are kept: a text that doesn't change is put together once.
// =============================================================================
#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "frame.h"

namespace native::line_picture {

constexpr uint32_t kPaletteBytes = 256 * 4;

// What a text's palette says about each of its 256 entries. The game makes one
// per colour, always the same way (measured): entry 0 = nothing, then the
// OUTLINE's colour, more and more opaque, then opaque from the outline's
// colour to the LETTER's.
struct Ramp {
  // (A of both as at full strength: a FADING text's palette has every opacity
  // scaled by the same share, taken out here and kept in `opacity`.)
  std::array<uint8_t, 4> outline{}, letter{};  // A R G B
  uint8_t opacity = 255;  // the whole text's, 255 = not fading
  // 0 = nothing, up to 128 = outline, more and more opaque; up to 255 = from
  // the outline's colour to the letter's.
  std::array<uint8_t, 256> strength{};
};
// False if `palette` (256 colours, bytes A R G B) isn't one of those: a button
// picture in the line has a palette of its own, and must stay as it is.
bool ReadRamp(const uint8_t* palette, Ramp* out);

// The draws of one line (one per font page, all with palettes that passed
// ReadRamp) -> one draw: `out` (its palette = `palette`, to be added to the
// frame's snapshots by the caller) and its 6 vertices, host-order words.
// False = they can't be joined (a scrolling line whose ends are cut or faded,
// letters in several colours, no memory): draw them as they are. Main thread.
bool Join(const std::vector<DrawCommand>& draws, const Frame& frame, uint64_t frame_number, DrawCommand* out,
          std::vector<uint32_t>* vertices, std::array<uint8_t, kPaletteBytes>* palette);

}  // namespace native::line_picture
