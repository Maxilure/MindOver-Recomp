// =============================================================================
// language/arabic.cpp -- see arabic.h
// =============================================================================
#include "arabic.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <string>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging.h>

#include "language.h"

REXCVAR_DEFINE_BOOL(arabic_digits, false, "CrashMoM",
                    "In Arabic: numbers in Eastern Arabic numerals (U+0660-0669) instead of 0123456789");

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

// VOWEL MARKS (harakat). A letter with its mark(s) is one picture of its own
// (tools/make_arabic_font.py "VOWEL MARKS"), so one code of our own:
//   kMarkedFirst + 0x80 x set + (the shape's code - 0xFE80)
// The sets, in the tool's order (MARK_SETS): the eight marks U+064B-0652 alone
// (tanween fath / damm / kasr, fatha, damma, kasra, shadda, sukun), then a
// shadda with each of the first six.
constexpr char16_t kShadda = 0x0651, kFirstMark = 0x064B, kLastMark = 0x0652;
constexpr int kSetShadda = kShadda - kFirstMark, kSetOnShadda = 8;
constexpr char16_t kShapesFirst = 0xFE80;

// One letter's marks as typed (in either order) -> its set, -1 = none.
int MarkSet(int set, char16_t mark) {
  if (mark < kFirstMark || mark > kLastMark) return set;  // (rare signs: no pictures)
  const int m = mark - kFirstMark;
  if (set < 0) return m;
  if (set == kSetShadda && m < 6) return kSetOnShadda + m;
  if (set < 6 && m == kSetShadda) return kSetOnShadda + set;
  return set;
}

// The marked letters that have a picture: those in both fonts' tables.
const std::set<char16_t>& MarkedPictures() {
  static const std::set<char16_t> codes = [] {
    std::set<char16_t> in_both;
    for (const char* font : {"small", "large"}) {
      std::ifstream table(rex::filesystem::GetExecutableFolder() / "assets" / "fonts" / "arabic" /
                          (std::string(font) + ".txt"));
      std::set<char16_t> here;
      std::string line;
      while (std::getline(table, line)) {
        unsigned code = 0;
        if (std::sscanf(line.c_str(), "%x", &code) == 1 && IsMarkedLetter(char16_t(code))) here.insert(char16_t(code));
      }
      if (std::strcmp(font, "small") == 0) {
        in_both = std::move(here);
      } else {
        std::erase_if(in_both, [&](char16_t c) { return !here.count(c); });
      }
    }
    REXLOG_INFO("Arabic: {} letters with vowel marks have a picture", in_both.size());
    return in_both;
  }();
  return codes;
}

// A shape with its marks: its own code when there is a picture, else with the
// shadda alone (the mark that matters most), else the plain shape.
char16_t WithMarks(char16_t shape, int set) {
  if (set < 0) return shape;
  auto code = [shape](int s) { return char16_t(kMarkedFirst + 0x80 * s + (shape - kShapesFirst)); };
  const std::set<char16_t>& pictures = MarkedPictures();
  if (pictures.count(code(set))) return code(set);
  if (set >= kSetOnShadda && pictures.count(code(kSetShadda))) return code(kSetShadda);
  return shape;
}

