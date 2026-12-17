// =============================================================================
// debug/damage_trace.cpp -- why did a hit break that object? (--debug_damage_trace)
// =============================================================================
//
// WHY: the original game has a known bug players call "super Crash": Crash on
// foot sometimes breaks objects that normally only a jacked titan can break
// (big Wumpa plants, ice formations). Nobody knows the trigger. This logs every
// verdict of the game's "does this hit count?" check, so one occurrence shows
// which number let the hit through.
//
// THE CHECK (read with Ghidra, 2026-11-20): CDamageableBehaviour's message
// handler sub_82132FF8, message 12/0 (a hit), fills its hit state and calls
//   sub_821347B8(r3 damageable, r4 hit record, r5 side class, r6 -> verdict,
//                r7 -> reaction, r8 -> "big" flag)
// verdict 0 = the hit counts, 1 = refused, 2 = the hitter is on the ignore list.
// Its rule, in order:
//   1. hitter (hit +0x14) in the damageable's ignore list +0x64..+0x68 -> 2
//   2. category mask +0xA0: 0 = any; else bit (hit +0x58) must be set, else 1
//   3. the attack ids hit +0x24 / +0x28 in the damageable's lists
//      +0x80..+0x8C / +0x90..+0x9C -> counts (names a move that always works)
//   4. threshold = +0x78 (side class 1: +0x7C); strength = hit +0x38, or the
//      larger of it and hit +0x5C when damageable +0xD4 bit 0x10 (side 1: 0x08)
//      is set. Counts when +0xD4 bit 0x80 is clear, threshold >= 0 and
//      (hit +0x60 bit 0x40 "always" OR threshold < strength); else 1.
// CORRECTION after the first playtest log (2026-11-20): this check is the
// FLINCH decision (does the object react / get knocked), not the damage. The
// handler takes hitpoints regardless: sub_821349E0(damageable, f1 = -(hit
// +0x3C)), health = **(damageable +0x40), max **(+0x44). Thresholds rise after
// each hit (guard). So this file also logs every hitpoint change
// (damage_trace::NoteHealthChange, from the cheats' sub_821349E0 wrapper) with
// the game function that asked for it, and the check line prints the hit's
// damage (+0x3C) and the object's health.
//
// LOG LINE (one per check):
//   Damage: <verdict> obj <owner> at (x y z) | by <hitter> [pN] str <+0x38>
//   alt <+0x5C> cat <+0x58> ids <+0x24>/<+0x28> flags <+0x60> | needs <thr>
//   side <r5> d4 <+0xD4> mask <+0xA0> | dmg <+0x3C> hp <health>/<max>
//   Damage: hp <owner> <before> -> <after> / <max> (change <f1>) from sub_X+off
// owner = damageable +0x1C (the actor; its world matrix = *(actor+44), position
// at +48). Players: the game's sub_8226FCD8.
// =============================================================================

#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_set>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "debug/damage_trace.h"
#include "game_bugs/breakable_protection.h"
#include "debug/guest_stack.h"
#include "guest_memory.h"
#include "world/breakable_hooks.h"

REXCVAR_DEFINE_BOOL(debug_damage_trace, false, "CrashMoM",
                    "Developer: log every 'does this hit count?' check of a damageable object "
                    "(strength, threshold, verdict) to find the 'super Crash' bug");

extern "C" REX_FUNC(__imp__sub_821347B8);  // the check (see the header)
extern "C" REX_FUNC(__imp__sub_8226FCD8);  // which player is this actor (-1 = none)

namespace {

constexpr uint32_t kGameObject = 0x825B0008;  // sub_82270608's answer: the players' lists

uint32_t Word(uint32_t address) {
  uint32_t v = 0;
  return guest_stack::SafeRead32(address, &v) ? v : 0;
}
float Float(uint32_t address) {
  const uint32_t w = Word(address);
  float f;
  std::memcpy(&f, &w, 4);
  return f;
}

// The game's own "which player" (a Crash, their titan or their mask), -1 = none.
// Called with a copy of the context: the caller's registers stay as they were.
int PlayerOf(const PPCContext& ctx, uint8_t* base, uint32_t actor) {
  if (!actor) return -1;
  PPCContext c = ctx;
  c.r1.u32 = ctx.r1.u32 - 256;  // below our caller's frame
  c.r3.u32 = kGameObject;
  c.r4.u32 = actor;
  __imp__sub_8226FCD8(c, base);
  return int(int32_t(c.r3.u32));
}

float HealthOf(uint32_t self, uint32_t slot) {
  const uint32_t p = Word(self + slot);
  return p ? Float(p) : 0.f;
}

}  // namespace

namespace damage_trace {

bool On() { return REXCVAR_GET(debug_damage_trace); }

void NoteHealthChange(uint32_t damageable, double change, uint32_t caller, float before) {
  if (change == 0.0) return;  // level loads "set" every object's health by 0: noise
  const uint32_t owner = Word(damageable + 0x1C);
  const uint32_t fn = guest_stack::FunctionContaining(caller);
  REXLOG_INFO("Damage: hp {:08X} {:.2f} -> {:.2f} / {:.2f} (change {:.2f}) from sub_{:08X}+{:X}", owner,
              before, HealthOf(damageable, 0x40), HealthOf(damageable, 0x44), change, fn, caller - fn);
}

float Health(uint32_t damageable) { return HealthOf(damageable, 0x40); }

}  // namespace damage_trace

