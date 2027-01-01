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
#include <string_view>
#include <vector>

namespace arabic {

// The game runs in Arabic (text_language = "ar"; fixed for the session).
bool Running();

// THE DIGITS NUMBERS ARE SHOWN IN (Options -> Language -> Numerals, the setting
// arabic_digits): 0123456789 ("Western Arabic numerals") or U+0660-0669
// ("Eastern Arabic numerals"). Takes effect at once: digits are changed as a
// line is laid out (OnScreen), so every number the game makes up follows.
// (A first version existed for a day, 2026-12-25; back on 2027-01-01.)
bool OwnDigits();
constexpr char16_t kFirstEastern = 0x0660;  // in an Arabic line
constexpr char16_t kTallDigit = 0xF7F0;     // a number on its own: as tall as the game's digits
constexpr bool IsEastern(char16_t c) {
  return (c >= kFirstEastern && c < kFirstEastern + 10) || (c >= kTallDigit && c < kTallDigit + 10);
}

// A letter with vowel marks (harakat) is one character of ours, one picture
// (arabic.cpp MarkSet; the pictures: tools/make_arabic_font.py).
constexpr char16_t kMarkedFirst = 0xF000, kMarkedLast = 0xF6FF;
constexpr bool IsMarkedLetter(char16_t c) { return c >= kMarkedFirst && c <= kMarkedLast; }

// NUMBERS IN ARABIC. While the game runs in Arabic its digits and the signs
// around them (kNumberSigns) are the game's own, scaled and raised to the
// Arabic line (font_letters.cpp FitNumber). A word with Latin letters in it
// ("H25T7", "Xbox 360") keeps the game's own, which match those letters: they
// stay in the font under codes of ours, kGameSign + their place in the list.
// And the x of "10x" / "1920 x 1080" is a sign too: kNumberX.
constexpr char16_t kNumberSigns[] = u"0123456789%/:.!()+-,";
constexpr char16_t kGameSign = 0xF7C0, kNumberX = 0xF7E0;
// A text on its way to the screen -> the same with those codes put in (only in
// Arabic; "{0}" left alone; doing it twice changes nothing).
std::u16string Numbers(const std::u16string& text);
// A NUMBER ON ITS OWN ("2,567", "4/9", "4:3": no Arabic in the text) has no
// Arabic line to fit: all its digits and signs keep the game's size (2026-12-26,
// playtest: the HUD's counters looked shrunk, with a full-size comma between
// raised digits). OwnSign: a digit or sign -> its code of ours; anything else,
// and everything while the game isn't in Arabic, stays as it is.
bool HasArabic(std::u16string_view text);
char16_t OwnSign(char16_t c);
// A whole text as it goes to the screen: its digits and signs under the codes
// above, in the digits chosen. Those that belong to something in Latin letters
// stay 0-9 whatever is chosen: "X24Q5", "Xbox 360", an address (192.168.1.2),
// and every number in a text that is English. `latin_before`: this is the rest
// of a longer text, and what came before it had Latin letters.
// (Only while the game runs in Arabic; doing it twice changes nothing.)
std::u16string OnScreen(const std::u16string& text, bool latin_before = false);

// Letters -> presentation forms, with their vowel marks where there is a
// picture for the pair (else without); everything else (Latin, digits, {0}, button pictures) stays as it is.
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
  std::vector<Placed> order;
  if (!VisualOrderUnmirrored(line.data(), int(line.size()), &order)) return row;
  Row out;
  for (const Placed& p : order) {
    out.push_back(row[piece[size_t(p.from)]]);
    out.back().text = std::u16string(1, p.as);
  }
  return out;
}

}  // namespace arabic
