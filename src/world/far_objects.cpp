// world/far_objects.cpp -- see far_objects.h
#include "world/far_objects.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "guest_memory.h"
#include "native/recorder.h"
#include "players/split_screen.h"
#include "system/command_ring.h"

REXCVAR_DEFINE_DOUBLE(far_object_pixels, 0.0, "CrashMoM",
                      "Objects smaller than this on screen aren't drawn (pixels of a 720p picture; 0 = all of them, "
                      "the original)");
REXCVAR_DEFINE_INT32(water_reflections, 2, "CrashMoM",
                     "Water mirrors the scenery around it: 0 off (plain water), 1 the mirror image is drawn every second "
                     "frame, 2 every frame (the original). Less = less work for the processor and the graphics card")
    .range(0, 2);
REXCVAR_DEFINE_BOOL(debug_far_objects, false, "CrashMoM",
                    "Debug: log every second how large the objects in view are, picture and mirror image");

namespace far_objects {
namespace {

constexpr uint32_t kGame = 0x8259B190;         // -> the game object
constexpr uint32_t kRenderManager = 0x4C;      // game + this -> CRenderManager
constexpr uint32_t kCamera = 0x1BC;            // CRenderManager + this -> the VectorCamera drawn with
constexpr uint32_t kCameraFov = 16, kCameraPosition = 216;

constexpr float kCut = 2.0f;  // units: a camera that moved further in one frame has jumped

bool g_has_mirror = true;  // the view being drawn has a mirror image of its own (MirrorPicture)
bool g_reflection = false;  // inside the mirror image's pass (game main thread)

float F(uint8_t* base, uint32_t address) {
  uint32_t v;
  std::memcpy(&v, GuestPtr(base, address), 4);
  return std::bit_cast<float>(__builtin_bswap32(v));
}
uint32_t W(uint8_t* base, uint32_t address) {
  uint32_t v;
  std::memcpy(&v, GuestPtr(base, address), 4);
  return __builtin_bswap32(v);
}

// How tall and wide the box's enclosing ball is, in pixels of a 720p picture.
// A ball: its size doesn't depend on how the box is turned. Never smaller than
// the box really looks, so nothing visible is taken for too small.
float PixelsOf(uint8_t* base, uint32_t box) {
  const uint32_t manager = W(base, W(base, kGame) + kRenderManager);
  const uint32_t camera = manager ? W(base, manager + kCamera) : 0;
  if (!camera) return 1e9f;
  float middle = 0, across = 0;
  for (uint32_t i = 0; i < 3; ++i) {
    const float lo = F(base, box + 4 * i), hi = F(base, box + 12 + 4 * i);
    if (!(lo <= hi)) return 1e9f;  // empty or not a number: the game's business
    const float d = 0.5f * (lo + hi) - F(base, camera + kCameraPosition + 4 * i);
    middle += d * d;
    across += (hi - lo) * (hi - lo);
  }
  const float radius = 0.5f * std::sqrt(across), away = std::sqrt(middle);
  if (away <= radius) return 1e9f;  // the camera is inside
  // The picture is 1280 across for 2 x tan(half the horizontal field of view).
  const float tangent = std::tan(0.5f * F(base, camera + kCameraFov));
  if (!(tangent > 0.01f)) return 1e9f;
  return radius / away * 1280.0f / tangent;
}

// --debug_far_objects: how many objects in view are how large.
struct Census {
  static constexpr std::array<float, 8> kUpTo = {2, 4, 8, 16, 32, 64, 128, 1e30f};
  std::array<uint32_t, 8> count{};
  uint32_t left_out = 0;
};
Census g_census[2];
uint32_t g_frames = 0;

void Count(int pass, float pixels, bool out) {
  Census& c = g_census[pass];
  for (size_t i = 0; i < c.count.size(); ++i) {
    if (pixels < Census::kUpTo[i]) {
      ++c.count[i];
      break;
    }
  }
  c.left_out += out;
}

void LogCensus() {
  static auto last = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  ++g_frames;
  if (now - last < std::chrono::seconds(1)) return;
  last = now;
  for (int p = 0; p < 2; ++p) {
    const Census& c = g_census[p];
    const float n = float(g_frames);
    REXLOG_INFO("Far objects ({}), per frame by size: <2 px {:.1f}, <4 {:.1f}, <8 {:.1f}, <16 {:.1f}, <32 {:.1f}, <64 "
                "{:.1f}, <128 {:.1f}, larger {:.1f}; left out {:.1f}",
                p ? "mirror image" : "picture", c.count[0] / n, c.count[1] / n, c.count[2] / n, c.count[3] / n,
                c.count[4] / n, c.count[5] / n, c.count[6] / n, c.count[7] / n, c.left_out / n);
    g_census[p] = Census{};
  }
  g_frames = 0;
}

bool Test(uint8_t* base, uint32_t box, double limit, int pass) {
  const bool counting = REXCVAR_GET(debug_far_objects);
  if (limit <= 0 && !counting) return false;
  const float pixels = PixelsOf(base, box);
  const bool out = limit > 0 && pixels < float(limit);
  if (counting) Count(pass, pixels, out);
  return out;
}

}  // namespace

bool Active() { return REXCVAR_GET(far_object_pixels) > 0 || REXCVAR_GET(debug_far_objects); }

bool TooSmall(uint8_t* base, uint32_t box) { return Test(base, box, REXCVAR_GET(far_object_pixels), 0); }

bool MirrorPicture() { return g_has_mirror; }

void CountInReflection(uint8_t* base, uint32_t box) {
  if (g_reflection && REXCVAR_GET(debug_far_objects)) Test(base, box, 0, 1);
}

}  // namespace far_objects

