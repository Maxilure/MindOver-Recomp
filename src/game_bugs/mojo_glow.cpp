// =============================================================================
// game_bugs/mojo_glow.cpp -- the buried mojo orbs blink at a pickup
// =============================================================================
//
// THE BUG (2026-12-04, a playtest at the Ratcicle Kingdom dig spot): while
// digging, every orb around turns pale in one frame and eases back to pink
// over about a quarter of a second, usually right after a pickup. The Xbox
// 360 game does it too (emulated renderer, 0.2.2 build, every port fix off).
//
// THE CAUSE (2026-12-05, findings/61 s.4):
// * Buried objects (the zone's +0x7C list) fade in near a digger and out away
//   from one: fade +0x178, speed +0x17C (+-3 per second), stepped by
//   sub_822F4908. sub_822F4D78 draws the list; per object sub_822B7550 puts
//   the object's fade in the context (pddiBaseContext v98 = +364), draws it
//   (object +36, slot 32) and puts the old fade back.
// * The fade only reaches the GPU in the material's SET-UP (PS fade constant,
//   blending on below 1). xnContext::DrawPrimBuffer skips the set-up when the
//   same material is applied twice in a row (its key +12 against the global
//   0x824EE830, 0x8243C0D0 / 0x8243C198), and every buried orb shares one
//   material.
// * A pickup dash brings the next orb within the digger's reach: it starts
//   fading in (0 -> 1 at 0.05 a frame) and, drawn before the others, sets the
//   shared material up with ITS fade. The orbs drawn after it skip the set-up
//   and inherit that fade: all of them pale at once, back to full as the new
//   one fades in. A draw list of a blink frame (game slowed to 0.1 with the
//   console's `cheat speed`) showed it: every orb draw blended at 0.345, the
//   fading-in one first; a normal frame: unblended at 1.
//
// THE FIX (fix_buried_fade, default on): before each buried object's draw the
// last-material key is set to -1, as the game's own reset does (0x8243C250),
// so each orb gets its own set-up and its own fade. A few dozen extra set-ups
// in a frame at most (only buried objects in view with a fade above 0).
// --fix_buried_fade=false = the original (the blink).
//
// --debug_mojo_glow_trace (off): the tools of the hunt (palette animation
// times, buried fades, underground slots, each faded buried draw).
// =============================================================================

#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "guest_memory.h"

REXCVAR_DEFINE_BOOL(fix_buried_fade, true, "CrashMoM",
                    "Fix (original game): the buried mojo orbs no longer blink pale when another one starts "
                    "fading in (each buried object gets its own material set-up)");
REXCVAR_DEFINE_BOOL(debug_mojo_glow_trace, false, "CrashMoM",
                    "Debug: log every palette animation (sub_8238EF70) whose time jumps backwards "
                    "(the mojo orbs' glow restarting at a pickup)");

extern "C" REX_FUNC(__imp__sub_8238EF70);

namespace mojo_glow {
// Called by the render-object draw wrapper (players/outfits.cpp, sub_822B6FB8):
// logs an object drawn partly faded (its fade = +0x180 x +0x170 x +0x188).
void NoteObjectDraw(uint8_t* base, uint32_t object);
}  // palette animation: blend two keyframe palettes by time

