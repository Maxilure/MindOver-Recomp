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

#include <cstdint>

namespace split_screen {

// Is the game drawing a view other than the first one right now? (The free
// camera and the co-op camera leave the game's camera alone while it is.)
// Game main thread.
bool DrawingExtraView();

// THIS FRAME's arrangement of the views (settings read once per frame by the
// world draw, so the picture, the HUD and the reticle agree within a frame).
struct Layout {
  bool stacked = false;    // 2 views: top / bottom (split_screen_layout 1), else side by side
  int three = 0;           // 3 views, the lone one (split_screen_three_view): kThreeWide / kThreeBlurred / kThreeBlack
  bool three_top = false;  // 3 views: the lone view on the TOP row (split_screen_three_alone 1), else the bottom
  bool swapped = false;    // views 0 and 1 change places (split_screen_player_one 1)
};
constexpr int kThreeWide = 0, kThreeBlurred = 1, kThreeBlack = 2;

// What part of its own picture a view shows (each view is drawn as a whole
// 16:9 picture, then put on the screen):
//   kSideHalf -- the middle half of its WIDTH, full height (side by side);
//   kBand     -- the middle half of its HEIGHT, full width (a 32:9 band: the
//                top / bottom halves, and three players' wide lone view);
//   kQuarter  -- the whole picture at half size.
// The two crops (kSideHalf, kBand) see less of the world, so they get the
// wider lens (split_screen_wider_view).
enum class Shape { kSideHalf, kBand, kQuarter };

// Where view `v` of `count` sits on the picture, in 0..1 (x right, y DOWN):
//   2 views: left / right halves (full height), or with `stacked` (setting
//            split_screen_layout = 1, "Top and Bottom") top / bottom halves
//            (full width);
//   3 views: views 0-1 = quarters side by side on one row, view 2 alone on
//            the other row (the bottom one, or the top with three_top): a
//            band over the whole row (kThreeWide), or a quarter in the
//            middle of it (kThreeBlurred: the renderer's present pass fills
//            the sides with it blurred; kThreeBlack: black sides);
//   4 views: quarters (top left, top right, bottom left, bottom right).
// Shared by the renderer's composing (native/render_targets.cpp), the
// present pass (native_renderer.cpp, blurred sides) and the HUD's placement
// (ui/hud_scale.cpp), so they always agree.
inline bool ViewArea(int count, int v, const Layout& l, float& x0, float& y0, float& x1, float& y1) {
  if (count < 2 || count > 4 || v < 0 || v >= count) return false;
  // PLAYER 1'S SIDE (2027-01-01, a playtest: decide if player 1 or 2 is on
  // top or bottom, left or right): only the PLACES change, so everything
  // that asks here (picture, HUD, reticle, mouse, sounds) follows by itself.
  if (l.swapped && v < 2) v ^= 1;
  if (count == 2 && l.stacked) {
    x0 = 0.0f, x1 = 1.0f, y0 = 0.5f * float(v), y1 = y0 + 0.5f;
    return true;
  }
  if (count == 2) {
    x0 = 0.5f * float(v), x1 = x0 + 0.5f, y0 = 0.0f, y1 = 1.0f;
    return true;
  }
  if (count == 3) {
    const float pair_row = l.three_top ? 0.5f : 0.0f, lone_row = l.three_top ? 0.0f : 0.5f;
    if (v < 2) {
      x0 = 0.5f * float(v), y0 = pair_row;
    } else if (l.three == kThreeWide) {
      x0 = 0.0f, x1 = 1.0f, y0 = lone_row, y1 = lone_row + 0.5f;
      return true;
    } else {
      x0 = 0.25f, y0 = lone_row;  // the 3rd player's view in the middle of its row
    }
    x1 = x0 + 0.5f, y1 = y0 + 0.5f;
    return true;
  }
  x0 = 0.5f * float(v & 1), y0 = 0.5f * float(v >> 1);
  x1 = x0 + 0.5f, y1 = y0 + 0.5f;
  return true;
}
inline Shape ViewShape(int count, int v, const Layout& l) {
  if (count == 2) return l.stacked ? Shape::kBand : Shape::kSideHalf;
  if (count == 3 && v == 2 && l.three == kThreeWide) return Shape::kBand;
  return Shape::kQuarter;
}

// How big a player's HUD is in their view, times the HUD Size setting: a
// side-by-side half is still full height (90 %: only its width is halved,
// and the corner pieces take about a third of it); a band or a quarter is
// half height (70 %). 2026-12-09: was 70 % / 50 %, which with
// the default HUD Size (80 %) left 40 % of the original in a quarter: the
// portrait about 30 pixels tall at 720p, hard to read from a couch. Each
// player has their own view, so the four-player ceiling of hud_scale.h does
// not apply on top of this (hud_scale::Scale).
inline float HudScaleFor(Shape shape) { return shape == Shape::kSideHalf ? 0.9f : 0.7f; }

// THIS FRAME's layout (above). Game main thread.
const Layout& CurrentLayout();
// Player p's view's shape this frame; false when p has no view.
bool ShapeOfPlayer(int player, Shape& shape);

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
// The split_screen setting is on and this isn't an online session (online:
// one player per PC, nothing to split). Use this, not the setting itself.
bool Wanted();
// While the world is drawn for one player's view (split screen): that player
// (0-3), else -1. Game main thread. (Floating buttons: input/prompt_icons.cpp.)
int DrawingPlayer();
// While a view is drawn: is this CRenderObject3D another player's flying
// mojo (collected, on its way to THEIR portrait)? Then the zone draw culls
// it for this view (game_bugs/state_prop_bounds.cpp's cull-box hook).
bool CulledInThisView(uint32_t drawable);
// Is a view being drawn with another player's flying mojo hidden in it?
bool HidingFlights();
// ...and is the drawing view's CAMERA-space point (x, y, z) within `reach`
// of such a mojo? (Its glow is a batch of additive quads drawn apart from
// it: native/recorder.cpp hides those quads.)
bool NearHiddenFlightInView(float x, float y, float z, float reach);
// The height player p's camera follows (their own interest's answer y) with
// the solo camera's jump hold, for players the game's hold doesn't serve
// (not the focus). coop_camera.cpp, during p's own camera run.
float HoldJumpHeight(int p, float y);
// LEAVING A MASK (split_screen.cpp): for a moment after player p's view stops
// being their host's, their camera point is eased from the host's camera
// target to their own; true while easing (xyz changed in place).
bool HandOffPoint(int p, float xyz[3]);
// Player p's own view camera direction this frame (their host's while a
// mask), false when split screen isn't on or p has none. (cheats/spawn.cpp:
// "in front of the player".)
bool CameraDirectionOf(int p, float out[3]);
// The canvas range (640 x 480 reticle canvas, y up) a player's reticle must
// stay in so it stays inside their view (side-by-side halves show the middle
// half of their picture's width, bands (top / bottom halves, three players'
// wide view) the middle half of its height); false = no limit (quarters). (input/mouse_reticle.cpp)
bool ReticleRange(int player, float& x_min, float& x_max, float& y_min, float& y_max);
// THE MOUSE IN A PLAYER'S VIEW (2026-12-15, playtest: in split screen the
// mask's / TK's reticle didn't follow the mouse and the cursor's mojo pull
// missed). The mouse spot (0..1 across the game's screen, y down) inside
// `player`'s view, held to its edges: `screen_*` = that spot on the screen
// (where the cursor is drawn), `pic_*` = the same spot on the player's own
// picture (0..1, what the game's canvas and rays use: a side-by-side half
// shows the middle half of its picture's width, a band the middle half of
// its height, a quarter all of it). False = the player has no view. Game thread.
// Player p's view in the MOUSE's units: 0..1 across the game's screen (the
// picture's middle 16:9 / 4:3 part; below 0 / above 1 at a wide picture's
// sides), y down. False = no view. Game thread.
bool ViewOnGameScreen(int player, float& x0, float& y0, float& x1, float& y1);
bool PointerInView(int player, float px, float py, float& pic_x, float& pic_y, float& screen_x,
                   float& screen_y);
// THE MOUSE HELD IN A VIEW BY ITS MOVEMENT (2026-12-15, playtest: "at the
// edges of the other player's screen the cursor gets stuck, I can't pull it
// back unless quick"): the system pointer is free over the whole window, so
// clamping its absolute spot to the view left it running on unseen into the
// other view; coming back, all that overshoot had to be undone first. Now
// the held spot moves by the pointer's MOVEMENT since the last call and is
// clamped to the view (x0..x1, y0..y1 of the screen, 0..1, y down): pulling
// back answers at once. Starts at (and re-syncs to) the pointer's own spot
// after 0.5 s without a call or when the view changes. Any thread (the game
// thread's reticle and the overlay's cursor share it: each applies the
// movement since the last call by either).
void HoldInView(int player, float x0, float y0, float x1, float y1, float px, float py, float& hx,
                float& hy);
// THE AIM THROUGH A PLAYER'S OWN CAMERA (same playtest: "aiming is slightly
// off"): while one lives, the game's render camera is `player`'s view
// camera AND LENS (the halves' wider one, split_screen_wider_view, and their
// own volume's field of view), the way their view is drawn; put back after.
// The mask's aim (sub_822AC668) and the cursor's ray (ui/wii_cursor.cpp)
// unproject the reticle's spot with it. Does nothing outside split screen.
class AimCamera {
 public:
  AimCamera(uint8_t* base, int player);
  ~AimCamera();
  bool swapped() const { return camera_ != 0; }

 private:
  uint8_t* base_ = nullptr;
  uint32_t camera_ = 0;
  uint8_t saved_[252 - 208] = {};  // +208..+251: rebuilt flag + position / direction / up
  uint32_t saved_fov_ = 0;         // +16
};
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

// EACH PLAYER'S OWN CAMERA FOR THEIR OWN UPDATE (split_screen.cpp): around
// CBehaviourController's update sub_82103680 (r4 = the actor). Begin returns
// true when it put that player's view into the game camera; then End.
bool BeginActorUpdate(uint32_t actor);
void EndActorUpdate();
// The game's camera now: position and forward (net/state_sync.cpp sends ours
// with our controls). False = none.
bool GameCamera(float eye[3], float forward[3]);

// (debug) The objective being run (more_players.cpp's runner wrapper); returns the one before.
uint32_t SetRunningObjective(uint32_t objective);
// The objective being run right now (0 = none). Game main thread.
uint32_t RunningObjective();

}  // namespace split_screen
