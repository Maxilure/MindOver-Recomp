// =============================================================================
// game_bugs/breakable_protection.cpp -- "super Crash": titan-only objects lose
// their protection when their area wakes up (a bug of the original)
// =============================================================================
//
// THE BUG (players call it "super Crash"): Crash on foot sometimes damages or
// breaks objects only a titan should: the blue ice barricades in the
// Ratcicle Kingdom, the big Wumpa plants once they are in their last
// stage, ice crystals. It seems random; it is not.
//
// HOW BREAKABLES WORK (read 2026-11-20, findings/61 s.4):
// * A breakable prop = script class Breakable (vtable 0x820348EC) with a
//   STATE PROP (+184: idle1 -> breaking1 -> idle2 ... -> broken) and a
//   CDamageableBehaviour (+180). Each state in the prop's data
//   (default.rcf, PTRN_sp_* records) lists its protection: strength_to_hit
//   (the barricade: 15; Crash's attacks are 2 / 4 / 6, a titan's 20-30),
//   strength_to_destroy, attackType_to_hit (only these moves count: the
//   freezable water pools want the Ratcicle's freeze attacks).
// * sub_82195AE0 copies the CURRENT state's numbers into the damageable
//   (+0x78/+0x7C strength needed, +200 destroy, +0x80 move list, +0xD4 flags)
//   and refills its 1 hitpoint. Missing keys = no protection (0 / none).
// * Two callers: slot 21 sub_821959F0 ("my state changed": applies when the
//   state differs from +176, then stores it) and slot 10 sub_82195C98 (the
//   prop is switched ON, e.g. when its area wakes up around the player).
// * The damageable's hit check sub_821347B8 then refuses weak hits.
//
// WHAT GOES WRONG: slot 10 applies while the state prop has no state yet
// (its entity, *(*(+184)+0x50)+0x1C, is still null: "Can't get state"), so
// every key reads as missing: strength needed 0, no move list. Slot 21 only
// applies when the state differs from +176 (-1 for a new prop, the old state
// for one that was protected before), so nothing applies the real numbers
// again. Until the prop's state changes (= the first hit that gets
// through), anyone can hit it. Measured with --debug_damage_trace: 163 props
// switched on in one go, all "needs 0.00", entity 00000000; the barricade at
// the Ratcicle Kingdom entrance took Crash's first two hits ("needs 0"), the
// third was refused ("needs 15"). An area that wakes up again (walk away and
// come back) is open again: a plant left in its last stage breaks to Crash.
//
// THE FIX: slot 10 is wrapped; a prop it left without a state is remembered (damageable -> prop). Just before the hit check of such a
// damageable, if the state prop now has its state, the real numbers are
// applied the way slot 21 would (+176 = state, sub_82195AE0), and the check
// runs on them. Props that never get hit cost nothing. The damageable's
// hitpoint is refilled to 1 by the apply, as the original does at every state
// change. --fix_breakable_protection=false = the original.
// =============================================================================

#include <chrono>
#include <cstdint>
#include <string>

#include <fmt/format.h>
#include <mutex>
#include <unordered_map>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "debug/damage_trace.h"
#include "debug/guest_stack.h"
#include "guest_memory.h"

REXCVAR_DEFINE_BOOL(fix_breakable_protection, true, "CrashMoM",
                    "Titan-only objects keep their protection when their area wakes up (the original "
                    "leaves them open to Crash's first hits: 'super Crash'); off = the original");

extern "C" REX_FUNC(__imp__sub_82195C98);  // Breakable slot 10: switched on (applies, see above)
extern "C" REX_FUNC(__imp__sub_82195AE0);  // Breakable: apply the current state's protection