// The hit check itself; game_bugs/breakable_protection.cpp owns the strong
// sub_821347B8 and calls this (one definition per game function).
void damage_trace::RunHitCheck(PPCContext& ctx, uint8_t* base) {
  if (!REXCVAR_GET(debug_damage_trace)) {
    __imp__sub_821347B8(ctx, base);
    return;
  }
  // Inputs first: the check may change its registers.
  const uint32_t self = ctx.r3.u32, hit = ctx.r4.u32, verdict_at = ctx.r6.u32;
  const int side = int32_t(ctx.r5.u32);
  const PPCContext before = ctx;
  __imp__sub_821347B8(ctx, base);

  const uint32_t owner = Word(self + 0x1C), hitter = Word(hit + 0x14);
  const uint32_t matrix = owner ? Word(owner + 44) : 0;
  const int verdict = int32_t(Word(verdict_at));
  const char* said = verdict == 0 ? "COUNTS " : verdict == 2 ? "ignored" : "refused";
  REXLOG_INFO(
      "Damage: {} obj {:08X} at ({:.1f} {:.1f} {:.1f}) | by {:08X} p{} str {:.2f} alt {:.2f} cat {} "
      "ids {:08X}/{:08X} flags {:02X} | needs {:.2f}/{:.2f} side {} d4 {:02X} mask {:08X} | dmg {:.2f} "
      "hp {:.2f}/{:.2f}",
      said, owner, matrix ? Float(matrix + 48) : 0.f, matrix ? Float(matrix + 52) : 0.f,
      matrix ? Float(matrix + 56) : 0.f, hitter, PlayerOf(before, base, hitter) + 1, Float(hit + 0x38),
      Float(hit + 0x5C), int32_t(Word(hit + 0x58)), Word(hit + 0x24), Word(hit + 0x28),
      Word(hit + 0x60) >> 24, Float(self + 0x78), Float(self + 0x7C), side, Word(self + 0xD4) >> 24,
      Word(self + 0xA0), Float(hit + 0x3C), HealthOf(self, 0x40), HealthOf(self, 0x44));
}

// BREAKABLE STATE PROTECTION (2026-11-20, second playtest log): a breakable prop
// (script class Breakable, vtable 0x820348EC; +176 last applied state, starts
// -1; +180 its damageable; +184 the state prop) copies the CURRENT state's
// data (strength_to_hit, strength_to_destroy, attackType_to_hit...) into the
// damageable only in sub_82195AE0, called by slot 21 sub_821959F0 when the
// state differs from +176, and by slot 10 sub_82195C98. Lines:
//   Damage: state <owner> applied state <n> needs <+0x78> destroy <+200> d4 <+0xD4>
//   Damage: slot21 <owner> first call (state <+176>)   (once per prop)
// The two hooks belong to world/breakable_hooks.cpp (one owner for both
// branches: online co-op listens to the same functions); these are listeners.
namespace {
// The state the apply will read, seen before it runs (same thread, no nesting).
thread_local int g_state_before = -1;
thread_local uint32_t g_entity_before = 0, g_apply_caller = 0;

void BeforeApply(PPCContext& ctx, uint8_t* /*base*/, uint32_t self) {
  if (!REXCVAR_GET(debug_damage_trace)) return;
  g_apply_caller = uint32_t(ctx.lr);
  // state prop +0x50 -> +0x1C entity, state byte +0x5C (sub_8218DE88 /
  // sub_8218D878); no entity = "Can't get state", every key missing.
  const uint32_t sp = Word(self + 184), holder = sp ? Word(sp + 0x50) : 0;
  g_entity_before = holder ? Word(holder + 0x1C) : 0;
  g_state_before = g_entity_before ? int(Word(g_entity_before + 0x5C) >> 24) : -1;
}

void AfterApply(PPCContext& /*ctx*/, uint8_t* /*base*/, uint32_t self) {
  breakable_protection::NoteApply(self);  // "super Crash" fix: which damageables are breakables
  if (!REXCVAR_GET(debug_damage_trace)) return;
  const uint32_t caller = g_apply_caller;
  const uint32_t dmg = Word(self + 180);
  const uint32_t owner = dmg ? Word(dmg + 0x1C) : 0;
  const uint32_t fn = guest_stack::FunctionContaining(caller);
  const uint32_t matrix = owner ? Word(owner + 44) : 0;
  REXLOG_INFO("Damage: state {:08X} at ({:.1f} {:.1f} {:.1f}) applied state {} (prop's state {}, entity {:08X}) needs {:.2f} destroy {:.2f} d4 {:02X} (from sub_{:08X}+{:X})",
              owner, matrix ? Float(matrix + 48) : 0.f, matrix ? Float(matrix + 52) : 0.f,
              matrix ? Float(matrix + 56) : 0.f, int32_t(Word(self + 176)), g_state_before, g_entity_before,
              dmg ? Float(dmg + 0x78) : 0.f, dmg ? Float(dmg + 200) : 0.f,
              dmg ? Word(dmg + 0xD4) >> 24 : 0u, fn, caller - fn);
}

void BeforeUpdate(PPCContext& /*ctx*/, uint8_t* /*base*/, uint32_t self) {
  if (!REXCVAR_GET(debug_damage_trace)) return;
  static std::mutex m;
  static std::unordered_set<uint32_t> seen;
  bool first;
  {
    std::lock_guard<std::mutex> lock(m);
    first = seen.insert(self).second;
  }
  if (first) {
    const uint32_t dmg = Word(self + 180);
    REXLOG_INFO("Damage: slot21 {:08X} first call (state {}, prop {:08X})", dmg ? Word(dmg + 0x1C) : 0u,
                int32_t(Word(self + 176)), self);
  }
}

const breakable_hooks::Register kBeforeApply(&breakable_hooks::BeforeApply, &BeforeApply);
const breakable_hooks::Register kAfterApply(&breakable_hooks::AfterApply, &AfterApply);
const breakable_hooks::Register kBeforeUpdate(&breakable_hooks::BeforeUpdate, &BeforeUpdate);
}  // namespace
