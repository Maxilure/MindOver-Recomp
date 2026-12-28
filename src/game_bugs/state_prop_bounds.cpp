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
// is wrapped: after a state change the prop is "widening" until it has been
// DRAWN (cull bit +0x194 0x40 clear) on two updates with the same bounds (the
// game works a drawn prop's bounds out itself), see "DRAWN, NOT GUESSED". (2) the
// zone draw's cull test (midasm hook CrashMomStatePropCullBox at 0x822F2B98,
// right after sub_822F2AF8 copied the cached world box to its stack) sees, for
// a widening prop, a box at least 2 x 24 units across (around its centre), so
// the prop is drawn and skinned. Never settled within 60 s = back to the game's own.
// Props whose state never changes cost one map lookup per update. Log:
// "Game bugs: prop X (state N) drawn in its new shape". --fix_state_prop_bounds
// =false = the original. Checked: one player and split screen (player 2, 291
// units from player 1), the frozen sheet drawn at (105.3, 88) at once.
//
// ONLY THE CULL'S COPY IS WIDENED (2026-11-29, a player's report: Wumpa Island's
// springs VANISHED for up to a minute after any attack, still working). The
// first version widened the cached world box ITSELF (+0xA8, in a wrapper of
// sub_822B7658). Other code reads that box too: a spring's
// CFadeWhenCloseToCameraBehaviour (vtable 0x820333B4, Update sub_82186F90)
// takes it through an actor variable (0x82186FC8) and fades the object OUT
// when the camera is within its distance of the box (sub_82186D80): with a
// 48-unit box the camera always was. An attack puts a spring in state 1 (hit),
// then back to 0; that step was never seen "drawn" (faded = not drawn) -> 60 s
// widening = 60 s invisible. A bounce (1 -> 2 -> 0) ended it at once, so
// jumping on a spring never showed it. Reproduced on save 2: goto 1 -615.8 -79
// 320.8, lsright 500, x. Now the cached box stays the game's own; the zone
// draw's stack copy alone is widened.
// =============================================================================

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <unordered_map>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "guest_memory.h"
#include "players/split_screen.h"
#include "world/far_objects.h"

REXCVAR_DEFINE_BOOL(fix_state_prop_bounds, true, "CrashMoM",
                    "A prop that changes shape while off camera (a frozen pool) gets its visibility bounds "
                    "worked out again, so it isn't left invisible; off = the original");

extern "C" REX_FUNC(__imp__sub_8218C820);  // CStatePropBehaviour::Update (slot 4)

namespace {

constexpr uint32_t kStatePropVtable = 0x8200C38C;
constexpr uint32_t kBehaviourDrawable = 0x50;  // CStatePropBehaviour -> drawable
constexpr uint32_t kDrawableProp = 0x1C;       // drawable -> StateProp (sub_8218D878)
constexpr uint32_t kPropState = 0x5C;          // top byte = current state (-1 = none)
constexpr uint32_t kPropSphere = 0x2C;         // centre xyz + radius (floats)
constexpr uint32_t kPropBoundsChanged = 0x3D;  // byte: "bounds changed" -> CRenderObject3D (sub_822B7658)
                                               // rebuilds its cached world box (+0xA8) from them
constexpr uint32_t kRenderCullFlags = 0x194;   // CRenderObject3D byte: bit 0x40 = culled by the last zone draw
constexpr uint8_t kRenderCulled = 0x40;
constexpr uint32_t kPropBox = 0x14;            // min xyz, max xyz (floats, the prop's own space)
constexpr auto kWidenFor = std::chrono::seconds(60);  // give up if never drawn by then
constexpr float kWideRadius = 24.0f;           // wide enough for the biggest shape change seen (ice: 13)

struct Seen {
  uint8_t state = 0xFF;
  bool widening = false;                    // cull box held wide until drawn and settled
  float last[10] = {};                      // the game's own bounds at the last DRAWN update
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
    // A new state: the cull test sees a wide box for it until it was drawn
    // and its shape settled (below).
    seen.state = state;
    seen.widening = state != 0xFF;
    seen.have_last = false;
    seen.until = now + kWidenFor;
  }
  if (!seen.widening) return;
  // DRAWN, NOT GUESSED (2026-11-29): the zone draw's cull test marks a skipped
  // object with +0x194 bit 0x40 (sub_822F2AF8) and clears it when it draws it;
  // a drawn prop gets its bounds (+0x14..+0x38) worked out again by the game
  // itself (CRenderBehaviour's update sub_82189D38, skinning included). So:
  // the prop counts as settled once it was DRAWN on two updates in a row with
  // the SAME bounds. The first version instead called slot 12 off the draw and
  // stopped at any change of its numbers: the freeze's first step (state 1,
  // the ice GROWING for ~2 s) moved them a hair without a draw, the help ended,
  // and the growing sheet stayed invisible until the frozen step (state 2)
  // popped it in (a player's report, same spot as this file's header). A
  // growing shape keeps changing while drawn, so it keeps the help for the
  // whole growing step; a settled one hands back to the game at once.
  const bool drawn = guest_memory::Readable(drawable + kRenderCullFlags, 1) &&
                     (*GuestPtr(base, drawable + kRenderCullFlags) & kRenderCulled) == 0;
  bool settled = false;
  if (drawn) {
    float now_bounds[10];
    for (int i = 0; i < 10; ++i) now_bounds[i] = LoadF(base, prop + kPropBox + 4 * i);
    settled = seen.have_last;
    for (int i = 0; i < 10 && settled; ++i) {
      settled = now_bounds[i] == seen.last[i];  // NaN-safe: a NaN never counts as the same
    }
    for (int i = 0; i < 10; ++i) seen.last[i] = now_bounds[i];
    seen.have_last = true;
  }
  if (settled || now >= seen.until) {
    seen.widening = false;
    *GuestPtr(base, prop + kPropBoundsChanged) = 1;  // the game's own numbers into the cached world box
    static int told = 0;
    if (told < 30) {
      ++told;
      REXLOG_INFO("Game bugs: prop {:08X} (state {}) {}: visibility radius {:.2f} (fix_state_prop_bounds)", prop,
                  state, settled ? "drawn in its new shape" : "never settled within 60 s, back to its own bounds",
                  LoadF(base, prop + kPropSphere + 12));
    }
    return;
  }
  // Still the old shape's bounds: the zone draw's cull test sees a wide box
  // for it (CrashMomStatePropCullBox below) until it has been drawn once.
}

