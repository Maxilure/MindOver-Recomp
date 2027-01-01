// =============================================================================
// players/coop_camera.cpp -- the shared co-op camera: one picture, 2-4 players
// =============================================================================
// THE GAME'S CAMERA (findings/28 s.1 + s.12, short version). A level is filled
// with CAMERA VOLUMES the designers placed. Each maps "where the player is" to
// "where the camera sits and looks", smoothly, with a zoom range. With one
// player it is always right: inside the level, looking the designed way.
//
// WHAT WAS WRONG BEFORE (two reworks, 2026-10-06 and 2026-11-14). The old
// co-op camera fed that machine ONE made-up player, the middle of everybody,
// and then corrected the result: a distance fit reading last frame's picture
// (so it chased itself), rules with yes / no answers (is the middle inside a
// volume? does a ray hit?) that flipped and moved the aim, springs on springs.
// And it was either ON or OFF: a partner turning into a mask or dying switched
// it off, and the picture lurched to the original camera in ONE frame
// (measured 2026-12-29: 8 units at a mask, 11 and 19 at a death; a running
// player moves the camera 0.15 a frame).
//
// NOW (third rework, 2026-12-29, findings/28 s.15). Split screen taught us to
// run the game's own one-player camera once PER PLAYER, exactly as the
// original would (players/split_screen.cpp). So:
//   1. Every player in game has their real one-player camera (SoloView).
//   2. Every player has a WEIGHT, 0..1, that only ever GLIDES. The shared
//      picture is the weighted blend of the players' cameras: what they look
//      at, which way, from how far, through which lens. Joining = a weight
//      gliding up; a mask, a death, dropping out = gliding down. With one
//      weight left the blend IS that player's original camera, so there is no
//      switching on or off any more.
//   3. If somebody would be outside the picture it moves straight BACK, by an
//      amount computed directly from the blend (NeedOf: no search, nothing
//      read back from the last picture), up to the area's own designed
//      farthest distance.
//   4. A partner who can't be shown even from there (too far, behind
//      scenery, in a place filmed from the other side) is LET GO: their weight
//      glides to 0 and the camera is the lead player's own. The game's B button
//      brings them back as a mask (findings/28 s.4). Whether they fit is
//      worked out as if they were fully counted, so letting go can't change
//      the answer (no back and forth).
//   5. A NEW LEAD far from what is on screen (the lead died, the partner is half
//      a level away) is a cut, like the original's, not a flight through the
//      scenery (kCutBeyond).
//   6. SAFETY NET (JOLTS): whatever still jumps in one frame (a script, a
//      teleport, a new lead) is noticed and eased out.
// With one player nothing here runs: the original camera, untouched.
// Online every PC shows its own player (RunOnlineCamera): not here either.
//
// --debug_coop_camera_trace logs the drawn camera and the players;
// tools: notes/scratch-tools/coop-camera-3 (motion.py measures the motion).
#include "coop_camera.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "more_players.h"
#include "../net/state_sync.h"
#include "split_screen.h"

REXCVAR_DEFINE_BOOL(coop_camera, true, "CrashMoM",
                    "Co-op camera: frame every player in game (blend their own cameras, back off until all "
                    "fit); false = the original camera that follows one player");
REXCVAR_DEFINE_DOUBLE(coop_camera_max_distance, 30.0, "CrashMoM",
                      "Co-op camera: the farthest it ever sits from the players (game units; the original's "
                      "range is about 12-20)");
REXCVAR_DEFINE_DOUBLE(coop_camera_reach, 1.0, "CrashMoM",
                      "Co-op camera: how far it may back off compared to the area's own farthest camera distance "
                      "(1 = never farther than the original camera; 1.3 = 30% farther)");
REXCVAR_DEFINE_DOUBLE(coop_camera_group_focus, 2.0, "CrashMoM",
                      "Co-op camera (3-4 players): how much more a GROUP of players near each other counts "
                      "in the centre than a player on their own (each player counts by group size to this "
                      "power; 0 = everyone counts the same)");
REXCVAR_DEFINE_DOUBLE(coop_camera_room, 2.0, "CrashMoM",
                      "Co-op camera: how much of each player's surroundings must stay on screen (game units "
                      "left / right of them and beyond them; Crash is about 2 tall). 0 = just the players");
REXCVAR_DEFINE_BOOL(coop_camera_pinned_rooms, true, "CrashMoM",
                    "Co-op camera: in rooms whose camera never moves in the original (Crash's house), widen the "
                    "view instead of backing off (backing off there shows the outside)");
REXCVAR_DEFINE_BOOL(coop_camera_walls, true, "CrashMoM",
                    "Co-op camera: don't share the picture through scenery (a cliff or wall between the players' "
                    "cameras): stay with the lead player's own camera there");
REXCVAR_DEFINE_BOOL(debug_coop_camera_trace, false, "CrashMoM",
                    "Debug: log the game camera, the players and the camera volume's numbers (co-op camera)");
REXCVAR_DEFINE_INT32(debug_coop_camera_trace_every, 10, "CrashMoM",
                     "Debug: --debug_coop_camera_trace logs every Nth camera frame");

