// =============================================================================
// ui/marquee.cpp -- see marquee.h
// =============================================================================
#include "marquee.h"
#include "../input/prompt_icons.h"
#include "hud_scale.h"
#include "mirror.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "../guest_memory.h"
#include "../native/guest.h"

namespace marquee {
namespace {

using Clock = std::chrono::steady_clock;

// THE TIMELINE of one round (seconds; speed in the caller's units per
// second: the menus' 640 x 480 canvas units, ~1.5 screen pixels each at 720p).
constexpr double kHoldStart = 1.6;  // the start is read first
constexpr double kSpeed = 45.0;     // ~a word a second: readable, not sluggish
constexpr double kHoldEnd = 1.2;    // the end is read too
constexpr double kFade = 0.35;      // out at the end, in at the start
constexpr double kLineSeconds = 1.1;  // UP AND DOWN: the time a line takes to scroll past
// A text not drawn for this long (its screen closed, a page turned) starts
// again from its beginning when it shows again.
constexpr double kForgetAfter = 0.3;
// Fits within this much (0.5 %) don't scroll (measuring noise).
constexpr float kSlack = 1.005f;

struct Text {
  float width = 0, room = 0;  // as Fit got them
  Clock::time_point start{};   // the round's clock (restarted on changes)
  Clock::time_point last_drawn{};
  Clock::time_point last_fit{};  // the caller's last Fit
  bool drawn_once = false;
  // Measured from the game's own vertices (unshifted), any units:
  float full_min = 0, full_max = 0;   // the whole text's left / right, last draw
  float first_offset = 0;             // first batch's left - the whole text's left, last draw
  bool measured = false;
  // This draw (wrapper -> batches):
  float cur_min = 0, cur_max = 0, cur_first_min = 0;
  int batches = 0;
  bool logged = false;
  // UP AND DOWN (FitLines): the line count wanted, the words' id; from the
  // last draw (unshifted): each line's middle y in drawing order of the lines
  // (sorted along the page: first line first), a glyph's height, the first
  // glyph's middle y (the anchor: the page may move between frames).
  bool vertical = false;
  int max_lines = 0;
  uint64_t content = 0;
  std::vector<float> lines, cur_lines;
  float glyph_h = 0, cur_glyph_h = 0;
  float first_y = 0, cur_first_y = 0;
  float cur_line_ref = 0;  // this draw's first batch's line (VS c7.y)
  bool y_down = true;  // the lines go down the page as y grows
  // COLOURED LABELS (TintLabels): the colours, top line first; per line
  // (keyed by its transform's y, VS c7.y) the labels' inner edge from the
  // last draw, and this draw's glyph left / right edges per line.
  bool labels = false;
  std::vector<uint32_t> label_colours;
  uint32_t label_rest = 0;  // the other letters' colour (0 = leave them)
  int label_glyphs = 3;       // how many letters the label has
  bool label_right = false;   // it stands at the line's right end (right to left)
  struct Line {
    int key = 0;       // its transform's y
    float edge = 0;    // the label's inner edge (its right one; right to left: its left one)
    float shift = 0;   // right to left: how far the line moves to end where the widest does
  };
  std::vector<Line> label_lines;  // last draw, top first
  struct Glyph {
    float x0 = 0, x1 = 0;
    bool picture = false;
  };
  std::map<int, std::vector<Glyph>> cur_glyphs;
  uint32_t letters = 0;  // TintLetters: the letters' colour (0 = not that mode)
};

std::mutex g_mutex;
std::unordered_map<uint32_t, Text> g_texts;
// The text drawing right now (its wrapper is running), or null. Read by the
// renderer hooks on every batch: kept separate from the map's lock.
std::atomic<Text*> g_active{nullptr};
std::atomic<uint32_t> g_active_text{0};
uint8_t g_justify = 0;  // the active text's justification byte
uint8_t g_drawn_justify = 0;  // the same of whatever text is drawn (DrawnJustify)

// The open batch (between BeginPrims and EndPrims of the active text).
struct Batch {
  bool open = false;
  uint32_t vertices = 0, stride = 0, count = 0, prim_type = 0;
  int uv = -1, colour = -1;
  float line_y = 0, scale_y = 0;  // UP AND DOWN: the transform's y translation and y scale (VS c7.y, c5.y)
  bool picture = false;  // TintLetters / TintLabels: a page of button pictures (left alone)
} g_batch;

float LoadF(const uint8_t* base, uint32_t a) {
  uint32_t v = native::guest::Load32(base, a);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
void StoreF(uint8_t* base, uint32_t a, float f) {
  uint32_t v;
  std::memcpy(&v, &f, 4);
  uint8_t* p = GuestPtr(base, a);
  p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
}

// Where the round is: scroll position 0..1 and the fade (alpha factor).
void Timeline(double t, double scroll_seconds, float* position, float* alpha) {
  const double round = kFade + kHoldStart + scroll_seconds + kHoldEnd + kFade;
  // The very first round starts already faded in.
  double local = std::fmod(t + kFade, round);
  *position = 0, *alpha = 1;
  if (local < kFade) {
    *alpha = float(local / kFade);
    return;
  }
  local -= kFade;
  if (local < kHoldStart) return;
  local -= kHoldStart;
  if (local < scroll_seconds) {
    *position = float(local / scroll_seconds);
    return;
  }
  local -= scroll_seconds;
  *position = 1;
  if (local < kHoldEnd) return;
  local -= kHoldEnd;
  *alpha = float(std::clamp(1.0 - local / kFade, 0.0, 1.0));
}

}  // namespace

void Fit(uint32_t text, float width, float room) {
  if (!text) return;
  std::lock_guard lock(g_mutex);
  if (!(width > room * kSlack) || room <= 0) {
    if (g_texts.erase(text)) REXLOG_DEBUG("Marquee: text {:08X} fits again", text);
    return;
  }
  Text& t = g_texts[text];
  t.last_fit = Clock::now();
  if (std::fabs(t.width - width) > 0.5f || std::fabs(t.room - room) > 0.5f) {
    // New words or a new box: from the start.
    t.width = width, t.room = room;
    t.start = Clock::now();
    t.measured = false;
    REXLOG_INFO("Marquee: text {:08X} scrolls ({:.0f} wide, room {:.0f})", text, width, room);
  }
}

void FitLines(uint32_t text, int max_lines, uint64_t content) {
  if (!text || max_lines <= 0) return;
  std::lock_guard lock(g_mutex);
  Text& t = g_texts[text];
  t.last_fit = Clock::now();
  if (!t.vertical || t.max_lines != max_lines || t.content != content) {
    t.vertical = true;
    t.max_lines = max_lines;
    t.content = content;
    t.start = Clock::now();
    t.measured = false;
    t.lines.clear();
  }
}

void TintLabels(uint32_t text, const std::vector<uint32_t>& colours, uint32_t rest, int glyphs, bool right) {
  if (!text) return;
  std::lock_guard lock(g_mutex);
  if (colours.empty()) {
    const auto it = g_texts.find(text);
    if (it != g_texts.end() && it->second.labels) g_texts.erase(it);
    return;
  }
  Text& t = g_texts[text];
  t.labels = true;
  t.last_fit = Clock::now();
  t.label_colours = colours;
  t.label_rest = rest;
  t.label_glyphs = std::max(1, glyphs);
  t.label_right = right;
}

void TintLetters(uint32_t text, uint32_t colour) {
  if (!text) return;
  std::lock_guard lock(g_mutex);
  if (!colour) {
    const auto it = g_texts.find(text);
    if (it != g_texts.end() && it->second.letters) g_texts.erase(it);
    return;
  }
  Text& t = g_texts[text];
  t.letters = colour;
  t.last_fit = Clock::now();
}

uint8_t DrawnJustify() { return g_drawn_justify; }

double OnePassSeconds(float width, float room) {
  if (!(width > room * kSlack) || room <= 0) return 0;
  return kHoldStart + (width - room) / kSpeed + kHoldEnd;
}

void Stop(uint32_t text) {
  std::lock_guard lock(g_mutex);
  g_texts.erase(text);
}

void OnBeginPrims(uint8_t* base, uint32_t xn_context, uint32_t prim_type, uint32_t material) {
  if (!g_active.load(std::memory_order_relaxed)) return;
  g_batch = {};
  // TintLetters / TintLabels: which page this batch draws (the simple material's
  // xnTexture, guest.h kSimpleTexture): a page of button pictures stays.
  if (const Text* a = g_active.load(std::memory_order_relaxed); (a->letters || a->labels) && material) {
    g_batch.picture = prompt_icons::IsPicturePage(native::guest::Load32(base, material + native::guest::shader::kSimpleTexture));
  }
  const uint32_t stream = native::guest::Load32(base, xn_context + native::guest::context::kPrimStream);
  if (!stream) return;
  const uint32_t vertices = native::guest::Load32(base, stream + native::guest::stream::kPosition);
  const uint32_t stride = native::guest::Load32(base, stream + native::guest::stream::kStride);
  const uint32_t count = native::guest::Load32(base, stream + native::guest::stream::kCount);
  if (!vertices || stride < 12 || stride > 252 || !count || count > 4096) return;
  auto offset_of = [&](uint32_t field) {
    const uint32_t p = native::guest::Load32(base, stream + field);
    return p > vertices && p - vertices < stride ? int(p - vertices) : -1;
  };
  g_batch.open = true;
  g_batch.vertices = vertices, g_batch.stride = stride, g_batch.count = count;
  g_batch.prim_type = prim_type;
  g_batch.uv = offset_of(native::guest::stream::kUv);
  g_batch.colour = offset_of(native::guest::stream::kColour);
  // UP AND DOWN: a text's glyphs come in its own units (each line at y 0..30)
  // and its LINE goes in the transform: every line (in one batch per font
  // page) gets its own MVP, a line lower = c7.y down by one line's height
  // (read 2026-10-30: c5.y 0.0042 per unit, c7.y -0.2437 / -0.3688 / -0.4938
  // = 30 units a line). The MVP's y scale + translation turn the glyphs'
  // y into one "text space" for every line.
  if (g_active.load(std::memory_order_relaxed)->vertical || g_active.load(std::memory_order_relaxed)->labels) {
    const uint32_t device = native::guest::Load32(base, xn_context + native::guest::context::kDevice);
    if (device) {
      g_batch.scale_y = LoadF(base, device + native::guest::device::VsConstant(5) + 4);
      g_batch.line_y = LoadF(base, device + native::guest::device::VsConstant(7) + 4);
    }
  }
}

// UP AND DOWN: one batch of a FitLines text. Every glyph (3 or 4 vertices)
// has a middle y; glyphs within half a glyph's height share a line.
void OnEndPrimsLines(uint8_t* base, Text* t, const Batch& b) {
  const bool list = b.prim_type == 0 && b.count % 3 == 0;
  const bool quads = b.prim_type == 1 && b.count % 4 == 0;
  if (!list && !quads) return;
  const uint32_t group = list ? 3 : 4;
  auto y_at = [&](uint32_t v) { return b.vertices + v * b.stride + 4; };  // y = second float
  if (!(std::fabs(b.scale_y) > 1e-9f)) return;
  // This batch's line, in the text's units from the draw's first batch.
  if (t->batches == 0) t->cur_line_ref = b.line_y;
  const float off = (b.line_y - t->cur_line_ref) / b.scale_y;
  // 1. Measured (as the game laid it out): the lines' middles, a glyph's height.
  for (uint32_t g0 = 0; g0 < b.count; g0 += group) {
    float lo = 1e30f, hi = -1e30f;
    for (uint32_t v = g0; v < g0 + group; ++v) {
      const float y = LoadF(base, y_at(v));
      if (!std::isfinite(y)) return;
      lo = std::min(lo, y), hi = std::max(hi, y);
    }
    const float mid = (lo + hi) / 2 + off, h = hi - lo;
    if (t->batches == 0 && g0 == 0) t->cur_first_y = mid;
    t->cur_glyph_h = std::max(t->cur_glyph_h, h);
    bool known = false;
    for (float l : t->cur_lines) known = known || std::fabs(l - mid) < std::max(h, 1e-6f) * 0.5f;
    if (!known) t->cur_lines.push_back(mid);
  }
  ++t->batches;
  // 2. Last draw's lines: more than wanted? Then the window = the first
  //    max_lines lines (a little room above and below), and the text moves
  //    up through it.
  const int n = int(t->lines.size());
  if (!t->measured || n <= t->max_lines || t->glyph_h <= 0) return;
  const float anchor = t->cur_first_y - t->first_y;  // the page moved by this since the last draw
  const float dir = t->y_down ? 1.0f : -1.0f;        // down the page
  const float pad = t->glyph_h * 0.6f;
  const float top = t->lines[0] + anchor - dir * pad;
  const float bottom = t->lines[size_t(t->max_lines - 1)] + anchor + dir * pad;
  const float lo = std::min(top, bottom), hi = std::max(top, bottom);
  const float distance = std::fabs(t->lines[size_t(n - 1)] - t->lines[size_t(t->max_lines - 1)]);
  const double now = std::chrono::duration<double>(Clock::now() - t->start).count();
  float position, alpha;
  Timeline(now, (n - t->max_lines) * kLineSeconds, &position, &alpha);
  const float shift = -dir * position * distance;  // up the page
  // 3. Each glyph: moved, cut at the window (its v moved alike), faded.
  for (uint32_t g0 = 0; g0 < b.count; g0 += group) {
    float gy0 = 1e30f, gy1 = -1e30f, gv0 = 0, gv1 = 0;
    for (uint32_t v = g0; v < g0 + group; ++v) {
      const float y = LoadF(base, y_at(v));
      const float tv = b.uv >= 0 ? LoadF(base, b.vertices + v * b.stride + b.uv + 4) : 0;
      if (y < gy0) gy0 = y, gv0 = tv;
      if (y > gy1) gy1 = y, gv1 = tv;
    }
    const float dvdy = gy1 > gy0 ? (gv1 - gv0) / (gy1 - gy0) : 0;
    for (uint32_t v = g0; v < g0 + group; ++v) {
      const float y = LoadF(base, y_at(v)) + off + shift;  // (text space)
      const float clamped = std::clamp(y, lo, hi);
      StoreF(base, y_at(v), clamped - off);
      const uint32_t uv = b.vertices + v * b.stride + uint32_t(b.uv) + 4;
      if (b.uv >= 0 && clamped != y) StoreF(base, uv, LoadF(base, uv) + (clamped - y) * dvdy);
      if (b.colour >= 0 && alpha < 1) {
        uint8_t* a = GuestPtr(base, b.vertices + v * b.stride + uint32_t(b.colour));  // ARGB: A first
        a[0] = uint8_t(std::lround(a[0] * alpha));
      }
    }
  }
}

// COLOURED LABELS: one batch. Every line has its own transform (VS c7.y,
// see UP AND DOWN), so the glyphs' own x within a line are comparable across
// the line's batches (text pages and button-picture pages). Recorded for the
// next draw; coloured with the last draw's measurement.
void OnEndPrimsLabels(uint8_t* base, Text* t, const Batch& b) {
  const bool list = b.prim_type == 0 && b.count % 3 == 0;
  const bool quads = b.prim_type == 1 && b.count % 4 == 0;
  if (!list && !quads) return;
  const uint32_t group = list ? 3 : 4;
  const int key = int(std::lround(b.line_y * 10000.0f));
  ++t->batches;
  // Last draw's line with this key: its colour and the label's inner edge (the
  // middle of its last letter: half a unit past it is still the label).
  int index = -1;
  Text::Line line;
  for (size_t i = 0; i < t->label_lines.size(); ++i) {
    if (std::abs(t->label_lines[i].key - key) <= 2) index = int(i), line = t->label_lines[i];
  }
  // The glyphs' left / right, measured for the next draw (as the game placed
  // them), then the letters coloured: a page of letters is a page that isn't
  // one of button pictures (prompt_icons::IsPicturePage). (Before 2026-12-25 it
  // was a page that held part of the label. A word whose letters came from
  // other pages stayed white, and with a longer label pictures were tinted.)
  auto& glyphs = t->cur_glyphs[key];
  const size_t first = glyphs.size();
  for (uint32_t g0 = 0; g0 < b.count; g0 += group) {
    float x0 = 1e30f, x1 = -1e30f;
    for (uint32_t v = g0; v < g0 + group; ++v) {
      const float x = LoadF(base, b.vertices + v * b.stride);
      if (!std::isfinite(x)) return;
      x0 = std::min(x0, x), x1 = std::max(x1, x);
    }
    glyphs.push_back({x0, x1, b.picture});
  }
  if (index < 0) return;
  // The letters' colour comes from their font page's palette (the text's own
  // colour: the game recolours a white palette per text), times the vertex
  // colour. The caller made the text WHITE (TintLabels' `rest` = its colour
  // before): the label gets the player's colour, the other letters `rest`.
  const uint32_t label = size_t(index) < t->label_colours.size() ? t->label_colours[size_t(index)] : t->label_rest;
  for (uint32_t g0 = 0, i = 0; g0 < b.count; g0 += group, ++i) {
    const float middle = (glyphs[first + i].x0 + glyphs[first + i].x1) / 2;
    const bool in_label = t->label_right ? middle >= line.edge - 0.5f : middle <= line.edge + 0.5f;
    const uint32_t c = in_label ? label : t->label_rest;
    for (uint32_t v = g0; v < g0 + group; ++v) {
      const uint32_t at = b.vertices + v * b.stride;
      if (line.shift > 0) StoreF(base, at, LoadF(base, at) + line.shift);
      if (!c || b.picture || b.colour < 0) continue;
      uint8_t* p = GuestPtr(base, at + uint32_t(b.colour));  // ARGB, big-endian: A first
      p[1] = uint8_t(c >> 16), p[2] = uint8_t(c >> 8), p[3] = uint8_t(c);
    }
  }
}

void OnEndPrims(uint8_t* base) {
  Text* t = g_active.load(std::memory_order_relaxed);
  if (!t || !g_batch.open) return;
  g_batch.open = false;
  const Batch& b = g_batch;
  auto x_at = [&](uint32_t v) { return b.vertices + v * b.stride; };  // x = first float
  if (t->letters) {
    if (b.picture || b.colour < 0) return;
    const uint32_t c = t->letters;
    for (uint32_t v = 0; v < b.count; ++v) {
      uint8_t* p = GuestPtr(base, b.vertices + v * b.stride + uint32_t(b.colour));  // ARGB, big-endian: A first
      p[1] = uint8_t(c >> 16), p[2] = uint8_t(c >> 8), p[3] = uint8_t(c);
    }
    return;
  }
  if (t->labels) {
    OnEndPrimsLabels(base, t, b);
    return;
  }
  if (t->vertical) {
    OnEndPrimsLines(base, t, b);
    return;
  }
  // 1. This batch's extent, as the game laid it out.
  float lo = 1e30f, hi = -1e30f;
  for (uint32_t v = 0; v < b.count; ++v) {
    const float x = LoadF(base, x_at(v));
    if (!std::isfinite(x)) return;
    lo = std::min(lo, x), hi = std::max(hi, x);
  }
  if (t->batches == 0) {
    t->cur_min = lo, t->cur_max = hi, t->cur_first_min = lo;
  } else {
    t->cur_min = std::min(t->cur_min, lo), t->cur_max = std::max(t->cur_max, hi);
  }
  ++t->batches;
  if (!t->logged) {
    t->logged = true;
    REXLOG_INFO("Marquee: text {:08X} batch: type {} vertices {} stride {} uv +{} colour +{} x {:.1f}..{:.1f}",
                g_active_text.load(), b.prim_type, b.count, b.stride, b.uv, b.colour, lo, hi);
  }
  // Glyph quads only: triangle lists (3 per triangle) or 4-vertex strips.
  const bool list = b.prim_type == 0 && b.count % 3 == 0;
  const bool quads = b.prim_type == 1 && b.count % 4 == 0;
  if (!list && !quads) return;
  // 2. The whole text's extent: last draw's width, anchored at this draw's
  //    first batch (the page may slide between frames); the first draw
  //    uses what it has.
  float full_min = t->cur_first_min, full_max = t->cur_max;
  if (t->measured) {
    full_min = t->cur_first_min - t->first_offset;
    full_max = full_min + (t->full_max - t->full_min);
  }
  const float extent = full_max - full_min;
  if (!(extent > 0)) return;
  const float visible = extent * std::clamp(t->room / t->width, 0.05f, 1.0f);
  float left;
  switch (g_justify) {
    case 0: left = full_min; break;                                // left
    case 1: left = full_max - visible; break;                      // right
    default: left = (full_min + full_max) / 2 - visible / 2; break;  // centred
  }
  const float right = left + visible;
  // 3. Where the round is.
  const double now = std::chrono::duration<double>(Clock::now() - t->start).count();
  float position, alpha;
  Timeline(now, (t->width - t->room) / kSpeed, &position, &alpha);
  const float shift = (left - full_min) - position * (extent - visible);
  // 4. Each glyph: moved, clamped to the window with its u moved alike, faded.
  const uint32_t group = list ? 3 : 4;
  for (uint32_t g0 = 0; g0 < b.count; g0 += group) {
    // The glyph's du/dx from its own corners (the two x extremes).
    float gx0 = 1e30f, gx1 = -1e30f, gu0 = 0, gu1 = 0;
    for (uint32_t v = g0; v < g0 + group; ++v) {
      const float x = LoadF(base, x_at(v));
      const float u = b.uv >= 0 ? LoadF(base, x_at(v) + b.uv) : 0;
      if (x < gx0) gx0 = x, gu0 = u;
      if (x > gx1) gx1 = x, gu1 = u;
    }
    const float dudx = gx1 > gx0 ? (gu1 - gu0) / (gx1 - gx0) : 0;
    for (uint32_t v = g0; v < g0 + group; ++v) {
      const float x = LoadF(base, x_at(v)) + shift;
      const float clamped = std::clamp(x, left, right);
      StoreF(base, x_at(v), clamped);
      if (b.uv >= 0 && clamped != x) {
        StoreF(base, x_at(v) + b.uv, LoadF(base, x_at(v) + b.uv) + (clamped - x) * dudx);
      }
      if (b.colour >= 0 && alpha < 1) {
        uint8_t* a = GuestPtr(base, x_at(v) + uint32_t(b.colour));  // ARGB, big-endian: A first
        a[0] = uint8_t(std::lround(a[0] * alpha));
      }
    }
  }
}

}  // namespace marquee

// =============================================================================
// Text@frontend slot 6 (sub_82371D68): one Scrooby text draws itself. Ours
// (in the map) are marked active around the original, so the renderer hooks
// change their batches; afterwards the draw's measurements are kept for the
// next frame.
// =============================================================================
extern "C" REX_FUNC(__imp__sub_82371D68);
extern "C" REX_FUNC(sub_82371D68) {
  using namespace marquee;
  marquee::g_drawn_justify = *GuestPtr(base, ctx.r3.u32 + 108);
  const uint32_t text = ctx.r3.u32;
  // HUD size (ui/hud_scale.h): a player's text on the shared page InGame
  // (mojo count, multiplier, counter Y) shrinks toward that player's corner.
  hud_scale::Scope hud_size(ctx, base, hud_scale::WhereOfText(text));
  mirror::TextScope reading_way(ctx, base, text);  // (Arabic: the tabs stay in their places, ui/mirror.h)
  Text* t = nullptr;
  {
    std::lock_guard lock(g_mutex);
    if (!g_texts.empty()) {
      const auto it = g_texts.find(text);
      if (it != g_texts.end()) t = &it->second;
    }
  }
  if (!t) {
    __imp__sub_82371D68(ctx, base);
    return;
  }
  const auto now = Clock::now();
  if (t->drawn_once &&
      std::chrono::duration<double>(now - t->last_drawn).count() > kForgetAfter) {
    if (t->last_fit < t->last_drawn) {
      // Gone from the screen and nobody asked again since: forgotten (its
      // page may have been unloaded and this address be another text now).
      {
        std::lock_guard lock(g_mutex);
        g_texts.erase(text);
      }
      __imp__sub_82371D68(ctx, base);
      return;
    }
    t->start = now;  // back on screen: from the beginning
  }
  t->drawn_once = true;
  t->last_drawn = now;
  t->batches = 0;
  t->cur_glyphs.clear();
  t->cur_lines.clear();
  t->cur_glyph_h = 0;
  g_justify = *GuestPtr(base, text + 108);  // 0 left, 1 right, else centred (findings/39)
  g_active_text = text;
  g_active = t;
  __imp__sub_82371D68(ctx, base);
  g_active = nullptr;
  g_batch.open = false;
  if (t->batches > 0 && t->labels) {
    // Each line's label = its first `label_glyphs` letters from the end it is
    // read from ("P", digit, ":"; a glyph
    // comes as two triangles: the same edges = one glyph; a space is a cell like
    // a letter, 6.5 wide; between two glyphs come slivers that join them, 0 to
    // 1.5 wide where they overlap: not counted; button pictures aren't letters). Lines
    // top first = the largest transform y first (a lower line = c7.y down).
    std::vector<Text::Line> lines;
    std::vector<float> ends;
    const bool rtl = t->label_right;
    for (auto& [key, glyphs] : t->cur_glyphs) {
      std::sort(glyphs.begin(), glyphs.end(), [rtl](const Text::Glyph& a, const Text::Glyph& b) {
        return rtl ? a.x1 + a.x0 > b.x1 + b.x0 : a.x1 + a.x0 < b.x1 + b.x0;
      });
      int seen = 0;
      float last_middle = 1e30f, edge = rtl ? 1e30f : -1e30f, end = -1e30f;
      for (const auto& g : glyphs) {
        if (g.x1 - g.x0 < 3.0f) continue;  // (the slivers)
        end = std::max(end, g.x1);
        if (g.picture) continue;
        const float middle = (g.x0 + g.x1) / 2;
        if (std::fabs(middle - last_middle) > 1e-3f) ++seen, last_middle = middle;
        if (seen <= t->label_glyphs) edge = rtl ? std::min(edge, middle) : std::max(edge, middle);
      }
      lines.push_back({key, edge, 0});
      ends.push_back(end);
    }
    if (rtl && !ends.empty()) {
      const float widest = *std::max_element(ends.begin(), ends.end());
      for (size_t i = 0; i < lines.size(); ++i) lines[i].shift = ends[i] > -1e29f ? widest - ends[i] : 0;
    }
    std::sort(lines.begin(), lines.end(), [](const auto& a, const auto& b) { return a.key > b.key; });
    t->label_lines = std::move(lines);
  } else if (t->batches > 0 && t->vertical) {
    // The lines along the page: the first glyph's line is the first line, so
    // y grows down the page when it's the smallest.
    std::vector<float> lines = t->cur_lines;
    std::sort(lines.begin(), lines.end());
    t->y_down = !lines.empty() && std::fabs(lines.front() - t->cur_first_y) <= std::fabs(lines.back() - t->cur_first_y);
    if (!t->y_down) std::reverse(lines.begin(), lines.end());
    if (!t->measured || t->lines.size() != lines.size()) {
      REXLOG_INFO("Marquee: text {:08X} has {} lines ({} shown){}", text, lines.size(), t->max_lines,
                  int(lines.size()) > t->max_lines ? ": scrolls up" : "");
    }
    t->lines = std::move(lines);
    t->glyph_h = t->cur_glyph_h;
    t->first_y = t->cur_first_y;
    t->measured = true;
  } else if (t->batches > 0) {
    t->full_min = t->cur_min, t->full_max = t->cur_max;
    t->first_offset = t->cur_first_min - t->cur_min;
    t->measured = true;
  }
}
