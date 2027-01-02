// =============================================================================
// players/free_look.cpp -- the free camera (what and why: free_look.h)
// =============================================================================
//
// THE SHAPE. A view is kept as numbers AROUND THE PLAYER (Orbit): which way it
// looks (yaw, pitch), how far back it sits, how far it is shifted off the
// player sideways / up, and its lens. ANY camera can be written that way, the
// original's too. That is what makes the switch seamless:
//   * ON: the original camera's view becomes the free camera's first numbers,
//     to the digit, so nothing moves; then the shift, the distance and the
//     lens ease to the free camera's own, the direction stays the player's.
//   * OFF: the numbers glide to the original's. In these numbers the way from
//     "behind Crash" to "in front of him" is an arc AROUND him; blending the
//     two positions in a straight line would fly through him.
//
// WHY MANY FREE CAMERAS IN OLD GAMES LOOK OFF, and what is done here:
//   * they turn around the feet or the model's centre, and every jump, stair
//     and animation shakes the picture -> the point is at the chest, taken
//     from the original camera's own point (it holds its height through a
//     jump: findings/28 s.1), on soft springs, softest up and down;
//   * they go through walls and hills, or snap in and out at every post ->
//     five rays to the corners of a small frame around the eye (not one to
//     its middle: the picture's corners cut into walls first); in fast, out
//     slowly and only after a moment;
//   * with the player's back to a wall they end up inside the player -> it
//     rises over them, looking down, and back when there is room again;
//   * from low down they stare at the ground from inside it -> the distance
//     shrinks as the camera goes below the player, the view tilts up instead;
//   * the stick is linear, twitchy near the middle -> a round dead zone, a
//     curve, and a few hundredths of a second of run-up;
//   * nobody steers and it stays pointing where it was while the player runs
//     off sideways -> it turns along, gently, only by how sideways the run is
//     (running AT the camera never swings it round), never with the mouse.
//
// All time comes from the camera's own time step: same feel at any frame rate.
#include "free_look.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../cheats/free_camera.h"
#include "../input/keyboard_mouse.h"
#include "../input/players.h"
#include "../input/prompt_icons.h"
#include "../native/seen_scenery.h"
#include "../net/state_sync.h"
#include "coop_camera.h"
#include "more_players.h"
#include "split_screen.h"