// One zone's part of the mirror image (called per zone by the reflection pass
// sub_822B2638): its scenery (+0x9C) and its objects (+0x8C).
extern "C" REX_FUNC(__imp__sub_822F2CD0);
extern "C" REX_FUNC(sub_822F2CD0) {
  far_objects::g_reflection = true;
  __imp__sub_822F2CD0(ctx, base);
  far_objects::g_reflection = false;
}

// The whole mirror image, once a frame (once per view in split screen).
// Answering 0 = "there is none", as the game itself does where no zone in view
// has water that mirrors: it then draws that water without one. Answering 1
// without drawing = the frame before's is used again: the game copies the
// (empty) drawing into the water's texture, and our renderer puts the kept
// picture there instead (native/render_targets.h ReuseMirror).
extern "C" REX_FUNC(__imp__sub_822B2638);
extern "C" REX_FUNC(sub_822B2638) {
  using namespace far_objects;
  static bool have = false;   // the frame before drew one
  static float from[3] = {};  // where its camera was
  const int level = REXCVAR_GET(water_reflections);
  if (level <= 0) {
    ctx.r3.u64 = 0;
    have = false;
  } else {
    const uint32_t manager = ctx.r3.u32, camera = W(base, manager + kCamera);
    float at[3] = {}, moved = 1e9f;
    if (camera) {
      moved = 0;
      for (uint32_t i = 0; i < 3; ++i) {
        at[i] = F(base, camera + kCameraPosition + 4 * i);
        moved += (at[i] - from[i]) * (at[i] - from[i]);
      }
    }
    // Only where our renderer is the only one drawing (it keeps the picture),
    // with one view (split screen: every player has a mirror image of their
    // own), and not across a camera cut.
    if (level == 1 && have && command_ring::Wanted() && !split_screen::On() && moved < kCut * kCut) {
      ctx.r3.u64 = 1;
      native::recorder::MarkMirrorCopy(/*reuse=*/true);
      have = false;  // the next frame draws again
    } else {
      __imp__sub_822B2638(ctx, base);
      have = (ctx.r3.u32 & 0xFF) != 0;
      std::copy_n(at, 3, from);
      if (have) native::recorder::MarkMirrorCopy(/*reuse=*/false);
    }
  }
  // (One view with everything on stays the original's business.)
  g_has_mirror = (ctx.r3.u32 & 0xFF) != 0 || (level > 0 && !split_screen::On());
  if (REXCVAR_GET(debug_far_objects)) LogCensus();
}
