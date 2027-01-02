// =============================================================================
// game_bugs/buried_pickups.cpp -- what is buried can only be picked up by a digger
// =============================================================================
//
// THE BUG (2027-01-01, a playtest: mojo under the ground was picked up from
// above). A pickup (CCollectableBehaviour, vtable 0x8202CA94) is taken by
// whoever's collector touches it: its message handler sub_82131088 gets "touched"
// (message 9, kind 4; the toucher = [message +0x2C] +0x70), asks that actor "do
// you take this kind?" (sub_820B4220) and remembers the taker at +0x24. Nobody
// asks whether the ground is in between: a deep orb is safe only because it is out
// of reach. A shallow one, or a longer reach (the crosshair's mojo vacuum, a jump
// attack, a titan), takes it through the floor.
//
// THE RULE: a floor is straight above it, deeper than it is tall; there is floor above
// it on every side too; and the player isn't digging himself.
//   * DEEPER THAN IT IS TALL: an orb's point is its middle, kOrbDeep hides all of it.
//     Everything else (voodoo dolls, the gloves, the shoes) STANDS, its point is at its
//     soles and a little inside a sloping floor: the shoes in N. Gin's area lie 0.24
//     "under" it, in plain view.
//   * ON EVERY SIDE: the mojo along the slide there hangs on the wall's outside, 1.5
//     under its top, and is taken while sliding past.
// The first version asked only for a floor 0.2 above it (2027-01-01), and refused
// both: playtest, "the shoes can't be picked up until I switch the free camera
// off". The camera had no part in it: with the original one the mouse cursor's pull
// is on, and that isn't asked here.
// (No help: the area's list of things drawn for diggers, zone +0x7C. It holds all of
// the area's mojo, the one in the trees as well.)
// Setting: fix_buried_pickups.
// =============================================================================
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "../guest_memory.h"
#include "../players/coop_camera.h"
#include "../players/more_players.h"

REXCVAR_DEFINE_BOOL(fix_buried_pickups, true, "CrashMoM",
                    "Buried mojo and other buried pickups are only collected by a player who is digging; false = the original");

namespace {

uint32_t W(uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, GuestPtr(base, a), 4);
  return __builtin_bswap32(v);
}

float F(uint8_t* base, uint32_t a) { return std::bit_cast<float>(W(base, a)); }

// How deep the pickup lies under the floor the player at `player` stands above;
// 0 = not under it.
float DepthUnderTheFloor(PPCContext& ctx, uint8_t* base, uint32_t actor, uint32_t player) {
  constexpr uint32_t kMatrix = 44;
  constexpr float kChest = 1.0f, kHighest = 8.0f;  // units
  if (!guest_memory::Readable(actor + kMatrix, 4) || !guest_memory::Readable(player + kMatrix, 4)) return 0;
  const uint32_t its = W(base, actor + kMatrix), his = W(base, player + kMatrix);
  if (!its || !his || !guest_memory::Readable(its, 64) || !guest_memory::Readable(his, 64)) return 0;
  const float x = F(base, its + 48), y = F(base, its + 52), z = F(base, its + 56), feet = F(base, his + 52);
  if (!(y < feet)) return 0;
  const float from[3] = {x, std::min(feet + kChest, y + kHighest), z}, to[3] = {x, y, z};
  const float hit = coop_camera::SceneryHit(ctx, base, from, to);
  return hit < from[1] - y ? from[1] - hit - y : 0;
}

// Can it be got at from the side: is there a place near it, with nothing in between, that
// is open up to the player's height?
bool OpenOnASide(PPCContext& ctx, uint8_t* base, uint32_t actor, uint32_t player) {
  constexpr float kUp = 0.3f;  // (a standing thing's soles are in the floor: from a little above them)
  const uint32_t its = W(base, actor + 44), his = W(base, player + 44);
  const float x = F(base, its + 48), y = F(base, its + 52) + kUp, z = F(base, its + 56), top = F(base, his + 52) + 1.0f;
  for (const float far_off : {1.2f, 2.4f}) {
    for (int k = 0; k < 8; ++k) {
      const float a = float(k) * 0.785398f, sx = x + far_off * std::cos(a), sz = z + far_off * std::sin(a);
      const float from[3] = {x, y, z}, side[3] = {sx, y, sz}, over[3] = {sx, std::max(top, y + 1.0f), sz};
      // (Downwards: what the floors are made for.)
      if (!coop_camera::SceneryBetween(ctx, base, over, side) && !coop_camera::SceneryBetween(ctx, base, from, side) &&
          !coop_camera::SceneryBetween(ctx, base, side, from)) {
        return true;
      }
    }
  }
  return false;
}

// Deeper than this = hidden (units): an orb (kinds 0-2, 5: health, mojo, the
// multiplier), anything that stands on the ground.
constexpr float kOrbDeep = 0.4f, kThingDeep = 1.5f;
float HiddenDepth(uint32_t kind) { return kind <= 2 || kind == 5 ? kOrbDeep : kThingDeep; }

}  // namespace

extern "C" REX_FUNC(__imp__sub_82131088);
extern "C" REX_FUNC(sub_82131088) {
  // r3 = the behaviour, r4 = its actor, r5 = the message.
  const uint32_t actor = ctx.r4.u32, message = ctx.r5.u32;
  if (REXCVAR_GET(fix_buried_pickups) && message && W(base, message + 4) == 9 && W(base, message + 0x28) == 4) {
    const uint32_t contact = W(base, message + 0x2C);
    const uint32_t toucher = contact ? W(base, contact + 0x70) : 0;
    for (int p = 0; toucher && p < 4; ++p) {
      if (toucher != more_players::CharacterOfPlayer(p) && toucher != more_players::TitanOfPlayer(p)) continue;
      if (more_players::Underground(p)) break;
      PPCContext ask = ctx;  // (the ray's own registers; its frame under ours)
      ask.r1.u64 = ctx.r1.u32 - 512;
      const uint32_t kind = W(base, ctx.r3.u32 + 0x20) >> 24;
      const float depth = DepthUnderTheFloor(ask, base, actor, toucher);
      if (depth <= 0) break;
      const bool refused = depth > HiddenDepth(kind) && !OpenOnASide(ask, base, actor, toucher);
      static uint32_t last = 0;
      if (actor != last) {
        REXLOG_INFO("Buried pickup {:08X} (kind {:02X}): {:.2f} under the floor, player {} isn't digging: {}", actor, kind, depth,
                    p + 1, refused ? "not collected" : "in the open, collected");
      }
      last = actor;
      if (refused) return;
      break;
    }
  }
  __imp__sub_82131088(ctx, base);
}