// One flag per player and setting (Options -> Gameplay -> Camera changes the
// menu's own player's; settings.toml holds all of them).
#define CRASHMOM_FREE_LOOK_FLAGS(n)                                                                             \
  REXCVAR_DEFINE_BOOL(free_camera_player##n, false, "CrashMoM",                                                 \
                      "Player " #n ": turn the camera yourself (right stick / mouse; the right stick's click "   \
                      "switches); false = the original camera");                                                \
  REXCVAR_DEFINE_INT32(free_camera_mouse_speed_player##n, 5, "CrashMoM",                                        \
                       "Player " #n "'s free camera: mouse sensitivity (1 slowest .. 10 fastest)")              \
      .range(1, 10);                                                                                            \
  REXCVAR_DEFINE_INT32(free_camera_stick_speed_player##n, 5, "CrashMoM",                                        \
                       "Player " #n "'s free camera: controller sensitivity (1 slowest .. 10 fastest)")         \
      .range(1, 10);                                                                                            \
  REXCVAR_DEFINE_INT32(free_camera_smoothing_player##n, 2, "CrashMoM",                                          \
                       "Player " #n "'s free camera: how softly it turns and follows (0 off, 1 low, 2 normal, " \
                       "3 high)")                                                                               \
      .range(0, 3);                                                                                             \
  REXCVAR_DEFINE_BOOL(free_camera_invert_player##n, false, "CrashMoM",                                          \
                      "Player " #n "'s free camera: up and down swapped");                                      \
  REXCVAR_DEFINE_INT32(free_camera_distance_player##n, 1, "CrashMoM",                                           \
                       "Player " #n "'s free camera: how far away it sits (0 close, 1 normal, 2 far)")          \
      .range(0, 2);                                                                                             \
  REXCVAR_DEFINE_INT32(free_camera_fov_player##n, 80, "CrashMoM",                                               \
                       "Player " #n "'s free camera: field of view, degrees across a 16:9 picture (original 64)")      \
      .range(60, 110);                                                                                          \
  REXCVAR_DEFINE_BOOL(free_camera_follow_player##n, true, "CrashMoM",                                           \
                      "Player " #n "'s free camera: turn along while running when nobody steers it "            \
                      "(controllers; never with the mouse)")
CRASHMOM_FREE_LOOK_FLAGS(1);
CRASHMOM_FREE_LOOK_FLAGS(2);
CRASHMOM_FREE_LOOK_FLAGS(3);
CRASHMOM_FREE_LOOK_FLAGS(4);
#undef CRASHMOM_FREE_LOOK_FLAGS
REXCVAR_DEFINE_BOOL(debug_free_look_trace, false, "CrashMoM", "Free camera: log its numbers every camera frame");

namespace free_look {
namespace {

// --- Tuning ---------------------------------------------------------------------
constexpr float kPi = 3.14159265f, kDegree = kPi / 180.0f;
// The point looked at: this high above the feet (Crash is about 2 tall, a
// titan about 4.5), and how soon it catches up with the player.
constexpr float kChest = 1.45f, kTitanChest = 3.1f;
// FOLLOWING: SMALL MOVES SOFTLY, BIG ONES AT ONCE (playtest, 2027-01-01:
// landings, slides, ledge grabs and air spins shook the picture, but the quick
// following was liked, above all on a springboard). One spring can't be both,
// so its time depends on how far behind it is: a step of a few tenths of a unit
// takes the slow time (Softness, below), and the farther away the player gets
// the quicker it is, down to these. {from, to} = the distances between the two.
constexpr float kPointTime = 0.12f, kPointHeightTime = 0.10f;
constexpr float kPointNear[2] = {0.1f, 1.1f}, kHeightNear[2] = {0.4f, 3.0f};
// The held height gives way when the player is this far above it (a long
// climb), so they never leave the picture. SHOT UP faster than any jump (a
// springboard; units/s, from .. to): it gives way at once, until they land.
constexpr float kHeldMost = 3.5f, kHeldLaunched = 0.3f, kLaunch[2] = {22.0f, 27.0f};
constexpr float kLaunchTime = 0.05f;
constexpr float kTrailTime = 0.2f;
// CAMERA SMOOTHING, the player's setting: Off, Low, Normal, High. The slow times
// above (level, height), how long a mouse movement is spread out (s), and the
// stick's run-up (x kRunUp).
struct Softness { float level, height, mouse, stick; };
constexpr Softness kSoftness[4] = {{0.12f, 0.30f, 0.0f, 0.35f}, {0.20f, 0.40f, 0.018f, 0.7f},
                                   {0.28f, 0.50f, 0.035f, 1.0f}, {0.42f, 0.70f, 0.075f, 2.0f}};
// Distances (units) for Close / Normal / Far; the original sits at 12-20.
constexpr float kDistance[3] = {7.0f, 9.5f, 13.0f};
constexpr float kTitanFarther = 1.45f;
// THE LENS: a wide one from close by, not the original's narrow one (64 degrees)
// from far away. Seen from far through a narrow lens the near and the far lie
// flat on top of each other (telephoto), and the player looks zoomed in on;
// close and wide gives the world its depth (playtest, 2027-01-01). Crash is
// about as big in the picture as before. Setting free_camera_fov_playerN.
constexpr int kLensLeast = 60, kLensMost = 110;
constexpr float kOriginalLens = 1.113f;
// How far up and down it goes: from 32 degrees below the player to 72 above.
constexpr float kLowest = -32.0f * kDegree, kHighest = 72.0f * kDegree;
// The stick: dead zone and full push (of 1), the curve, the run-up, and the
// speed at the middle setting (up / down is slower: there is less of it).
constexpr float kDeadZone = 0.20f, kFullPush = 0.95f, kCurve = 1.7f, kRunUp = 0.09f;
constexpr float kStickTurn = 165.0f * kDegree, kStickTilt = 105.0f * kDegree;
// The mouse: radians per pixel at the middle setting.
constexpr float kMouseTurn = 0.11f * kDegree;
constexpr float kSpeeds[10] = {0.3f, 0.45f, 0.6f, 0.8f, 1.0f, 1.25f, 1.55f, 1.95f, 2.45f, 3.1f};  // (mouse and stick, each its own)
// ARRIVING somewhere (see Arrive): the free camera takes over once the player
// walked this far, or turned it: pixels of mouse.
constexpr float kArrivedAfter = 1.5f, kMouseMeant = 3.0f;
// ... and the game's own "walk on out of the door" ends once they turned it this much.
constexpr float kTurnedEnough = 4.0f * kDegree;
// Switching: on = the shift, distance and lens ease to ours; off = the glide.
constexpr float kSettleTime = 0.9f, kLeaveTime = 0.7f;
// SCENERY: half the size of the frame around the eye the rays go to, the gap
// kept to what they hit, the closest it may get; in, out, and the wait before out.
constexpr float kNear = 0.5f, kSkin = 0.25f, kClosest = 0.5f;
constexpr float kInTime = 0.09f, kOutTime = 0.8f, kOutWait = 0.25f;
// SOMETHING PASSING BY: a hit that much nearer all at once, while nobody turns
// the camera, is an edge crossing the line of sight (a rock, a post; measured:
// 4 frames long, and the camera lunged from 9.4 to 4.2 units and crept back).
// It must last this long (s) first; shorter while the player steers, who may
// have turned it into a wall.
constexpr float kSudden = 1.5f, kSuddenWait = 0.14f, kSuddenWaitSteered = 0.03f;
// BACK TO A WALL: closer than this it gets too tight; it then rises, in these
// steps, to the first height with room, and looks over the player's head the
// closer it must sit. It STAYS there: until 2027-01-01 the player's own tilt was
// kept underneath and came back by itself once there was room, also when they
// had pushed against the block meanwhile (playtest: it does it by itself).
// Now the rise moves their tilt itself, and a push into a block does nothing.
// (Crash's house, one small room: at 5 units it looked down from the ceiling
// everywhere; a close camera is the better picture there.)
constexpr float kTight = 3.0f, kRoomEnough = 3.8f, kLiftStep = 14.0f * kDegree;
constexpr float kLiftTime = 0.5f, kOverHead = 1.3f, kSteepest = 84.0f * kDegree;
// A STAGE ROOM (Subject::pinned: Crash's house; 2027-01-02, asked for). It has no
// wall on the side its original camera looks in from: turned round, the picture shows
// the nothing behind the room, and up at the ceiling the room's edges. So there the
// free camera turns this far to either side of the original's direction (slowing
// down over the last part: no hard stop), tilts between these, never rises by itself,
// and has the original's lens and about its distance (x the setting's share of Normal).
// Furniture farther than kStageReach stops it there (the stove fills half the room);
// what stands right beside the player (the chest) is looked through as elsewhere. And a
// turn that leaves less than kStageRoom isn't taken.
constexpr float kStageTurn = 50.0f * kDegree, kStageSoft = 22.0f * kDegree;
constexpr float kStageLowest = -6.0f * kDegree, kStageHighest = 42.0f * kDegree, kStageDistance = 6.0f;
constexpr float kStageReach = 2.6f, kStageRoom = 2.4f;
// TURNING ALONG: after this long without steering, at most this fast.
constexpr float kFollowAfter = 1.2f, kFollowTurn = 65.0f * kDegree, kRunning = 8.0f;
// The player moved farther than this in one frame: carried off (a respawn, a
// warp), not walking: start anew.
constexpr float kTeleport = 8.0f;

struct Vec { float x = 0, y = 0, z = 0; };
Vec operator+(Vec a, Vec b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec operator*(Vec a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(Vec a, Vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
float Length(Vec a) { return std::sqrt(Dot(a, a)); }
Vec Load(const float f[3]) { return {f[0], f[1], f[2]}; }
void Store(float f[3], Vec v) { f[0] = v.x, f[1] = v.y, f[2] = v.z; }
bool Finite(Vec v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
float Mix(float a, float b, float k) { return a + (b - a) * k; }
float Smooth(float t) { t = std::clamp(t, 0.0f, 1.0f); return t * t * (3.0f - 2.0f * t); }
float Wrapped(float a) { return std::remainder(a, 2.0f * kPi); }  // -pi .. pi

// A critically damped spring (the co-op camera's): no overshoot, exact at any
// frame rate; `time` = about how long it takes to arrive.
struct Spring {
  float at = 0, speed = 0;
  void Set(float v) { at = v, speed = 0; }
  float Go(float goal, float time, float dt) {
    const float w = 4.0f / std::max(time, 1e-3f), e = std::exp(-w * dt);
    const float off = at - goal, k = speed + w * off;
    at = goal + (off + k * dt) * e;
    speed = (speed - w * k * dt) * e;
    return at;
  }
};

// A view as numbers around a point (file header). pitch > 0 = looking down
// on the player, from above.
struct Orbit {
  float yaw = 0, pitch = 0, back = 0, right = 0, up = 0, fov = kOriginalLens;
};
struct Axes { Vec r, u, f; };
Axes AxesOf(float yaw, float pitch) {
  // The game's axes: y up, yaw 0 looks along +z, right = up x forward.
  const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
  return {{cy, 0, -sy}, {sy * sp, cp, cy * sp}, {sy * cp, -sp, cy * cp}};
}
Orbit OrbitOf(const View& v, Vec point) {
  Orbit o;
  o.yaw = std::atan2(v.forward[0], v.forward[2]);
  o.pitch = std::asin(std::clamp(-v.forward[1], -1.0f, 1.0f));
  const Axes a = AxesOf(o.yaw, o.pitch);
  const Vec d = Load(v.eye) - point;
  o.back = -Dot(d, a.f), o.right = Dot(d, a.r), o.up = Dot(d, a.u), o.fov = v.fov;
  return o;
}
void ViewOf(const Orbit& o, Vec point, View& v) {
  const Axes a = AxesOf(o.yaw, o.pitch);
  Store(v.eye, point - a.f * o.back + a.r * o.right + a.u * o.up);
  Store(v.forward, a.f), Store(v.up, a.u);
  v.fov = o.fov;
}

enum class Mode { kOff, kOn, kLeaving };
struct Look {
  Mode mode = Mode::kOff;
  Spring px, py, pz;      // the point looked at
  Spring chest, want;     // its height over the feet; the distance asked for
  float yaw = 0, pitch = 0;
  Spring right, up, fov;  // what is left of the original's view after switching on
  Spring reach;           // how far back the scenery lets it sit
  bool rising = false;    // BACK TO A WALL: on its way up to rise_to
  float rise_to = 0;
  Spring rise;
  float blocked_for = 0;  // seconds something has been in the way all at once (kSudden)
  bool arriving = false;  // just came to a new place: the original's view (Arrive)
  float walked = 0;       // ... and how far they walked there
  bool original = false;  // switched to the original camera while playing (Using)
  float turned = 0;       // how far the player turned it since (radians)
  float launch = 0;       // 0..1: shot up by a springboard, until landing
  Spring trail{1.0f, 0};  // how much of its way behind the player the point may keep (a wall in between)
  float up_speed = 0;     // how fast they rise (units/s, averaged)
  float mouse[2] = {};    // mouse movement not shown yet (Camera Smoothing), radians
  float clear_for = 0;    // seconds the way farther out has been free
  float since_on = 0;     // seconds since switching on
  // 0..1 of the way back to the original: a spring behind a short lag, so it
  // sets off and turns round (switched on again half-way) without a kick.
  Spring leaving;
  float leaving_goal = 0;
  float turn[2] = {}, tilt[2] = {};  // the stick's speed through the run-up's two steps ([1] = now)
  float idle = 0;         // seconds since somebody steered
  bool by_mouse = false;  // ... and with what
  float follow = 0;       // 0..1: turning along
  Vec last_feet;
  bool was_under = false;  // digging, the frame before
  bool stage = false;      // A STAGE ROOM, and which way its original camera looks
  float stage_yaw = 0;
  bool known = false;     // last_feet is from the frame before
};
Look g_look[4];

// --- Input (written by the controller poll, read by Drive: same thread) -----------
struct Input {
  float x = 0, y = 0;     // the right stick after the dead zone and the curve
  bool pressed = false;   // its click, last poll
};
Input g_input[4];
std::atomic<bool> g_reticle[4] = {};

// The player whose camera the mouse turns: the keyboard's, while they play on
// it (player 1 may hold a controller too: the one used last), -1 = nobody.
int MousePlayer() {
  if (net::Active()) return prompt_icons::KeysLookFor(0) ? net::LocalSlot() : -1;
  const kbm::PlayerAssignment* players = kbm::PlayerAssignment::Get();
  if (!players) return -1;
  for (int p = 0; p < 4; ++p) {
    if (players->KeyboardAnswersFor(uint32_t(p))) return p != 0 || prompt_icons::KeysLookFor(0) ? p : -1;
  }
  return -1;
}
bool CanSteer() { return more_players::InPlay() && !more_players::Loading() && !menu_input::MenuOnScreen(); }

template <typename T>
T Value(Setting s, int p) {
  const char* name = FlagName(s, p);
  return name ? rex::cvar::Query<T>(name) : T{};
}

float LensOf(int p) {
  return float(std::clamp(int(Value<int32_t>(Setting::kFov, p)), kLensLeast, kLensMost)) * kDegree;
}

// ONLY WHAT IS SEEN AND IS NO PROP STOPS THE CAMERA (playtest, 2027-01-01;
// native/seen_scenery.h: props are drawn see-through instead). The game's
// collision ray also meets the props' collision shapes and invisible walls
// that keep players from edges. So a hit counts if the level's own surface is
// drawn about there; if not, it goes on behind it, as long as that place has
// been drawn at all (there is ground below it): what the camera has never
// looked at yet is believed, or it would back through an unseen wall.
float LevelHit(PPCContext& ctx, uint8_t* base, const float from[3], const float to[3], float drawn, bool props_stop) {
  float start[3] = {from[0], from[1], from[2]}, gone = 0;
  for (int tries = 0; tries < 4; ++tries) {
    const float hit = coop_camera::SceneryHit(ctx, base, start, to);
    if (hit > 1e29f) return hit;
    if (std::fabs(gone + hit - drawn) < 1.5f) return gone + hit;
    float d[3], length = 0, at[3];
    for (int k = 0; k < 3; ++k) d[k] = to[k] - start[k], length += d[k] * d[k];
    length = std::sqrt(length);
    for (int k = 0; k < 3; ++k) at[k] = start[k] + d[k] / length * hit;
    const bool prop = seen_scenery::OnProp(at);
    if (prop && props_stop && gone + hit > kStageReach) return gone + hit;
    if (!prop) {
      const float above[3] = {at[0], at[1] + 0.5f, at[2]}, below[3] = {at[0], at[1] - 12.0f, at[2]};
      if (seen_scenery::Hit(above, below) > 1e29f) return gone + hit;
    }
    const float on = hit + 0.3f;
    if (on >= length) return 1e30f;
    for (int k = 0; k < 3; ++k) start[k] += d[k] / length * on;
    gone += on;
  }
  return 1e30f;
}

// How far back the camera may sit: `want`, or less where scenery is in the
// way. Five rays from the point to a small frame around the eye.
float Clear(PPCContext& ctx, uint8_t* base, Vec point, const Axes& a, float want, float lens, bool stage) {
  // The frame: a little more than what the lens sees at its near edge.
  const float half = std::max(0.45f, kNear * std::tan(0.5f * lens) + 0.05f);
  float clear = want;
  const float reach = want + kSkin;
  constexpr float kCorners[5][2] = {{0, 0}, {1, 1}, {-1, 1}, {1, -1}, {-1, -1}};
  // What is DRAWN counts too (native/seen_scenery.h: much of the scenery has
  // no collision), but only when it hides the middle and at least two corners:
  // a pole, a rope or a blade of grass passing by must not pull the camera in.
  float seen = want;
  int seen_hits = 0;
  bool seen_middle = false;
  for (const auto& c : kCorners) {
    const Vec to = point - a.f * reach + a.r * (c[0] * half) + a.u * (c[1] * 0.45f);
    float from3[3], to3[3];
    Store(from3, point), Store(to3, to);
    const float drawn = seen_scenery::Hit(from3, to3);
    const float hit = LevelHit(ctx, base, from3, to3, drawn, stage);
    const float length = Length(to - point);
    if (hit < length) clear = std::min(clear, hit / length * reach - kSkin);
    if (drawn < length) {
      seen = std::min(seen, drawn / length * reach - kSkin);
      ++seen_hits, seen_middle = seen_middle || &c == &kCorners[0];
    }
  }
  if (seen_middle && seen_hits >= 3) clear = std::min(clear, seen);
  return std::max(clear, std::min(kClosest, want));
}

// Distance asked for: the setting, longer for a titan, shorter from below
// (the ground is right there), a little longer from high above.
float WantedDistance(int p, bool titan, float pitch, bool stage) {
  if (stage) return kStageDistance * kDistance[std::clamp(Value<int32_t>(Setting::kDistance, p), 0, 2)] / kDistance[1];
  float d = kDistance[std::clamp(Value<int32_t>(Setting::kDistance, p), 0, 2)] * (titan ? kTitanFarther : 1.0f);
  d *= Mix(0.55f, 1.0f, Smooth((pitch - kLowest) / (18.0f * kDegree - kLowest)));
  return d * Mix(1.0f, 1.12f, Smooth((pitch - 30.0f * kDegree) / (kHighest - 30.0f * kDegree)));
}

const Softness& SoftnessOf(int p) { return kSoftness[std::clamp(Value<int32_t>(Setting::kSmoothing, p), 0, 3)]; }
float SpeedOf(Setting s, int p) { return kSpeeds[std::clamp(Value<int32_t>(s, p), 1, 10) - 1]; }

// Switching on, or done arriving: from `view`, the one on screen.
void Start(Look& l, int p, const Subject& s, const View& view) {
  const float chest = s.titan ? kTitanChest : kChest;
  l.px.Set(s.target[0]), l.py.Set(s.target[1]), l.pz.Set(s.target[2]);
  l.chest.Set(chest);
  const Orbit o = OrbitOf(view, {s.target[0], s.target[1] + chest, s.target[2]});
  l.mode = Mode::kOn;
  l.yaw = o.yaw, l.pitch = std::clamp(o.pitch, kLowest, kHighest);
  l.rising = false;
  l.want.Set(o.back), l.reach.Set(o.back), l.right.Set(o.right), l.up.Set(o.up), l.fov.Set(o.fov);
  l.since_on = 0;
  l.clear_for = l.follow = l.leaving_goal = 0;
  l.leaving.Set(0);
  l.turn[0] = l.turn[1] = l.tilt[0] = l.tilt[1] = 0;
  l.trail.Set(1.0f);
  l.idle = l.blocked_for = l.launch = l.up_speed = 0;
}

// The mouse's movement since the last frame, into l.mouse. True = it moved.
bool TakeMouse(Look& l, int p, bool can) {
  kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get();
  if (!driver || p != MousePlayer()) {
    l.mouse[0] = l.mouse[1] = 0;
    return false;
  }
  float mx = 0, my = 0;
  driver->TakeLook(&mx, &my);
  if (!can) {
    l.mouse[0] = l.mouse[1] = 0;
    return false;
  }
  const float speed = SpeedOf(Setting::kMouseSpeed, p) * kMouseTurn;
  l.mouse[0] += mx * speed, l.mouse[1] += my * speed * (Value<bool>(Setting::kInvert, p) ? -1.0f : 1.0f);
  return mx != 0 || my != 0;
}

// ARRIVING (playtest, 2027-01-01: entering a new area can put the camera in
// awkward positions). The designers placed the original camera for every
// entrance, respawn and cutscene's end. The free camera used to copy its
// direction on the very first frame, when it may still be on its way there (or
// under the loading picture), and sat down at a distance of its own. Now the
// original's whole view is shown, untouched, until the player walks a few steps
// or turns the camera; only then does the free camera take over, from exactly
// that picture, as when it is switched on. True = still arriving.
bool Arrive(Look& l, int p, Vec moved) {
  const bool can = CanSteer();
  TakeMouse(l, p, can);
  const float pixel = SpeedOf(Setting::kMouseSpeed, p) * kMouseTurn;
  const bool steered = can && (g_input[p].x != 0 || g_input[p].y != 0 || std::hypot(l.mouse[0], l.mouse[1]) > kMouseMeant * pixel);
  if (can) l.walked += std::hypot(moved.x, moved.z);
  else l.walked = 0;  // (carried along under a loading picture or by a script)
  if (!steered && l.walked < kArrivedAfter) return true;
  l.arriving = false;
  return false;
}

// The player steers: stick and mouse into yaw / pitch.
void Steer(PPCContext& ctx, uint8_t* base, Look& l, int p, Vec point, float tight, float dt) {
  const float speed = SpeedOf(Setting::kStickSpeed, p);
  const Softness& soft = SoftnessOf(p);
  const float upside = Value<bool>(Setting::kInvert, p) ? -1.0f : 1.0f;
  const bool can = CanSteer();
  const float sx = can ? g_input[p].x : 0.0f, sy = can ? g_input[p].y : 0.0f;
  // The run-up (both ways: letting go stops as softly).
  // Two steps one after the other: the speed itself starts from a standstill.
  const float ease = 1.0f - std::exp(-dt / (kRunUp * 0.3f * soft.stick));
  auto run_up = [ease](float v[2], float goal) {
    v[0] += (goal - v[0]) * ease;
    return v[1] += (v[0] - v[1]) * ease;
  };
  const float pitch_before = l.pitch;
  float yaw = run_up(l.turn, sx * kStickTurn * speed) * dt;
  float pitch = -run_up(l.tilt, sy * kStickTilt * speed) * upside * dt;  // stick up = look up = the camera goes down
  bool steered = sx != 0 || sy != 0;
  if (steered) l.by_mouse = false;
  if (TakeMouse(l, p, can)) steered = l.by_mouse = true;
  // A mouse reports in uneven lumps, and a hand trembles: each movement is
  // spread over a few hundredths of a second. None of it is ever lost.
  const float share = soft.mouse > 0 ? 1.0f - std::exp(-dt / soft.mouse) : 1.0f;
  const float mouse_yaw = l.mouse[0] * share, mouse_pitch = l.mouse[1] * share;
  l.mouse[0] -= mouse_yaw, l.mouse[1] -= mouse_pitch;
  yaw += mouse_yaw, pitch += mouse_pitch;
  l.turned += std::fabs(yaw);
  if (l.stage) {  // towards an end: slower and slower
    const float off = Wrapped(l.yaw - l.stage_yaw), left = kStageTurn - (yaw > 0 ? off : -off);
    yaw *= std::clamp(left / kStageSoft, 0.0f, 1.0f);
  }
  if (l.stage && yaw != 0) {
    const float before = Clear(ctx, base, point, AxesOf(l.yaw, pitch_before), l.want.at, l.fov.at, true);
    const float after = Clear(ctx, base, point, AxesOf(l.yaw + yaw, pitch_before), l.want.at, l.fov.at, true);
    if (after < kStageRoom && after < before) yaw = 0, l.turn[0] = l.turn[1] = 0;
  }
  l.yaw = Wrapped(l.yaw + yaw);
  // (It may have risen above kHighest by itself: no jump back down.)
  l.pitch = l.stage ? std::clamp(l.pitch + pitch, std::min(kStageLowest, pitch_before), std::max(kStageHighest, pitch_before))
                    : std::clamp(l.pitch + pitch, kLowest, std::max(kHighest, pitch_before));
  // INTO A BLOCK: a tilt to where there is no room isn't taken at all.
  if (l.pitch != pitch_before && !l.stage && l.reach.at < tight + 2.0f) {
    const float before = Clear(ctx, base, point, AxesOf(l.yaw, pitch_before), l.want.at, l.fov.at, l.stage);
    const float after = Clear(ctx, base, point, AxesOf(l.yaw, l.pitch), l.want.at, l.fov.at, l.stage);
    if (after < tight + 0.1f && after < before) l.pitch = pitch_before, l.tilt[0] = l.tilt[1] = 0;
  }
  if (l.pitch < pitch_before) l.rising = false;
  l.idle = steered ? 0.0f : l.idle + dt;
}

// TURNING ALONG while running (file header): by the sideways part of the run.
void TurnAlong(Look& l, int p, Vec moved, float dt) {
  const float run = std::hypot(moved.x, moved.z) / dt;
  const bool on = l.idle > kFollowAfter && !l.by_mouse && run > 1.5f && Value<bool>(Setting::kFollow, p);
  l.follow += ((on ? 1.0f : 0.0f) - l.follow) * (1.0f - std::exp(-dt / (on ? 0.5f : 0.15f)));
  if (run < 0.5f || l.follow < 0.01f) return;
  const float aside = std::sin(std::atan2(moved.x, moved.z) - l.yaw);
  l.yaw = Wrapped(l.yaw + aside * kFollowTurn * std::min(run / kRunning, 1.0f) * l.follow * dt);
}

int PlayersIn() {
  int n = 0;
  for (int p = 0; p < 4; ++p) n += menu_input::PlayerPlays(p);
  return n;
}
}  // namespace

const char* FlagName(Setting s, int p) {
  static const char* const kNames[8][4] = {
#define CRASHMOM_FOUR(name) {name "1", name "2", name "3", name "4"}
      CRASHMOM_FOUR("free_camera_player"), CRASHMOM_FOUR("free_camera_mouse_speed_player"),
      CRASHMOM_FOUR("free_camera_stick_speed_player"), CRASHMOM_FOUR("free_camera_smoothing_player"),
      CRASHMOM_FOUR("free_camera_invert_player"), CRASHMOM_FOUR("free_camera_distance_player"),
      CRASHMOM_FOUR("free_camera_follow_player"),
      CRASHMOM_FOUR("free_camera_fov_player")};
#undef CRASHMOM_FOUR
  // ONLINE this PC's player may be number 2-4 of the session: still the person
  // sitting here, with the settings they use alone (player 1's).
  if (net::Active()) p = 0;
  return p >= 0 && p < 4 ? kNames[int(s)][p] : nullptr;
}
bool Chosen(int p) { return p >= 0 && p < 4 && Value<bool>(Setting::kOn, p); }
namespace {
// The setting allows it AND they haven't switched to the original meanwhile.
bool Using(int p) { return Chosen(p) && !g_look[p].original; }
}  // namespace

Blocked Why(int) {
  if (!net::Active() && !split_screen::Wanted() && PlayersIn() > 1) return Blocked::kSharedPicture;
  return Blocked::kNo;
}

bool Steering(int p) { return p >= 0 && p < 4 && g_look[p].mode == Mode::kOn; }
bool OwnsStick(int p) { return Steering(p) && !g_look[p].arriving; }
bool EndsWalkingOn(int p) { return OwnsStick(p) && g_look[p].turned > kTurnedEnough; }
void NoteReticle(int p, bool on) {
  if (p >= 0 && p < 4) g_reticle[p] = on;
}

namespace {
// Player p has a reticle: a mask's, or a titan's that has one (TK, holding
// guard). (The reticle's "on" alone isn't enough: with Mouse Aiming on
// Crosshair it stays on while the player is on foot.)
bool Aiming(int p) { return g_reticle[p] && (more_players::HostPlayerOf(p) >= 0 || more_players::TitanOfPlayer(p)); }
// The view they see is turned by themselves (not their carrier's).
bool OwnView(int p) { return net::Active() || more_players::HostPlayerOf(p) < 0; }
}  // namespace

bool MouseTurns() {
  const int p = MousePlayer();
  if (p < 0 || p > 3 || !Steering(p) || free_camera::Enabled() || !CanSteer()) return false;
  // A mask in split screen is shown its carrier's view and can't turn it: the
  // mouse moves their reticle, as with the original camera.
  return !(Aiming(p) && !OwnView(p));
}

// AIMING WITH THE FREE CAMERA AND THE MOUSE (2027-01-02). The mouse used to move
// the reticle then and the camera stood still: TK holding guard could only aim at what
// was in the picture already, never behind him. Now the mouse goes on turning the
// camera and the reticle stands in the picture's middle, over the player's head: he
// aims where he looks. (A controller needs none of this: the game aims with the
// LEFT stick, the camera has the right one.)
bool AimsByLooking(int p) { return p >= 0 && p < 4 && p == MousePlayer() && MouseTurns() && Aiming(p); }
bool TurnedJustNow(int p) { return Steering(p) && g_look[p].idle < 0.15f; }

void FollowHost(int p, int host) {
  if (p < 0 || p > 3 || host < 0 || host > 3 || p == host) return;
  const bool original = g_look[p].original;  // (their own switch)
  g_look[p] = g_look[host];
  g_look[p].original = original;
  seen_scenery::LookAs(p, host);
}

void FilterPad(uint32_t user, uint8_t* g, bool connected) {
  // Online this PC's device arrives on socket 0 and the network moves it to
  // its player's (net/state_sync.cpp); the other sockets are other PCs'.
  const int p = net::Active() && more_players::InPlay() ? (user == 0 ? net::LocalSlot() : -1) : int(user);
  if (p < 0 || p > 3) return;
  Input& in = g_input[p];
  if (!connected || !g) {
    in = Input{};
    return;
  }
  constexpr uint8_t kRightThumb = 0x80;  // X_INPUT_GAMEPAD_RIGHT_THUMB, in the buttons' low byte
  const bool pressed = (g[1] & kRightThumb) != 0;
  const int32_t state = CanSteer() ? 1 : 0;
  // THE SWITCH WORKS ONLY WITH THE SETTING ON (playtest, 2027-01-01): Camera
  // Mode: Original = always the original, whatever is pressed. With Free
  // Camera the click goes back and forth; the setting itself stays as it is,
  // and turning it on anew starts with the free camera.
  if (!Chosen(p)) {
    g_look[p].original = false;
  } else if (pressed && !in.pressed && state && Why(p) == Blocked::kNo) {
    g_look[p].original = !g_look[p].original;
    REXLOG_INFO("Free camera: player {} switches it {}", p + 1, g_look[p].original ? "off" : "on");
  }
  in.pressed = pressed;
  auto axis = [g](int at) { return std::max(-1.0f, float(int16_t(uint16_t(g[at]) << 8 | g[at + 1])) / 32767.0f); };
  const float x = axis(8), y = axis(10), push = std::hypot(x, y);
  in.x = in.y = 0;
  if (push > kDeadZone) {
    const float k = std::pow(std::min((push - kDeadZone) / (kFullPush - kDeadZone), 1.0f), kCurve) / push;
    in.x = x * k, in.y = y * k;
  }
  if (Steering(p)) std::memset(g + 8, 0, 4);  // the camera's now, not the spin's
}

bool Drive(PPCContext& ctx, uint8_t* base, int p, const Subject& s, float dt, View& view) {
  if (p < 0 || p > 3) return false;
  Look& l = g_look[p];
  const Vec feet = Load(s.feet);
  if (!Finite(feet) || !Finite(Load(s.target)) || !Finite(Load(view.eye)) || !Finite(Load(view.forward))) return false;  // (a level's very first frame)
  dt = std::clamp(dt, 0.0f, 0.1f);
  const Vec moved = l.known ? feet - l.last_feet : Vec{};
  // (Coming up from a dig moves the body 8 units at once: no reason to start anew.)
  const bool dug = s.underground || l.was_under;
  const bool anew = s.cut || (l.known && !dug && Length(moved) > kTeleport);
  l.last_feet = feet, l.known = true, l.was_under = s.underground;
  l.stage = s.pinned;
  l.stage_yaw = std::atan2(view.forward[0], view.forward[2]);

  const bool wanted = Using(p) && s.own_picture && !s.underground;
  if (wanted && l.mode != Mode::kOff && (anew || more_players::Loading()) && !l.arriving) {
    l.arriving = true, l.walked = l.turned = 0;
  }
  if (wanted && l.mode == Mode::kOff) {
    l.arriving = anew || more_players::Loading();
    l.walked = 0, l.turned = l.arriving ? 0.0f : kPi;
    Start(l, p, s, view);
  } else if (l.mode == Mode::kOff) {
    seen_scenery::Stop(p);
    return false;
  } else if (!wanted) {
    if (anew) {  // the picture cut anyway: nothing to glide from
      l.mode = Mode::kOff;
      seen_scenery::Stop(p);
      return false;
    }
    if (l.mode == Mode::kOn) l.mode = Mode::kLeaving;
  } else if (l.mode == Mode::kLeaving) {
    l.mode = Mode::kOn;  // changed their mind on the way: from what shows now (below)
  }

  if (l.arriving) {
    if (!wanted) {  // (the original's view is what shows: nothing to glide back from)
      l.arriving = false, l.mode = Mode::kOff;
      seen_scenery::Stop(p);
      return false;
    }
    const bool still = Arrive(l, p, anew ? Vec{} : moved);
    Start(l, p, s, view);  // the free camera's numbers = the picture shown, every frame
    if (still) {
      seen_scenery::Stop(p);
      if (REXCVAR_GET(debug_free_look_trace)) {
        REXLOG_INFO("Free camera: P{} arriving: the original's view, yaw {:.1f} pitch {:.1f}, walked {:.2f}", p + 1, l.yaw / kDegree,
                    l.pitch / kDegree, l.walked);
      }
      return false;
    }
  }

  // --- The point looked at ---------------------------------------------------------
  // (Digging: the body drops into the ground at once; the point stays up while
  // the picture glides to the original camera.)
  const Softness& soft = SoftnessOf(p);
  const float off_ground = feet.y - s.target[1];
  // (Averaged over a few hundredths of a second: at high frame rates a step up
  // a stair is a tall jump in one frame, and no launch.)
  if (dt > 0) l.up_speed += (moved.y / dt - l.up_speed) * (1.0f - std::exp(-dt / kLaunchTime));
  const float launched = Smooth((l.up_speed - kLaunch[0]) / (kLaunch[1] - kLaunch[0]));
  if (launched > l.launch) l.launch += (launched - l.launch) * (1.0f - std::exp(-dt / 0.1f));  // (no kick)
  if (off_ground < 0.3f && moved.y <= 0) l.launch = 0;
  const float height = s.underground ? l.py.at : std::max(s.target[1], feet.y - Mix(kHeldMost, kHeldLaunched, l.launch));
  auto time = [](float slow, float fast, float behind, const float range[2]) {
    return Mix(slow, std::min(slow, fast), Smooth((behind - range[0]) / (range[1] - range[0])));
  };
  const float level = time(soft.level, kPointTime, std::hypot(s.target[0] - l.px.at, s.target[2] - l.pz.at), kPointNear);
  l.px.Go(s.target[0], level, dt), l.pz.Go(s.target[2], level, dt);
  l.py.Go(height, time(soft.height, kPointHeightTime, std::fabs(height - l.py.at), kHeightNear), dt);
  l.chest.Go(s.titan ? kTitanChest : kChest, 0.5f, dt);
  Vec point{l.px.at, l.py.at + l.chest.at, l.pz.at};
  point.y += kOverHead * (1.0f - Smooth((l.reach.at - 1.5f) / 3.5f)) * std::clamp(1.0f - l.leaving.at, 0.0f, 1.0f);
  if (!s.underground) {
    // It trails the player a little: never on the far side of a wall they
    // just came round (the rays below start from it).
    const Vec body = feet + Vec{0, l.chest.at, 0};
    float a[3], b[3];
    Store(a, body), Store(b, point);
    const float gap = Length(point - body), hit = gap > 0.05f ? coop_camera::SceneryHit(ctx, base, a, b) : 1e30f;
    // (Eased: landing on a ledge with the point still at the height before the
    // jump puts the ledge itself in between; at once, the picture hopped by 2 units.)
    point = body + (point - body) * l.trail.Go(hit < gap ? 0.8f * hit / gap : 1.0f, kTrailTime, dt);
  }

  const float size = s.titan ? kTitanFarther : 1.0f;
  // --- Steering --------------------------------------------------------------------
  if (l.mode == Mode::kOn) {
    Steer(ctx, base, l, p, point, kTight * size, dt);
    if (dt > 0) TurnAlong(l, p, moved, dt);
    if (l.stage) {  // (the original may turn a little as the player walks: kept within reach of it, softly)
      const float off = Wrapped(l.yaw - l.stage_yaw), over = std::fabs(off) - kStageTurn;
      if (over > 0) l.yaw = Wrapped(l.yaw - std::copysign(over * (1.0f - std::exp(-dt / 0.15f)), off));
    }
  }
  const float way = l.mode == Mode::kLeaving ? 1.0f : 0.0f;
  l.leaving_goal += (way - l.leaving_goal) * (1.0f - std::exp(-dt / (0.15f * kLeaveTime)));
  l.leaving.Go(l.leaving_goal, 0.8f * kLeaveTime, dt);
  l.since_on += dt;
  const float settle = l.since_on < 2.0f ? kSettleTime : 0.45f;
  l.want.Go(WantedDistance(p, s.titan, l.pitch, l.stage), settle, dt);
  l.right.Go(0, kSettleTime, dt), l.up.Go(0, kSettleTime, dt), l.fov.Go(l.stage ? kOriginalLens : LensOf(p), kSettleTime, dt);

  // --- Scenery ---------------------------------------------------------------------
  seen_scenery::Want(s.feet);
  float clear = Clear(ctx, base, point, AxesOf(l.yaw, l.pitch), l.want.at, l.fov.at, l.stage);
  if (clear < std::min(l.want.at, kTight * size) && !s.underground && !l.stage && l.mode == Mode::kOn) {
    float best = l.pitch, most = clear;
    for (float pitch = l.pitch + kLiftStep; pitch < kSteepest + kLiftStep; pitch += kLiftStep) {
      const float high = std::min(pitch, kSteepest);
      const float room = Clear(ctx, base, point, AxesOf(l.yaw, high), l.want.at, l.fov.at, l.stage);
      if (room > most + 0.3f) most = room, best = high;
      if (room >= std::min(l.want.at, kRoomEnough * size)) break;
    }
    if (best > l.pitch) {
      if (!l.rising) l.rise.Set(l.pitch);
      l.rising = true, l.rise_to = best;
    }
  }
  if (l.rising) {
    l.rise.at = l.pitch;
    l.pitch = l.rise.Go(l.rise_to, kLiftTime, dt);
    if (l.pitch > l.rise_to - 0.3f * kDegree) l.rising = false;
    clear = Clear(ctx, base, point, AxesOf(l.yaw, l.pitch), l.want.at, l.fov.at, l.stage);
  }
  if (s.underground) {
    // (the rays would hit the ground the player is in)
  } else if (clear < l.reach.at - kSudden && (l.blocked_for += dt) < (l.idle > 0.2f ? kSuddenWait : kSuddenWaitSteered)) {
    l.reach.Go(l.reach.at, 0.2f, dt);  // SOMETHING PASSING BY: not yet
  } else if (clear < l.reach.at) {
    // In: quickly; softly right after switching on (the original may look
    // past things the rays hit, and that must not be a jolt).
    l.clear_for = 0;
    l.reach.Go(clear, Mix(0.5f, kInTime, Smooth(l.since_on / kSettleTime)), dt);
  } else if ((l.clear_for += dt) > kOutWait || l.reach.at >= l.want.at - 0.5f) {
    l.reach.Go(clear, kOutTime, dt);
  } else {
    l.reach.Go(l.reach.at, 0.2f, dt);  // (waits; what speed it had runs out softly)
  }

  // (Kept while it is moving in for it; over when the way is free again.)
  if (clear > l.reach.at - 0.3f) l.blocked_for = 0;

  // --- The view ---------------------------------------------------------------------
  Orbit o{l.yaw, l.pitch, std::min(l.reach.at, l.want.at), l.right.at, l.up.at, l.fov.at};
  if (l.leaving.at > 1e-4f || l.mode == Mode::kLeaving) {
    if (l.mode == Mode::kLeaving && l.leaving.at > 0.9995f) {
      l.mode = Mode::kOff;
      seen_scenery::Stop(p);
      return false;
    }
    const Orbit to = OrbitOf(view, point);
    const float k = l.leaving.at;
    o.yaw = Wrapped(o.yaw + Wrapped(to.yaw - o.yaw) * k);
    o.pitch = Mix(o.pitch, to.pitch, k), o.back = Mix(o.back, to.back, k);
    o.right = Mix(o.right, to.right, k), o.up = Mix(o.up, to.up, k), o.fov = Mix(o.fov, to.fov, k);
  }
  ViewOf(o, point, view);
  {
    float at[3];
    Store(at, point);
    seen_scenery::Look(p, view.eye, view.forward, view.up, at, l.chest.at / kChest, l.mode == Mode::kOn, dt);  // props in between: see-through
  }
  if (REXCVAR_GET(debug_free_look_trace)) {
    REXLOG_INFO("Free camera: P{} {} eye {:.3f} {:.3f} {:.3f} yaw {:.2f} pitch {:.2f} back {:.2f} want {:.2f} clear {:.2f} "
                "leaving {:.2f} follow {:.2f} point {:.2f} {:.2f} {:.2f} target {:.2f} {:.2f} {:.2f} feet {:.2f} {:.2f} {:.2f}",
                p + 1, l.mode == Mode::kOn ? "on" : "leaving", view.eye[0], view.eye[1], view.eye[2], o.yaw / kDegree,
                o.pitch / kDegree, o.back, l.want.at, clear, l.leaving.at, l.follow, point.x, point.y, point.z, s.target[0],
                s.target[1], s.target[2], feet.x, feet.y, feet.z);
  }
  return true;
}

}  // namespace free_look
