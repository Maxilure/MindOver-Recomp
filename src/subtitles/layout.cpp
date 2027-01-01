// =============================================================================
// subtitles/layout.cpp -- see layout.h
// =============================================================================
#include "subtitles/layout.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace subtitles::layout {
namespace {

// How good a place the end of a word is to stop at.
enum class Stop { kNone, kClause, kSentence, kWriter };

struct Word {
  std::u16string text;
  Stop stop = Stop::kNone;
};

Stop StopOf(const std::u16string& word) {
  // The last letter that isn't a closing quote or bracket.
  size_t n = word.size();
  while (n > 0 && (word[n - 1] == u'"' || word[n - 1] == u'\'' || word[n - 1] == u')' || word[n - 1] == u'\u2019' ||
                   word[n - 1] == u'\u201D')) {
    --n;
  }
  if (n == 0) return Stop::kNone;
  switch (word[n - 1]) {
    case u'.': case u'!': case u'?': case u'\u2026': return Stop::kSentence;
    case u',': case u';': case u':': case u'-': case u'\u2013': case u'\u2014': return Stop::kClause;
    default: return Stop::kNone;
  }
}

std::vector<Word> WordsOf(std::u16string_view text) {
  std::vector<Word> words;
  std::u16string now;
  const auto end = [&] {
    if (!now.empty()) words.push_back({now, StopOf(now)});
    now.clear();
  };
  for (char16_t c : text) {
    if (c == u' ' || c == u'\n') {
      end();
      if (c == u'\n' && !words.empty()) words.back().stop = Stop::kWriter;
    } else {
      now += c;
    }
  }
  end();
  return words;
}

std::u16string Join(const std::vector<Word>& words, size_t from, size_t to) {
  std::u16string out;
  for (size_t i = from; i < to; ++i) {
    if (i > from) out += u' ';
    out += words[i].text;
  }
  return out;
}

constexpr float kNever = std::numeric_limits<float>::infinity();

}  // namespace

std::vector<Page> Pages(std::u16string_view text, const Measure& measure, float max_width, int max_letters,
                        float indent) {
  const std::vector<Word> words = WordsOf(text);
  const size_t n = words.size();
  std::vector<Page> pages;
  if (!n) return pages;

  // THE WRITER'S OWN BREAK (Enter in the subtitle editor), one of them: those are the
  // two rows, whatever would be more even (until 2026-12-26 it was only a hint, and a
  // text that fitted one row lost it). Too wide = a page each: the caller tries smaller
  // letters first (subtitles.cpp Fitted). Several breaks = hints, as before.
  size_t breaks = 0, second = 0;
  for (size_t i = 0; i + 1 < n; ++i)
    if (words[i].stop == Stop::kWriter) ++breaks, second = i + 1;
  if (breaks == 1) {
    std::u16string a = Join(words, 0, second), b = Join(words, second, n);
    if (measure(a) + indent <= max_width && measure(b) <= max_width) return {Page{{std::move(a), std::move(b)}, 0}};
    const float from = float(a.size() + 1) / float(a.size() + 1 + b.size());
    return {Page{{std::move(a)}, 0}, Page{{std::move(b)}, from}};
  }

  // The width of words from..to as one row, or -1 if they don't fit one. (A
  // single word too long for a row stands alone all the same.)
  const auto row = [&](size_t from, size_t to) {
    const std::u16string s = Join(words, from, to);
    const float w = measure(s) + (from == 0 ? indent : 0.0f);
    return (w <= max_width && int(s.size()) <= max_letters) || to - from == 1 ? w : -1.0f;
  };
  // The cost of the page from..to, and where its second row begins (`split`,
  // `to` = one row).
  const auto page_cost = [&](size_t from, size_t to, size_t& split) {
    split = to;
    if (row(from, to) >= 0) return 0.0f;
    float best = kNever;
    for (size_t k = from + 1; k < to; ++k) {
      const float a = row(from, k), b = row(k, to);
      if (a < 0 || b < 0) continue;
      // Even rows, the upper one the longer; a stop at its end is worth a
      // little unevenness, a tiny word ("a", "to") hanging there costs some.
      float cost = 10.0f + 40.0f * std::fabs(a - b) / max_width + (a < b ? 3.0f : 0.0f);
      switch (words[k - 1].stop) {
        case Stop::kWriter: cost -= 40.0f; break;
        case Stop::kSentence: cost -= 12.0f; break;
        case Stop::kClause: cost -= 8.0f; break;
        case Stop::kNone: if (words[k - 1].text.size() <= 2) cost += 4.0f; break;
      }
      if (cost < best) best = cost, split = k;
    }
    return best;
  };

  // The cheapest way to cut the line: best[i] = the first i words. Fewer
  // pages first (each costs 100), then the better places to cut.
  std::vector<float> best(n + 1, kNever);
  std::vector<size_t> before(n + 1, 0), split_at(n + 1, 0);
  best[0] = 0;
  for (size_t to = 1; to <= n; ++to) {
    for (size_t from = 0; from < to; ++from) {
      if (best[from] == kNever) continue;
      size_t split = to;
      float cost = page_cost(from, to, split);
      if (cost == kNever) continue;
      cost += best[from] + 100.0f;
      if (to < n) {
        switch (words[to - 1].stop) {
          case Stop::kWriter: break;
          case Stop::kSentence: cost += 2.0f; break;
          case Stop::kClause: cost += 15.0f; break;
          case Stop::kNone: cost += 130.0f; break;
        }
      }
      // A page of a word or two flashes by.
      if ((from > 0 || to < n) && Join(words, from, to).size() < 14) cost += 40.0f;
      if (cost < best[to]) best[to] = cost, before[to] = from, split_at[to] = split;
    }
  }
  float letters = 0;
  for (size_t to = n; to > 0; to = before[to]) {
    Page p;
    const size_t from = before[to], split = split_at[to];
    p.rows.push_back(Join(words, from, split));
    if (split < to) p.rows.push_back(Join(words, split, to));
    p.from = float(from ? Join(words, 0, from).size() + 1 : 0);
    letters = std::max(letters, float(Join(words, 0, to).size()));
    pages.insert(pages.begin(), std::move(p));
  }
  for (Page& p : pages) p.from /= std::max(letters, 1.0f);
  return pages;
}

std::vector<std::u16string> Wrap(std::u16string_view text, const Measure& measure, float max_width, float indent) {
  std::vector<std::u16string> rows;
  std::u16string now;
  for (const Word& w : WordsOf(text)) {
    const std::u16string with = now.empty() ? w.text : now + u' ' + w.text;
    if (!now.empty() && measure(with) + (rows.empty() ? indent : 0.0f) > max_width) {
      rows.push_back(now);
      now = w.text;
    } else {
      now = with;
    }
    if (w.stop == Stop::kWriter) rows.push_back(now), now.clear();
  }
  if (!now.empty()) rows.push_back(now);
  return rows;
}

}  // namespace subtitles::layout
