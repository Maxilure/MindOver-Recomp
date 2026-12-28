// =============================================================================
// version_overlay.h -- the port's version (and the PC) in a corner, and the
//                      window's title
// =============================================================================
//
// WHAT THE PLAYER SEES: two small lines in the bottom right
// corner of the picture, always (menus, movies, loading, play):
//   Mind over Recomp 0.3.0-alpha-exp-12
// and the PC under it:
//   GTX 1070, Core i5-9400F, 16 GB RAM, Windows 11 build 26200
// WHY: a screenshot or a video of a problem then says by itself which build
// it was and on what PC.
//
// NOT A SETTING (since 2026-12-24): every build shows it, stable ones too, and
// nothing hides it. A report without it leaves everyone guessing which build
// the player ran. (An old `version_overlay` line in settings.toml does nothing.)
//
// THE WINDOW'S TITLE says the same first line (it was the SDK's
// "crash_mom" + its own build stamp until 2026-12-24).
//
// SEVERAL COPIES ON ONE PC (testing online play): --debug_window_label="..."
// adds those words to the title and as a line of their own above the version.
// In the picture too, because not every desktop draws title bars.
//
// HOW IT'S DRAWN: like the frame-rate counter (fps_overlay.h): by us, over the
// finished picture, in the same plain font. If the counter is in the same
// corner, this goes above it. Not in F10 photos (they are the game's picture).
// =============================================================================
#pragma once

#include <string>

namespace rex::ui {
class ImGuiDrawer;
}  // namespace rex::ui

namespace version_overlay {

// The drawing (CrashMomApp::OnCreateDialogs, UI thread).
void Create(rex::ui::ImGuiDrawer* drawer);

// The main window's title: "Mind over Recomp <version>", plus the label.
std::string WindowTitle();

// The graphics card's name, once the renderer knows it. Any thread.
void SetGraphicsCard(const std::string& name);
// The same, for the performance report ("?" before the renderer knows it).
std::string GraphicsCard();

}  // namespace version_overlay