namespace {

constexpr uint32_t kBreakableVtable = 0x820348EC;
constexpr uint32_t kAppliedState = 176;  // s32, -1 = never applied by slot 21
constexpr uint32_t kDamageable = 180;
constexpr uint32_t kStateProp = 184;

uint32_t Word(uint32_t address) {
  uint32_t v = 0;
  return guest_stack::SafeRead32(address, &v) ? v : 0;
}

void Write32(uint8_t* base, uint32_t address, uint32_t value) {
  uint8_t* p = GuestPtr(base, address);
  p[0] = uint8_t(value >> 24), p[1] = uint8_t(value >> 16), p[2] = uint8_t(value >> 8), p[3] = uint8_t(value);
}

// The state prop's current state (0..254), or -1 while it has none.
int CurrentState(uint32_t prop) {
  const uint32_t sp = Word(prop + kStateProp), holder = sp ? Word(sp + 0x50) : 0;
  const uint32_t entity = holder ? Word(holder + 0x1C) : 0;
  return entity ? int(Word(entity + 0x5C) >> 24) : -1;
}

std::mutex g_mutex;
std::unordered_map<uint32_t, uint32_t> g_open;  // damageable -> its prop, left without protection

}  // namespace

// Slot 10 (switched on): the original, then note a prop it left open.
extern "C" REX_FUNC(sub_82195C98) {
  const uint32_t prop = ctx.r3.u32;
  if (damage_trace::On()) {  // who switches the props on (once per burst)
    static std::chrono::steady_clock::time_point last{};
    const auto now = std::chrono::steady_clock::now();
    if (now - last > std::chrono::seconds(1)) {
      uint32_t callers[10] = {};
      callers[0] = uint32_t(ctx.lr);
      const int n = 1 + guest_stack::Callers(ctx.r1.u32, callers + 1, 9);
      std::string text;
      for (int i = 0; i < n; ++i) {
        const uint32_t fn = guest_stack::FunctionContaining(callers[i]);
        text += fmt::format(" sub_{:08X}+{:X}", fn, callers[i] - fn);
      }
      REXLOG_INFO("Damage: breakables switched on (slot 10) from{}", text);
    }
    last = now;
  }
  __imp__sub_82195C98(ctx, base);
  if (!REXCVAR_GET(fix_breakable_protection)) return;
  if (CurrentState(prop) >= 0) return;  // applied with a real state: fine
  if (const uint32_t damageable = Word(prop + kDamageable)) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_open[damageable] = prop;
  }
}

// The damageable's hit check (r3 = the damageable): a prop left open gets its
// real protection first.
extern "C" REX_FUNC(sub_821347B8) {
  if (REXCVAR_GET(fix_breakable_protection)) {
    const uint32_t damageable = ctx.r3.u32;
    uint32_t prop = 0;
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      const auto it = g_open.find(damageable);
      if (it != g_open.end()) prop = it->second;
    }
    // Still the same prop (memory can be reused after a level change), and its
    // state is known now? (+176 may hold an old state: slot 21 then sees no
    // change and never applies again, so it is not asked.)
    if (prop && Word(prop) == kBreakableVtable && Word(prop + kDamageable) == damageable) {
      const int state = CurrentState(prop);
      if (state >= 0) {
        Write32(base, prop + kAppliedState, uint32_t(state));  // as slot 21 does before applying
        PPCContext c = ctx;
        c.r1.u32 = ctx.r1.u32 - 256;  // below our caller's frame
        c.r3.u32 = prop;
        __imp__sub_82195AE0(c, base);
        // One line per prop (few: only props hit while left open).
        REXLOG_INFO("Game bugs: breakable {:08X} (state {}) got its protection back before a hit "
                    "(fix_breakable_protection)",
                    Word(damageable + 0x1C), state);
        std::lock_guard<std::mutex> lock(g_mutex);
        g_open.erase(damageable);
      }
    } else if (prop) {
      std::lock_guard<std::mutex> lock(g_mutex);
      g_open.erase(damageable);  // applied meanwhile, or not that prop any more
    }
  }
  damage_trace::RunHitCheck(ctx, base);
}