namespace coop_camera {
namespace {

constexpr int kMaxPlayers = 4;
constexpr uint32_t kPlayerStates = 0x8259B11C;  // u32 per player (4 entries since more_players)
constexpr uint32_t kInGame = 2;                 // ECoOpPlayerState IN_GAME
constexpr uint32_t kFocusPlayer = 0x825B0008 + 40;  // the game object's focus player

// VectorCamera (findings/27): position / direction / up, horizontal field of
// view (radians) and aspect ratio.
constexpr uint32_t kCamPosition = 216, kCamDirection = 228;
constexpr uint32_t kCamFovX = 16;
// CCameraInterestBehaviour: +28 its actor, +56 flags (0x10 = fixed position).
constexpr uint32_t kInterestActor = 28, kInterestFlags = 56;
// An interest record of the volume behaviour (36 bytes): +4 the interest.
constexpr uint32_t kRecordInterest = 4;
// CCameraVolumeBehaviour: the volume it is in (index), the zoom now.
constexpr uint32_t kVolumeIndex = 264, kVolumeDistance = 296;

// --- Tuning ---------------------------------------------------------------------
// How much of the picture the players may use (fractions of the half-width /
// half-height from the centre): HUDs sit in the corners.
constexpr float kMarginX = 0.78f, kMarginTop = 0.62f, kMarginBottom = 0.85f;
constexpr float kCrashHeight = 2.0f, kTitanHeight = 4.5f;
// WEIGHTS: a joiner pops out of the mask in a jump ~4 units up; they start to
// count kJoinWait seconds later, over about kJoinTime. Leaving (mask, death,
// drop out) takes about kLeaveTime, being let go / picked up again kLetGoTime.
// The farther apart the two cameras, the longer it takes (GlideTime): the
// picture never travels faster than about 1.5 x kGlideSpeed units a second (a
// running Crash does 8-9).
constexpr float kJoinWait = 0.35f, kJoinTime = 0.8f, kLeaveTime = 0.6f, kLetGoTime = 0.7f;
constexpr float kGlideSpeed = 13.0f, kGlideMost = 2.5f;
// BACKING OFF: out within about kBackTime; the need is remembered on its way
// down (it falls at most kNeedFall units a second), so players milling about
// don't pump the picture in and out.
constexpr float kBackTime = 0.55f, kNeedFall = 3.0f;
constexpr float kShiftTime = 0.35f;
// LETTING GO is a clear yes or no with room in between (kTakeBack), then the
// weight glides: a first version shared "a little" near the limit, and the
// picture settled between the two players with neither in it. How far past the
// farthest distance (units) both are still shown, sharing the picture's edges;
// and how different their cameras' directions may be (cosines of 60 and 100
// degrees).
// A partner deep in the picture always "fits", as a speck: let go between
// kSpeckFrom and kSpeckTo x the area's farthest camera distance (20 units
// mostly: 36 .. 50, where Crash is about 1/14 of the picture's height).
constexpr float kSpeckFrom = 1.8f, kSpeckTo = 2.5f;
constexpr float kTakeBack = 0.35f;  // taken back once this far (0..1) from the limit
constexpr float kLetGoOver = 4.5f, kSameWay = 0.5f, kOtherWay = -0.17f;
// SCENERY between the cameras must last this long to count, and be gone this
// long to stop counting (a passing tree trunk must not move the picture).
// The camera itself behind scenery counts in full; the lead only hidden from
// it (in a ditch, behind a rock) at kHiddenCounts of the time: a much smaller
// problem, and mostly over by itself.
constexpr float kBlockedAfter = 0.4f, kClearAfter = 1.0f, kHiddenCounts = 0.15f;
// THE GROUP LEADS (3-4 players): the lead cut off from everybody this long
// while others are together: the camera goes to them.
constexpr float kAloneAfter = 1.2f;
// NEAREST PLAYER: front to back the picture stays with the player nearest the
// camera (a far one is just smaller, not outside); blended over this many units.
constexpr float kNearBlend = 2.0f;
// PINNED ROOMS: the lens widens up to this much (on the tangent) instead.
constexpr float kMaxFovScale = 1.4f;
// JOLTS: a change of the picture's speed of more than this many units / second
// (radians / second for the direction) in one frame is eased over kJoltTime;
// farther than kCutBeyond units = a real cut (gliding across half a level
// through the scenery would be worse).
constexpr float kJoltSpeed = 14.0f, kJoltTurn = 0.9f, kJoltTime = 0.45f, kCutBeyond = 35.0f;
// Groups (3-4 players): "near each other" fades from kGroupNear to kGroupFar.
constexpr float kGroupNear = 7.0f, kGroupFar = 15.0f, kGroupTime = 1.5f;

uint8_t* Guest(uint32_t a) { return rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a); }
uint32_t Read32(uint32_t a) {
  const uint8_t* p = Guest(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
float ReadFloat(uint32_t a) {
  const uint32_t b = Read32(a);
  float f;
  std::memcpy(&f, &b, 4);
  return f;
}
void WriteFloat(uint32_t a, float f) {
  uint32_t b;
  std::memcpy(&b, &f, 4);
  uint8_t* p = Guest(a);
  p[0] = uint8_t(b >> 24); p[1] = uint8_t(b >> 16); p[2] = uint8_t(b >> 8); p[3] = uint8_t(b);
}

struct Vec { float x = 0, y = 0, z = 0; };
Vec operator+(Vec a, Vec b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec operator*(Vec a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(Vec a, Vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec Cross(Vec a, Vec b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float Length(Vec a) { return std::sqrt(Dot(a, a)); }
Vec Normalized(Vec a) {
  const float l = Length(a);
  return l > 1e-6f ? a * (1.0f / l) : Vec{0, 0, 1};
}
Vec Load(const float f[3]) { return {f[0], f[1], f[2]}; }
void Store(float f[3], Vec v) { f[0] = v.x, f[1] = v.y, f[2] = v.z; }
Vec ReadVec(uint32_t a) { return {ReadFloat(a), ReadFloat(a + 4), ReadFloat(a + 8)}; }
bool Finite(Vec v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
float Smoothstep(float from, float to, float x) {
  const float t = std::clamp((x - from) / (to - from), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

// A critically damped spring: eases in and out, never overshoots (exact for
// any frame rate). `time` = about how long it takes to arrive.
struct Spring {
  float at = 0, speed = 0;
  void Set(float v) { at = v, speed = 0; }
  float Go(float goal, float time, float dt) {
    const float w = 4.0f / std::max(time, 1e-3f), e = std::exp(-w * dt);
    const float off = at - goal, k = speed + w * off;
    at = goal + (off + k * dt) * e;
    speed = (speed - w * k * dt) * e;
    if (std::fabs(at - goal) < 1e-4f && std::fabs(speed) < 1e-3f) Set(goal);
    return at;
  }
};

// A WEIGHT's way from 0 to 1 and back: the spring above behind a short lag, so
// it starts as softly as it ends (the bare spring pulls at full strength from
// its first frame: the picture set off with a small kick).
struct Glide {
  Spring spring;
  float goal = 0;  // lagging behind the real goal
  float at = 0;
  void Set(float v) { spring.Set(v), goal = at = v; }
  float Go(float to, float time, float dt) {
    goal += (to - goal) * (1.0f - std::exp(-dt / (0.2f * std::max(time, 1e-3f))));
    if (std::fabs(goal - to) < 1e-3f) goal = to;
    return at = spring.Go(goal, 0.8f * time, dt);
  }
};

// Where player p's body is (the titan they ride, else their Crash).
bool BodyOf(int p, Vec& at) {
  const uint32_t t = more_players::TitanOfPlayer(p);
  const uint32_t actor = t ? t : more_players::CharacterOfPlayer(p);
  if (!actor) return false;
  const uint32_t matrix = Read32(actor + 44);  // the actor's world matrix (position at +48)
  if (matrix < 0x40000000) return false;
  at = ReadVec(matrix + 48);
  return Finite(at);
}
// Player p whose body this actor is (Crash or jacked titan), -1 if none.
int PlayerOfActor(uint32_t actor) {
  if (!actor) return -1;
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (actor == more_players::CharacterOfPlayer(p) || actor == more_players::TitanOfPlayer(p)) return p;
  }
  return -1;
}

// --- State (game main thread only) ---------------------------------------------
// A camera's axes: right, up, forward.
struct Axes { Vec r, u, f; };
Axes AxesOf(Vec forward, Vec up) {
  const Vec f = Normalized(forward), r = Normalized(Cross(up, f));
  return {r, Cross(f, r), f};
}
struct Player {
  bool known = false;   // `view` holds a view (kept while fading out)
  bool was_in = false;  // in game last frame
  float wait = 0;       // seconds until a joiner starts to count
  Glide in;             // 0..1: in game
  float in_time = kJoinTime;  // how long that glide takes (worked out when it begins)
  Glide shared;         // 0..1: can share the picture with the lead (LETTING GO)
  Glide group;          // 1..4: how many players are together there, themself included
  Spring zoom_max;      // their volume's farthest distance, eased across volumes
  Spring pinned;        // 0..1: their volume never moves its camera
  bool let_go = false;  // LETTING GO, before the scenery test
  bool blocked = false; // scenery between the cameras (debounced)
  float blocked_for = 0;  // seconds the ray's answer has differed from `blocked`
  // Their view, as numbers to blend.
  Vec target, feet, offset;  // offset: target -> eye in the camera's own axes (right, up, forward)
  Axes axes;
  float zoom = 0, tan_x = 0.62f, aspect = 16.0f / 9.0f, height = kCrashHeight;
};
Player g_players[kMaxPlayers];
bool g_started = false;     // something was composed since Reset
bool g_all_at_once = true;  // Reset's `cut`
bool g_settled = false;     // see Settled()
bool g_scene_cut = false;   // see TakeSceneCut()
float g_need = 0;           // the back-off asked for, remembered on its way down
Spring g_back;              // units backed off
Spring g_shift_x, g_shift_y;  // sideways help at the farthest distance
Spring g_fov;               // 1 = the blend's lens, up to kMaxFovScale
// JOLTS: what is still being eased out, and last frame's blend to notice one.
Spring g_jolt[6];           // position x y z, forward x y z
Vec g_last_eye, g_last_f, g_speed_eye, g_speed_f;
float g_jolt_time = kJoltTime;
bool g_just_jolted = false;  // the frame after a jolt only measures the new speed
// THE GROUP LEADS: the player leading instead of the usual one, -1 = nobody.
int g_group_lead = -1;
int g_last_lead = -1;       // last frame's lead
float g_alone_for = 0;      // seconds the usual lead has been cut off from everybody
std::string g_note;         // (trace) what the last Compose did

Vec OwnEye(const Player& pl) {
  return pl.target + pl.axes.r * pl.offset.x + pl.axes.u * pl.offset.y + pl.axes.f * pl.offset.z;
}
// How long player p's weight takes to change (see kGlideSpeed): by how far
// their own camera is from the others that count.
float GlideTime(int p, float shortest) {
  float farthest = 0;
  for (int q = 0; q < kMaxPlayers; ++q) {
    if (q == p || !g_players[q].known) continue;
    farthest = std::max(farthest, Length(OwnEye(g_players[p]) - OwnEye(g_players[q])));
  }
  return std::clamp(farthest / kGlideSpeed, shortest, kGlideMost);
}

// The blend of some players' views. weight[] needn't add up to 1.
struct Blend {
  bool valid = false;
  Axes axes;
  Vec eye;
  float tan_x = 0.62f, tan_y = 0.35f;
  float zoom = 0, zoom_max = 0, pinned = 0;
  float together = 0;  // 0 = one player's view, 1 = shared evenly
};
Blend BlendOf(const float weight[4]) {
  Blend b;
  float total = 0, most = 0;
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (g_players[p].known) total += weight[p], most = std::max(most, weight[p]);
  }
  if (total < 1e-4f) return b;
  Vec f, u, target, offset;
  float aspect = 0;
  b.tan_x = 0;
  for (int p = 0; p < kMaxPlayers; ++p) {
    const Player& pl = g_players[p];
    if (!pl.known || weight[p] <= 0) continue;
    const float k = weight[p] / total;
    f = f + pl.axes.f * k, u = u + pl.axes.u * k;
    target = target + pl.target * k, offset = offset + pl.offset * k;
    b.zoom += pl.zoom * k, b.zoom_max += pl.zoom_max.at * k, b.pinned += pl.pinned.at * k;
    b.tan_x += pl.tan_x * k, aspect += pl.aspect * k;
  }
  b.tan_y = b.tan_x / std::max(aspect, 0.5f);
  b.axes = AxesOf(f, u);
  b.together = std::clamp(2.0f * (1.0f - most / total), 0.0f, 1.0f);
  // NEAREST PLAYER: along the view, stay with whoever is nearest the camera
  // (a soft minimum, so two players swapping places changes nothing at once).
  const float middle = Dot(target, b.axes.f);
  float nearest = 1e9f;
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (!g_players[p].known || weight[p] <= 0) continue;
    const float d = (Dot(g_players[p].target, b.axes.f) - middle) * (weight[p] / most);
    if (nearest > 1e8f) {
      nearest = d;
    } else {
      const float h = std::max(kNearBlend - std::fabs(nearest - d), 0.0f) / kNearBlend;
      nearest = std::min(nearest, d) - h * h * kNearBlend * 0.25f;
    }
  }
  target = target + b.axes.f * (nearest * b.together);
  b.eye = target + b.axes.r * offset.x + b.axes.u * offset.y + b.axes.f * offset.z;
  b.valid = true;
  return b;
}

// The room player `pl` takes in the picture seen from `eye`: how far (units)
// the camera must move straight back until their feet, head and surroundings
// are inside the margins (negative = room to spare), and the lens scale that
// would do the same without moving. DIRECT: for a camera with a fixed
// direction, "inside the picture" is |sideways| <= margin x depth, and depth
// grows by exactly what we back off.
struct Need { float back = -1e9f, lens = 0; };
Need NeedOf(const Player& pl, Vec eye, const Axes& a, float tan_x, float tan_y) {
  const float room = std::clamp(float(REXCVAR_GET(coop_camera_room)), 0.0f, 10.0f);
  const Vec side = Normalized(Vec{a.r.x, 0, a.r.z}) * room, ahead = Normalized(Vec{a.f.x, 0, a.f.z}) * room;
  const Vec points[5] = {pl.feet, pl.feet + Vec{0, pl.height, 0}, pl.feet + side, pl.feet - side, pl.feet + ahead};
  Need n;
  for (const Vec& point : points) {
    const Vec v = point - eye;
    const float x = std::fabs(Dot(v, a.r)) / (kMarginX * tan_x), y = Dot(v, a.u), z = Dot(v, a.f);
    const float up = y >= 0 ? y / (kMarginTop * tan_y) : -y / (kMarginBottom * tan_y);
    const float wide = std::max(x, up);
    n.back = std::max({n.back, wide - z, 1.0f - z});
    n.lens = std::max(n.lens, z > 0.5f ? wide / z : 10.0f);
  }
  return n;
}
// The same in the player's OWN camera: what the original accepts (it lets
// Crash stand low in some pictures). Only more than this is worth a back-off.
float OwnNeed(const Player& pl) {
  return std::max(0.0f, NeedOf(pl, OwnEye(pl), pl.axes, pl.tan_x, pl.tan_x / pl.aspect).back);
}
// How far the camera may back off from this blend: to the area's farthest.
float RoomBehind(const Blend& b) {
  const float farthest = std::min(b.zoom_max * std::max(1.0f, float(REXCVAR_GET(coop_camera_reach))),
                                  float(REXCVAR_GET(coop_camera_max_distance)));
  const bool pinned_rooms = REXCVAR_GET(coop_camera_pinned_rooms);
  return std::max(0.0f, farthest - b.zoom) * (pinned_rooms ? 1.0f - b.pinned : 1.0f);
}

float SceneryRay(PPCContext& ctx, uint8_t* base, Vec from, Vec to);  // (below)

// LETTING GO: can `p` share the picture with the lead? Worked out on the EVEN
// blend of just these two, whatever their weights are now, so the answer
// doesn't depend on what the camera is doing about it. Returns 0..1.
float CanShare(PPCContext& ctx, uint8_t* base, int lead, int p, float dt) {
  Player& a = g_players[lead];
  Player& b = g_players[p];
  float even[4] = {};
  even[lead] = even[p] = 1.0f;
  const Blend both = BlendOf(even);
  if (!both.valid) return 0.0f;
  // Too far apart: the smallest back-off with BOTH in the picture, the camera
  // free to slide sideways: the two players' allowed ranges must overlap.
  const Vec va = a.feet + Vec{0, 0.5f * a.height, 0} - both.eye, vb = b.feet + Vec{0, 0.5f * b.height, 0} - both.eye;
  const float mx = kMarginX * both.tan_x, mt = kMarginTop * both.tan_y, mb = kMarginBottom * both.tan_y;
  const float za = Dot(va, both.axes.f), zb = Dot(vb, both.axes.f);
  const float ya = Dot(va, both.axes.u), yb = Dot(vb, both.axes.u);
  const float across = (std::fabs(Dot(va - vb, both.axes.r)) - mx * (za + zb)) / (2.0f * mx);
  const float above = std::max(ya - yb - mt * za - mb * zb, yb - ya - mt * zb - mb * za) / (mt + mb);
  const float need = std::max({across, above, 1.0f - std::min(za, zb)});
  const float room = RoomBehind(both);
  // PINNED ROOMS (Crash's house: one small room, a camera that never moves):
  // nobody is ever let go, the lens widens for them; the furniture between the
  // camera and the players is no scenery to stop at.
  if (REXCVAR_GET(coop_camera_pinned_rooms) && both.pinned > 0.5f) {
    b.blocked = b.let_go = false, b.blocked_for = 0;
    return 1.0f;
  }
  const float deep = (std::max(za, zb) + std::clamp(need, 0.0f, room)) / std::max(both.zoom_max, 1.0f);
  // 0 = no problem, 1 = let go: too far apart, a speck, filmed from another side.
  const float strain = std::max({(need - room) / kLetGoOver, (deep - kSpeckFrom) / (kSpeckTo - kSpeckFrom),
                                 (kSameWay - Dot(a.axes.f, b.axes.f)) / (kSameWay - kOtherWay)});
  if (strain > 1.0f) b.let_go = true;
  if (strain < kTakeBack) b.let_go = false;
  // Scenery between the lead's own camera (always a good spot) and the shared
  // one, or between the lead and the shared one while their own sees them.
  float hit = 0;  // 1 = the camera would be behind scenery, kHiddenCounts = the lead hidden
  if (REXCVAR_GET(coop_camera_walls)) {
    const Vec own = OwnEye(a);
    const Vec eye = both.eye - both.axes.f * std::clamp(need, 0.0f, room);
    const Vec head = a.feet + Vec{0, a.height, 0};
    if (SceneryRay(ctx, base, own, eye) < 1e29f) {
      hit = 1.0f;
    } else if (SceneryRay(ctx, base, head, eye) < 1e29f && SceneryRay(ctx, base, head, own) >= 1e29f) {
      hit = kHiddenCounts;
    }
  }
  if ((hit > 0) == b.blocked) {
    b.blocked_for = 0;
  } else {
    b.blocked_for += dt * (b.blocked ? 1.0f : hit);
    if (b.blocked_for > (b.blocked ? kClearAfter : kBlockedAfter)) b.blocked = hit > 0, b.blocked_for = 0;
  }
  return b.blocked || b.let_go ? 0.0f : 1.0f;
}

int g_trace_count = 0;
bool g_volume_ran = false;  // the volume camera built the view since the last rebuild
uint32_t g_volume = 0;      // the last CCameraVolumeBehaviour seen
uint32_t g_frame = 1;       // camera rebuilds counted
Vec g_view_direction;       // the drawn camera's forward
uint32_t g_answer = 0;      // guest buffer (3 floats) our answers point to
Vec g_solo_point[kMaxPlayers];
bool g_solo_point_valid[kMaxPlayers] = {};

void Trace(uint32_t camera) {
  if (++g_trace_count % std::max(1, REXCVAR_GET(debug_coop_camera_trace_every))) return;
  const Vec c = ReadVec(camera + kCamPosition), d = ReadVec(camera + kCamDirection);
  std::string s = fmt::format("Co-op camera: {} cam ({:.3f} {:.3f} {:.3f}) dir ({:.4f} {:.4f} {:.4f}) fov {:.3f}{}",
                              g_started ? "ON " : "off", c.x, c.y, c.z, d.x, d.y, d.z, ReadFloat(camera + kCamFovX),
                              g_started ? g_note : std::string());
  for (int p = 0; p < kMaxPlayers; ++p) {
    const uint32_t state = Read32(kPlayerStates + 4 * p);
    const Player& pl = g_players[p];
    Vec at;
    if ((state != kInGame && !(g_started && pl.in.at > 0)) || !BodyOf(p, at)) continue;
    s += fmt::format(" | P{} st {} w {:.2f} group {:.2f} ({:.3f} {:.3f} {:.3f})", p + 1, state,
                     g_started ? pl.in.at : 1.0f, g_started ? pl.shared.at : 1.0f, at.x, at.y, at.z);
  }
  if (g_volume) {
    s += fmt::format(" || volume {} distance {:.1f} focus P{}", int32_t(Read32(g_volume + kVolumeIndex)),
                     ReadFloat(g_volume + kVolumeDistance), int32_t(Read32(kFocusPlayer)) + 1);
  }
  REXLOG_INFO("{}", s);
}

}  // namespace

bool Wanted() { return REXCVAR_GET(coop_camera) && !split_screen::Wanted() && !net::Active(); }

void Reset(bool cut) {
  g_all_at_once = cut;
  for (Player& pl : g_players) pl = Player{};
  g_started = g_settled = false;
  g_group_lead = g_last_lead = -1, g_alone_for = 0;
}

bool TakeSceneCut() {
  const bool cut = g_scene_cut;
  g_scene_cut = false;
  return cut;
}

bool Settled() { return g_settled; }

bool SoloPoint(int p, float out[3]) {
  if (p < 0 || p >= kMaxPlayers || !g_solo_point_valid[p]) return false;
  Store(out, g_solo_point[p]);
  return true;
}

// +388 min, +392 max of the volume's 424-byte record in the camera manager
// (*(*(0x8259B190)+44), records from +8 to +12).
bool VolumeZoomRange(uint32_t behaviour, float& zoom_min, float& zoom_max) {
  if (!behaviour) return false;
  const int32_t index = int32_t(Read32(behaviour + kVolumeIndex));
  const uint32_t uber = Read32(0x8259B190);
  const uint32_t manager = uber ? Read32(uber + 44) : 0;
  if (index < 0 || !manager) return false;
  const uint32_t begin = Read32(manager + 8), end = Read32(manager + 12);
  if (begin < 0x40000000 || end <= begin || uint32_t(index) >= (end - begin) / 424) return false;
  zoom_min = ReadFloat(begin + 424 * uint32_t(index) + 388);
  zoom_max = ReadFloat(begin + 424 * uint32_t(index) + 392);
  return std::isfinite(zoom_min) && std::isfinite(zoom_max) && zoom_max > 0.0f;
}

int LeadPlayer(const SoloView views[4]) {
  const int32_t focus = int32_t(Read32(kFocusPlayer));
  const bool focus_ok = focus >= 0 && focus < kMaxPlayers && views[focus].in_game;
  // A TITAN RIDER FIRST (2026-11-14, the Cortex fight: the one riding the
  // platform up is doing the important thing).
  if (focus_ok && views[focus].titan) return focus;
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (views[p].in_game && views[p].titan) return p;
  }
  // THE GROUP LEADS (Compose), as long as that player is in game and the usual
  // lead hasn't come back to them.
  if (g_group_lead >= 0) {
    const Player& usual = g_players[focus_ok ? focus : g_group_lead];
    if (views[g_group_lead].in_game && focus_ok && focus != g_group_lead && (usual.let_go || usual.blocked)) {
      return g_group_lead;
    }
    g_group_lead = -1;
  }
  if (focus_ok) return focus;
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (views[p].in_game) return p;
  }
  return -1;
}

bool Compose(PPCContext& ctx, uint8_t* base, const SoloView views[4], int lead, float dt, SharedView& out) {
  dt = std::clamp(dt, 0.0f, 0.1f);
  const bool first = !g_started;
  bool anybody = false;
  for (const Player& pl : g_players) anybody = anybody || pl.known;
  if (!anybody && lead < 0) return false;

  // --- 1. Take in the players' own cameras -------------------------------------
  for (int p = 0; p < kMaxPlayers; ++p) {
    Player& pl = g_players[p];
    const SoloView& v = views[p];
    if (v.in_game) {
      const bool fresh = !pl.known;
      const Vec old_target = pl.target;
      pl.target = Load(v.target), pl.feet = Load(v.feet);
      pl.axes = AxesOf(Load(v.forward), Load(v.up));
      const Vec off = Load(v.eye) - pl.target;
      pl.offset = {Dot(off, pl.axes.r), Dot(off, pl.axes.u), Dot(off, pl.axes.f)};
      pl.zoom = v.zoom, pl.aspect = std::clamp(v.aspect, 1.0f, 4.0f);
      pl.tan_x = std::tan(0.5f * std::clamp(v.fov, 0.2f, 2.6f));
      pl.height = v.titan ? kTitanHeight : kCrashHeight;
      const float far_goal = v.zoom_max > 0 ? v.zoom_max : v.zoom;
      const float pinned_goal = v.zoom_max > 0 && v.zoom_max - v.zoom_min < 0.01f ? 1.0f : 0.0f;
      if (fresh || !pl.was_in) {
        pl.zoom_max.Set(far_goal), pl.pinned.Set(pinned_goal);
        pl.blocked = pl.let_go = false, pl.blocked_for = 0;
        if (first && (g_all_at_once || p == lead)) {
          pl.in.Set(1.0f), pl.shared.Set(1.0f), pl.wait = 0;
        } else {
          pl.shared.Set(1.0f), pl.wait = kJoinWait;  // (`in` goes on from where it is: a quick mask and back)
        }
      } else if (!first && p != lead && Length(pl.target - old_target) > kCutBeyond) {
        pl.in.Set(0.0f), pl.wait = kJoinWait;  // a partner teleported: like leaving and joining
      }
      pl.zoom_max.Go(far_goal, 0.6f, dt), pl.pinned.Go(pinned_goal, 0.6f, dt);
      pl.known = pl.was_in = true;
      pl.wait = std::max(0.0f, pl.wait - dt);
      if (pl.wait > 0.0f || fresh) pl.in_time = GlideTime(p, kJoinTime);
      if (pl.wait <= 0.0f) pl.in.Go(1.0f, pl.in_time, dt);
    } else if (pl.known) {
      if (pl.was_in) pl.in_time = GlideTime(p, kLeaveTime);
      pl.was_in = false;  // their last view stays while they fade out
      if (pl.in.Go(0.0f, pl.in_time, dt) <= 0.0f) pl.known = false;
    }
  }
  // Nobody counted yet (the only ones left just died or hopped): the lead does.
  // A NEW LEAD far away: cut to them (their own camera, nobody else counted).
  if (!first && lead >= 0 && lead != g_last_lead && g_players[lead].known &&
      Length(OwnEye(g_players[lead]) - g_last_eye) > kCutBeyond) {
    for (int p = 0; p < kMaxPlayers; ++p) {
      Player& pl = g_players[p];
      if (p == lead) {
        pl.in.Set(1.0f), pl.shared.Set(1.0f), pl.wait = 0;
      } else {
        pl.shared.Set(0.0f), pl.let_go = true;  // (CanShare takes them back if they are near)
        if (!pl.was_in) pl.known = false;
      }
    }
    g_need = 0, g_back.Set(0), g_shift_x.Set(0), g_shift_y.Set(0), g_fov.Set(1.0f);
    REXLOG_INFO("Co-op camera: cut to player {} (the picture was {:.0f} units away)", lead + 1, Length(OwnEye(g_players[lead]) - g_last_eye));
  }
  g_last_lead = lead;
  // --- 2. Who can share the lead's picture -------------------------------------
  bool with_lead = false;
  int partners = 0;
  for (int p = 0; p < kMaxPlayers; ++p) {
    Player& pl = g_players[p];
    if (!pl.known) continue;
    if (p == lead || lead < 0) {
      if (first) pl.shared.Set(1.0f);
      else pl.shared.Go(1.0f, GlideTime(p, kLetGoTime), dt);
    } else if (pl.was_in) {
      const float share = CanShare(ctx, base, lead, p, dt);
      if (first) pl.shared.Set(share);
      // (as far as the lead's own camera is: that is where it goes)
      else pl.shared.Go(share, std::clamp(Length(OwnEye(pl) - OwnEye(g_players[lead])) / kGlideSpeed, kLetGoTime, kGlideMost), dt);
      with_lead = with_lead || share > 0.3f;
      ++partners;
    }
  }
  // THE GROUP LEADS (see kAloneAfter; LeadPlayer gives the answer next frame).
  if (partners < 2 || with_lead || lead < 0) {
    g_alone_for = 0;
  } else if ((g_alone_for += dt) > kAloneAfter) {
    g_alone_for = 0;
    int pick = -1;
    for (int p = 0; p < kMaxPlayers && pick < 0; ++p) {
      for (int q = 0; q < kMaxPlayers && pick < 0; ++q) {
        if (p == lead || q == lead || p == q || !g_players[p].was_in || !g_players[q].was_in) continue;
        if (Length(g_players[p].target - g_players[q].target) < kGroupFar) pick = p;
      }
    }
    if (pick >= 0) {
      REXLOG_INFO("Co-op camera: player {} is cut off from everybody: the camera goes to player {}'s group", lead + 1, pick + 1);
      g_group_lead = pick;
      g_players[lead].let_go = true;  // (until CanShare, now asked from the group's side, says otherwise)
    }
  }
  // --- 3. The blend --------------------------------------------------------------
  float count[4] = {}, weight[4] = {}, most = 0;
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (!g_players[p].known) continue;
    count[p] = std::clamp(g_players[p].in.at, 0.0f, 1.0f) * std::clamp(g_players[p].shared.at, 0.0f, 1.0f);
    most = std::max(most, count[p]);
  }
  if (most < 1e-3f) {  // everyone at 0 at once: the lead's own camera (the JOLT net eases it)
    const int only = lead >= 0 ? lead : -1;
    if (only < 0) return false;
    g_players[only].in.Set(1.0f), g_players[only].shared.Set(1.0f), g_players[only].wait = 0;
    count[only] = most = 1.0f;
  }
  // GROUPS (3-4 players): the middle leans toward where most players are.
  const float power = std::max(0.0f, float(REXCVAR_GET(coop_camera_group_focus)));
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (count[p] <= 0) continue;
    float group = 1.0f;
    for (int q = 0; q < kMaxPlayers; ++q) {
      if (q == p || count[q] <= 0) continue;
      const float apart = Length(g_players[q].target - g_players[p].target);
      group += count[q] * std::clamp((kGroupFar - apart) / (kGroupFar - kGroupNear), 0.0f, 1.0f);
    }
    Player& pl = g_players[p];
    if (pl.group.at < 1.0f || first) pl.group.Set(group);
    weight[p] = count[p] * std::pow(std::max(pl.group.Go(group, kGroupTime, dt), 1.0f), power);
  }
  const Blend b = BlendOf(weight);
  if (!b.valid || !Finite(b.eye)) return false;

  // --- 4. Back off until everybody fits ------------------------------------------
  const float room = RoomBehind(b);
  float need = 0, lens = 1.0f;
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (count[p] <= 0) continue;
    const Need n = NeedOf(g_players[p], b.eye, b.axes, b.tan_x, b.tan_y);
    const float share = count[p] / most;  // (someone fading in or out asks for a part of it)
    need = std::max(need, share * (n.back - OwnNeed(g_players[p])));
    lens = std::max(lens, 1.0f + share * (std::min(n.lens, kMaxFovScale) - 1.0f));
  }
  need *= b.together;
  g_need = std::max(std::min(need, room), first ? 0.0f : std::min(g_need, room) - kNeedFall * dt);
  const float back_goal = g_need;
  const float fov_goal = 1.0f + (lens - 1.0f) * b.together * b.pinned * (REXCVAR_GET(coop_camera_pinned_rooms) ? 1.0f : 0.0f);
  if (first) g_back.Set(back_goal), g_fov.Set(fov_goal), g_shift_x.Set(0), g_shift_y.Set(0);
  g_back.Go(back_goal, kBackTime, dt), g_fov.Go(fov_goal, kBackTime, dt);
  // At the farthest and still not everybody: slide sideways / up so that all
  // fit if they can, the lead in any case.
  float sx = 0, sy = 0;
  if (const float over = Smoothstep(0.0f, 1.0f, need - room) * b.together; over > 0 && b.pinned < 0.5f) {
    float x0 = -1e6f, x1 = 1e6f, y0 = -1e6f, y1 = 1e6f, lx0 = -1e6f, lx1 = 1e6f, ly0 = -1e6f, ly1 = 1e6f;
    for (int p = 0; p < kMaxPlayers; ++p) {
      if (count[p] <= 0) continue;
      const Player& pl = g_players[p];
      const Vec v = pl.feet + Vec{0, 0.5f * pl.height, 0} - b.eye;
      const float z = std::max(Dot(v, b.axes.f) + g_back.at, 1.0f), x = Dot(v, b.axes.r), y = Dot(v, b.axes.u);
      const float loose = (1.0f - count[p] / most) * 60.0f;  // a fading player holds less and less
      const float ax0 = x - kMarginX * b.tan_x * z - loose, ax1 = x + kMarginX * b.tan_x * z + loose;
      const float ay0 = y - kMarginTop * b.tan_y * z - loose, ay1 = y + kMarginBottom * b.tan_y * z + loose;
      x0 = std::max(x0, ax0), x1 = std::min(x1, ax1), y0 = std::max(y0, ay0), y1 = std::min(y1, ay1);
      if (p == lead) lx0 = ax0, lx1 = ax1, ly0 = ay0, ly1 = ay1;
    }
    sx = x0 <= x1 ? std::clamp(0.0f, x0, x1) : 0.5f * (x0 + x1);
    sy = y0 <= y1 ? std::clamp(0.0f, y0, y1) : 0.5f * (y0 + y1);
    if (lx0 <= lx1) sx = std::clamp(sx, lx0, lx1);
    if (ly0 <= ly1) sy = std::clamp(sy, ly0, ly1);
    sx *= over, sy *= over;
  }
  g_shift_x.Go(sx, kShiftTime, dt), g_shift_y.Go(sy, kShiftTime, dt);
  const Vec eye = b.eye - b.axes.f * g_back.at + b.axes.r * g_shift_x.at + b.axes.u * g_shift_y.at;
  const Vec f = b.axes.f;

  // --- 5. Jolts ------------------------------------------------------------------
  // Whatever moved the blend at once: go on as the picture was going and ease
  // the difference out.
  if (first) {
    for (Spring& s : g_jolt) s.Set(0);
    g_speed_eye = g_speed_f = {};
    g_just_jolted = true;  // (nothing measured yet)
  } else if (dt > 0) {
    const Vec jump = g_last_eye + g_speed_eye * dt - eye, turn = g_last_f + g_speed_f * dt - f;
    const bool jolted = !g_just_jolted && (Length(jump) > kJoltSpeed * dt || Length(turn) > kJoltTurn * dt);
    g_just_jolted = jolted;
    if (jolted) {
      const Vec left{g_jolt[0].at + jump.x, g_jolt[1].at + jump.y, g_jolt[2].at + jump.z};
      if (Length(left) > kCutBeyond) {
        for (Spring& s : g_jolt) s.Set(0);
      } else {
        g_jolt[0].at += jump.x, g_jolt[1].at += jump.y, g_jolt[2].at += jump.z;
        g_jolt[3].at += turn.x, g_jolt[4].at += turn.y, g_jolt[5].at += turn.z;
      }
    } else {
      g_speed_eye = (eye - g_last_eye) * (1.0f / dt), g_speed_f = (f - g_last_f) * (1.0f / dt);
    }
    const float left = Length({g_jolt[0].at, g_jolt[1].at, g_jolt[2].at});
    if (jolted) g_jolt_time = std::clamp(left / kGlideSpeed, kJoltTime, kGlideMost);
    for (Spring& s : g_jolt) s.Go(0, g_jolt_time, dt);
  }
  g_last_eye = eye, g_last_f = f;
  const Vec ease{g_jolt[0].at, g_jolt[1].at, g_jolt[2].at}, ease_f{g_jolt[3].at, g_jolt[4].at, g_jolt[5].at};
  const Axes shown = AxesOf(f + ease_f, b.axes.u);
  Store(out.eye, eye + ease), Store(out.forward, shown.f), Store(out.up, shown.u);
  out.fov = 2.0f * std::atan(b.tan_x * g_fov.at);

  g_started = true;
  g_settled = b.together <= 0 && lead >= 0 && count[lead] >= most && g_back.at < 1e-3f && g_fov.at < 1.0005f &&
              std::fabs(g_shift_x.at) + std::fabs(g_shift_y.at) < 1e-3f && Length(ease) < 1e-3f && Length(ease_f) < 1e-4f;
  if (REXCVAR_GET(debug_coop_camera_trace)) {
    g_note = fmt::format(" lead P{} back {:.2f} need {:.2f} room {:.2f} shift {:.2f} {:.2f} lens x{:.2f} ease {:.2f}{}", lead + 1,
                         g_back.at, need, room, g_shift_x.at, g_shift_y.at, g_fov.at, Length(ease), g_settled ? " settled" : "");
    for (int p = 0; p < kMaxPlayers; ++p) {
      if (g_players[p].known && g_players[p].blocked) g_note += fmt::format(" P{} behind scenery", p + 1);
    }
  }
  return true;
}

void OnGameCameraRebuilt(uint32_t camera) {
  // During a player's own camera run the game looks through THEIR view for a
  // moment (split_screen.cpp RunCamera): not a drawn picture.
  if (split_screen::CameraPlayer() >= 0) return;
  g_view_direction = ReadVec(camera + kCamDirection);
  // Cutscenes and scripted shots rebuild the same VectorCamera without the
  // volume camera (findings/28 s.5): after one, the picture has cut.
  // (Only if it really shows something else: a paused game rebuilds the same view.)
  static Vec volume_position;
  const Vec position = ReadVec(camera + kCamPosition);
  if (g_volume_ran) volume_position = position;
  else if (Length(position - volume_position) > 0.5f) g_scene_cut = true;
  g_volume_ran = false;
  ++g_frame;
  // Our answers' home in guest memory (once).
  if (!g_answer) g_answer = rex::system::kernel_memory()->SystemHeapAlloc(16);
  if (REXCVAR_GET(debug_coop_camera_trace) && more_players::InPlay()) Trace(camera);
}

bool GetForwardXZ(float& out_x, float& out_z) {
  if (!Finite(g_view_direction)) return false;
  const float len = std::hypot(g_view_direction.x, g_view_direction.z);
  if (len < 1e-4f) return false;
  out_x = g_view_direction.x / len;
  out_z = g_view_direction.z / len;
  return true;
}

// ONLINE: each PC's camera follows its own player (split_screen.cpp
// RunOnlineCamera hides the other players' records). What is left to do here:
// the record it keeps may belong to somebody without a fresh camera point.
namespace {
Vec g_online_point[kMaxPlayers];
uint32_t g_online_frame[kMaxPlayers] = {};
// The point the camera follows online, false = the original's own answer.
bool OnlinePoint(Vec& at) {
  const int local_slot = net::LocalSlot();
  int follow = more_players::OnlineViewPlayer();
  // OUR PLAYER IS A MASK (2026-11-27 playtest: player 3's camera wandered off):
  // a mask gets no camera point of its own; it follows the player CARRYING it.
  // Entering a mask (3) keeps its own point while it still has one.
  if (follow == local_slot && follow >= 0 && follow < kMaxPlayers && Read32(kPlayerStates + 4 * uint32_t(follow)) == 3 &&
      g_online_frame[follow] + 5 < g_frame) {
    const int host = more_players::MaskHostOf(follow);
    if (host >= 0 && host < kMaxPlayers) follow = host;
  }
  if (follow < 0 || follow >= kMaxPlayers) return false;
  if (net::DebugTraceOn() && follow != local_slot) {
    static int traced = -1;
    if (traced != follow) {
      traced = follow;
      REXLOG_INFO("OnlineTrace: our mask's camera follows P{}", follow + 1);
    }
  }
  // No fresh point (digging in, a warp, a respawn): their body's place, never
  // the middle of everybody (2026-12-24: a guest's camera framed the host too).
  if (g_online_frame[follow] + 5 >= g_frame) {
    at = g_online_point[follow];
    return true;
  }
  return BodyOf(follow, at);
}
bool OnlineCoop() {
  if (!net::Active() || !REXCVAR_GET(coop_camera) || !more_players::InPlay() || !g_answer) return false;
  int in_game = 0;
  for (int p = 0; p < kMaxPlayers; ++p) {
    Vec at;
    in_game += Read32(kPlayerStates + 4 * p) == kInGame && BodyOf(p, at);
  }
  return in_game >= 2;
}
}  // namespace
}  // namespace coop_camera

