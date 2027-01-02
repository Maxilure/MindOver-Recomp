// native/widescreen.cpp -- see widescreen.h (a picture as wide as the window)
#include "widescreen.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/ui/window.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "../pddi/intercept.h"
#include "../ui/window_mode.h"  // VisibleSize

REXCVAR_DEFINE_INT32(aspect_ratio, 0, "CrashMoM",
                     "Picture shape (native renderer, Native Only): 0 = match the window, 1 = 16:9 "
                     "(the original), 2 = 21:9, 3 = 32:9, 4 = 4:3 (the game's own 4:3 TV mode). "
                     "Wider than 16:9 shows MORE of the world at the sides (nothing stretched); a "
                     "window of another shape gets black bars")
    .range(0, 4);
REXCVAR_DEFINE_DOUBLE(widescreen_max_aspect, 3.6, "CrashMoM",
                      "Widest picture shape when matching the window (width / height; 3.6 = just "
                      "over 32:9). A wider window gets black bars at the sides")
    .range(1.78, 6.0);
REXCVAR_DEFINE_DOUBLE(debug_widescreen_aspect, 0.0, "CrashMoM",
                      "Testing widescreen without a wide window: pretend the window is this "
                      "shape (width / height, e.g. 2.37 = 21:9); 0 = the real window");

