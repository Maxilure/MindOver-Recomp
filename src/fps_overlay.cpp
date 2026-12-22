// =============================================================================
// fps_overlay.cpp -- see fps_overlay.h
// =============================================================================
#include "fps_overlay.h"
#include "native/widescreen.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <imgui.h>
#include <rex/cvar.h>
#include <rex/runtime.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/immediate_drawer.h>

#include "language/texts.h"
#include "frame_rate.h"
#include "pddi/intercept.h"
#include "ui/imgui_fonts.h"

REXCVAR_DEFINE_INT32(fps_overlay_position, 0, "CrashMoM",
                     "Where the frame-rate counter is: 0 top left, 1 top centre, 2 top right, 3 "
                     "bottom left, 4 bottom right")
    .range(0, 4);
REXCVAR_DEFINE_INT32(fps_overlay, 0, "CrashMoM",
                     "Frame-rate counter at the top of the window: 0 off, 1 FPS, 2 + average and "
                     "1% low, 3 + frame times (game / swap)")
    .range(0, 3);

namespace fps_overlay {
namespace {

using Clock = std::chrono::steady_clock;

constexpr double kLiveSeconds = 0.25;
constexpr double kAverageSeconds = 5.0;
constexpr double kLowSeconds = 10.0;

// One game frame.
struct Frame {
  Clock::time_point end;
  float ms, game_ms, swap_ms;
};

// Written by the frame listener (game's main thread), read by the overlay
// (UI thread).
std::mutex g_mutex;
std::deque<Frame> g_frames;  // the last kLowSeconds
Clock::time_point g_previous;
bool g_have_previous = false;

void OnFrameEnd(void*) {
  const Clock::time_point now = Clock::now();
  if (REXCVAR_GET(fps_overlay) <= 0) {
    g_have_previous = false;  // nothing to show: keep no history
    return;
  }
  if (!g_have_previous) {
    g_have_previous = true;
    g_previous = now;
    return;
  }
  const pddi::FrameTiming& timing = pddi::LastFrameTiming();
  // The game's own work: without the pacer's wait for the frame's start time.
  const double game_ms = timing.game_ms - std::min(frame_rate::TakePaceWaitMs(), timing.game_ms);
  const float ms = float(std::chrono::duration<double, std::milli>(now - g_previous).count());
  g_previous = now;
  std::lock_guard lock(g_mutex);
  g_frames.push_back({now, ms, float(game_ms), float(timing.swap_ms)});
  while (!g_frames.empty() &&
         std::chrono::duration<double>(now - g_frames.front().end).count() > kLowSeconds) {
    g_frames.pop_front();
  }
}

// The numbers of one draw.
struct Numbers {
  double fps = 0, average = 0, low = 0, ms = 0, game_ms = 0, swap_ms = 0;
  bool valid = false;
};

Numbers Compute() {
  Numbers n;
  std::lock_guard lock(g_mutex);
  if (g_frames.empty()) return n;
  const Clock::time_point last = g_frames.back().end;
  double live_ms = 0, live_game = 0, live_swap = 0, average_ms = 0;
  int live = 0, average = 0;
  std::vector<float> all;
  all.reserve(g_frames.size());
  for (auto it = g_frames.rbegin(); it != g_frames.rend(); ++it) {
    const double age = std::chrono::duration<double>(last - it->end).count();
    if (age < kLiveSeconds) {
      live_ms += it->ms;
      live_game += it->game_ms;
      live_swap += it->swap_ms;
      ++live;
    }
    if (age < kAverageSeconds) {
      average_ms += it->ms;
      ++average;
    }
    all.push_back(it->ms);
  }
  if (!live || live_ms <= 0) return n;
  n.fps = 1000.0 * live / live_ms;
  n.ms = live_ms / live;
  n.game_ms = live_game / live;
  n.swap_ms = live_swap / live;
  n.average = average_ms > 0 ? 1000.0 * average / average_ms : n.fps;
  // The 99th percentile frame time = the slowest 1 %.
  const size_t k = std::min(all.size() - 1, size_t(double(all.size()) * 0.99));
  std::nth_element(all.begin(), all.begin() + std::ptrdiff_t(k), all.end());
  n.low = all[k] > 0 ? 1000.0 / all[k] : 0;
  n.valid = true;
  return n;
}


// The line's colour, against the frame-rate cap: green at it, yellow below
// 90 %, red below 75 %.
ImU32 ColourFor(double fps) {
  const int cap = frame_rate::EffectiveCap();
  const double share = cap > 0 ? fps / cap : 1.0;
  return share >= 0.9 ? IM_COL32(0x73, 0xFF, 0x73, 0xFF)
         : share >= 0.75 ? IM_COL32(0xFF, 0xD9, 0x40, 0xFF)
                         : IM_COL32(0xFF, 0x66, 0x59, 0xFF);
}

// The line in one of the three styles (fps_overlay.h).
std::u16string Line(const Numbers& n, int style) {
  // Numbers in plain ASCII, the words in the player's language (upper case).
  auto num = [](const char* f, double v) {
    const std::string t = fmt::format(fmt::runtime(f), v);
    return std::u16string(t.begin(), t.end());
  };
  // TR: The frame-rate counter at the top of the screen, in capitals. {0} = frames per second.
  std::u16string s = trf(trc("fps counter", u"{0} FPS"), {num("{:.0f}", n.fps)});
  if (style >= 2) {
    // TR: Frame-rate counter: the average frame rate. Keep it short, capitals.
    s += u"   " + trf(trc("fps counter", u"AVG {0}"), {num("{:.1f}", n.average)});
    // TR: Frame-rate counter: the slowest 1 % of frames. Keep it short, capitals.
    s += u"   " + trf(trc("fps counter", u"1% LOW {0}"), {num("{:.1f}", n.low)});
  }
  if (style >= 3) {
    // TR: Frame-rate counter: milliseconds per frame. Capitals.
    s += u"   " + trf(trc("fps counter", u"{0} MS"), {num("{:.1f}", n.ms)});
    // TR: Frame-rate counter: how long the game's own work took (ms). Capitals.
    s += u"   " + trf(trc("fps counter", u"GAME {0}"), {num("{:.1f}", n.game_ms)});
    // TR: Frame-rate counter: how long showing the picture (the "swap") took (ms). Capitals.
    s += u"   " + trf(trc("fps counter", u"SWAP {0}"), {num("{:.1f}", n.swap_ms)});
  }
  return s;
}

// ---------------------------------------------------------------------------
// The drawing: plain text on the layer over the finished picture
// ---------------------------------------------------------------------------
// An ImGui "dialog" with no window: it puts a small dark box and the line, in
// a plain system font (ui/imgui_fonts.h CounterFont: NOT the game's font, on
// purpose: the counter is a tool over the picture, not part of the game), on
// ImGui's foreground draw list, which the SDK paints over the guest picture
// in the main window, whichever renderer made it. Nothing in the game
// decides whether it shows.

constexpr float kTextHeight = 17.0f;  // the font's size (em) at 720p
constexpr float kMargin = 10.0f;      // from the picture's edges, at 720p
constexpr float kPadX = 6.0f, kPadY = 3.0f;  // the box around the text, at 720p
constexpr ImU32 kBoxColour = IM_COL32(0, 0, 0, 150);
constexpr ImU32 kShadowColour = IM_COL32(0, 0, 0, 220);

// UTF-16 (the texts' form, language/texts.h) -> UTF-8 (ImGui's).
std::string Utf8(const std::u16string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    uint32_t c = s[i];
    if (c >= 0xD800 && c < 0xDC00 && i + 1 < s.size()) {  // surrogate pair
      c = 0x10000 + ((c - 0xD800) << 10) + (s[++i] - 0xDC00);
    }
    if (c < 0x80) {
      out += char(c);
    } else if (c < 0x800) {
      out += char(0xC0 | (c >> 6));
      out += char(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
      out += char(0xE0 | (c >> 12));
      out += char(0x80 | ((c >> 6) & 0x3F));
      out += char(0x80 | (c & 0x3F));
    } else {
      out += char(0xF0 | (c >> 18));
      out += char(0x80 | ((c >> 12) & 0x3F));
      out += char(0x80 | ((c >> 6) & 0x3F));
      out += char(0x80 | (c & 0x3F));
    }
  }
  return out;
}

class CounterDialog : public rex::ui::ImGuiDialog {
 public:
  explicit CounterDialog(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {}

  // The window repaints with every game frame anyway; no extra repaints.
  bool WantsContinuousRepaint() const override { return false; }

 protected:
  void OnDraw(ImGuiIO& io) override {
    const int style = REXCVAR_GET(fps_overlay);
    if (style <= 0) return;
    // New numbers 4 times a second (every frame would be unreadable).
    const Clock::time_point now = Clock::now();
    if (now >= next_update_ || style != shown_style_) {
      next_update_ = now + std::chrono::milliseconds(250);
      shown_style_ = style;
      const Numbers n = Compute();
      line_ = n.valid ? Utf8(Line(n, style)) : std::string();
      colour_ = n.valid ? ColourFor(n.fps) : 0;
    }
    if (line_.empty()) return;

    // The picture's rectangle in the window (the presenter's fit). In a
    // WIDESCREEN picture (native/widescreen.h) the counter follows the
    // Widescreen HUD choice: in place = the game's middle 16:9, screen edges
    // = the whole picture.
    const float window_w = io.DisplaySize.x, window_h = io.DisplaySize.y;
    if (window_w <= 0 || window_h <= 0) return;
    const widescreen::Rect pic = rex::cvar::Query<int32_t>("widescreen_hud") == 1
                                     ? widescreen::Picture(window_w, window_h)
                                     : widescreen::Game(window_w, window_h);
    const float unit = pic.h / 720.0f;  // one pixel of the game's 720p picture
    ImFont* font = imgui_fonts::CounterFont();
    if (!font) font = ImGui::GetFont();  // no system font: ImGui's own
    // Whole pixels: a fractional size blurs the letters.
    const float size = std::max(10.0f, std::round(kTextHeight * unit));
    const ImVec2 text = font->CalcTextSizeA(size, 1e9f, 0.0f, line_.c_str());
    const float pad_x = std::round(kPadX * unit), pad_y = std::round(kPadY * unit);
    const float width = text.x + 2 * pad_x, height = text.y + 2 * pad_y;
    const float margin = kMargin * unit;

    // The place (--fps_overlay_position): 0 top left, 1 top centre, 2 top
    // right, 3 bottom left, 4 bottom right.
    const int place = std::clamp(int(REXCVAR_GET(fps_overlay_position)), 0, 4);
    float x = pic.x + margin;
    if (place == 1) x = pic.x + (pic.w - width) * 0.5f;
    if (place == 2 || place == 4) x = pic.x + pic.w - margin - width;
    const float y = place >= 3 ? pic.y + pic.h - margin - height : pic.y + margin;
    const ImVec2 box_a(std::round(x), std::round(y));
    const ImVec2 box_b(box_a.x + std::round(width), box_a.y + std::round(height));

    // A soft dark box (readable over snow and sky), then the line with a
    // one-pixel shadow, in the frame-rate colour.
    ImDrawList* list = ImGui::GetForegroundDrawList();
    list->AddRectFilled(box_a, box_b, kBoxColour, 4.0f * unit);
    const ImVec2 pen(box_a.x + pad_x, box_a.y + pad_y);
    const float shadow = std::max(1.0f, std::round(unit));
    list->AddText(font, size, ImVec2(pen.x + shadow, pen.y + shadow), kShadowColour, line_.c_str());
    list->AddText(font, size, pen, colour_, line_.c_str());
  }

 private:
  Clock::time_point next_update_;
  int shown_style_ = -1;
  std::string line_;
  ImU32 colour_ = 0;
};

// The one dialog, kept for the whole session (like overlay_banner's: the
// drawer doesn't own its dialogs and the process ends right after it goes).
CounterDialog* g_dialog = nullptr;

}  // namespace

void Install() { pddi::AddFrameEndListener(&OnFrameEnd, nullptr); }

void Create(rex::ui::ImGuiDrawer* drawer, rex::ui::ImmediateDrawer* immediate) {
  if (drawer && !g_dialog) {
    (void)immediate;
    g_dialog = new CounterDialog(drawer);  // registers itself with the drawer
  }
}

}  // namespace fps_overlay