// The position of an interest record (r3 = record; returns r3 = a pointer to 3
// floats). While the volume camera runs for ONE player (split screen and the
// shared co-op camera: split_screen::CameraPlayer()), every player's interest
// answers that player's own point, so the game sees one player. The original
// runs first for that player's record: it keeps the JUMP HOLD going
// (sub_82105758: the height is held from take-off while the interest's "in the
// air" flag 0x80 is set, eased to the new ground after landing, followed at
// once when landing lower; findings/28 s.1). Record creation (sub_82105420
// copies the answer into the new record, call at 0x82105450) gets the original.
REXCVAR_DECLARE(bool, debug_split_hold_trace);  // players/split_screen.cpp
extern "C" REX_FUNC(__imp__sub_82105538);
extern "C" REX_FUNC(sub_82105538) {
  using namespace coop_camera;
  const uint32_t record = ctx.r3.u32;
  const int solo = split_screen::CameraPlayer();
  if (solo >= 0 && uint32_t(ctx.lr) != 0x82105454) {
    if (!g_answer) g_answer = rex::system::kernel_memory()->SystemHeapAlloc(16);
    const uint32_t interest = Read32(record + kRecordInterest);
    const int p = interest && !(*Guest(interest + kInterestFlags) & 0x10)
                      ? PlayerOfActor(Read32(interest + kInterestActor))
                      : -1;
    if (p == solo || p < 0 || !g_answer) {
      const float b0 = ReadFloat(record + 8), h0 = ReadFloat(record + 16);
      const uint8_t f0 = interest ? *Guest(interest + kInterestFlags) : 0;
      const uint32_t lr = uint32_t(ctx.lr);
      __imp__sub_82105538(ctx, base);
      if (p == solo && REXCVAR_GET(debug_split_hold_trace) && (b0 < 1.0f || (f0 & 0x80))) {
        REXLOG_INFO("Hold: 82105538 rec {:08X} run p{} flags {:02X}->{:02X} blend {:.3f}->{:.3f} held {:.3f}->{:.3f} "
                    "answer y {:.3f} lr {:08X}",
                    record, solo + 1, f0, *Guest(interest + kInterestFlags), b0, ReadFloat(record + 8), h0,
                    ReadFloat(record + 16), ReadFloat(ctx.r3.u32 + 4), lr);
      }
      if (p == solo) {
        Vec point = ReadVec(ctx.r3.u32);
        // The solo camera's jump hold (split_screen.cpp "THE JUMP HOLD FOR
        // EVERY PLAYER").
        const float held = split_screen::HoldJumpHeight(solo, point.y);
        float eased[3] = {point.x, held, point.z};
        const bool handing = split_screen::HandOffPoint(solo, eased);  // (leaving a mask: split_screen.cpp)
        if (Finite(point) && (held != point.y || handing) && g_answer) {
          point = Vec{eased[0], eased[1], eased[2]};
          WriteFloat(g_answer, point.x);
          WriteFloat(g_answer + 4, point.y);
          WriteFloat(g_answer + 8, point.z);
          ctx.r3.u64 = g_answer;
        }
        if (Finite(point)) g_solo_point[solo] = point, g_solo_point_valid[solo] = true;
      }
      return;
    }
    Vec point = g_solo_point[solo];
    if (!(Finite(point) && Length(point) > 0.0f)) BodyOf(solo, point);
    WriteFloat(g_answer, point.x);
    WriteFloat(g_answer + 4, point.y);
    WriteFloat(g_answer + 8, point.z);
    ctx.r3.u64 = g_answer;
    return;
  }
  if (OnlineCoop() && uint32_t(ctx.lr) != 0x82105454) {
    const uint32_t interest = Read32(record + kRecordInterest);
    // An interest with a fixed position (flag 0x10, set by scripts) keeps it.
    const int p = interest && !(*Guest(interest + kInterestFlags) & 0x10)
                      ? PlayerOfActor(Read32(interest + kInterestActor))
                      : -1;
    if (p >= 0) {
      __imp__sub_82105538(ctx, base);
      const Vec point = ReadVec(ctx.r3.u32);
      if (Finite(point)) g_online_point[p] = point, g_online_frame[p] = g_frame;
      Vec at;
      if (OnlinePoint(at) && Finite(at)) {
        WriteFloat(g_answer, at.x);
        WriteFloat(g_answer + 4, at.y);
        WriteFloat(g_answer + 8, at.z);
        ctx.r3.u64 = g_answer;
      }
      return;
    }
  }
  __imp__sub_82105538(ctx, base);
}