// What a character is for the reading direction.
enum class Dir : uint8_t { kNeutral, kLeft, kRight };  // kLeft = reads left to right (Latin, digits)
bool IsDigit(char16_t c) { return (c >= u'0' && c <= u'9') || IsEastern(c); }
// A code of kGameSign / kNumberX -> the plain character it stands for.
char16_t Plain(char16_t c) {
  if (c == kNumberX) return u'x';
  if (c >= kGameSign && c < kGameSign + std::size(kNumberSigns) - 1) return kNumberSigns[c - kGameSign];
  return c;
}
bool IsLatin(char16_t c) { return (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z') || (c >= 0x00C0 && c <= 0x024F); }
Dir DirOf(char16_t c) {
  c = Plain(c);
  if (IsDigit(c) || (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z')) return Dir::kLeft;
  // (U+00A5-00BE are the font's button pictures: neutral.)
  if ((c >= 0x00C0 && c <= 0x024F && c != 0x00D7 && c != 0x00F7) || (c >= 0x0400 && c <= 0x04FF)) return Dir::kLeft;
  if ((c >= 0x0600 && c <= 0x06FF) || (c >= 0xFB50 && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFF) || IsMarkedLetter(c)) {
    return Dir::kRight;
  }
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
    case kGameSign + 15: return kGameSign + 16;  // (the game's own brackets, kNumberSigns)
    case kGameSign + 16: return kGameSign + 15;
    case 0xE140: return 0xE141;  // « » (font_letters.h kLeftQuote / kRightQuote)
    case 0xE141: return 0xE140;
    default: return c;
  }
}

}  // namespace

std::u16string InDrawingOrder(const std::u16string& line) {
  std::vector<Placed> order;
  if (!VisualOrderUnmirrored(line.data(), int(line.size()), &order)) return line;
  std::u16string out;
  for (const Placed& p : order) out += p.as;
  return out;
}

bool Running() {
  const int i = language::RunningText();
  const auto& texts = language::TextLanguages();
  return i >= 0 && i < int(texts.size()) && std::strcmp(texts[size_t(i)].key, "ar") == 0;
}

bool HasArabic(std::u16string_view text) {
  return std::any_of(text.begin(), text.end(), [](char16_t c) { return DirOf(c) == Dir::kRight; });
}

char16_t OwnSign(char16_t c) {
  if (c < u'!' || c > u':' || !Running()) return c;
  for (size_t s = 0; s + 1 < std::size(kNumberSigns); ++s)
    if (c == kNumberSigns[s]) return char16_t(kGameSign + s);
  return c;
}

bool OwnDigits() { return Running() && REXCVAR_GET(arabic_digits); }

std::u16string OnScreen(const std::u16string& text, bool latin_before) {
  if (!Running()) return text;
  std::u16string out = Numbers(text);
  const bool alone = !HasArabic(text);
  bool eastern = OwnDigits();
  if (eastern && alone) {
    // AN ENGLISH TEXT HAS ENGLISH DIGITS, all of them (playtest, 2027-01-01: the
    // copyright screen at the start, in English, with Arabic numbers). One Latin
    // letter anywhere makes it one; the x of "10x" is a sign of the number.
    eastern = !latin_before;
    for (size_t i = 0; i < out.size() && eastern; ++i) eastern = !IsLatin(Plain(out[i])) || out[i] == kNumberX;
  }
  for (size_t i = 0; i < out.size(); ++i) {
    char16_t& c = out[i];
    if (alone && c == kNumberX) c = u'x';
    if (eastern && c >= u'0' && c <= u'9') {
      if (i > 0 && out[i - 1] == u'{') continue;  // "{0}": a place to fill in
      c = char16_t((alone ? kTallDigit : kFirstEastern) + (c - u'0'));
    } else if (alone) {
      c = OwnSign(c);
    }
  }
  return out;
}

std::u16string Numbers(const std::u16string& text) {
  if (!Running()) return text;
  std::u16string out = text;
  bool latin_before = false;  // the word before had Latin letters
  for (size_t i = 0; i < text.size();) {
    if (text[i] == u' ' || text[i] == u'\n') {
      if (text[i] == u'\n') latin_before = false;
      ++i;
      continue;
    }
    size_t end = i;
    while (end < text.size() && text[end] != u' ' && text[end] != u'\n') ++end;
    // Its characters: a number with an x behind it, or a lone x between two numbers?
    size_t letters = 0, digits = 0, arabic = 0, dots = 0;
    for (size_t k = i; k < end; ++k) {
      letters += IsLatin(text[k]);
      digits += IsDigit(text[k]);
      dots += text[k] == u'.' && k + 1 < end && IsDigit(text[k + 1]);
      arabic += DirOf(text[k]) == Dir::kRight;
    }
    const bool lone = end - i == 1 && text[i] == u'x' && i >= 2 && IsDigit(text[i - 2]) && end + 1 < text.size() &&
                      IsDigit(text[end + 1]);
    size_t x = std::u16string::npos;
    if (lone) x = i;
    for (size_t k = i + 1; letters == 1 && k < end; ++k)
      if (text[k] == u'x' && IsDigit(text[k - 1])) x = k;
    if (x != std::u16string::npos) {
      out[x] = kNumberX;
    } else if (!arabic && (letters || dots >= 3 || (latin_before && digits && text[i] != u'('))) {
      for (size_t k = i; k < end; ++k) {
        if (IsDigit(text[k]) && k > i && text[k - 1] == u'{') continue;  // "{0}": a place to fill in
        for (size_t s = 0; s + 1 < std::size(kNumberSigns); ++s)
          if (text[k] == kNumberSigns[s]) out[k] = char16_t(kGameSign + s);
      }
    }
    latin_before = letters && x == std::u16string::npos;
    i = end;
  }
  return out;
}

std::u16string Shape(const std::u16string& typed) {
  const std::u16string text = Numbers(typed);
  // 1. Marks to their letter, lam + alef together (it keeps the lam's marks:
  //    "awwalan" is typed lam, tanween, alef).
  struct Item {
    char16_t c = 0;            // the character
    char16_t first = 0;        // its first form (0 = not an Arabic letter)
    uint8_t forms = 0;
    int marks = -1;            // its vowel marks (MarkSet)
  };
  std::vector<Item> items;
  items.reserve(text.size());
  for (char16_t c : text) {
    if (IsMark(c)) {
      if (!items.empty()) items.back().marks = MarkSet(items.back().marks, c);
      continue;
    }
    if (!items.empty() && items.back().c == kLam) {
      const auto* la = std::find_if(std::begin(kLamAlef), std::end(kLamAlef), [c](const LamAlef& l) { return l.alef == c; });
      if (la != std::end(kLamAlef)) {
        items.back() = {char16_t(0), la->first, 2, items.back().marks};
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
    out += WithMarks(char16_t(it.first + (before ? 1 : 0) + (after ? 2 : 0)), it.marks);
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
