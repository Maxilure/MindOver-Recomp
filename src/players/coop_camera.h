// =============================================================================
// players/coop_camera.h -- the shared co-op camera (one picture, 2-4 players)
// =============================================================================
// THIRD REWORK (2026-12-29, findings/28 s.15). split_screen.cpp runs the
// game's OWN one-player camera once for every player in game (the same runs a
// split screen draws), and hands the results here as SoloViews. Compose()
// blends them into the one picture everybody shares.
#pragma once

#include <cstdint>

#include <rex/ppc/context.h>

namespace coop_camera {

// What the game's one-player camera wants for ONE player this frame.
struct SoloView {
  bool in_game = false;   // on foot or riding a titan (co-op state 2); false = the rest is ignored
  bool cut = false;       // this player's camera started afresh this frame (it did not glide here)
  bool titan = false;     // riding a titan (taller; and the one the camera stays with)
  float eye[3] = {}, forward[3] = {}, up[3] = {};
  float target[3] = {};   // the point their camera is built around (volume camera +0xE4)
  float feet[3] = {};     // their camera point: their position, height held through a jump
  float zoom = 0;         // their camera's distance from its target now (+0x128)
  float zoom_min = 0, zoom_max = 0;  // their camera volume's designed range (0, 0 = unknown)
  float fov = 0, aspect = 16.0f / 9.0f;  // horizontal field of view (radians), width / height
};
struct SharedView {
  float eye[3] = {}, forward[3] = {}, up[3] = {};
  float fov = 0;
};

// The shared co-op picture is wanted (the setting, not split screen, not online).
bool Wanted();
// Forget everything: the next Compose starts anew. `cut` = the picture itself
// cut (a new level, back from a cutscene): everybody counts from the first
// frame. Otherwise it goes on from the lead's own camera (= what the original
// was showing) and the others fade in.
void Reset(bool cut);
// A view that wasn't the volume camera's was built since the last call (a
// cutscene, a scripted shot): the picture cut, so ours may too. Clears itself.
bool TakeSceneCut();
// Who the camera stays with when not everybody fits: a titan rider, else the
// game's focus player, else the first in game. -1 = nobody in game.
int LeadPlayer(const SoloView views[4]);
// Blend the players' views. False = nothing to show (nobody has ever been in
// game since Reset). `dt` = the camera's time step. Game main thread.
bool Compose(PPCContext& ctx, uint8_t* base, const SoloView views[4], int lead, float dt, SharedView& out);
// The last Compose was exactly player `lead`'s own camera (everybody else
// faded out, nothing left to ease): the original can take over unseen.
bool Settled();

// Player p's camera point from their own camera run (sub_82105538's answer).
bool SoloPoint(int p, float out[3]);
// The designed zoom range of the camera volume `behaviour` is in now.
bool VolumeZoomRange(uint32_t behaviour, float& zoom_min, float& zoom_max);

// The game has just written its camera's position / direction / up (r3 of the
// VectorCamera rebuild sub_82373D18, free camera off): called before the
// matrices are rebuilt from them.
void OnGameCameraRebuilt(uint32_t camera);

// Horizontal (XZ) unit forward vector of the local camera from the most recent
// camera rebuild. Used by online state sync (net/state_sync.cpp) to rotate a
// remote player's world movement direction into this PC's camera-relative left
// stick so locomotion plays full run animations regardless of camera angle.
bool GetForwardXZ(float& out_x, float& out_z);

// Is there scenery on the straight line between two points (the game's own ray)?
bool SceneryBetween(PPCContext& ctx, uint8_t* base, const float from[3], const float to[3]);
// ... and how far from `from` it is (1e30 = nothing in the way).
float SceneryHit(PPCContext& ctx, uint8_t* base, const float from[3], const float to[3]);
}  // namespace coop_camera
