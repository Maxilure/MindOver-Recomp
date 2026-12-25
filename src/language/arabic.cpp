// =============================================================================
// language/arabic.cpp -- see arabic.h
// =============================================================================
#include "arabic.h"

#include <algorithm>
#include <cstring>

#include <rex/cvar.h>

#include "language.h"

REXCVAR_DEFINE_BOOL(arabic_digits, false, "CrashMoM",
                    "In Arabic: numbers in Arabic digits (the ones Unicode calls Arabic-Indic, U+0660-0669) instead "
                    "of 0123456789");

namespace arabic {
namespace {

// The letters: base code, its first presentation form, how many forms it has
// (4 = alone, end, start, middle: joins both ways; 2 = alone, end: never joins
// the letter after it; 1 = alone). Unicode keeps each letter's forms together
// in that order (U+FE80-FEF4).
struct Letter {
  char16_t base, first;
  uint8_t forms;
};
constexpr Letter kLetters[] = {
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
constexpr LamAlef kLamAlef[] = {{0x0622, 0xFEF5}, {0x0623, 0xFEF7}, {0x0625, 0xFEF9}, {0x0627, 0xFEFB}};
constexpr char16_t kLam = 0x0644, kTatweel = 0x0640;

const Letter* Find(char16_t c) {
  for (const Letter& l : kLetters)
    if (l.base == c) return &l;
  return nullptr;
}
bool IsMark(char16_t c) { return (c >= 0x064B && c <= 0x065F) || c == 0x0670; }

// What a character is for the reading direction.
enum class Dir : uint8_t { kNeutral, kLeft, kRight };  // kLeft = reads left to right (Latin, digits)
bool IsDigit(char16_t c) { return (c >= u'0' && c <= u'9') || (c >= 0x0660 && c <= 0x0669); }
Dir DirOf(char16_t c) {
  if (IsDigit(c) || (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z')) return Dir::kLeft;
  // (U+00A5-00BE are the font's button pictures: neutral.)
  if ((c >= 0x00C0 && c <= 0x024F && c != 0x00D7 && c != 0x00F7) || (c >= 0x0400 && c <= 0x04FF)) return Dir::kLeft;
  if ((c >= 0x0600 && c <= 0x06FF) || (c >= 0xFB50 && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFF)) return Dir::kRight;
  return Dir::kNeutral;
}
char16_t TurnedRound(char16_t c) {
  switch (c) {
    case u'(': return u')';
    case u')': return u'(';
    case u'<': return u'>';
    case u'>': return u'<';
    case u'[': return u']';
    case u']': return u'[';
    case u'{': return u'}';
    case u'}': return u'{';
    case 0xE140: return 0xE141;  // « » (font_letters.h kLeftQuote / kRightQuote)
    case 0xE141: return 0xE140;
    default: return c;
  }
}

}  // namespace

// Which digits change: not those that are part of something Latin (2026-12-25,
// playtest: the monitor "1: ABC X24Q5" came out with both kinds in one name).
// "Part of" = in one left-to-right stretch with a Latin letter, the same
// stretches VisualOrder makes: "1: ABC X24Q5", "1920 x 1080", "2x", "Xbox 360".
bool ToOwnDigits(std::u16string* text) {
  if (!OwnDigits()) return false;
  bool any = false;
  const size_t n = text->size();
  for (size_t i = 0; i < n;) {
    if (DirOf((*text)[i]) != Dir::kLeft) {
      ++i;
      continue;
    }
    size_t end = i;
    bool latin = false;
    for (; end < n && (*text)[end] != u'\n' && DirOf((*text)[end]) != Dir::kRight; ++end) {
      latin |= DirOf((*text)[end]) == Dir::kLeft && !IsDigit((*text)[end]);
    }
    for (size_t k = i; k < end && !latin; ++k) {
      char16_t& c = (*text)[k];
      if (c >= u'0' && c <= u'9') c = char16_t(kFirstDigit + (c - u'0')), any = true;
    }
    i = end;
  }
  return any;
}

std::u16string InDrawingOrder(const std::u16string& given) {
  std::u16string line = given;
  ToOwnDigits(&line);
  std::vector<Placed> order;
  if (!VisualOrderUnmirrored(line.data(), int(line.size()), &order)) return line;
  std::u16string out;
  for (const Placed& p : order) out += p.as;
  return out;
}

bool OwnDigits() { return Running() && REXCVAR_GET(arabic_digits); }

bool Running() {
  const int i = language::RunningText();
  const auto& texts = language::TextLanguages();
  return i >= 0 && i < int(texts.size()) && std::strcmp(texts[size_t(i)].key, "ar") == 0;
}

std::u16string Shape(const std::u16string& text) {
  // 1. Marks out, lam + alef together.
  struct Item {
    char16_t c = 0;            // the character
    char16_t first = 0;        // its first form (0 = not an Arabic letter)
    uint8_t forms = 0;
  };
  std::vector<Item> items;
  items.reserve(text.size());
  for (char16_t c : text) {
    if (IsMark(c)) continue;
    if (!items.empty() && items.back().c == kLam) {
      const auto* la = std::find_if(std::begin(kLamAlef), std::end(kLamAlef), [c](const LamAlef& l) { return l.alef == c; });
      if (la != std::end(kLamAlef)) {
        items.back() = {char16_t(0), la->first, 2};
        continue;
      }
    }
    const Letter* l = Find(c);
    items.push_back({c, l ? l->first : char16_t(0), l ? l->forms : uint8_t(0)});
  }
  // 2. Each letter's shape from its neighbours. Forms: +0 alone, +1 end,
  //    +2 start, +3 middle.
  auto joins_next = [](const Item& i) { return i.forms == 4 || i.c == kTatweel; };
  auto joins_previous = [](const Item& i) { return i.forms >= 2 || i.c == kTatweel; };
  std::u16string out;
  out.reserve(items.size());
  for (size_t i = 0; i < items.size(); ++i) {
    const Item& it = items[i];
    if (!it.first) {
      out += it.c;
      continue;
    }
    const bool before = i > 0 && joins_next(items[i - 1]) && joins_previous(it);
    const bool after = i + 1 < items.size() && joins_next(it) && joins_previous(items[i + 1]);
    out += char16_t(it.first + (before ? 1 : 0) + (after ? 2 : 0));
  }
  return out;
}

// A small version of Unicode's bidirectional rules, enough for a game's lines
// (the base direction is always right to left):
//   * a stretch from one Latin letter / digit to the next with only neutral
//     characters (spaces, punctuation) between = one left-to-right stretch:
//     "3 / 10", "Mind over Recomp";
//   * a sign that belongs to a number goes with it: "50%", "+3", "#1";
//   * everything else keeps the line's direction, its brackets turned round.
// A line without any Arabic is all left to right (an untranslated text reads
// as it should; in mirror mode without Arabic every line is one of these).
void VisualOrder(const char16_t* line, int count, std::vector<Placed>* out) {
  out->clear();
  out->resize(size_t(count));
  std::vector<Dir> dir(static_cast<size_t>(count));
  bool any_right = false;
  for (int i = 0; i < count; ++i) {
    dir[size_t(i)] = DirOf(line[i]);
    any_right |= dir[size_t(i)] == Dir::kRight;
  }
  for (int i = 0; i < count; ++i) (*out)[size_t(i)] = {i, line[i]};
  if (!any_right) {
    // (The space a line was broken at stays at its end, outside the turn.)
    int n = count;
    while (n > 0 && line[n - 1] == u' ') --n;
    std::reverse(out->begin(), out->begin() + n);
    return;
  }
  for (int i = 0; i < count; ++i) {
    const char16_t c = line[i];
    if (c == u'%' && i > 0 && IsDigit(line[i - 1])) dir[size_t(i)] = Dir::kLeft;
    if ((c == u'+' || c == u'-' || c == u'#' || c == u'$') && i + 1 < count && IsDigit(line[i + 1]) &&
        (i == 0 || dir[size_t(i - 1)] != Dir::kRight)) {
      dir[size_t(i)] = Dir::kLeft;
    }
  }
  for (int i = 0; i < count;) {
    if (dir[size_t(i)] != Dir::kLeft) {
      (*out)[size_t(i)].as = TurnedRound(line[i]);
      ++i;
      continue;
    }
    int last = i;  // the stretch's last left-to-right character
    for (int k = i + 1; k < count && dir[size_t(k)] != Dir::kRight; ++k)
      if (dir[size_t(k)] == Dir::kLeft) last = k;
    std::reverse(out->begin() + i, out->begin() + last + 1);
    i = last + 1;
  }
}

bool VisualOrderUnmirrored(const char16_t* line, int count, std::vector<Placed>* out) {
  if (std::none_of(line, line + count, [](char16_t c) { return DirOf(c) == Dir::kRight; })) return false;
  if (Running()) {
    // An Arabic line: the order for a flipped screen, back to front. (The
    // space it was broken at stays at its end.)
    VisualOrder(line, count, out);
    int n = count;
    while (n > 0 && line[n - 1] == u' ') --n;
    std::reverse(out->begin(), out->begin() + n);
    return true;
  }
  out->clear();
  for (int i = 0; i < count; ++i) out->push_back({i, line[i]});
  for (int i = 0; i < count; ++i) {
    if (DirOf(line[i]) != Dir::kRight) continue;
    int last = i;
    for (int k = i + 1; k < count && DirOf(line[k]) != Dir::kLeft; ++k)
      if (DirOf(line[k]) == Dir::kRight) last = k;
    std::reverse(out->begin() + i, out->begin() + last + 1);
    i = last;
  }
  return true;
}

}  // namespace arabic
