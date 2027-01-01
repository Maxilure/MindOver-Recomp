// world/wall_climb.cpp -- see wall_climb.h
#include "world/wall_climb.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "guest_memory.h"
#include "players/free_look.h"
#include "players/more_players.h"

REXCVAR_DEFINE_BOOL(climb_edge_hold, true, "CrashMoM",
                    "Climbing: Crash stops at a wall's edge instead of letting go and grabbing again many times a second; "
                    "false = the original");
REXCVAR_DEFINE_BOOL(climb_runaway_guard, true, "CrashMoM",
                    "Climbing: a rise that goes on without the stick is stopped");

REXCVAR_DEFINE_BOOL(debug_climb_trace, false, "CrashMoM", "Debug: log every way out of the climbing state");

extern "C" REX_FUNC(__imp__sub_821165A8);  // (climb) -> is he at a wall to climb?
extern "C" REX_FUNC(__imp__sub_82116648);  // (climb) -> ... a fence (its offset isn't refreshed)?
extern "C" REX_FUNC(__imp__sub_82271D20);  // (stick, &xy, 0) -> f1 = how far it leans
extern "C" REX_FUNC(__imp__sub_822EA8E0);  // (three smoothers, &vector): set at once

namespace wall_climb {
namespace {

using Vec = std::array<float, 3>;

constexpr uint32_t kSmoother = 0x1C, kOffset = 0x58, kActor = 0x68, kStick = 0x70, kFlags = 0x88;
constexpr uint8_t kClimbing = 0x40;
constexpr uint32_t kPosition = 140, kVelocity = 104;  // CPhysicsBehaviour
constexpr uint32_t kMatrix = 44;                      // an actor's world matrix (pointer)
constexpr uint32_t kZeroVector = 0x8259F788;          // the game's own (0, 0, 0)
constexpr double kOriginalFrame = 1.0 / 30.0;

uint32_t W(uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, GuestPtr(base, a), 4);
  return __builtin_bswap32(v);
}
float F(uint8_t* base, uint32_t a) { return std::bit_cast<float>(W(base, a)); }
void PutF(uint8_t* base, uint32_t a, float f) {
  const uint32_t v = __builtin_bswap32(std::bit_cast<uint32_t>(f));
  std::memcpy(GuestPtr(base, a), &v, 4);
}
Vec V(uint8_t* base, uint32_t a) { return {F(base, a), F(base, a + 4), F(base, a + 8)}; }
void PutV(uint8_t* base, uint32_t a, const Vec& v) {
  for (uint32_t i = 0; i < 3; ++i) PutF(base, a + 4 * i, v[i]);
}

// One per climbing Crash (there are at most a few).
struct Climb {
  uint32_t at = 0;          // the behaviour
  double frame_time = 0;
  // The edge.
  bool have_good = false;
  Vec good{};               // the last spot with a wall
  Vec wish{};               // where the stick last wanted to go (unit, level part)
  enum class Edge : uint8_t { kNone, kStepping, kHeld } edge = Edge::kNone;
  float lost_for = 0;       // s since the wall went missing
  Vec before_step{};        // where he was before the last step over a gap
  float since_step = 1e9f;  // ... and how long ago that found a wall again
  Vec away{};               // kHeld: the level direction that leads off the wall
  // The rise without the stick.
  float idle = 0, idle_from = 0;  // s with the stick at rest, and his height then
  bool told = false;
};
std::array<Climb, 8> g_climbs;
Climb* g_updating = nullptr;  // the one whose Update runs (the stick's direction: sub_821168A0)

Climb& Of(uint32_t at) {
  for (Climb& c : g_climbs)
    if (c.at == at) return c;
  static size_t next = 0;
  Climb& c = g_climbs[next++ % g_climbs.size()];
  c = Climb{};
  c.at = at;
  return c;
}

uint32_t PhysicsOf(uint8_t* base, uint32_t climb) {
  constexpr uint32_t kActorPhysics = 308, kPhysicsVtable = 0x82032FC4;  // (Crash's; titans don't climb)
  const uint32_t actor = W(base, climb + kActor);
  if (!actor || !guest_memory::Readable(actor + kActorPhysics, 4)) return 0;
  const uint32_t physics = W(base, actor + kActorPhysics);
  return physics && guest_memory::Readable(physics, kPosition + 12) && W(base, physics) == kPhysicsVtable ? physics : 0;
}
bool Ask(PPCContext& ctx, uint8_t* base, PPCFunc* question, uint32_t climb) {
  PPCContext call = ctx;
  call.r1.u64 = ctx.r1.u32 - 256;  // (a frame of its own)
  call.r3.u64 = climb;
  question(call, base);
  return (call.r3.u32 & 0xFF) != 0;
}
void StopSmoother(PPCContext& ctx, uint8_t* base, uint32_t climb) {
  PPCContext call = ctx;
  call.r1.u64 = ctx.r1.u32 - 256;
  call.r3.u64 = climb + kSmoother;
  call.r4.u64 = kZeroVector;
  __imp__sub_822EA8E0(call, base);
}
float StickLean(PPCContext& ctx, uint8_t* base, uint32_t climb) {
  const uint32_t holder = W(base, climb + kStick);
  const uint32_t stick = holder ? W(base, holder) : 0;
  if (!stick) return 0;
  static const uint32_t out = rex::system::kernel_memory()->SystemHeapAlloc(16);
  PPCContext call = ctx;
  call.r1.u64 = ctx.r1.u32 - 256;
  call.r3.u64 = stick, call.r4.u64 = out, call.r5.u64 = 0;
  __imp__sub_82271D20(call, base);
  return float(call.f1.f64);
}

void Place(uint8_t* base, uint32_t climb, uint32_t physics, const Vec& at) {
  PutV(base, physics + kPosition, at);
  PutV(base, physics + kVelocity, Vec{});
  const uint32_t actor = W(base, climb + kActor);
  const uint32_t matrix = actor ? W(base, actor + kMatrix) : 0;
  if (matrix && guest_memory::Readable(matrix, 64)) PutV(base, matrix + 48, at);
}

float Level(const Vec& v) { return std::hypot(v[0], v[2]); }

// A wall is only noticed by moving INTO it (the contact comes from the collision
// sweep; on a wall the pull sees to that). While it is missing nothing pulls, so
// his body is given the speed: toward the wall, as fast as he climbs.
void PushToWall(uint8_t* base, uint32_t climb, uint32_t physics) {
  const Vec from_wall = V(base, climb + kOffset);
  const float level = Level(from_wall);
  if (level < 1e-3f) return;
  PutV(base, physics + kVelocity, {-5.0f * from_wall[0] / level, 0, -5.0f * from_wall[2] / level});
}

// The climbing state found no wall. True = he stays on it (and was moved).
bool Hold(PPCContext& ctx, uint8_t* base, uint32_t climb) {
  constexpr float kPatience = 0.05f;  // s for the contact to come back (found one frame after a move)
  Climb& c = Of(climb);
  const uint32_t physics = PhysicsOf(base, climb);
  if (!physics || !c.have_good || Level(c.wish) < 0.3f) return false;  // straight up or down: the original's way out
  const float dt = float(c.frame_time);
  const Vec now = V(base, physics + kPosition);
  // (Far from that spot: thrown, teleported, carried off.)
  if (std::hypot(now[0] - c.good[0], now[1] - c.good[1], now[2] - c.good[2]) > 1.0f) return false;
  c.lost_for += dt;
  if (c.edge == Climb::Edge::kNone) {
    c.lost_for = 0;
    // (The wall gone again just after a step over a gap: that was no gap, it is
    // the edge, and he belongs where he was before it.)
    if (c.since_step < 0.25f) {
      c.good = c.before_step;
    } else if (dt < kOriginalFrame * 0.9) {
      c.before_step = c.good;
      // As far as a 30 fps frame would have gone (the climb's 5 units/s).
      const float more = 5.0f * float(kOriginalFrame - dt);
      c.edge = Climb::Edge::kStepping;
      Place(base, climb, physics, {now[0] + c.wish[0] * more, now[1] + c.wish[1] * more, now[2] + c.wish[2] * more});
      PushToWall(base, climb, physics);
      return true;
    }
  }
  if (c.edge == Climb::Edge::kStepping && c.lost_for < std::min(kPatience, 2.5f * dt)) {
    PushToWall(base, climb, physics);
    return true;
  }
  if (c.edge != Climb::Edge::kHeld) {
    const float level = Level(c.wish);
    c.away = {c.wish[0] / level, 0, c.wish[2] / level};
    c.edge = Climb::Edge::kHeld;
    c.lost_for = 0;
    Place(base, climb, physics, c.good);
    StopSmoother(ctx, base, climb);
    PushToWall(base, climb, physics);
    return true;
  }
  if (c.lost_for < std::max(kPatience, 2.5f * dt)) {
    PushToWall(base, climb, physics);
    return true;
  }
  return false;  // held, and still no wall there: let go after all
}

// SIDEWAYS WITH THE FREE CAMERA (2027-01-01, players/free_look.h). The game takes
// the camera's right as the way sideways, and the wall lets only the part
// along itself through. The original camera always looks at the wall, so that
// is nearly all of it. A player's own camera may look along the wall: he then
// climbed sideways at a fraction of the speed, or not at all. So the push is
// laid along the wall, at its full size, to the side it points to in the
// picture; looking exactly along the wall it is neither: the side before is kept.
void AlongTheWall(uint8_t* base, uint32_t out, uint32_t climb) {
  constexpr uint32_t kContacts = 0x78, kContactNormal = 0x44;
  const uint32_t actor = W(base, climb + kActor);
  int player = -1;
  for (int p = 0; p < 4 && player < 0; ++p) {
    if (actor && actor == more_players::CharacterOfPlayer(p)) player = p;
  }
  if (!free_look::OwnsStick(player)) return;
  const Vec push = V(base, out);
  const float side = Level(push);
  const uint32_t contacts = W(base, climb + kContacts);
  const uint32_t contact = contacts && guest_memory::Readable(contacts, 4) ? W(base, contacts) : 0;
  if (side < 0.05f || !contact || !guest_memory::Readable(contact, 0x70)) return;
  const Vec n = V(base, contact + kContactNormal);
  const float level = Level(n);
  if (!(level > 0.7f && level < 1.1f)) return;  // (no wall's normal)
  const Vec along{n[2] / level, 0, -n[0] / level};
  const float part = (push[0] * along[0] + push[2] * along[2]) / side;
  static float last[4] = {1, 1, 1, 1};
  if (std::fabs(part) > 0.1f) last[player] = part > 0 ? 1.0f : -1.0f;
  PutV(base, out, {along[0] * last[player] * side, push[1], along[2] * last[player] * side});
}

}  // namespace

