// =============================================================================
// language/arabic.h -- Arabic writing rules: joined letters, right to left
// =============================================================================
//
// The game knows nothing about Arabic: to it a text is a row of separate
// pictures, first letter leftmost. Two things are missing:
//
//   1. SHAPES. An Arabic letter looks different alone, at the start, in the
//      middle and at the end of a joined group (ب: بـ ـبـ ـب). Shape() turns
//      the letters of a text into Unicode's "presentation forms" (U+FE70-FEFF:
//      one code per shape), which are plain letters to the game. Done once,
//      when a translation is read (texts.cpp). The pictures for them:
//      ui/font_letters.cpp + assets/fonts/arabic (tools/make_arabic_font.py).
//
//   2. DIRECTION. Solved by the MIRROR (ui/mirror.h): menus are
//      flipped as they're drawn, each letter flipped back. The game's own left-to-
//      right layout (line breaks, alignment, boxes) then IS right to left.
//      What's left for us: numbers and Latin words inside a line, which read
//      left to right in Arabic too ("100", "Crash"). VisualOrder() says in
//      which order a line's characters go so that they do after the mirror.
//      It works on one finished LINE: the game breaks lines first, then
//      draws each one, and the port steps in between (mirror.cpp).
// =============================================================================
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace arabic {

// The game runs in Arabic (text_language = "ar"; fixed for the session).
bool Running();

// Numbers are shown in the digits ٠١٢٣٤٥٦٧٨٩ (the setting arabic_digits; takes
// effect at once: the digits are changed as each line is laid out, so every
// number the game makes up follows: counters, dates, percentages).
bool OwnDigits();
constexpr char16_t kFirstDigit = 0x0660;
// A text's digits as shown now (the setting). Those that belong to something in
// Latin letters stay 0-9 ("1: ABC X24Q5", "1920 x 1080"). True = some changed.
bool ToOwnDigits(std::u16string* text);

// Letters -> presentation forms. Vowel marks are dropped (the font has none);
// everything else (Latin, digits, {0}, button pictures) stays as it is.
std::u16string Shape(const std::u16string& text);

// One line as the game stores it (reading order) -> for each place from the
// mirrored start: which character goes there (`from`), and what it is drawn
// as (`as`: brackets turn round in a right-to-left stretch).
struct Placed {
  int from = 0;
  char16_t as = 0;
};
void VisualOrder(const char16_t* line, int count, std::vector<Placed>* out);
// The same for a line that is NOT flipped afterwards: first place = leftmost.
// In Arabic the whole line right to left; in another language only the Arabic
// words in it (the Language row offering "العربية").
// False = nothing to turn (`out` untouched).
bool VisualOrderUnmirrored(const char16_t* line, int count, std::vector<Placed>* out);

// For the lines the PORT draws itself over the picture (subtitles and the
// Options descriptions, the status line; never flipped): one finished line,
// first character = leftmost.
std::u16string InDrawingOrder(const std::u16string& line);
// The same for a line in coloured pieces (any type with .text and .colour).
template <class Row>
Row InDrawingOrder(const Row& row) {
  std::u16string line;
  std::vector<size_t> piece;
  for (size_t i = 0; i < row.size(); ++i)
    for (char16_t c : row[i].text) line += c, piece.push_back(i);
  const bool digits = ToOwnDigits(&line);
  std::vector<Placed> order;
  if (!VisualOrderUnmirrored(line.data(), int(line.size()), &order)) {
    if (!digits) return row;
    for (int i = 0; i < int(line.size()); ++i) order.push_back({i, line[size_t(i)]});
  }
  Row out;
  for (const Placed& p : order) {
    out.push_back(row[piece[size_t(p.from)]]);
    out.back().text = std::u16string(1, p.as);
  }
  return out;
}

}  // namespace arabic