// Midasm hook at 0x822F2B98 in the zone draw's per-object loop sub_822F2AF8,
// right after it copied the object's cached world box (sub_822B7A08 ->
// +0xA8 min xyz, +0xB4 max xyz) to its stack at r1+80..r1+100 (0x822F2B68-
// 0x822F2B94) and before the frustum test sub_822ED0C8 reads that copy
// (0x822F2BA8 addi r4,r1,80). r31 = the CRenderObject3D (its +0x1C = the
// StateProp, as in the cached box's rebuild sub_822B7658). A prop still
// waiting to be drawn in its new shape gets a copy at least 2 x kWideRadius
// across; the object's own box (read by the fade, see the header) is untouched.
void CrashMomStatePropCullBox(PPCRegister& r31, PPCRegister& r1) {
  uint8_t* base = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(0);
  // SPLIT SCREEN: another player's flying mojo, not in this view (players/
  // split_screen.cpp "THE GLOW TOO"): an empty box far below the world =
  // the frustum test fails = the whole object (mesh, glow) skipped here.
  if (split_screen::CulledInThisView(r31.u32)) {
    for (int i = 0; i < 6; ++i) StoreF(base, r1.u32 + 80 + 4 * i, i % 3 == 1 ? -100000.0f : 0.0f);
    return;
  }
  // TOO SMALL TO SEE (world/far_objects.h): the same empty box. Not for a prop
  // whose new shape still has to be drawn once (below).
  if (far_objects::Active()) {
    const uint32_t prop = guest_memory::Readable(r31.u32 + kDrawableProp, 4) ? Load32(base, r31.u32 + kDrawableProp) : 0;
    const auto seen = g_seen.find(prop);
    if ((seen == g_seen.end() || !seen->second.widening) && far_objects::TooSmall(base, r1.u32 + 80)) {
      for (int i = 0; i < 6; ++i) StoreF(base, r1.u32 + 80 + 4 * i, i % 3 == 1 ? -100000.0f : 0.0f);
      return;
    }
  }
  if (!REXCVAR_GET(fix_state_prop_bounds) || g_seen.empty()) return;
  const uint32_t render = r31.u32;
  if (!guest_memory::Readable(render + kDrawableProp, 4)) return;
  const auto it = g_seen.find(Load32(base, render + kDrawableProp));
  if (it == g_seen.end() || !it->second.widening) return;
  const uint32_t box = r1.u32 + 80;  // min xyz, max xyz (the stack copy)
  for (int i = 0; i < 3; ++i) {
    const float lo = LoadF(base, box + 4 * i), hi = LoadF(base, box + 12 + 4 * i);
    if (!(lo <= hi)) return;  // empty / NaN box: leave the game's
    const float mid = 0.5f * (lo + hi), half = std::max(0.5f * (hi - lo), kWideRadius);
    StoreF(base, box + 4 * i, mid - half);
    StoreF(base, box + 12 + 4 * i, mid + half);
  }
}
