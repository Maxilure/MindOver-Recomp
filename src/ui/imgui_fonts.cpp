// =============================================================================
// ui/imgui_fonts.cpp -- see imgui_fonts.h
// =============================================================================
#include "imgui_fonts.h"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include <imgui.h>
#include <rex/logging.h>

namespace imgui_fonts {

namespace {

// Where a sans font with Cyrillic usually is.
std::vector<std::filesystem::path> Candidates() {
  std::vector<std::filesystem::path> out;
#if defined(_WIN32)
  const char* windir = std::getenv("WINDIR");
  const std::filesystem::path fonts = std::filesystem::path(windir ? windir : "C:\\Windows") / "Fonts";
  out.push_back(fonts / "segoeui.ttf");
  out.push_back(fonts / "arial.ttf");
#else
  for (const char* p : {
           "/usr/share/fonts/noto/NotoSans-Regular.ttf",                // Arch
           "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",       // Debian / Ubuntu
           "/usr/share/fonts/google-noto/NotoSans-Regular.ttf",         // Fedora
           "/usr/share/fonts/google-noto-vf/NotoSans[wght].ttf",        // Fedora (variable)
           "/usr/share/fonts/TTF/DejaVuSans.ttf",                       // Arch
           "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",           // Debian / Ubuntu
           "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",         // Fedora
       }) {
    out.emplace_back(p);
  }
#endif
  return out;
}

// A plain font for the frame-rate counter: mono first (steady digits), then
// any sans.
std::vector<std::filesystem::path> CounterCandidates() {
  std::vector<std::filesystem::path> out;
#if defined(_WIN32)
  const char* windir = std::getenv("WINDIR");
  const std::filesystem::path fonts = std::filesystem::path(windir ? windir : "C:\\Windows") / "Fonts";
  out.push_back(fonts / "consola.ttf");   // Consolas
  out.push_back(fonts / "segoeui.ttf");
  out.push_back(fonts / "arial.ttf");
#else
  for (const char* p : {
           "/usr/share/fonts/noto/NotoSansMono-Regular.ttf",            // Arch
           "/usr/share/fonts/truetype/noto/NotoSansMono-Regular.ttf",   // Debian / Ubuntu
           "/usr/share/fonts/google-noto/NotoSansMono-Regular.ttf",     // Fedora
           "/usr/share/fonts/TTF/DejaVuSansMono.ttf",                   // Arch
           "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",       // Debian / Ubuntu
           "/usr/share/fonts/dejavu-sans-mono-fonts/DejaVuSansMono.ttf",// Fedora
       }) {
    out.emplace_back(p);
  }
#endif
  for (auto& p : Candidates()) out.push_back(p);
  return out;
}

ImFont* g_counter_font = nullptr;

}  // namespace

ImFont* CounterFont() { return g_counter_font; }

void AddCounterFont(ImFontAtlas* atlas) {
  // Letters the counter's words can use in any of the port's languages
  // (texts.h): Latin with accents, Greek, Cyrillic.
  static const ImWchar kRanges[] = {
      0x0020, 0x00FF,  // Basic Latin + Latin-1
      0x0100, 0x017F,  // Latin Extended-A
      0x0370, 0x03FF,  // Greek
      0x0400, 0x04FF,  // Cyrillic
      0,
  };
  std::error_code ec;
  for (const auto& path : CounterCandidates()) {
    if (!std::filesystem::is_regular_file(path, ec)) continue;
    ImFontConfig config;  // its own font (not merged), smooth (oversampled)
    config.OversampleH = 2;
    config.OversampleV = 1;
    if (ImFont* f = atlas->AddFontFromFileTTF(path.string().c_str(), kCounterFontPixels, &config, kRanges)) {
      g_counter_font = f;
      REXLOG_INFO("ImGui: frame-rate counter font {}", path.string());
      return;
    }
  }
  REXLOG_WARN("ImGui: no system font for the frame-rate counter: it uses ImGui's own font");
}

void AddExtraLetters(ImFontAtlas* atlas) {
  // The SDK's pixel font is 10 px; a slightly bigger outline font matches its
  // letter height best.
  static const ImWchar kRanges[] = {
      0x0100, 0x017F,  // Latin Extended-A (ł ř ő ...)
      0x0370, 0x03FF,  // Greek
      0x0400, 0x04FF,  // Cyrillic
      0x2010, 0x2026,  // dashes, quotes, ellipsis
      0,
  };
  std::error_code ec;
  for (const auto& path : Candidates()) {
    if (!std::filesystem::is_regular_file(path, ec)) continue;
    ImFontConfig config;
    config.MergeMode = true;
    config.OversampleH = config.OversampleV = 1;
    config.PixelSnapH = true;
    if (atlas->AddFontFromFileTTF(path.string().c_str(), 12.0f, &config, kRanges)) {
      REXLOG_INFO("ImGui: extra letters (Cyrillic, Latin Extended) from {}", path.string());
      return;
    }
  }
  REXLOG_WARN("ImGui: no system font with Cyrillic found: those letters draw as boxes in the tool windows");
}

}  // namespace imgui_fonts
