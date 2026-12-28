// =============================================================================
// version_overlay.cpp -- see version_overlay.h
// =============================================================================
#include "version_overlay.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <mutex>
#include <string>
#include <vector>

#include <imgui.h>
#include <rex/cvar.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>

#include "build_version.h"
#include "native/widescreen.h"
#include "session_log.h"
#include "ui/imgui_fonts.h"

REXCVAR_DEFINE_STRING(debug_window_label, "", "CrashMoM",
                      "Extra words for this copy's window title and version corner, to tell several copies "
                      "on one PC apart");

namespace version_overlay {
namespace {

std::mutex g_mutex;
std::string g_card;       // the graphics card, as the driver names it
bool g_changed = true;    // the PC line has to be put together again

// "NVIDIA GeForce GTX 1070" -> "GTX 1070", "Intel(R) Core(TM) i5-9400F CPU @
// 2.90GHz" -> "Intel Core i5-9400F": the short name people use.
std::string Short(std::string name) {
  for (const char* end : {" @", " (RADV", " with Radeon", "/PCIe"}) {
    if (const size_t at = name.find(end); at != std::string::npos) name.erase(at);
  }
  for (const char* part : {"(R)", "(TM)", "(tm)", "NVIDIA GeForce ", " CPU", " Processor"}) {
    const std::string text = part;
    for (size_t at; (at = name.find(text)) != std::string::npos;) name.erase(at, text.size());
  }
  // AMD's "Ryzen 5 3600 6-Core": the core count goes too.
  if (const size_t core = name.find("-Core"); core != std::string::npos) {
    const size_t space = name.rfind(' ', core);
    if (space != std::string::npos) name.erase(space);
  }
  while (!name.empty() && name.back() == ' ') name.pop_back();
  return name;
}

std::string PcLine() {
  std::string line;
  const auto add = [&](const std::string& part) {
    if (part.empty() || part == "?") return;
    line += (line.empty() ? "" : ", ") + part;
  };
  {
    std::lock_guard lock(g_mutex);
    add(Short(g_card));
  }
  const session_log::Pc pc = session_log::ThisPc();
  add(Short(pc.cpu));
  if (pc.ram_gb > 0) add(std::to_string(int(std::lround(pc.ram_gb))) + " GB RAM");
  add(pc.system);
  return line;
}

// Sizes at 720p (one unit = one pixel of the game's 720p picture).
constexpr float kTextHeight = 14.0f, kMargin = 10.0f, kPadX = 6.0f, kPadY = 3.0f;
constexpr float kSmallest = 13.0f;     // window pixels: below this, letters run together
constexpr float kCounterGap = 4.0f;    // between this box and the frame-rate counter's
// The counter's soft dark box, lighter, and grey letters: readable over snow
// and grass (a bare half-transparent line wasn't), but nothing that draws the eye.
constexpr ImU32 kBoxColour = IM_COL32(0, 0, 0, 110);
constexpr ImU32 kTextColour = IM_COL32(225, 225, 225, 230);

class VersionDialog : public rex::ui::ImGuiDialog {
 public:
  explicit VersionDialog(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {}
  // Repainted with every game frame anyway.
  bool WantsContinuousRepaint() const override { return false; }

 protected:
  void OnDraw(ImGuiIO& io) override {
    if (io.DisplaySize.x <= 0 || io.DisplaySize.y <= 0) return;
    if (title_.empty()) {
      const std::string label = REXCVAR_GET(debug_window_label);
      title_ = (label.empty() ? "" : label + "\n") + "Mind over Recomp " + build_version::Label();
    }
    bool changed;
    {
      std::lock_guard lock(g_mutex);
      changed = g_changed;
      g_changed = false;
    }
    if (changed) pc_ = PcLine();
    // The picture's own corner (as the counter: the game's middle 16:9, or
    // the whole wide picture when the HUD is at the screen's edges).
    const widescreen::Rect pic = rex::cvar::Query<int32_t>("widescreen_hud") == 1
                                     ? widescreen::Picture(io.DisplaySize.x, io.DisplaySize.y)
                                     : widescreen::Game(io.DisplaySize.x, io.DisplaySize.y);
    const float unit = pic.h / 720.0f;
    ImFont* font = imgui_fonts::CounterFont();
    if (!font) font = ImGui::GetFont();
    const float size = std::max(kSmallest, std::round(kTextHeight * unit));  // whole pixels = sharp
    const std::string text = !pc_.empty() ? title_ + "\n" + pc_ : title_;
    const ImVec2 area = font->CalcTextSizeA(size, 1e9f, 0.0f, text.c_str());
    const float pad_x = std::round(kPadX * unit), pad_y = std::round(kPadY * unit);
    const ImVec2 b(std::round(pic.x + pic.w - kMargin * unit), std::round(Bottom(pic, unit)));
    const ImVec2 a(std::round(b.x - area.x - 2 * pad_x), std::round(b.y - area.y - 2 * pad_y));
    ImDrawList* list = ImGui::GetForegroundDrawList();
    list->AddRectFilled(a, b, kBoxColour, 4.0f * unit);
    // Each line ends at the right edge (the corner's side).
    float y = a.y + pad_y;
    size_t start = 0;
    while (start <= text.size()) {
      const size_t end = std::min(text.find('\n', start), text.size());
      const std::string line = text.substr(start, end - start);
      const float width = font->CalcTextSizeA(size, 1e9f, 0.0f, line.c_str()).x;
      list->AddText(font, size, ImVec2(std::round(b.x - pad_x - width), y), kTextColour, line.c_str());
      y += size;
      start = end + 1;
    }
  }

 private:
  // Where the box ends: the margin, or above the frame-rate counter when that
  // is in this corner too (place 4; its box: fps_overlay.cpp, 17 px letters +
  // 3 px above and below at 720p, never under 10 px letters).
  static float Bottom(const widescreen::Rect& pic, float unit) {
    float bottom = pic.y + pic.h - kMargin * unit;
    // (The performance panel is tall: it stands above this box itself.)
    const int style = rex::cvar::Query<int32_t>("fps_overlay");
    if (style > 0 && !rex::cvar::Query<bool>("performance_panel") && rex::cvar::Query<int32_t>("fps_overlay_position") == 4) {
      bottom -= std::max(10.0f, std::round(17.0f * unit)) + 2 * std::round(3.0f * unit) + kCounterGap * unit;
    }
    return bottom;
  }

  std::string title_, pc_;
};

VersionDialog* g_dialog = nullptr;  // kept for the whole session, like the counter's

}  // namespace

std::string WindowTitle() {
  const std::string label = REXCVAR_GET(debug_window_label);
  return (label.empty() ? "" : label + " - ") + "Mind over Recomp " + build_version::Label();
}

std::string GraphicsCard() {
  std::lock_guard lock(g_mutex);
  return g_card.empty() ? "?" : g_card;
}

void SetGraphicsCard(const std::string& name) {
  std::lock_guard lock(g_mutex);
  g_card = name;
  g_changed = true;
}

void Create(rex::ui::ImGuiDrawer* drawer) {
  if (drawer && !g_dialog) g_dialog = new VersionDialog(drawer);  // registers itself
}

}  // namespace version_overlay
