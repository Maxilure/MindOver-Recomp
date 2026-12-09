// =============================================================================
// SPLIT SCREEN (2026-11-21, PROTOTYPE): every player gets their own view of
// the world, side by side (2 players) or in quarters (3-4).
//
// How (players/split_screen.cpp):
//   * The game draws its world in ONE method, CRenderManager::Render
//     (sub_822B37D0, vtable 0x8204195C slot 10): it sets up the camera
//     (*(this + 0x1BC), a Pure3D VectorCamera), draws the scene, then runs the
//     post effects (depth of field...). The HUD and the menus come AFTER it.
//   * We call it once per player per frame. Before each extra call the camera
//     is moved (prototype: shifted by that player's offset from the players'
//     centre) and the time step (f1) is 0, so nothing in it animates twice.
//   * After each call the native renderer's recorder marks "view N ended"
//     (native/frame.h ViewCommand); the renderer saves that picture and, after
//     the last one, puts them all on the screen before the HUD is drawn.
//
// NATIVE RENDERER ONLY (the emulated GPU would just show the last view).
// Off by default: flag split_screen (prototype, console `flag split_screen 1`).
// =============================================================================

#pragma once

namespace split_screen {

// Is the game drawing a view other than the first one right now? (The free
// camera and the co-op camera leave the game's camera alone while it is.)
// Game main thread.
bool DrawingExtraView();

// Where view `v` of `count` sits on the picture, in 0..1 (x right, y DOWN):
//   2 views: left / right halves (full height), or with `stacked` (setting
//            split_screen_layout = 1, "Top and Bottom") top / bottom halves
//            (full width);
//   3 views: top left, top right, and the 3rd CENTRED at the bottom;
//   4 views: quarters (top left, top right, bottom left, bottom right).
// Shared by the renderer's composing (native/render_targets.cpp) and the
// HUD's placement (ui/hud_scale.cpp), so both always agree.
inline bool ViewArea(int count, int v, float& x0, float& y0, float& x1, float& y1, bool stacked = false) {
  if (count < 2 || count > 4 || v < 0 || v >= count) return false;
  if (count == 2 && stacked) {
    x0 = 0.0f, x1 = 1.0f, y0 = 0.5f * float(v), y1 = y0 + 0.5f;
    return true;
  }
  if (count == 2) {
    x0 = 0.5f * float(v), x1 = x0 + 0.5f, y0 = 0.0f, y1 = 1.0f;
    return true;
  }
  x0 = 0.5f * float(v & 1), y0 = 0.5f * float(v >> 1);
  if (count == 3 && v == 2) x0 = 0.25f;  // the 3rd player's view in the middle
  x1 = x0 + 0.5f, y1 = y0 + 0.5f;
  return true;
}

// How big a player's HUD is in their view, times the HUD Size setting: a
// side-by-side half is still full height (70 %); a top / bottom half is half
// height like a quarter (50 %).
inline float HudScaleFor(int count, bool stacked = false) { return count == 2 && !stacked ? 0.7f : 0.5f; }

// THIS FRAME's two views are top / bottom (split_screen_layout = 1, read once
// per frame by the world draw so the picture, HUD and reticle agree). Game
// main thread.
bool TwoViewsStacked();

// THIS FRAME's views (set by the world draw, read by the HUD drawn after it):
// how many (0 = no split screen this frame) and player p's view area, false
// when p has none. Game main thread.
// Is split screen on right now (the flag, in play, 2+ players with a body)?
// The co-op camera stands aside then. Game main thread.
bool Active();
// Split screen is on in this level (flag, in play, no loading screen or
// cutscene, the port's renderer drawing), even with fewer than 2 views right
// now (a player who just died has none). Game main thread.
bool On();
// While the world is drawn for one player's view (split screen): that player
// (0-3), else -1. Game main thread. (Floating buttons: input/prompt_icons.cpp.)
int DrawingPlayer();
// The height player p's camera follows (their own interest's answer y) with
// the solo camera's jump hold, for players the game's hold doesn't serve
// (not the focus). coop_camera.cpp, during p's own camera run.
float HoldJumpHeight(int p, float y);
// Player p's own view camera direction this frame (their host's while a
// mask), false when split screen isn't on or p has none. (cheats/spawn.cpp:
// "in front of the player".)
bool CameraDirectionOf(int p, float out[3]);
// The canvas range (640 x 480 reticle canvas, y up) a player's reticle must
// stay in so it stays inside their view (side-by-side halves show the middle
// half of their picture's width, top / bottom halves the middle half of its
// height); false = no limit. (input/mouse_reticle.cpp)
bool ReticleRange(int player, float& x_min, float& x_max, float& y_min, float& y_max);
// While the volume camera runs for one player (split screen: once per
// player per frame), that player (0-3), else -1. Every player's camera
// interest then answers that player's position (players/coop_camera.cpp).
int CameraPlayer();

int ViewCount();
bool ViewOfPlayer(int player, float& x0, float& y0, float& x1, float& y1);

// Where every view's camera is this frame (x, y, z each), for game code that
// works from "the" camera's position (decomp/zone_fade.cpp: level objects
// fade in near it). Returns how many (0 = no split screen: use the game's).
int CameraPositions(float out[4][3], int* who = nullptr);  // who[i] = camera i's player

}  // namespace split_screen