namespace {

constexpr uint32_t kTime = 0x2C;  // the animation object's time (float)
constexpr uint32_t kLastMaterialKey = 0x824EE830;  // the material last applied (its key +12); -1 = none

float LoadFloat(uint8_t* base, uint32_t address) {
  const uint8_t* p = GuestPtr(base, address);
  const uint32_t bits = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

std::unordered_map<uint32_t, float> g_last_time;  // animation object -> its time at the last call

}  // namespace

extern "C" REX_FUNC(sub_8238EF70) {
  const uint32_t self = ctx.r3.u32;
  if (REXCVAR_GET(debug_mojo_glow_trace) && guest_memory::Readable(self + kTime, 4)) {
    const float now = LoadFloat(base, self + kTime);
    const auto it = g_last_time.find(self);
    if (it != g_last_time.end() && now < it->second - 0.001f) {
      REXLOG_INFO("Mojo glow: palette animation {:08X} time {:.3f} -> {:.3f} (lr {:08X})", self, it->second, now,
                  uint32_t(ctx.lr));
    }
    g_last_time[self] = now;
    if (g_last_time.size() > 4096) g_last_time.clear();
  }
  __imp__sub_8238EF70(ctx, base);
  // The palette it made (256 colours, 0xAARRGGBB, at *(this +0x3C) +0x10): its
  // mean colour per call, to see a blink as numbers.
  if (REXCVAR_GET(debug_mojo_glow_trace)) {
    uint32_t out = 0;
    if (guest_memory::Readable(self + 0x3C, 4)) {
      const uint8_t* p = GuestPtr(base, self + 0x3C);
      out = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
    }
    if (out && guest_memory::Readable(out + 0x10, 1024)) {
      const uint8_t* c = GuestPtr(base, out + 0x10);
      double sum[4] = {};
      for (int i = 0; i < 256; ++i)
        for (int k = 0; k < 4; ++k) sum[k] += c[4 * i + k];
      REXLOG_INFO("Mojo glow: {:08X} time {:.3f} palette mean A {:.1f} R {:.1f} G {:.1f} B {:.1f}", self,
                  LoadFloat(base, self + kTime), sum[0] / 256, sum[1] / 256, sum[2] / 256, sum[3] / 256);
    }
  }
}

void mojo_glow::NoteObjectDraw(uint8_t* base, uint32_t object) {
  if (!REXCVAR_GET(debug_mojo_glow_trace) || !guest_memory::Readable(object + 0x170, 0x20)) return;
  const float a = LoadFloat(base, object + 0x180), z = LoadFloat(base, object + 0x170),
              c = LoadFloat(base, object + 0x188);
  const float f = a * z * c;
  if (f > 0.0f && f < 0.99f) {
    REXLOG_INFO("Mojo glow: object {:08X} drawn faded {:.3f} (+0x180 {:.3f}, +0x170 {:.3f}, +0x188 {:.3f})", object,
                f, a, z, c);
  }
}

// (the orb-blink hunt) The buried objects' fade step (r3 = the zone's list
// +0x7C, r4 = the underground renderer, f1 = time step): logged when the
// renderer holds no digger (every buried object then fades OUT).
extern "C" REX_FUNC(__imp__sub_822F4908);
namespace {
std::unordered_map<uint32_t, std::pair<uint32_t, float>> g_buried_seen;  // object -> (list, fade after a step)
void RememberBuried(uint8_t* base, uint32_t list) {
  if (!guest_memory::Readable(list, 8)) return;
  const uint8_t* lp = GuestPtr(base, list);
  const uint32_t b = uint32_t(lp[0]) << 24 | uint32_t(lp[1]) << 16 | uint32_t(lp[2]) << 8 | lp[3];
  const uint32_t e = uint32_t(lp[4]) << 24 | uint32_t(lp[5]) << 16 | uint32_t(lp[6]) << 8 | lp[7];
  if (b < 0x40000000 || e < b || (e - b) / 4 >= 4096) return;
  for (uint32_t a = b; a < e; a += 4) {
    const uint8_t* q = GuestPtr(base, a);
    const uint32_t obj = uint32_t(q[0]) << 24 | uint32_t(q[1]) << 16 | uint32_t(q[2]) << 8 | q[3];
    if (obj >= 0x40000000 && guest_memory::Readable(obj + 0x178, 8))
      g_buried_seen[obj] = {list, LoadFloat(base, obj + 0x178)};
  }
  if (g_buried_seen.size() > 8192) g_buried_seen.clear();
}
}  // namespace
extern "C" REX_FUNC(sub_822F4908) {
  if (REXCVAR_GET(debug_mojo_glow_trace)) {
    const uint32_t r = ctx.r4.u32;
    if (r >= 0x40000000 && guest_memory::Readable(r, 8)) {
      const uint8_t* p = GuestPtr(base, r + 4);
      const uint32_t end = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
      int used = 0;
      for (uint32_t s = 0; s < end - r && s < 2; ++s) used += GuestPtr(base, r + s)[0] != 0;
      static int last_used = -1;
      if (used != last_used) {
        REXLOG_INFO("Mojo glow: buried fade step: renderer {:08X} holds {} digger(s) in use (slots {}), step {:.4f}", r,
                    used, end - r, ctx.f1.f64);
        last_used = used;
      }
      // Each buried object: new in a list, or its fade reset between two walks.
      auto& seen = g_buried_seen;
      const uint32_t list = ctx.r3.u32;
      const uint8_t* lp = GuestPtr(base, list);
      const uint32_t b = uint32_t(lp[0]) << 24 | uint32_t(lp[1]) << 16 | uint32_t(lp[2]) << 8 | lp[3];
      const uint32_t e = uint32_t(lp[4]) << 24 | uint32_t(lp[5]) << 16 | uint32_t(lp[6]) << 8 | lp[7];
      if (b >= 0x40000000 && e >= b && (e - b) / 4 < 4096) {
        for (uint32_t a = b; a < e; a += 4) {
          const uint8_t* q = GuestPtr(base, a);
          const uint32_t obj = uint32_t(q[0]) << 24 | uint32_t(q[1]) << 16 | uint32_t(q[2]) << 8 | q[3];
          if (obj < 0x40000000 || !guest_memory::Readable(obj + 0x178, 8)) continue;
          const float f = LoadFloat(base, obj + 0x178);
          const auto it = seen.find(obj);
          if (it == seen.end()) {
            REXLOG_INFO("Mojo glow: buried object {:08X} new in list {:08X}, fade {:.3f}", obj, list, f);
          } else if (it->second.second > 0.5f && f < 0.2f) {
            REXLOG_INFO("Mojo glow: buried object {:08X} fade RESET {:.3f} -> {:.3f} (list {:08X}, was {:08X})", obj,
                        it->second.second, f, list, it->second.first);
          }
        }
      }
      static double last_step = 0;
      if (ctx.f1.f64 > 0.1 && ctx.f1.f64 != last_step)
        REXLOG_INFO("Mojo glow: buried fade step: big time step {:.4f}", ctx.f1.f64);
      last_step = ctx.f1.f64;
    }
  }
  const uint32_t list_after = ctx.r3.u32;
  __imp__sub_822F4908(ctx, base);
  if (REXCVAR_GET(debug_mojo_glow_trace) && list_after >= 0x40000000) {  // remember each object's fade after the step
    RememberBuried(base, list_after);
  }
}

// (the orb-blink hunt) The underground renderer's slot release (r3 renderer, r4 slot).
extern "C" REX_FUNC(__imp__sub_822BD6C0);
extern "C" REX_FUNC(sub_822BD6C0) {
  if (REXCVAR_GET(debug_mojo_glow_trace))
    REXLOG_INFO("Mojo glow: underground slot {} released (renderer {:08X}, lr {:08X})", ctx.r4.u32, ctx.r3.u32,
                uint32_t(ctx.lr));
  __imp__sub_822BD6C0(ctx, base);
}

// One buried object's draw (THE FIX, see the header; the log = the hunt) (r3 = the object; sub_822F4D78
// walks the zone's +0x7C list and calls this for each one in view): its fade
// +0x178 is put in the context for the draw. Logged when below 1.
extern "C" REX_FUNC(__imp__sub_822B7550);
extern "C" REX_FUNC(sub_822B7550) {
  const uint32_t obj = ctx.r3.u32;
  if (REXCVAR_GET(debug_mojo_glow_trace) && guest_memory::Readable(obj + 124, 0x60)) {
    const float fade = LoadFloat(base, obj + 0x178);
    if (fade < 0.999f) {
      REXLOG_INFO("Mojo glow: buried draw {:08X} fade {:.3f} speed {:.2f} at ({:.2f} {:.2f} {:.2f})", obj, fade,
                  LoadFloat(base, obj + 0x17C), LoadFloat(base, obj + 124), LoadFloat(base, obj + 128),
                  LoadFloat(base, obj + 132));
    }
  }
  // The fix: forget the last material applied, so this object's draw sets
  // the shared material up again with its own fade (see the header).
  if (REXCVAR_GET(fix_buried_fade) && guest_memory::Readable(obj + 0x178, 4) && LoadFloat(base, obj + 0x178) > 0.0f) {
    uint8_t* key = GuestPtr(base, kLastMaterialKey);
    key[0] = key[1] = key[2] = key[3] = 0xFF;  // -1, as the game's own reset (0x8243C250)
  }
  __imp__sub_822B7550(ctx, base);
}