void BeforeUpdate(PPCContext& ctx, uint8_t* base, uint32_t climb, double frame_time) {
  Climb& c = Of(climb);
  c.frame_time = frame_time;
  g_updating = nullptr;
  const bool climbing = (*GuestPtr(base, climb + kFlags) & kClimbing) != 0;
  const uint32_t physics = PhysicsOf(base, climb);
  if (!climbing || !physics) {
    c.have_good = false;
    c.edge = Climb::Edge::kNone;
    c.since_step = 1e9f;
    c.idle = 0;
    c.told = false;
    return;
  }
  const bool wall = Ask(ctx, base, __imp__sub_821165A8, climb);
  if (wall) {
    c.good = V(base, physics + kPosition);
    c.have_good = true;
    c.lost_for = 0;
    c.since_step += float(frame_time);
    if (c.edge == Climb::Edge::kStepping) c.edge = Climb::Edge::kNone, c.since_step = 0;  // (the gap is behind him)
  }
  g_updating = &c;

  if (!REXCVAR_GET(climb_runaway_guard)) return;
  // A fence's contact leaves the offset as it was: it fades at the rate at which
  // the pull closes it on a wall (30 % a 30 fps frame).
  const Vec offset = V(base, climb + kOffset);
  if (wall && Ask(ctx, base, __imp__sub_82116648, climb)) {
    const float keep = float(std::pow(0.7, frame_time / kOriginalFrame));
    PutV(base, climb + kOffset, {offset[0] * keep, offset[1] * keep, offset[2] * keep});
  }
  // Rising with the stick at rest (the jump up a wall takes up to ~0.5 s to end).
  const float height = F(base, physics + kPosition + 4);
  if (StickLean(ctx, base, climb) > 0.2f) {
    c.idle = 0;
    return;
  }
  const float before = c.idle;
  c.idle += float(frame_time);
  constexpr float kJumpEnds = 0.8f, kWatch = 0.3f;
  if (before < kJumpEnds) {
    c.idle_from = height;
  } else if (c.idle >= kJumpEnds + kWatch) {
    if (height - c.idle_from > 0.25f) {
      const Vec v = V(base, physics + kVelocity);
      if (!c.told) {
        REXLOG_WARN("Wall climb: rising without the stick ({:.2f} units in {:.1f} s): stopped. Body speed ({:.2f}, {:.2f}, "
                    "{:.2f}), wall offset ({:.2f}, {:.2f}, {:.2f}), climb speed {:.2f}, at ({:.1f}, {:.1f}, {:.1f})",
                    height - c.idle_from, kWatch, v[0], v[1], v[2], offset[0], offset[1], offset[2],
                    F(base, climb + kSmoother + 0x14 + 0x10), F(base, physics + kPosition), height,
                    F(base, physics + kPosition + 8));
        c.told = true;
      }
      PutV(base, physics + kVelocity, Vec{});
      PutV(base, climb + kOffset, Vec{});
      StopSmoother(ctx, base, climb);
    }
    c.idle = kJumpEnds;  // (watched again from here)
    c.idle_from = height;
  }
}

