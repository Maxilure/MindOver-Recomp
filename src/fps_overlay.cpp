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

#include "debug/performance_report.h"
#include "language/texts.h"
#include "frame_rate.h"
#include "pddi/intercept.h"
#include "ui/game_font.h"
#include "language/arabic.h"
#include "ui/imgui_fonts.h"

REXCVAR_DEFINE_INT32(fps_overlay_position, 0, "CrashMoM",
                     "Where the frame-rate counter is: 0 top left, 1 top centre, 2 top right, 3 "
                     "bottom left, 4 bottom right")
    .range(0, 4);
REXCVAR_DEFINE_INT32(fps_overlay, 0, "CrashMoM",
                     "Frame-rate counter at the top of the window: 0 off, 1 FPS, 2 + average and "
                     "1% low, 3 + frame times (game / swap)")
    .range(0, 3);
REXCVAR_DEFINE_BOOL(performance_panel, false, "CrashMoM",
                    "Developer: a panel in the frame-rate counter's place: what holds the frame rate back, how busy "
                    "the PC is, the area and the heaviest thing in it (debug/performance_report.h)");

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
  // The counter's plain system font has Latin, Greek and Cyrillic letters
  // (imgui_fonts.cpp AddCounterFont), and ImGui can't join Arabic ones: a language it
  // can't write gets the English words, never question marks (2026-12-26).
  auto words = [](std::u16string text, std::u16string_view english) {
    const bool writable = std::all_of(text.begin(), text.end(), [](char16_t c) { return c >= 0x20 && c < 0x0500; });
    return writable ? text : std::u16string(english);
  };
  auto num = [](const char* f, double v) {
    const std::string t = fmt::format(fmt::runtime(f), v);
    return std::u16string(t.begin(), t.end());
  };
  // TR: The frame-rate counter at the top of the screen, in capitals. {0} = frames per second.
  std::u16string s = trf(words(trc("fps counter", u"{0} FPS"), u"{0} FPS"), {num("{:.0f}", n.fps)});
  if (style >= 2) {
    // TR: Frame-rate counter: the average frame rate. Keep it short, capitals.
    s += u"   " + trf(words(trc("fps counter", u"AVG {0}"), u"AVG {0}"), {num("{:.1f}", n.average)});
    // TR: Frame-rate counter: the slowest 1 % of frames. Keep it short, capitals.
    s += u"   " + trf(words(trc("fps counter", u"1% LOW {0}"), u"1% LOW {0}"), {num("{:.1f}", n.low)});
  }
  if (style >= 3) {
    // TR: Frame-rate counter: milliseconds per frame. Capitals.
    s += u"   " + trf(words(trc("fps counter", u"{0} MS"), u"{0} MS"), {num("{:.1f}", n.ms)});
    // TR: Frame-rate counter: how long the game's own work took (ms). Capitals.
    s += u"   " + trf(words(trc("fps counter", u"GAME {0}"), u"GAME {0}"), {num("{:.1f}", n.game_ms)});
    // TR: Frame-rate counter: how long showing the picture (the "swap") took (ms). Capitals.
    s += u"   " + trf(words(trc("fps counter", u"SWAP {0}"), u"SWAP {0}"), {num("{:.1f}", n.swap_ms)});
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

constexpr ImU32 kOutlineColour = IM_COL32(0, 0, 0, 210);
// The status line (SetStatusLine): in the GAME'S font
// (a menu text, unlike the counter), white, its middle
// at kStatusY of the game's 720p picture (between the main menu's list and
// its prompt bar).
constexpr float kStatusCapHeight = 18.0f;
constexpr ImU32 kStatusColour = IM_COL32(0xFF, 0xFF, 0xFF, 0xFF);

std::mutex g_status_mutex;
std::u16string g_status;
float g_status_y = kStatusBottom;

class CounterDialog : public rex::ui::ImGuiDialog {
 public:
  CounterDialog(rex::ui::ImGuiDrawer* drawer, rex::ui::ImmediateDrawer* immediate)
      : ImGuiDialog(drawer), immediate_(immediate) {}

  // The window repaints with every game frame anyway; no extra repaints.
  bool WantsContinuousRepaint() const override { return false; }

 protected:
  void OnDraw(ImGuiIO& io) override {
    std::u16string status;
    float status_y;
    {
      std::lock_guard lock(g_status_mutex);
      status = g_status;
      status_y = g_status_y;
    }
    if (!status.empty() && FontReady()) DrawStatus(io, status, status_y);
    if (REXCVAR_GET(performance_panel)) {  // instead of the counter: it has the frame rate too
      DrawPerformance(io);
      return;
    }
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
  // The panel: the performance report's live lines (new once a second) over a
  // graph of the latest 240 frames, in the chosen corner.
  void DrawPerformance(ImGuiIO& io) {
    const Clock::time_point now = Clock::now();
    if (now >= next_update_ || shown_style_ != kPanel) {
      next_update_ = now + std::chrono::milliseconds(250);
      shown_style_ = kPanel;
      live_ = performance_report::Now();
      line_.clear();
    }
    const float window_w = io.DisplaySize.x, window_h = io.DisplaySize.y;
    if (!live_.valid || window_w <= 0 || window_h <= 0) return;
    const widescreen::Rect pic = rex::cvar::Query<int32_t>("widescreen_hud") == 1
                                     ? widescreen::Picture(window_w, window_h)
                                     : widescreen::Game(window_w, window_h);
    const float unit = pic.h / 720.0f;
    ImFont* font = imgui_fonts::CounterFont();
    if (!font) font = ImGui::GetFont();
    const float size = std::max(11.0f, std::round(14.0f * unit));
    const float pad = std::round(6.0f * unit), graph_h = std::round(44.0f * unit), margin = kMargin * unit;
    float text_w = 260.0f * unit;
    for (const std::string& l : live_.lines) {
      text_w = std::max(text_w, font->CalcTextSizeA(size, 1e9f, 0.0f, l.c_str()).x);
    }
    text_w = std::min(text_w, pic.w - 2 * margin - 2 * pad);
    const float width = std::round(text_w + 2 * pad);
    const float height = std::round(size * 1.15f * float(live_.lines.size()) + graph_h + 3 * pad);
    const int place = std::clamp(int(REXCVAR_GET(fps_overlay_position)), 0, 4);
    float x = pic.x + margin;
    if (place == 1) x = pic.x + (pic.w - width) * 0.5f;
    if (place == 2 || place == 4) x = pic.x + pic.w - margin - width;
    // (Bottom right: above the version's two lines, version_overlay.cpp.)
    const float raised = place == 4 ? 2 * std::max(13.0f, std::round(14.0f * unit)) + 10.0f * unit : 0.0f;
    const float y = place >= 3 ? pic.y + pic.h - margin - raised - height : pic.y + margin;
    const ImVec2 a(std::round(x), std::round(y)), b(a.x + width, a.y + height);
    ImDrawList* list = ImGui::GetForegroundDrawList();
    list->AddRectFilled(a, b, IM_COL32(0, 0, 0, 175), 4.0f * unit);
    list->PushClipRect(a, b, true);
    float pen = a.y + pad;
    for (size_t i = 0; i < live_.lines.size(); ++i) {
      // The limit stands out: it is the answer the panel is there for.
      list->AddText(font, size, ImVec2(a.x + pad, pen),
                    i == 1 ? IM_COL32(0xFF, 0xD9, 0x40, 0xFF) : IM_COL32(235, 235, 235, 255), live_.lines[i].c_str());
      pen += size * 1.15f;
    }
    // THE GRAPH: one bar per frame, newest right; its top = 50 ms (20 fps),
    // the thin line = the frame time the cap asks for (60 fps without one).
    const float left = a.x + pad, right = b.x - pad, base = b.y - pad;
    const int cap = frame_rate::EffectiveCap();
    const float target = 1000.0f / float(cap > 0 ? cap : 60), full = std::max(50.0f, target * 1.5f);
    const float step = (right - left) / 240.0f;
    float bar = right - step * float(live_.frame_ms.size());
    for (float ms : live_.frame_ms) {
      const ImU32 colour = ms <= target * 1.15f  ? IM_COL32(0x73, 0xFF, 0x73, 0xE0)
                           : ms <= target * 1.6f ? IM_COL32(0xFF, 0xD9, 0x40, 0xE0)
                                                 : IM_COL32(0xFF, 0x66, 0x59, 0xF0);
      list->AddRectFilled(ImVec2(bar, base - graph_h * std::min(1.0f, ms / full)),
                          ImVec2(bar + std::max(1.0f, step), base), colour);
      bar += step;
    }
    const float goal = base - graph_h * target / full;
    list->AddLine(ImVec2(left, goal), ImVec2(right, goal), IM_COL32(255, 255, 255, 110));
    list->PopClipRect();
  }

  // One line in the game's font at (x, y) (top left), `scale` x the font's
  // pixels: the outline layer first (dark), then the letters, each at whole
  // pixels so it stays sharp.
  void DrawText(const std::u16string& text, float x, float y, float scale, ImU32 colour) {
    ImDrawList* list = ImGui::GetForegroundDrawList();
    for (int layer = 0; layer < 2; ++layer) {
      float pen = std::round(x);
      for (char16_t c : text) {
        const game_font::Glyph* g = font_.Find(c);
        if (!g) continue;
        if (g->width > 0) {
          if (rex::ui::ImmediateTexture* texture = Texture(g->page, layer == 1)) {
            const ImVec2 a(std::round(pen + g->left * scale), std::round(y + g->top * scale));
            const ImVec2 b(a.x + g->width * scale, a.y + g->height * scale);
            list->AddImage(ImTextureID(reinterpret_cast<uintptr_t>(texture)), a, b,
                           ImVec2(g->u0, g->v0), ImVec2(g->u1, g->v1),
                           layer == 0 ? kOutlineColour : colour);
          }
        }
        pen += g->advance * scale;
      }
    }
  }

  // The status line(s), each centred in the game's 16:9 picture, the first
  // one's middle at `centre_y` (720p pixels), the next ones below it.
  void DrawStatus(ImGuiIO& io, const std::u16string& text, float centre_y) {
    const float window_w = io.DisplaySize.x, window_h = io.DisplaySize.y;
    if (window_w <= 0 || window_h <= 0) return;
    const widescreen::Rect pic = widescreen::Game(window_w, window_h);
    const float unit = pic.h / 720.0f;
    const float scale = kStatusCapHeight * unit / font_.cap_height();
    const float height = font_.cell_height() * scale;
    float y = pic.y + centre_y * unit - height * 0.5f;
    size_t start = 0;
    while (start <= text.size()) {
      const size_t end = std::min(text.find(u'\n', start), text.size());
      const std::u16string line = arabic::InDrawingOrder(arabic::OnScreen(text.substr(start, end - start)));
      const float width = font_.Measure(line) * scale;
      DrawText(line, pic.x + (pic.w - width) * 0.5f, y, scale, kStatusColour);
      y += kStatusCapHeight * 1.6f * unit;
      start = end + 1;
    }
  }

  // The font, read once the first time a status line shows (from the game's
  // archive: the runtime must exist). A failure is final (logged once).
  bool FontReady() {
    if (font_.loaded()) return true;
    if (font_failed_ || !rex::Runtime::instance()) return false;
    font_failed_ = !font_.Load("Titans_Small");
    if (!font_failed_) {
      textures_.resize(font_.page_count());
    }
    return !font_failed_;
  }

  // A page's layer as a texture, made on first use (UI thread).
  rex::ui::ImmediateTexture* Texture(uint32_t page, bool fill) {
    if (!immediate_ || page >= textures_.size()) return nullptr;
    std::unique_ptr<rex::ui::ImmediateTexture>& slot = fill ? textures_[page].fill : textures_[page].outline;
    if (!slot) {
      const game_font::PageLayers& l = font_.Layers(page);
      slot = immediate_->CreateTexture(l.width, l.height, rex::ui::ImmediateTextureFilter::kLinear,
                                       false, fill ? l.fill.data() : l.outline.data());
    }
    return slot.get();
  }

  struct PageTextures {
    std::unique_ptr<rex::ui::ImmediateTexture> fill, outline;
  };
  rex::ui::ImmediateDrawer* immediate_;
  game_font::Font font_;
  bool font_failed_ = false;
  std::vector<PageTextures> textures_;
  Clock::time_point next_update_;
  static constexpr int kPanel = 100;  // (shown_style_ while the panel is up)
  int shown_style_ = -1;
  std::string line_;
  performance_report::Live live_;  // the panel
  ImU32 colour_ = 0;
};

// The one dialog, kept for the whole session (like overlay_banner's: the
// drawer doesn't own its dialogs and the process ends right after it goes).
CounterDialog* g_dialog = nullptr;

}  // namespace

void Install() { pddi::AddFrameEndListener(&OnFrameEnd, nullptr); }

void SetStatusLine(std::u16string text, float centre_y) {
  std::lock_guard lock(g_status_mutex);
  if (g_status != text) g_status = std::move(text);
  g_status_y = centre_y;
}

void Create(rex::ui::ImGuiDrawer* drawer, rex::ui::ImmediateDrawer* immediate) {
  if (drawer && !g_dialog) {
    g_dialog = new CounterDialog(drawer, immediate);  // registers itself with the drawer
  }
}

}  // namespace fps_overlay
