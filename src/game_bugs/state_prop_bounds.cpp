// =============================================================================
// game_bugs/state_prop_bounds.cpp -- a frozen pool you can stand on but not see
// (a bug of the original game; flag fix_state_prop_bounds, findings/70 s.16)
// =============================================================================
//
// THE BUG: freeze an ice pool with the Ratcicle's sneeze while the pool's
// middle is off camera (Ratcicle Kingdom: the pool at (98.8, -7.3, 89.7),
// sneezed at from the floe at (109.6, -6.4, 88.1)). The ice is solid (a titan
// stands on it) but nothing is drawn: it looks like open water. Get the pool's
// middle into view (jump onto it) and the ice appears and stays.
//
// WHY (measured with the debug console, 2026-11-23): a state prop
// (StateProp@prop@pure3d, vtable 0x8200C38C; the CStatePropBehaviour's
// drawable +0x50, its +0x1C) keeps its BOUNDS at +0x14 (box) / +0x2C (sphere).
// They are worked out from the pieces its CURRENT state shows by slot 12
// sub_8237FC78 (-> sub_82388530 on the inner drawable +0x54), and the game
// asks for that only while the prop is drawn (CRenderBehaviour's update
// sub_82189D38 takes that path only for a drawable not culled last frame).
// The idle pool is small (sphere radius 1.86); the frozen sheet is about 18
// units across (radius 13.02). Frozen while culled, the bounds stay the small
// ones, so the culling keeps skipping the whole sheet as long as that small
// sphere is out of view: a dead end that only the camera can break. Measured
// in order: 1.86 off camera, 1.86 standing on it (no ice drawn), 13.02 once
// the middle was on screen, 13.02 back at the first spot (ice drawn).
//
// WHY THE BOUNDS CAN'T JUST BE WORKED OUT AGAIN (tried, 2026-11-26): the
// frozen sheet is a skinned mesh (PolySkin@pure3d, 2nd piece of the prop's
// CompositeDrawable +0x54); its box comes only from its CPU skinning, which
// runs only when it is drawn. Calling slot 12 off screen (and even putting the
// animation on the skeleton first, as the draw does at 0x82387E74) gave 1.86
// again.
//
// WHERE THE CULL LOOKS: the zone draw's per-object test (sub_822F2AF8: frustum
// sub_822ED0C8 on the box from sub_822B7A08; a failed object gets +0x194 bit
// 0x40) reads the CRenderObject3D's CACHED world box (+0xA8 min, +0xB4 max).
// sub_822B7658 rebuilds it when the prop's "bounds changed" byte (+0x3D) is
// set; with +0x194 bit 0x20 it first lets the game work the prop's bounds out
// again, so numbers written into the prop itself are lost.
//
// THE FIX: (1) the behaviour's Update (vtable 0x82033BAC slot 4, sub_8218C820)
// is wrapped: after a state change, every update works the bounds out with the
// game's slot 12 and compares them with the previous update's; while they
// don't move (the new shape was never drawn), the prop is "widening" and its
// +0x3D is set. (2) sub_822B7658 is wrapped: for a widening prop the rebuilt
// world box is held at least 2 x 24 units across (around its centre), so the
// cull test lets it be drawn and skinned once. The first update whose bounds
// move (the skinning ran) ends it; never drawn within 60 s = back to the game's
// own. Props whose state never changes cost one map lookup per update. Log:
// "Game bugs: prop X (state N) drawn in its new shape". --fix_state_prop_bounds
// =false = the original. Checked: one player and split screen (player 2, 291
// units from player 1), the frozen sheet drawn at (105.3, 88) at once.
// =============================================================================

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <unordered_map>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "guest_memory.h"

REXCVAR_DEFINE_BOOL(fix_state_prop_bounds, true, "CrashMoM",
                    "A prop that changes shape while off camera (a frozen pool) gets its visibility bounds "
                    "worked out again, so it isn't left invisible; off = the original");

extern "C" REX_FUNC(__imp__sub_8218C820);  // CStatePropBehaviour::Update (slot 4)
extern "C" REX_FUNC(sub_8237FC78);         // StateProp slot 12: bounds from the current state's pieces
extern "C" REX_FUNC(__imp__sub_822B7658);  // CRenderObject3D: rebuild the cached world box (+0xA8)

