// =============================================================================
// version_overlay.h -- the port's version (and the PC) in a corner
// =============================================================================
//
// WHAT THE PLAYER SEES: one small line in the bottom right
// corner of the picture, always (menus, movies, loading, play):
//   Mind over Recomp 0.3.0-alpha-exp-12 (a1b2c3d)
// and, when asked for, the PC under it:
//   GTX 1070, Core i5-9400F, 16 GB RAM, Windows 11 build 26200
// WHY: a screenshot or a video of a problem then says by itself which build
// it was and on what PC.
//
// --version_overlay (Options -> Display -> Version):
//   -1  automatic (the default): the version in experimental builds, nothing
//       in the others
//    0  off    1  the version    2  the version and the PC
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

// The graphics card's name, once the renderer knows it. Any thread.
void SetGraphicsCard(const std::string& name);

// What is shown now: 0 off, 1 the version, 2 + the PC (-1 already resolved).
int Shown();

}  // namespace version_overlay
