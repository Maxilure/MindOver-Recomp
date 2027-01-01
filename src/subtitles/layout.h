// =============================================================================
// subtitles/layout.h -- how a spoken line is cut into what stands on screen
// (findings/63 s.29)
// =============================================================================
//
// THE RULES (from the published guidelines for games and television, sources
// in findings/63 s.29.1): TWO rows at once, the two about
// equally long, the upper one the longer.
//
// THE ROW'S LENGTH (kLettersARow): the guidelines say about 40, which cut or stacked
// 26 English pieces: this game's lines were never written to be read. At 64 (2026-12-26,
// asked for after a playtest) every English piece fits two rows.
//
// A LINE STAYS WHOLE, IN TWO ROWS (2026-12-26, playtest: a line timed by ear as one
// piece in the subtitle editor was cut in two in play, its last words gone too soon to
// read). One that doesn't fit gets smaller letters (subtitles.cpp Fitted), never a third
// row. Only if it would become too small to read is it cut into PAGES shown one after
// the other, where the sentence breathes (its full stops first, then its commas).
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

constexpr int kLettersARow = 64;  // the most (the game; the subtitle editor's warning)

using Measure = std::function<float(std::u16string_view)>;

struct Page {
  std::vector<std::u16string> rows;  // 1 or 2
  // The share of the line that has been spoken when this page begins (0 for
  // the first one): by its letters, which is close enough to the voice.
  float from = 0;
};

// `max_width` = the widest row in `measure`'s units, `max_letters` = its most
// letters; `indent` = room the speaker's name takes in the very first row.
// One "\n" in the text = where the writer wants the second row to begin: kept.
std::vector<Page> Pages(std::u16string_view text, const Measure& measure, float max_width, int max_letters,
                        float indent);

// Plain wrapping into as many rows as it takes (the Options descriptions).
std::vector<std::u16string> Wrap(std::u16string_view text, const Measure& measure, float max_width, float indent);

}  // namespace subtitles::layout
