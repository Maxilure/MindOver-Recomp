// =============================================================================
// subtitles/layout.h -- how a spoken line is cut into what stands on screen
// (findings/63 s.29)
// =============================================================================
//
// THE RULES (from the published guidelines for games and television, sources
// in findings/63 s.29.1): at most TWO rows at once, about 40 letters a row, a
// longer line cut into PAGES shown one after the other (never a paragraph),
// cut where the sentence breathes (its full stops first, then its commas),
// and the two rows of a page about equally long, the upper one the longer.
//
// Text only: the letters' widths come in through `measure`, so this file knows
// neither the font nor the screen, and can be run over every shipped line.
// =============================================================================
#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace subtitles::layout {

using Measure = std::function<float(std::u16string_view)>;

struct Page {
  std::vector<std::u16string> rows;  // 1 or 2
  // The share of the line that has been spoken when this page begins (0 for
  // the first one): by its letters, which is close enough to the voice.
  float from = 0;
};

// `max_width` = the widest row in `measure`'s units, `max_letters` = its most
// letters; `indent` = room the speaker's name takes in the very first row.
// "\n" in the text = a place where the writer wants a new row or page.
std::vector<Page> Pages(std::u16string_view text, const Measure& measure, float max_width, int max_letters,
                        float indent);

// Plain wrapping into as many rows as it takes (the Options descriptions).
std::vector<std::u16string> Wrap(std::u16string_view text, const Measure& measure, float max_width, float indent);

}  // namespace subtitles::layout