// The camera volume's zoom (r3 = CCameraVolumeBehaviour): runs every frame the
// volume camera does = this view is the gameplay camera's, not a cutscene's.
extern "C" REX_FUNC(__imp__sub_821076B0);
extern "C" REX_FUNC(sub_821076B0) {
  coop_camera::g_volume = ctx.r3.u32;
  coop_camera::g_volume_ran = true;
  __imp__sub_821076B0(ctx, base);
}

extern "C" REX_FUNC(__imp__sub_8224C7F8);
namespace coop_camera {
namespace {
// The game's scenery ray from `from` to `to`: the hit's distance from `from`,
// 1e30 if nothing is in the way (sub_8224C7F8:
// r3 the world = *(uber + 48), r4 start, r5 end, r6 a query: +0x1C flags 0x80 =
// scenery only, r7 the result: +0 the hit's distance from the start, +12
// nonzero = hit).
float SceneryRay(PPCContext& ctx, uint8_t* base, Vec from, Vec to) {
  static uint32_t room = 0;  // start, end, query, result (guest memory, made once)
  constexpr uint32_t kStart = 0, kEnd = 16, kQuery = 32, kResult = 32 + 0x24;
  if (!room) room = rex::system::kernel_memory()->SystemHeapAlloc(kResult + 0x20);
  const uint32_t uber = Read32(0x8259B190);
  const uint32_t world = uber ? Read32(uber + 48) : 0;
  if (!room || !world || !Finite(from) || !Finite(to)) return 1e30f;
  std::memset(Guest(room), 0, kResult + 0x20);
  for (int i = 0; i < 3; ++i) {
    WriteFloat(room + kStart + 4 * i, (&from.x)[i]);
    WriteFloat(room + kEnd + 4 * i, (&to.x)[i]);
  }
  *Guest(room + kQuery + 0x1C) = 0x80;  // scenery only
  const PPCContext saved = ctx;
  ctx.r3.u64 = world;
  ctx.r4.u64 = room + kStart;
  ctx.r5.u64 = room + kEnd;
  ctx.r6.u64 = room + kQuery;
  ctx.r7.u64 = room + kResult;
  __imp__sub_8224C7F8(ctx, base);
  ctx = saved;
  const float hit = std::fabs(ReadFloat(room + kResult));
  return Read32(room + kResult + 12) && std::isfinite(hit) ? hit : 1e30f;
}
}  // namespace
bool SceneryBetween(PPCContext& ctx, uint8_t* base, const float from[3], const float to[3]) {
  return SceneryRay(ctx, base, Vec{from[0], from[1], from[2]}, Vec{to[0], to[1], to[2]}) < 1e29f;
}
float SceneryHit(PPCContext& ctx, uint8_t* base, const float from[3], const float to[3]) {
  return SceneryRay(ctx, base, Vec{from[0], from[1], from[2]}, Vec{to[0], to[1], to[2]});
}
}  // namespace coop_camera

