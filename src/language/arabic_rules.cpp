// =============================================================================
// language/arabic_rules.cpp -- the order a line's characters are drawn in
// =============================================================================
// (VisualOrder is declared in arabic.h. In a file of its own so that the Mod
// Kit can build it without the SDK: arabic_rules.h.)
#include "arabic_rules.h"

#include <algorithm>

namespace arabic {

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

}  // namespace arabic
