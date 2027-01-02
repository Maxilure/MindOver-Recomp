// =============================================================================
// players/free_look.h -- THE FREE CAMERA: a player turns their own camera
// =============================================================================
//
// WHAT THE PLAYER GETS (2027-01-01): the original camera follows Crash by
// itself and can't be turned. With the free camera on, it circles the player
// instead, turned with the RIGHT STICK or the MOUSE. Clicking the right stick
// (key: C) switches between the two at any moment, per player, as long as the
// setting is on (Camera Mode: Free Camera; Original = no switch): switching ON
// starts from exactly what the original camera was showing, switching OFF
// glides back into it. Off by default (the original).
// (Not the cheat menu's "free camera", cheats/free_camera.h, which flies
// anywhere and leaves the player behind.)
//
// WHO MAY USE IT: whoever has a picture of their own:
//   * alone; online (every PC shows its own player); split screen (each view).
//   * NOT two or more players sharing one picture: the co-op camera frames
//     everybody, whatever anybody's setting says. The setting is kept and
//     works again the moment the picture is theirs (Why() tells the Options).
//   * in a room whose original camera never moves (Crash's house is a stage set: one
//     side has no wall, turning round shows the nothing behind it) it turns only so
//     far to the sides (free_look.cpp A STAGE ROOM);
//   * a MASK in split screen sees its carrier's view, free or not; digging
//     uses the original camera (the free one would sit inside the ground).
//
// WHERE IT GOES IN: the game's own camera (the volume camera) keeps running
// underneath, untouched; split_screen.cpp runs it for every player already
// and then asks Drive() for the view to show. So switching back always finds
// the original camera where it would have been, and everything that reads the
// game camera (the stick's directions, wall climbing, aiming, what the other
// PCs are told) follows the view the player really sees.
//
// WHAT MAKES IT A GOOD ONE (details in free_look.cpp): it looks at the
// player's chest and not their feet, holds its height through jumps, never
// goes through scenery (and comes back out slowly), follows small moves softly
// and big ones at once, shows the original's view at every entrance, sees through props instead
// of being pushed by them, looks through a wide lens from close by, sits closer when looking
// up from below, and turns gently along while running when nobody steers it.
#pragma once

#include <cstdint>

#include <rex/ppc/context.h>

namespace free_look {

// A camera view, as split_screen.cpp keeps them.
struct View {
  float eye[3] = {}, forward[3] = {}, up[3] = {};
  float fov = 0;  // horizontal, radians, for a 16:9 picture
};
// What Drive needs to know about the player this frame.
struct Subject {
  float target[3] = {};  // the original camera's own point on the player (height held through a jump)
  float feet[3] = {};    // where their body really is
  bool titan = false;    // riding one (taller)
  bool underground = false;  // digging: the original camera (the free one would sit in the ground)
  bool pinned = false;   // a room whose original camera never moves (Crash's house): built like a
                         // stage, with a side missing (free_look.cpp A STAGE ROOM)
  bool cut = false;      // the picture starts anew: a level, a cutscene's end, a respawn
  bool own_picture = true;  // false = a picture shared with others (glide back to it)
};

// Player p's view this frame: `view` comes in as the original camera's (or the
// shared co-op camera's) and goes out as the one to show. False = unchanged.
// `dt` = the camera's time step. Game main thread, once per player per frame.
bool Drive(PPCContext& ctx, uint8_t* base, int p, const Subject& subject, float dt, View& view);
// Player p rides as a mask and is shown player `host`'s view: their own camera
// goes on from there when they step out.
void FollowHost(int p, int host);
// Player p's free camera is steering the picture (not gliding away): the
// stick must always mean what the picture shows (split_screen.cpp, the held
// forward).
bool Steering(int p);
// ... and its own view is what shows (not still the original's, at the entrance
// of a new place): the stick's meaning never lags behind it (split_screen.cpp).
bool OwnsStick(int p);
// ... and the player has turned it since they arrived: the game's own "walk on
// the way the door faces until the stick moves" is over.
bool EndsWalkingOn(int p);

// A controller state on its way to the game (saves/save_library.cpp, the
// XInputGetState wrapper; `gamepad` = 12 big-endian bytes): reads the right
// stick and its click for the player it belongs to, and takes the stick out
// while it turns the camera (a circle on it is a spin to the game).
void FilterPad(uint32_t user, uint8_t* gamepad, bool connected);
// Player p's aiming reticle is on (input/mouse_reticle.cpp, every frame).
void NoteReticle(int p, bool on);
// The mouse turns a player's camera right now: the pointer is locked and the
// Wii cursor stays away (ui/wii_cursor.cpp asks every frame). Game thread.
bool MouseTurns();

// Player p aims with the mouse by turning the camera: the reticle stands still
// at kAimX / kAimY of their picture (0..1, y down; input/mouse_reticle.cpp).
bool AimsByLooking(int p);
constexpr float kAimX = 0.5f, kAimY = 0.35f;
// Player p turned their camera within the last moment (= they are aiming).
bool TurnedJustNow(int p);

// The settings, per player (0-3).
bool Chosen(int p);
// Why player p can't have the free camera at this moment.
enum class Blocked { kNo, kSharedPicture };
Blocked Why(int p);
// Names of the per-player flags, for the Options rows.
enum class Setting { kOn, kMouseSpeed, kStickSpeed, kSmoothing, kInvert, kDistance, kFollow, kFov };
const char* FlagName(Setting s, int p);

}  // namespace free_look
