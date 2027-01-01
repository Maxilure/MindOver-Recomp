// =============================================================================
// players/fight_walls.cpp -- nobody leaves a fight by turning into a mask
// (why, the rule, which side is the fight's: fight_walls.h)
// =============================================================================
#include "fight_walls.h"

#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>

#include "../data/fight_tree.h"
#include "../guest_memory.h"
#include "../world/trigger_volume_hooks.h"
#include "more_players.h"

REXCVAR_DEFINE_BOOL(fight_walls_hold_masks, true, "CrashMoM",
                    "Co-op: a player inside a fight's walls can't turn into a mask on a partner outside");

extern "C" REX_FUNC(__imp__sub_822FA4C0);  // the level's path named *r4 (r3 = the paths' manager)

namespace fight_walls {
namespace {

using Clock = std::chrono::steady_clock;
struct Point { float x = 0, y = 0, z = 0; };
struct Wall {
  uint32_t key = 0;  // its name (the list's entries carry it at +4)
  bool closed = false;
  std::vector<Point> path;
  int starter = -1;  // the player who set off the last trigger volume before it
  bool has_fight = false;
  Point fight;       // somewhere on the fight's side (open walls)
  Clock::time_point calm{};  // since when play goes on (no scene, no loading)
};
std::vector<Wall> g_walls;

uint32_t Read32(uint8_t* base, uint32_t a) {
  const uint8_t* p = GuestPtr(base, a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
float ReadFloat(uint8_t* base, uint32_t a) {
  const uint32_t bits = Read32(base, a);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}
// An actor's spot: +44 -> its world matrix, the move in its last row (more_players.cpp PositionOf).
bool SpotOf(uint8_t* base, uint32_t actor, Point& out) {
  if (!actor || !guest_memory::Readable(actor + 44, 4)) return false;
  const uint32_t m = Read32(base, actor + 44);
  if (!m || !guest_memory::Readable(m + 48, 12)) return false;
  out = {ReadFloat(base, m + 48), ReadFloat(base, m + 52), ReadFloat(base, m + 56)};
  return std::isfinite(out.x) && std::isfinite(out.z);
}

// WHO STARTED THE FIGHT: the last player found in a trigger volume that just
// answered "yes" (the volume's actors inside: +32 .. *(+48), prompt_icons.cpp).
struct Started { int player = -1; Clock::time_point when{}; };
Started g_started;
void WatchVolumes(PPCContext& ctx, uint8_t* base, uint32_t requirement) {
  if (!(ctx.r3.u32 & 0xFF)) return;
  const uint32_t volume = Read32(base, requirement + 8);
  if (!volume || !guest_memory::Readable(volume + 32, 20)) return;
  const uint32_t begin = volume + 32, end = Read32(base, volume + 48);
  if (end <= begin || end - begin > 4 * 256 || !guest_memory::Readable(begin, end - begin)) return;
  for (uint32_t a = begin; a < end; a += 4) {
    const uint32_t actor = Read32(base, a);
    if (!actor) continue;
    for (int p = 0; p < 4; ++p) {
      if (actor != more_players::CharacterOfPlayer(p) && actor != more_players::TitanOfPlayer(p)) continue;
      g_started = {p, Clock::now()};
      return;
    }
  }
}
const trigger_volume_hooks::Register kWatch(&trigger_volume_hooks::AfterCheckWatch, &WatchVolumes);

// The walls standing now: the game's list (0x8259B100: +0 next, +4 name,
// +15420 bit 0x80 = going down). Ours are forgotten with theirs.
void ForgetGone(uint8_t* base) {
  std::vector<uint32_t> standing;
  uint32_t wall = Read32(base, 0x8259B100);
  for (int i = 0; wall && i < 64 && guest_memory::Readable(wall, 15424); ++i, wall = Read32(base, wall)) {
    if (!(*GuestPtr(base, wall + 15420) & 0x80)) standing.push_back(Read32(base, wall + 4));
  }
  std::erase_if(g_walls, [&](const Wall& w) {
    for (const uint32_t key : standing) if (key == w.key) return false;
    return true;
  });
}

bool InRing(const std::vector<Point>& ring, float x, float z) {
  bool in = false;
  for (size_t i = 0, j = ring.size() - 1; i < ring.size(); j = i++) {
    const Point &a = ring[i], &b = ring[j];
    if ((a.z > z) != (b.z > z) && x < (b.x - a.x) * (z - a.z) / (b.z - a.z) + a.x) in = !in;
  }
  return in;
}
// Which side of an open wall: the sign against its nearest piece, the first
// and the last piece drawn on without end.
bool LeftOf(const std::vector<Point>& path, float x, float z) {
  float best = INFINITY;
  bool left = false;
  for (size_t i = 0; i + 1 < path.size(); ++i) {
    const Point &a = path[i], &b = path[i + 1];
    const float dx = b.x - a.x, dz = b.z - a.z, length = dx * dx + dz * dz;
    if (length < 1e-6f) continue;
    float t = ((x - a.x) * dx + (z - a.z) * dz) / length;
    if (t < 0 && i > 0) t = 0;
    if (t > 1 && i + 2 < path.size()) t = 1;
    const float ox = x - (a.x + t * dx), oz = z - (a.z + t * dz), away = ox * ox + oz * oz;
    if (away < best) best = away, left = dx * (z - a.z) - dz * (x - a.x) > 0;
  }
  return left;
}
bool InFight(const Wall& w, float x, float z) {
  if (w.closed) return InRing(w.path, x, z);
  return !w.has_fight || LeftOf(w.path, x, z) == LeftOf(w.path, w.fight.x, w.fight.z);
}

// A wall goes up (sub_8222FEF0's arguments: its name, its path's name, closed).
void Raised(PPCContext& ctx, uint8_t* base, uint32_t key, uint32_t path_name, bool closed) {
  const uint32_t game = Read32(base, 0x8259B190), paths = game ? Read32(base, game + 120) : 0;
  if (!paths) return;
  const PPCContext saved = ctx;
  ctx.r3.u64 = paths;
  ctx.r4.u64 = path_name;
  __imp__sub_822FA4C0(ctx, base);
  const uint32_t path = ctx.r3.u32;
  ctx = saved;
  // A path: +44 .. +48 = its points, 24 bytes each (position first; sub_822FBBB0 / sub_822FBBC8).
  if (!path || !guest_memory::Readable(path + 44, 8)) return;
  const uint32_t begin = Read32(base, path + 44), end = Read32(base, path + 48);
  const uint32_t count = end > begin ? (end - begin) / 24 : 0;
  if (count < 2 || count > 512 || !guest_memory::Readable(begin, count * 24)) return;
  Wall w;
  w.key = key;
  w.closed = closed && count > 2;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t at = begin + 24 * i;
    w.path.push_back({ReadFloat(base, at), ReadFloat(base, at + 4), ReadFloat(base, at + 8)});
  }
  w.starter = g_started.player >= 0 && Clock::now() - g_started.when < std::chrono::minutes(3) ? g_started.player : -1;
  const Point &a = w.path.front(), &b = w.path.back();
  REXLOG_INFO("Fight wall up: {} points from ({:.1f}, {:.1f}, {:.1f}) to ({:.1f}, {:.1f}, {:.1f}), {}", count, a.x, a.y,
              a.z, b.x, b.y, b.z,
              w.closed ? "a ring" : "a gate");
  std::erase_if(g_walls, [&](const Wall& old) { return old.key == key; });
  g_walls.push_back(std::move(w));
}

// WHERE THE FIGHT IS, for the gates that don't know yet, every frame a wall
// stands. Other gates of the same fight up: the middle of them is behind this
// one. Alone: where its starter stands once play goes on. NOT when the wall
// goes up: N. Gin's doorway raises its walls with the starter still on the way
// in, then plays a scene.
void FindFights(uint8_t* base) {
  const auto now = Clock::now();
  const bool play = more_players::InPlay() && !more_players::Loading() && fight_tree::CurrentFrontEnd().state == 489;
  for (Wall& w : g_walls) {
    if (w.closed || w.has_fight) continue;
    if (!play) { w.calm = {}; continue; }
    if (w.calm == Clock::time_point{}) w.calm = now;
    if (now - w.calm < std::chrono::milliseconds(300)) continue;
    Point sum;
    int gates = 0;
    for (const Wall& o : g_walls) {
      if (&o == &w || o.closed) continue;
      const Point& mid = o.path[o.path.size() / 2];
      sum.x += mid.x, sum.z += mid.z, ++gates;
    }
    if (gates) {
      w.fight = {sum.x / float(gates), 0, sum.z / float(gates)};
      w.has_fight = true;
    } else if (w.starter >= 0) {
      const uint32_t titan = more_players::TitanOfPlayer(w.starter);
      w.has_fight = SpotOf(base, titan ? titan : more_players::CharacterOfPlayer(w.starter), w.fight);
    }
    if (w.has_fight) {
      REXLOG_INFO("Fight wall from ({:.1f}, {:.1f}): the fight is on the side of ({:.1f}, {:.1f})", w.path[0].x,
                  w.path[0].z, w.fight.x, w.fight.z);
    }
  }
}

}  // namespace

bool MayMaskAcross(const float from[3], const float to[3]) {
  if (!REXCVAR_GET(fight_walls_hold_masks) || g_walls.empty()) return true;
  ForgetGone(rex::system::kernel_memory()->virtual_membase());
  for (const Wall& w : g_walls) {
    if (InFight(w, from[0], from[2]) && !InFight(w, to[0], to[2])) return false;
  }
  return true;
}

}  // namespace fight_walls

// CWorldCombatBarrierBehaviour's update: every standing wall, once a frame.
extern "C" REX_FUNC(__imp__sub_8222FE00);
extern "C" REX_FUNC(sub_8222FE00) {
  __imp__sub_8222FE00(ctx, base);
  if (fight_walls::g_walls.empty()) return;
  fight_walls::ForgetGone(base);
  fight_walls::FindFights(base);
}

extern "C" REX_FUNC(__imp__sub_8222FEF0);
extern "C" REX_FUNC(sub_8222FEF0) {
  const uint32_t name = ctx.r3.u32, path = ctx.r4.u32;
  const bool closed = (ctx.r5.u32 & 0xFF) != 0;
  __imp__sub_8222FEF0(ctx, base);
  fight_walls::Raised(ctx, base, name ? fight_walls::Read32(base, name) : 0, path, closed);
}