namespace {

constexpr uint32_t kStatePropVtable = 0x8200C38C;
constexpr uint32_t kBehaviourDrawable = 0x50;  // CStatePropBehaviour -> drawable
constexpr uint32_t kDrawableProp = 0x1C;       // drawable -> StateProp (sub_8218D878)
constexpr uint32_t kRenderBox = 0xA8;          // CRenderObject3D cached world box: min xyz, max xyz
constexpr uint32_t kPropState = 0x5C;          // top byte = current state (-1 = none)
constexpr uint32_t kPropSphere = 0x2C;         // centre xyz + radius (floats)
constexpr uint32_t kPropBoundsChanged = 0x3D;  // byte: "bounds changed" -> CRenderObject3D (sub_822B7658)
                                               // rebuilds its cached world box (+0xA8) from them
constexpr uint32_t kPropBox = 0x14;            // min xyz, max xyz (floats, the prop's own space)
constexpr auto kWidenFor = std::chrono::seconds(60);  // give up if never drawn by then
constexpr float kWideRadius = 24.0f;           // wide enough for the biggest shape change seen (ice: 13)

struct Seen {
  uint8_t state = 0xFF;
  bool widening = false;                    // bounds held wide until the game's own are new
  float last[10] = {};                      // the game's own bounds at the previous update
  bool have_last = false;
  std::chrono::steady_clock::time_point until{};
};
std::unordered_map<uint32_t, Seen> g_seen;  // StateProp -> what we saw (game main thread only)

uint32_t Load32(uint8_t* base, uint32_t address) {
  const uint8_t* p = GuestPtr(base, address);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

void StoreF(uint8_t* base, uint32_t address, float f) {
  uint32_t v;
  __builtin_memcpy(&v, &f, 4);
  uint8_t* p = GuestPtr(base, address);
  p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
}

float LoadF(uint8_t* base, uint32_t address) {
  const uint32_t v = Load32(base, address);
  float f;
  __builtin_memcpy(&f, &v, 4);
  return f;
}

// The behaviour's drawable (CRenderObject3D, vtable 0x820419FC), or 0.
uint32_t DrawableOf(uint8_t* base, uint32_t behaviour) {
  if (!guest_memory::Readable(behaviour + kBehaviourDrawable, 4)) return 0;
  const uint32_t drawable = Load32(base, behaviour + kBehaviourDrawable);
  return drawable && guest_memory::Readable(drawable, 0x20) ? drawable : 0;
}

// The drawable's StateProp, or 0 (pointers checked readable: never fault).
uint32_t PropOf(uint8_t* base, uint32_t drawable) {
  const uint32_t prop = Load32(base, drawable + kDrawableProp);
  if (!prop || !guest_memory::Readable(prop, 0x60)) return 0;
  return Load32(base, prop) == kStatePropVtable ? prop : 0;
}

}  // namespace

extern "C" REX_FUNC(sub_8218C820) {
  const uint32_t behaviour = ctx.r3.u32;
  if (!REXCVAR_GET(fix_state_prop_bounds)) {
    __imp__sub_8218C820(ctx, base);
    return;
  }
  const uint32_t drawable = DrawableOf(base, behaviour);
  const uint32_t prop = drawable ? PropOf(base, drawable) : 0;
  const auto now = std::chrono::steady_clock::now();
  __imp__sub_8218C820(ctx, base);
  if (!prop) return;
  const uint8_t state = *GuestPtr(base, prop + kPropState);
  if (g_seen.size() > 20000) g_seen.clear();  // level changes reuse addresses; keep it small
  auto [it, fresh] = g_seen.try_emplace(prop);
  Seen& seen = it->second;
  if (fresh) {
    seen.state = state;  // first sighting: the game set its bounds when it loaded
    return;
  }
  if (state != seen.state) {
    // A new state: hold its bounds (box + sphere, +0x14..+0x38) wide until
    // the game's own numbers move, i.e. the new shape was drawn once.
    seen.state = state;
    seen.widening = state != 0xFF;
    seen.have_last = false;
    seen.until = now + kWidenFor;
  }
  if (!seen.widening) return;
  // The game's own bounds from the pieces as they are now (its slot 12, which
  // it otherwise runs only for a shown prop). Moved since the previous update
  // = the pieces were posed (drawn) in their new shape: keep the game's. (A
  // skinned piece, PolySkin, gets its box only from its skinning, done only
  // when drawn: that is the dead end.)
  PPCContext c = ctx;
  c.r3.u64 = prop;
  sub_8237FC78(c, base);
  float now_bounds[10];
  for (int i = 0; i < 10; ++i) now_bounds[i] = LoadF(base, prop + kPropBox + 4 * i);
  bool changed = false;
  for (int i = 0; i < 10 && seen.have_last && !changed; ++i) {
    changed = !(now_bounds[i] == seen.last[i]);  // NaN-safe: a NaN counts as changed
  }
  for (int i = 0; i < 10; ++i) seen.last[i] = now_bounds[i];
  seen.have_last = true;
  if (changed || now >= seen.until) {
    seen.widening = false;
    *GuestPtr(base, prop + kPropBoundsChanged) = 1;  // the game's own numbers into the cached world box
    static int told = 0;
    if (told < 30) {
      ++told;
      REXLOG_INFO("Game bugs: prop {:08X} (state {}) {}: visibility radius {:.2f} (fix_state_prop_bounds)", prop,
                  state, changed ? "drawn in its new shape" : "never drawn within 60 s, back to its own bounds",
                  LoadF(base, prop + kPropSphere + 12));
    }
    return;
  }
  // Still the old shape's bounds: the render object's cached world box is
  // held wide (sub_822B7658 wrapper below); ask it to rebuild every update.
  *GuestPtr(base, prop + kPropBoundsChanged) = 1;
}

// CRenderObject3D's cached world box (+0xA8 min xyz, +0xB4 max xyz), the one
// the zone draw's cull test reads (sub_822F2AF8 -> sub_822B7A08). Rebuilt here
// from the prop's bounds (and, with +0x194 bit 0x20, after the game works the
// bounds out again itself: any number written into the prop is lost, so the
// widening happens HERE, after the rebuild). A prop still waiting to be drawn
// in its new shape gets a box at least 2 x kWideRadius across.
extern "C" REX_FUNC(sub_822B7658) {
  const uint32_t render = ctx.r3.u32;
  __imp__sub_822B7658(ctx, base);
  if (!REXCVAR_GET(fix_state_prop_bounds) || g_seen.empty()) return;
  const uint32_t prop = Load32(base, render + kDrawableProp);
  const auto it = g_seen.find(prop);
  if (it == g_seen.end() || !it->second.widening) return;
  for (int i = 0; i < 3; ++i) {
    const float lo = LoadF(base, render + kRenderBox + 4 * i), hi = LoadF(base, render + kRenderBox + 12 + 4 * i);
    if (!(lo <= hi)) return;  // empty / NaN box: leave the game's
    const float mid = 0.5f * (lo + hi), half = std::max(0.5f * (hi - lo), kWideRadius);
    StoreF(base, render + kRenderBox + 4 * i, mid - half);
    StoreF(base, render + kRenderBox + 12 + 4 * i, mid + half);
  }
}
