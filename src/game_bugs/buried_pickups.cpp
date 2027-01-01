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
// THE RULE: lower than the player's feet, with scenery straight above it up to the
// height of his chest = there is a floor between them, and it is not for him.
// Somebody who is digging is down there himself, whatever his body's height says.
// (Tried first: the area's list of things drawn for diggers, zone +0x7C. Mojo on
// the grass is in it as well: a digger sees that from below. It was refused.)
// Setting: fix_buried_pickups.
// =============================================================================
#include <algorithm>
#include <bit>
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

// Is there a floor between the player standing at `player` and the pickup?
bool UnderTheFloor(PPCContext& ctx, uint8_t* base, uint32_t actor, uint32_t player) {
  constexpr uint32_t kMatrix = 44;
  constexpr float kLower = 0.2f, kChest = 1.0f, kHighest = 8.0f, kItsTop = 0.2f;  // units
  if (!guest_memory::Readable(actor + kMatrix, 4) || !guest_memory::Readable(player + kMatrix, 4)) return false;
  const uint32_t its = W(base, actor + kMatrix), his = W(base, player + kMatrix);
  if (!its || !his || !guest_memory::Readable(its, 64) || !guest_memory::Readable(his, 64)) return false;
  const float x = F(base, its + 48), y = F(base, its + 52), z = F(base, its + 56), feet = F(base, his + 52);
  if (!(y < feet - kLower)) return false;
  const float from[3] = {x, std::min(feet + kChest, y + kHighest), z}, to[3] = {x, y + kItsTop, z};
  return coop_camera::SceneryBetween(ctx, base, from, to);
}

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
      if (!UnderTheFloor(ask, base, actor, toucher)) break;
      static uint32_t last = 0;
      if (actor != last) REXLOG_INFO("Buried pickup {:08X}: under the floor, player {} isn't digging: not collected", actor, p + 1);
      last = actor;
      return;
    }
  }
  __imp__sub_82131088(ctx, base);
}