void AfterUpdate(PPCContext& ctx, uint8_t* base, uint32_t climb) {
  (void)ctx, (void)base, (void)climb;
  g_updating = nullptr;
}

}  // namespace wall_climb

// The stick's direction on the wall (r3 = the vector made, r4 = the behaviour):
// noted, and held at an edge without its part that leads off the wall.
extern "C" REX_FUNC(__imp__sub_821168A0);
extern "C" REX_FUNC(sub_821168A0) {
  using namespace wall_climb;
  const uint32_t out = ctx.r3.u32, climb = ctx.r4.u32;
  __imp__sub_821168A0(ctx, base);
  AlongTheWall(base, out, climb);
  Climb* c = g_updating;
  if (!c || c->at != climb || !REXCVAR_GET(climb_edge_hold)) return;
  Vec v = V(base, out);
  if (c->edge == Climb::Edge::kHeld) {
    const float off = v[0] * c->away[0] + v[2] * c->away[2];
    if (off > 0.1f) {
      v[0] -= c->away[0] * off, v[2] -= c->away[2] * off;
      PutV(base, out, v);
      return;  // (the wish stays the one that led here)
    }
    c->edge = Climb::Edge::kNone;
  }
  c->wish = v;
}

// The climbing state's decision: 26 = no wall, let go.
extern "C" REX_FUNC(__imp__sub_8219E228);
extern "C" REX_FUNC(sub_8219E228) {
  const uint32_t tree = ctx.r3.u32;
  const PPCContext asked = ctx;
  __imp__sub_8219E228(ctx, base);
  const uint32_t climb = wall_climb::W(base, tree + 0x11C);
  if (REXCVAR_GET(debug_climb_trace) && climb) {
    const wall_climb::Climb& c = wall_climb::Of(climb);
    static int last_exit = -2, last_edge = 0;
    if (ctx.r3.s32 != last_exit || int(c.edge) != last_edge) {
      const uint32_t physics = wall_climb::PhysicsOf(base, climb);
      REXLOG_INFO("Climb: exit {} edge {} lost {:.3f} good {} wish ({:.2f} {:.2f} {:.2f}) at y {:.2f}", ctx.r3.s32,
                  int(c.edge), c.lost_for, c.have_good, c.wish[0], c.wish[1], c.wish[2],
                  physics ? wall_climb::F(base, physics + 144) : 0.0f);
      last_exit = ctx.r3.s32, last_edge = int(c.edge);
    }
  }
  if (ctx.r3.s32 != 26 || !REXCVAR_GET(climb_edge_hold)) return;
  PPCContext call = asked;
  if (climb && wall_climb::Hold(call, base, climb)) ctx.r3.s64 = -1;
}