namespace widescreen {
namespace {

// The game's display object (xnDisplay) and its shape floats (widescreen.h).
constexpr uint32_t kDisplayPointer = 0x82571B78;
constexpr uint32_t kWidth = 1680, kHeight = 1684, kWidth2 = 1688, kHeight2 = 1692;
constexpr float kGameHeightF = 0.5625f;  // 9 / 16: the game's height for width 1

std::atomic<rex::ui::Window*> g_window{nullptr};
std::atomic<float> g_aspect{kGameAspect};  // what the game draws with now
std::atomic<bool> g_original43{false};     // the game is in its own 4:3 TV mode now
float g_logged = 0.0f;                     // last aspect announced in the log
bool g_logged_camera = false;

uint8_t* Guest(uint32_t a) { return rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a); }
uint32_t Read32(uint32_t a) {
  const uint8_t* p = Guest(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
float ReadFloat(uint32_t a) {
  const uint32_t b = Read32(a);
  float f;
  std::memcpy(&f, &b, 4);
  return f;
}
void WriteFloat(uint32_t a, float f) {
  uint32_t b;
  std::memcpy(&b, &f, 4);
  uint8_t* p = Guest(a);
  p[0] = uint8_t(b >> 24); p[1] = uint8_t(b >> 16); p[2] = uint8_t(b >> 8); p[3] = uint8_t(b);
}

// The shape the window asks for: its own, between 16:9 and the cap, rounded
// to 1/200 so a window being dragged doesn't re-make the surfaces for every
// pixel of width.
// The fixed shapes of the Aspect Ratio setting (index = the flag): "21:9"
// monitors are 64:27 (2560 x 1080; 3440 x 1440 is a little wider: Match
// Window fits those exactly), 32:9 = two 16:9 screens side by side.
constexpr float kFixedAspects[5] = {0.0f, 16.0f / 9.0f, 64.0f / 27.0f, 32.0f / 9.0f, 4.0f / 3.0f};
constexpr int kChoice43 = 4;

float WantedAspect(bool allowed) {
  rex::ui::Window* window = g_window.load(std::memory_order_relaxed);
  if (!allowed) return kGameAspect;
  const int choice = std::clamp(int(REXCVAR_GET(aspect_ratio)), 0, 4);
  if (choice > 0 && REXCVAR_GET(debug_widescreen_aspect) <= 0.0) return kFixedAspects[choice];
  if (!window) return kGameAspect;
  float w = float(window->GetActualPhysicalWidth());
  float h = float(window->GetActualPhysicalHeight());
  window_mode::VisibleSize(w, h);  // (without the Borderless Window's line past the monitor)
  if (REXCVAR_GET(debug_widescreen_aspect) > 0.0) {
    w = float(REXCVAR_GET(debug_widescreen_aspect));
    h = 1.0f;
  }
  if (w <= 0.0f || h <= 0.0f) return kGameAspect;
  const float cap = float(REXCVAR_GET(widescreen_max_aspect));
  float a = std::clamp(w / h, kGameAspect, std::max(kGameAspect, cap));
  a = std::round(a * 200.0f) / 200.0f;
  return a < kGameAspect + 0.01f ? kGameAspect : a;
}

}  // namespace

void AttachWindow(rex::ui::Window* window) { g_window.store(window, std::memory_order_relaxed); }

float CurrentAspect() { return g_aspect.load(std::memory_order_relaxed); }

bool Original43() { return g_original43.load(std::memory_order_relaxed); }

float GameAspect() { return Original43() ? 4.0f / 3.0f : kGameAspect; }

float Wide() { return CurrentAspect() / GameAspect(); }

float GameCanvasWidth() {
  constexpr uint32_t kDisplayGlobal = 0x82571B78;                          // xnDisplay
  constexpr uint32_t kWideCanvas = 0x82046FC0, kNarrowCanvas = 0x82046F34;  // 853.3 / 640
  const uint32_t display = Read32(kDisplayGlobal);
  const bool wide = display && (*Guest(display + 1656) & 0x40);
  return ReadFloat(wide ? kWideCanvas : kNarrowCanvas);
}

Rect Picture(float window_w, float window_h) {
  const float a = CurrentAspect();
  Rect r;
  r.w = window_w;
  r.h = window_w / a;
  if (r.h > window_h) {
    r.h = window_h;
    r.w = window_h * a;
  }
  r.x = (window_w - r.w) * 0.5f;
  r.y = (window_h - r.h) * 0.5f;
  return r;
}

int WindowPictureHeight() {
  rex::ui::Window* window = g_window.load(std::memory_order_relaxed);
  if (!window) return 0;
  float w = float(window->GetActualPhysicalWidth()), h = float(window->GetActualPhysicalHeight());
  window_mode::VisibleSize(w, h);
  if (w <= 0.0f || h <= 0.0f) return 0;
  return int(Picture(w, h).h + 0.5f);
}

Rect Game(float window_w, float window_h) {
  Rect r = Picture(window_w, window_h);
  const float w = r.h * GameAspect();
  r.x += (r.w - w) * 0.5f;
  r.w = w;
  return r;
}

float Update(bool allowed) {
  const float drawn = g_aspect.load(std::memory_order_relaxed);
  const float next = WantedAspect(allowed);
  // The display object exists once the renderer is up (it's made before the
  // first frame); 0 = not yet.
  const uint32_t display = Read32(kDisplayPointer);
  if (display < 0x40000000u) return drawn;
  // Heights = 1 / aspect (16:9: 0.5625), +1688 = 1: the menus' projection
  // (aspect = slot 0x50 = +1688 / +1692) and their canvas scale
  // (min(+1680 / 640, +1684 / 480) / +1688, sub_8237BBE8) then cancel out:
  // pages keep their size and stay centred (measured 2026-11-07).
  // +1680 = (16 / 9) / aspect: slot 0x54 (+1680 / +1684, read by the views,
  // sub_82379B20 / sub_82379D40) still answers 16:9, like the camera's own
  // aspect (sub_82381E78 below): the game's logic keeps its 16:9 screen.
  // The canvas scale's min() picks +1684 either way.
  // THE GAME'S OWN 4:3 MODE (2026-12-14): the 360 build's path for a 4:3
  // TV, chosen by ONE flag, xnDisplay byte +1656 bit 0x40 ("the TV is
  // widescreen", slot 0x60 sub_824337A8; findings/56 s.4b). Its boot set-up
  // sub_824337E0 then fills the shape (read with xexdis, 1280 x 720 "HD"):
  //   4:3:  +1676 pixel shape 1, +1680 1, +1684 0.75,   +1688 1.333, +1692 0.75 (720p)
  //   16:9: +1676 1,             +1680 1, +1684 0.5625, +1688 1,     +1692 0.5625
  //   (+1696 / +1700 = 0.9 x +1684 / 0.9: the safe area.)
  // At 640 x 480 ("SD", the 4:3 TVs of the time) the same set-up gives +1676
  // = 1 and +1688 = 1 (640 x 0.75 / 480): slot 0x50 (+1688 / +1692, the
  // camera's aspect and the menus' projection) = 4:3. At 1280 x 720 it gives
  // +1688 = 1.333 (slot 0x50 = the 16:9 buffer's shape): the world then
  // came out SQUEEZED to 0.75 in our square-pixel 4:3 picture (first test,
  // 2026-12-14: Crash 0.73 as wide; the HUD was fine). So we put in the SD
  // 4:3 numbers (+1688 = 1) and draw the game's 1280 x 720 buffer 0.75 as
  // wide (the renderer's sideways scale = CurrentAspect() / 16:9): square
  // pixels, the game's own 4:3 picture. Its menus' canvas (640 x 480) fills the screen,
  // the main menu shows its 4:3 frame, markers use the 640-wide canvas.
  const bool original43 = next < kGameAspect - 0.01f;
  constexpr uint32_t kFlags = 1656, kPixelShape = 1676, kSafeH = 1696, kSafeW = 1700;
  constexpr uint8_t kWideBit = 0x40;
  uint8_t* flags = Guest(display + kFlags);
  if (original43) {
    if (*flags & kWideBit) *flags = uint8_t(*flags & ~kWideBit);
    if (ReadFloat(display + kHeight) != 0.75f || ReadFloat(display + kWidth2) != 1.0f ||
        ReadFloat(display + kWidth) != 1.0f) {
      WriteFloat(display + kPixelShape, 1.0f);
      WriteFloat(display + kWidth, 1.0f);
      WriteFloat(display + kHeight, 0.75f);
      WriteFloat(display + kWidth2, 1.0f);  // SD 4:3's (see above)
      WriteFloat(display + kHeight2, 0.75f);
      WriteFloat(display + kSafeH, 0.75f * 0.9f);
      WriteFloat(display + kSafeW, 0.9f);
    }
  } else {
    const bool was43 = !(*flags & kWideBit);
    if (was43) {
      *flags = uint8_t(*flags | kWideBit);
      WriteFloat(display + kPixelShape, 1.0f);
      WriteFloat(display + kSafeH, kGameHeightF * 0.9f);
      WriteFloat(display + kSafeW, 0.9f);
    }
    const float height = 1.0f / next, width = kGameAspect / next;
    if (was43 || ReadFloat(display + kHeight) != height || ReadFloat(display + kHeight2) != height ||
        ReadFloat(display + kWidth) != width || ReadFloat(display + kWidth2) != 1.0f) {
      WriteFloat(display + kWidth, width);
      WriteFloat(display + kHeight, height);
      WriteFloat(display + kWidth2, 1.0f);
      WriteFloat(display + kHeight2, height);
    }
  }
  g_original43.store(original43, std::memory_order_relaxed);
  g_aspect.store(next, std::memory_order_relaxed);
  if (next != g_logged) {
    g_logged = next;
    REXLOG_INFO("Widescreen: picture {:.3f}:1 ({})", next,
                original43 ? "the game's own 4:3 TV mode"
                : next > kGameAspect ? "wider than the game's 16:9" : "the game's 16:9");
  }
  return drawn;
}

namespace {

// pddiBaseContext::v29 = SET PROJECTION (sub_8243E4B8): f1 near, f2 far, f3
// HORIZONTAL field of view (radians), f4 aspect, r3 the context. It stores
// them in the context's state block (+0x88: +0x24 .. +0x30) and rebuilds the
// projection (xnContext slot 122, sub_824319A8, perspective case: x extent =
// near x tan(fov / 2), y extent = x extent / aspect).
// Callers seen (2026-11-07, Crash's house): the CAMERA's view set-up
// (VectorCamera slot 22 sub_82381B38, return address 0x82381BAC) with its
// field of view (+16) and aspect (+28: the game's, see CameraAspect); the
// menus (sub_8237BBE8 / sub_82262FA8: fov 1, the display's aspect); the
// context's state restore (sub_8243D4E8) and sub_822F2498 (reads the current
// projection back, sets it again with another near plane): both re-send what
// is stored = already converted. So ONLY the camera's set-up is converted:
// our aspect, and a field of view widened so the VERTICAL one stays the
// game's 16:9 one.
constexpr uint32_t kCameraSetProjection = 0x82381BAC;
// THE MAP SCREEN (Tab / Back, CMapScreenAction; findings/56 s.4d) has a camera
// of its own: its draw (sub_820D1E18) sends near, far and field of view from
// the action (+216 / +220 / +224) and, as the aspect, whatever is set at that
// moment: the menus', which is the wide picture's already. With the game's
// sideways field of view that is a narrower view from top to bottom: the map
// came out zoomed in, twice as big at 32:9. Only the field of view is wrong.
// (Its marks, Crash's face and the missions', are worked out by sub_820D22C8
// with the game's 16:9 camera: right as soon as the picture is.)
constexpr uint32_t kMapSetProjection = 0x820D1F04;

void OnSetProjection(PPCContext& ctx, uint8_t* base, PPCFunc* original) {
  const float aspect = g_aspect.load(std::memory_order_relaxed);
  const float fov = float(ctx.f3.f64), asked = float(ctx.f4.f64);
  if (uint32_t(ctx.lr) == kCameraSetProjection && !Original43() &&
      std::fabs(aspect - kGameAspect) > 0.001f && fov > 0.05f && fov < 3.0f) {
    // Wider by the picture's factor (the camera's own aspect is the game's:
    // 16:9, or another shape for a viewport of its own; CameraAspect below).
    const float wide = aspect / kGameAspect;
    ctx.f3.f64 = 2.0 * std::atan(double(std::tan(0.5f * fov)) * wide);
    ctx.f4.f64 = double(asked) * wide;
    if (!g_logged_camera) {
      g_logged_camera = true;
      REXLOG_INFO("Widescreen: world projection widened: field of view {:.3f} -> {:.3f} rad, "
                  "aspect {:.3f} -> {:.3f} (from {:08X})",
                  fov, float(ctx.f3.f64), asked, aspect, uint32_t(ctx.lr));
    }
  }
  if (uint32_t(ctx.lr) == kMapSetProjection && Wide() > 1.001f && fov > 0.05f && fov < 3.0f) {
    ctx.f3.f64 = 2.0 * std::atan(double(std::tan(0.5f * fov)) * Wide());
  }
  original(ctx, base);
}

}  // namespace

// THE CAMERA'S VIEW SET-UP: Camera slot 0x14 sub_82381E78 (r3 camera, f1 the
// field of view, f2 the viewport's shape), called by the view set-up before
// it hands +16 / +28 to the projection. Read 2026-11-07 (xexdis):
//   +16 field of view (f1; when byte +209 is set, made from a vertical one
//       with the display's aspect, sub_82381D88), +20 = f1, +24 = f2;
//   +28 aspect = +212 x +24 x xnDisplay slot 0x50 (the menus' WIDE aspect;
//       call 0x82381F08, store 0x82381F28, found with `who`);
//   +40 = 1 / tan(fov / 2), +44 = +28 x +40: the projection's scale factors;
//   +48..+76 = the VIEW FRUSTUM's side planes (sin / cos of fov / 2 and of
//       the vertical half angle atan(tan(fov / 2) / aspect)): what the game
//       CULLS with. With the 16:9 field of view they cut the wide picture's
//       sides: scenery there popped in only once the 16:9 view reached it
//       (playtest 2026-11-07).
// So the original runs with OUR field of view (Hor+, the wide picture's):
// its frustum is the drawn one. Then the game's 16:9 view goes back into
// +16 / +28 / +40 / +44, so everything the GAME computes with its camera
// (aiming, "where on screen", markers, the co-op camera's fit) is the middle
// 16:9 of our picture, exactly what the original shows. OnSetProjection
// widens the drawn projection from those.
constexpr uint32_t kCamFov = 16, kCamFovIn = 20, kCamAspect = 28, kCamScaleX = 40, kCamScaleY = 44;
constexpr uint32_t kCamFovFromVertical = 209;  // byte: +16 made from a vertical field of view
bool g_logged_vertical = false;

}  // namespace widescreen

extern "C" REX_FUNC(__imp__sub_82381E78);
extern "C" REX_FUNC(sub_82381E78) {
  using namespace widescreen;
  const uint32_t camera = ctx.r3.u32;
  const float wide = Wide();  // 4:3 mode: 1 (the game's own 4:3 camera)
  const bool from_vertical = camera && *Guest(camera + kCamFovFromVertical) != 0;
  const float game_fov = float(ctx.f1.f64);
  const bool widen = camera && wide > 1.001f && !from_vertical && game_fov > 0.05f && game_fov < 3.0f;
  if (widen) ctx.f1.f64 = 2.0 * std::atan(std::tan(0.5 * game_fov) * wide);
  __imp__sub_82381E78(ctx, base);
  if (!camera || wide <= 1.001f) return;
  if (from_vertical && !g_logged_vertical) {
    g_logged_vertical = true;  // (not seen yet: its +16 is already the display's wide one)
    REXLOG_INFO("Widescreen: camera {:08X} makes its view from a vertical field of view", camera);
  }
  // The game's own 16:9 view back for its logic (the frustum stays wide).
  const float now = ReadFloat(camera + kCamAspect);
  if (!(now > 0.1f && now < 20.0f)) return;
  const float game_aspect = now / wide;
  WriteFloat(camera + kCamAspect, game_aspect);
  if (widen) {
    WriteFloat(camera + kCamFov, game_fov);
    WriteFloat(camera + kCamFovIn, game_fov);
    const float scale_x = 1.0f / std::tan(0.5f * game_fov);
    WriteFloat(camera + kCamScaleX, scale_x);
    WriteFloat(camera + kCamScaleY, game_aspect * scale_x);
  }
}

namespace widescreen {

// THE PLAYERS' MARKERS IN THE WIDE SIDES (2026-12-09): the "1" / "2" / "3" /
// "4" marker (CPlayerIdentifierArrow, vtable 0x8203B21C) asks every frame in
// its Update (slot 3, sub_8226D0B8) whether its player is in view: the
// camera's slot 19, sub_82381A40 (r3 camera, r4 a VIEW-SPACE point; read
// with xexdis), answers an "outcode" like a clipper does:
//   x' = +40 x p.x, y' = +44 x p.y, z = p.z;
//   2 = beyond +36 (far), 1 = nearer than +32,
//   4 = y' > z, 8 = -y' > z (above / below),
//   32 = x' > z, 16 = -x' > z (right / left).
// The answer goes to marker +28 (store 0x8226D120); the draw (slot 4,
// sub_8226D358) puts the banner over the player's head when every bit but
// "far" is clear, else an arrow at the screen's edge pointing to them. +40
// is the game's 16:9 sideways scale (the view set-up above writes it back),
// so a player standing in the wide sides counted as off screen: arrow at the
// 16:9 edge although the player is in the picture. Asked from the marker's
// Update, x' uses the WIDE picture's scale (+40 / wide = 1 / tan of the
// wide half angle, the same Hor+ view the frustum has). Every other caller
// keeps the game's 16:9 answer. The function is pure maths: rewritten here
// (same order, same results at 16:9).
constexpr uint32_t kMarkerUpdateAsks = 0x8226D120;  // return address of the bctrl in sub_8226D0B8

}  // namespace widescreen

extern "C" REX_FUNC(sub_82381A40) {
  using namespace widescreen;
  const uint32_t camera = ctx.r3.u32;
  const uint32_t point = ctx.r4.u32;
  float scale_x = ReadFloat(camera + 40);
  if (uint32_t(ctx.lr) == kMarkerUpdateAsks) {
    const float wide = Wide();
    if (wide > 1.001f) scale_x /= wide;
  }
  const float x = scale_x * ReadFloat(point + 0);
  const float y = ReadFloat(camera + 44) * ReadFloat(point + 4);
  const float z = ReadFloat(point + 8);
  uint32_t code = 0;
  if (z > ReadFloat(camera + 36)) {
    code = 2;
  } else if (z < ReadFloat(camera + 32)) {
    code = 1;
  }
  if (y > z) {
    code |= 4;
  } else if (-y > z) {
    code |= 8;
  }
  if (x > z) {
    code |= 32;
  } else if (-x > z) {
    code |= 16;
  }
  ctx.r3.u64 = code;
}

// A SPOT IN THE VIEW -> WHERE ON THE SCREEN: sub_823796F8 (r3 the view, r4 the
// spot as its camera sees it, r5 <- x, y = -0.5..0.5 of the screen, z). x comes
// from the camera's field of view, which is the game's 16:9 one; y takes that
// times the display's shape (slot 0x50), which is the WIDE picture's: too far
// from the middle by the wide factor. Seen on the map screen (2027-01-02: at
// 32:9 Crash's face stood above the picture, 21:9 a little high). x and y are
// both the game's 16:9 screen now, like the camera's own numbers above.
extern "C" REX_FUNC(__imp__sub_823796F8);
extern "C" REX_FUNC(sub_823796F8) {
  const uint32_t out = ctx.r5.u32;
  __imp__sub_823796F8(ctx, base);
  const float wide = widescreen::Wide();
  if (out && wide > 1.001f) widescreen::WriteFloat(out + 4, widescreen::ReadFloat(out + 4) / wide);
}

namespace widescreen {

namespace {

// THE CANVAS <-> SCREEN CONVERSIONS (2026-11-07, playtest: the mojo cursor
// aimed off, players' markers sat at the bottom "off screen" though on screen,
// mojo flew past the portraits): the HUD's canvas point -> a 0..1 screen
// point (sub_82265D40: x = (+0xC / +0x10) / 480 x (cx - 320) + 0.5) and back
// (sub_82265DE8; its callers sub_82265E98 + the markers' sub_8226B2C8) read
// the display's shape (xnDisplay slot 0x48 = the struct at +1672: +8 / +0xC
// / +0x10 / +0x14 = +1680..+1692). Those say WIDE (the menus need it), but
// the 0..1 point goes through the GAME's camera, which stays 16:9 (see the
// camera's view set-up below): the two disagreed by the wide factor. Asked
// from those two helpers, the getter answers a copy with the game's own
// 16:9 shape, so canvas, 0..1 point and camera are all the game's 16:9 again
// (the middle 16:9 of our picture). Points beyond it (the wide sides) just
// fall outside 0..1, where the camera's maths carry on in a straight line.
constexpr uint32_t kShapeStruct = 1672;  // slot 0x48's answer: display + 1672
uint32_t g_game_shape = 0;               // guest copy (40 bytes), made once

void OnDisplayShape(PPCContext& ctx, uint8_t* base, PPCFunc* original) {
  const uint32_t lr = uint32_t(ctx.lr);
  const uint32_t display = ctx.r3.u32;
  original(ctx, base);
  const bool conversion = lr >= 0x82265D40 && lr < 0x82265E98;  // sub_82265D40 / sub_82265DE8
  if (!conversion || Original43() || std::fabs(CurrentAspect() - kGameAspect) < 0.001f) return;
  if (!g_game_shape) g_game_shape = rex::system::kernel_memory()->SystemHeapAlloc(40);
  if (!g_game_shape) return;
  std::memcpy(Guest(g_game_shape), Guest(display + kShapeStruct), 40);
  WriteFloat(g_game_shape + 8, 1.0f);              // +1680 width
  WriteFloat(g_game_shape + 0xC, kGameHeightF);    // +1684 height (16:9)
  WriteFloat(g_game_shape + 0x10, 1.0f);           // +1688
  WriteFloat(g_game_shape + 0x14, kGameHeightF);   // +1692
  ctx.r3.u64 = g_game_shape;
}

}  // namespace

void Install() {
  pddi::SetHandler(pddi::kFn_8243E4B8, &OnSetProjection);
  pddi::SetHandler(pddi::kFn_82433960, &OnDisplayShape);
}

}  // namespace widescreen