// ACTIVE ZONES: every player keeps their part of the level running.
// A level is split into ZONES (the world manager's list at +20; each frame
// sub_822E6EC0 runs sub_822F0100 per zone, which updates the zone's characters
// only if sub_822EFFD8 calls it ACTIVE; a character belongs to the zone its
// position falls in, actor +40). Active = the zone is loaded (+596 == 2) and
// either the CAMERA is near it (sub_822F4AA0: the camera position
// *(*(uber + 76) + 444) + 216 against the zone's sphere +488/+500, then its
// portals) or it's the zone of the player the camera FOCUSES on (sub_822E7A70:
// game +40 = that player, their character's +40). Only ONE player counts: the
// others' zones run only while the camera is close. With the original camera
// a partner who walked that far was already off screen (and B pulls them back
// as a mask, findings/28 s.4); with ours, which backs off to fit everyone,
// they're on screen and simply STOP: no gravity, no input, until the focus
// player walks near (found 2026-10-08, findings/28 s.6: player 2 on the path
// up from the Ratcicle Kingdom courtyard froze at one spot, wherever player 1
// stood; her physics update stopped being called; same with --coop_camera=
// false, so the rule is the game's).
// Fix: a mid-function hook where both of sub_822EFFD8's paths meet with the
// answer in r11 (0x822F003C, r31 = the zone): a loaded zone that holds any
// player in game (their Crash, or the titan they ride) is active too.
void CoopCameraZoneActive(PPCRegister& r11, PPCRegister& r31) {
  using namespace coop_camera;
  if (r11.u32 & 0xFF) return;  // active already
  const uint32_t zone = r31.u32;
  if (!zone || Read32(zone + 596) != 2) return;  // not loaded: can't run anyway
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (Read32(kPlayerStates + 4 * p) != kInGame) continue;
    const uint32_t t = more_players::TitanOfPlayer(p);
    const uint32_t actor = t ? t : more_players::CharacterOfPlayer(p);
    if (actor && Read32(actor + 40) == zone) {
      r11.u64 = 1;
      return;
    }
  }
  // SPLIT SCREEN (findings/70 s.13 + s.16): the game's "near the camera" asks
  // THE camera = one view's. A zone near ANY view's camera runs too, with the
  // game's own rule (sub_822F4AA0 without its one-camera cache): the farthest
  // of the zone's planes (*(*(zone +0x178)) .. +4, 16 B: a b c d, a*x + b*y +
  // c*z + d) under 50 units. Was described in findings/70 s.13 but missing from
  // the code (2026-11-26): a pool the level spawned in the zone next to player
  // 2 (Ratcicle Kingdom (98.8, -7.3, 89.7)) never woke up, so it could not be
  // frozen or seen; a falling mojo there would stop in mid-air.
  float cams[4][3];
  const int n = split_screen::CameraPositions(cams);
  if (n == 0) return;
  const uint32_t list = Read32(zone + 0x178);
  const uint32_t planes = list ? Read32(list) : 0;
  if (!planes) return;
  const uint32_t begin = Read32(planes), end = Read32(planes + 4);
  if (!begin || end <= begin || (end - begin) / 16 > 256) return;
  for (int v = 0; v < n; ++v) {
    float farthest = -1e7f;
    for (uint32_t a = begin; a < end; a += 16) {
      const float d = ReadFloat(a) * cams[v][0] + ReadFloat(a + 4) * cams[v][1] + ReadFloat(a + 8) * cams[v][2] +
                      ReadFloat(a + 12);
      farthest = std::max(farthest, d);
    }
    if (farthest - 50.0f < 0.0f) {
      r11.u64 = 1;
      return;
    }
  }
}
