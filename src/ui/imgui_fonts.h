// =============================================================================
// ui/imgui_fonts.h -- letters beyond Latin-1 in the ImGui windows
// =============================================================================
//
// WHY: the developer windows (F1 Tools, F5 Cheats, F6 Controls, the
// renderer banners) are ImGui, and their texts are translated like the rest
// of the port (language/texts.h). The SDK's ImGui font is a small pixel font
// with only Basic Latin + Latin-1 (imgui_drawer.cpp): Russian, and letters
// like ł ř ő, drew as "?" boxes.
//
// HOW: ReXApp's font hook (OnConfigureFonts, after the SDK's own font) MERGES
// a system font into it for Latin Extended-A, Greek and Cyrillic only: the
// pixel font keeps every letter it already has. The system font is the
// first that exists of a short list (Linux: Noto Sans / DejaVu Sans;
// Windows: Segoe UI). None found = a log line, and the boxes stay.
// =============================================================================
#pragma once

struct ImFontAtlas;
struct ImFont;

namespace imgui_fonts {

// From CrashMomApp::OnConfigureFonts.
void AddExtraLetters(ImFontAtlas* atlas);

// THE FRAME-RATE COUNTER'S FONT (fps_overlay.cpp): a plain system sans
// (mono first, so the digits don't jiggle as they change) loaded as its own
// font at kCounterFontPixels, then drawn smaller or bigger with
// ImDrawList::AddText(font, size, ...). A big atlas size keeps it smooth when
// scaled to a 1440p / 4K window. From CrashMomApp::OnConfigureFonts, after
// AddExtraLetters (the SDK's pixel font stays the default: it was added first).
constexpr float kCounterFontPixels = 48.0f;
void AddCounterFont(ImFontAtlas* atlas);

// The counter's font, or null when no system font was found (the counter
// then uses ImGui's default font).
ImFont* CounterFont();

}  // namespace imgui_fonts
