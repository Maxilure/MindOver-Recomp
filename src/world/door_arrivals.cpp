// =============================================================================
// world/door_arrivals.cpp -- a door doesn't send you back the moment you arrive
// (why and the rule: door_arrivals.h)
// =============================================================================
#include "door_arrivals.h"

#include <chrono>
#include <unordered_map>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>

#include "../gameplay/talk_skip.h"
#include "../guest_memory.h"
#include "../players/more_players.h"
#include "trigger_volume_hooks.h"

REXCVAR_DEFINE_BOOL(door_arrival_rule, true, "CrashMoM",
                    "Co-op: a player who arrives standing in a door's trigger doesn't set it off until they have "
                    "stepped out of it once (false = it can send everybody straight back)");

namespace door_arrivals {
namespace {

using Clock = std::chrono::steady_clock;
// A volume's first look this soon after an arrival (the checks may start only
// after the fade-in) tells who arrived inside it; the volumes' own lists of
// who is inside need a few frames to fill, so that look lasts a moment. Too
// short for anyone to have walked in.
constexpr auto kArrivalLasts = std::chrono::seconds(4);
constexpr auto kLookLasts = std::chrono::milliseconds(300);

struct Door {
  int door = -1;          // -1 = not asked yet (only asked when it matters)
  unsigned seen = 0;      // the arrival its players were looked at for
  unsigned waiting = 0;   // players (bits) who must step out first
  Clock::time_point first_look{};
};
std::unordered_map<uint32_t, Door> g_doors;  // by requirement
unsigned g_arrival = 1;
Clock::time_point g_arrived_at{};
uint32_t g_level = UINT32_MAX;  // more_players::PlayerSetsMade: a new level = new scripts

uint32_t Read32(uint8_t* base, uint32_t a) {
  const uint8_t* p = GuestPtr(base, a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
bool InGame(uint8_t* base, int p) { return Read32(base, 0x8259B11C + 4 * uint32_t(p)) == 2; }  // on foot or riding
// The players among the volume's actors inside (+32 .. *(+48)): their Crash or their titan.
unsigned PlayersInside(uint8_t* base, uint32_t volume) {
  unsigned mask = 0;
  if (!volume || !guest_memory::Readable(volume + 32, 20)) return 0;
  const uint32_t begin = volume + 32, end = Read32(base, volume + 48);
  if (end <= begin || end - begin > 4 * 256 || !guest_memory::Readable(begin, end - begin)) return 0;
  for (uint32_t a = begin; a < end; a += 4) {
    const uint32_t actor = Read32(base, a);
    for (int p = 0; actor && p < 4; ++p) {
      if (InGame(base, p) &&
          (actor == more_players::CharacterOfPlayer(p) || actor == more_players::TitanOfPlayer(p))) mask |= 1u << p;
    }
  }
  return mask;
}

void Answer(PPCContext& ctx, uint8_t* base, uint32_t requirement) {
  if (!REXCVAR_GET(door_arrival_rule)) return;
  const auto now = Clock::now();
  if (more_players::Loading()) {
    if (now - g_arrived_at > std::chrono::milliseconds(500)) ++g_arrival;
    g_arrived_at = now;  // (the arrival begins when the loading picture is gone)
  }
  if (g_level != more_players::PlayerSetsMade()) {
    g_level = more_players::PlayerSetsMade();
    g_doors.clear();
    Arrived();
  }
  Door& d = g_doors[requirement];
  if (d.seen != g_arrival) {
    d.seen = g_arrival;
    d.waiting = 0;
    d.first_look = now - g_arrived_at < kArrivalLasts ? now : Clock::time_point{};
  }
  const bool looking = d.first_look != Clock::time_point{} && now - d.first_look < kLookLasts;
  if (!looking && !d.waiting) return;
  const unsigned inside = PlayersInside(base, Read32(base, requirement + 8));
  if (looking) d.waiting |= inside;
  d.waiting &= inside;  // stepped out: counts from now on
  if (!(ctx.r3.u32 & 0xFF) || !inside || (inside & ~d.waiting)) return;
  int playing = 0;
  for (int p = 0; p < 4; ++p) playing += InGame(base, p);
  if (playing < 2) return;
  if (d.door < 0) d.door = talk_skip::VolumeIsADoor(base, requirement);
  if (!d.door) {
    d.waiting = 0, d.first_look = {};
    return;
  }
  ctx.r3.u64 = 0;
  static unsigned told = 0;
  if (told != g_arrival) {
    told = g_arrival;
    REXLOG_INFO("Co-op: players (mask {:X}) arrived standing in a door's trigger ({:08X}): it waits until they have "
                "stepped out", inside, requirement);
  }
}
const trigger_volume_hooks::Register kAnswer(&trigger_volume_hooks::AfterCheckAnswer, &Answer);

}  // namespace

void Arrived() {
  ++g_arrival;
  g_arrived_at = Clock::now();
}

}  // namespace door_arrivals
