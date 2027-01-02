// =============================================================================
// language/arabic_rules.h -- Arabic letters and reading direction, pure rules
// =============================================================================
//
// The tables and small questions behind language/arabic.h: which shapes a
// letter has, what is a vowel mark, which way a character reads. Nothing here
// knows the game or the SDK, so the MOD KIT (tools/mod_kit, the subtitle
// editor) uses the same file: a line looks the same there as in the game.
// =============================================================================
#pragma once

#include <cstdint>
#include <iterator>

#include "arabic.h"

namespace arabic {

// The letters: base code, its first presentation form, how many forms it has
// (4 = alone, end, start, middle: joins both ways; 2 = alone, end: never joins
// the letter after it; 1 = alone). Unicode keeps each letter's forms together
// in that order (U+FE80-FEF4).
struct Letter {
  char16_t base, first;
  uint8_t forms;
};
inline constexpr Letter kLetters[] = {
    {0x0621, 0xFE80, 1}, {0x0622, 0xFE81, 2}, {0x0623, 0xFE83, 2}, {0x0624, 0xFE85, 2}, {0x0625, 0xFE87, 2},
    {0x0626, 0xFE89, 4}, {0x0627, 0xFE8D, 2}, {0x0628, 0xFE8F, 4}, {0x0629, 0xFE93, 2}, {0x062A, 0xFE95, 4},
    {0x062B, 0xFE99, 4}, {0x062C, 0xFE9D, 4}, {0x062D, 0xFEA1, 4}, {0x062E, 0xFEA5, 4}, {0x062F, 0xFEA9, 2},
    {0x0630, 0xFEAB, 2}, {0x0631, 0xFEAD, 2}, {0x0632, 0xFEAF, 2}, {0x0633, 0xFEB1, 4}, {0x0634, 0xFEB5, 4},
    {0x0635, 0xFEB9, 4}, {0x0636, 0xFEBD, 4}, {0x0637, 0xFEC1, 4}, {0x0638, 0xFEC5, 4}, {0x0639, 0xFEC9, 4},
    {0x063A, 0xFECD, 4}, {0x0641, 0xFED1, 4}, {0x0642, 0xFED5, 4}, {0x0643, 0xFED9, 4}, {0x0644, 0xFEDD, 4},
    {0x0645, 0xFEE1, 4}, {0x0646, 0xFEE5, 4}, {0x0647, 0xFEE9, 4}, {0x0648, 0xFEED, 2}, {0x0649, 0xFEEF, 2},
    {0x064A, 0xFEF1, 4},
};
// LAM + ALEF is always written as one letter (لا): alone, end.
struct LamAlef {
  char16_t alef, first;
};
inline constexpr LamAlef kLamAlef[] = {{0x0622, 0xFEF5}, {0x0623, 0xFEF7}, {0x0625, 0xFEF9}, {0x0627, 0xFEFB}};
constexpr char16_t kLam = 0x0644, kTatweel = 0x0640;

inline const Letter* Find(char16_t c) {
  for (const Letter& l : kLetters)
    if (l.base == c) return &l;
  return nullptr;
}
inline bool IsMark(char16_t c) { return (c >= 0x064B && c <= 0x065F) || c == 0x0670; }

// What a character is for the reading direction.
enum class Dir : uint8_t { kNeutral, kLeft, kRight };  // kLeft = reads left to right (Latin, digits)
inline bool IsDigit(char16_t c) { return (c >= u'0' && c <= u'9') || IsEastern(c); }
// A code of kGameSign / kNumberX -> the plain character it stands for.
inline char16_t Plain(char16_t c) {
  if (c == kNumberX) return u'x';
  if (c >= kGameSign && c < kGameSign + std::size(kNumberSigns) - 1) return kNumberSigns[c - kGameSign];
  return c;
}
inline bool IsLatin(char16_t c) { return (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z') || (c >= 0x00C0 && c <= 0x024F); }
inline Dir DirOf(char16_t c) {
  c = Plain(c);
  if (IsDigit(c) || (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z')) return Dir::kLeft;
  // (U+00A5-00BE are the font's button pictures: neutral.)
  if ((c >= 0x00C0 && c <= 0x024F && c != 0x00D7 && c != 0x00F7) || (c >= 0x0400 && c <= 0x04FF)) return Dir::kLeft;
  if ((c >= 0x0600 && c <= 0x06FF) || (c >= 0xFB50 && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFF) || IsMarkedLetter(c)) {
    return Dir::kRight;
  }
  return Dir::kNeutral;
}
inline char16_t TurnedRound(char16_t c) {
  switch (c) {
    case u'(': return u')';
    case u')': return u'(';
    case u'<': return u'>';
    case u'>': return u'<';
    case u'[': return u']';
    case u']': return u'[';
    case u'{': return u'}';
    case u'}': return u'{';
    case kGameSign + 15: return kGameSign + 16;  // (the game's own brackets, kNumberSigns)
    case kGameSign + 16: return kGameSign + 15;
    case 0xE140: return 0xE141;  // « » (font_letters.h kLeftQuote / kRightQuote)
    case 0xE141: return 0xE140;
    default: return c;
  }
}

}  // namespace arabic
