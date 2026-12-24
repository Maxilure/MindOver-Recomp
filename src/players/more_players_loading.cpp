// =============================================================================
// players/more_players_loading.cpp -- the loading screen's paw prints for
// players 3 and 4 (findings/26 s.28)
// =============================================================================
//
// WHAT THE GAME DOES (found 2026-10-06, extends findings/26 s.14):
//   The loading screen (CLoadingScreen, vtable 0x8203B0CC, the front end's
//   element at +304; page GameLoad_Loading) draws trails of paw prints that
//   walk around the screen while a level loads, ONE TRAIL PER PLAYER WHO HAS
//   A CONTROLLER (the front end's "controller of player p", sub_82266130,
//   >= 0): player 2's trail appears once player 2 has joined. Each player
//   steers their own trail with the left stick. Both trails live INSIDE the
//   object, 548 bytes each:
//
//     +4      byte, bit 0x80 = active (set by slot 1, cleared by slot 2)
//     +8/+12/+16  the page, its root group, the paw picture (FE_Footprint)
//     +20 + 548 * t   trail t (t = 0, 1):
//       +0 .. +519      10 prints x 52 bytes (print +48 = its alpha, 0 = gone)
//       +520            index of the newest print (0-9, a ring)
//       +524 .. +544    position / heading / step data
//     +1116 / +1120   step timer (wraps every step) / time shown (page fade)
//
//   Update = slot 3 sub_8226B2C8 (f1 = frame time): asks players 0-1 for a
//   controller, steers each present player's trail, and on a step (the
//   +1116 timer wrapped) puts down that trail's next print (and plays a
//   footstep). With NO player present trail 0 wanders by itself, steered
//   by any pad. Draw = slot 4 sub_8226BDA0: the page, then every print of
//   every present player's trail through sub_8225F108 (this, print, the
//   left / right foot's 4 UV corners, ARGB colour, picture). Colours:
//   alone = white (0x825078E8); two players = player 1 0x82507920 (orange
//   0xC8501E), player 2 0x82507924 (blue 0x3CAFE1), alpha from the print.
//   Reset = sub_8226BF90 (called as a level starts loading).
//
// WHAT THIS MODULE DOES (only when player 3 or 4 has a controller, so with
// two players nothing changes):
//   * A SHADOW loading screen of our own (guest heap): its two trails are
//     players 3 and 4. After the real update runs, the game's own update
//     runs again on the shadow with the same step timing and the front
//     end's controller lookup shifted by 2 (more_players::
//     ShiftControllerLookup): players 3 and 4 steer their own paws.
//   * After the real draw, the shadow's prints are drawn with the same
//     picture and foot UVs, in the players' MARKER colours (the colour of
//     the banner over their heads: --marker_colour_player3 green,
//     --marker_colour_player4 purple, more_players_frontend.cpp).
//   * COLOURS COUNT EVERY PLAYER 1-4 (2026-10-25, findings/26 s.50): exactly
//     one player with a controller = white, whoever it is (was: player 4
//     alone got purple paws plus the game's own trail in player 1's
//     orange); two or more = each player's colour. The game's "nobody"
//     trail (trail 0 wandering when players 1-2 have no controller) isn't
//     drawn while players 3-4 have trails of their own.
//   * The shadow is reset with the real one.
//
// ONLINE (2026-12-24, net/loading_sync.h: one loading screen for everyone):
// every player who loads this level has a trail in their colour, wherever
// they sit. The same two objects and the game's own update / draw do it; only
// "does player p have a controller?" is answered from the session:
//   * WALKING while their PC loads. This PC's player steers theirs as always;
//     the others' have no stick here (RemotePawStick) and stroll in gentle
//     curves instead of the original's dead straight line.
//   * LEAVING once their PC is in (or they left the session): the trail turns
//     to the nearest edge of the picture and walks out. The original brings a
//     trail that walks out back in on the other side (sub_82265BD0: the
//     position jumps across the picture; that step leaves no print).
//   * GONE from that jump on: the update skips the trail, its last prints fade
//     (the original's rate: 0.12 per half second step), nothing new appears.
// =============================================================================
#include "marker_names.h"
#include "more_players.h"
#include "../net/loading_sync.h"
#include "../net/state_sync.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <iterator>
#include <cstring>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

REXCVAR_DECLARE(uint32_t, marker_colour_player3);
REXCVAR_DECLARE(uint32_t, marker_colour_player4);
REXCVAR_DECLARE(bool, debug_coop_trace);

extern "C" REX_FUNC(__imp__sub_8226B2C8);  // CLoadingScreen update (r3 this, f1 frame time)
extern "C" REX_FUNC(__imp__sub_8226BDA0);  // CLoadingScreen draw (r3 this)
extern "C" REX_FUNC(__imp__sub_8226BF90);  // CLoadingScreen reset of the trails (r3 this)
extern "C" REX_FUNC(__imp__sub_8225F108);  // front-end element: draw a sprite quad
extern "C" REX_FUNC(sub_82266130);         // front end: controller of player r4 (ours: four)

namespace more_players_loading {
namespace {

constexpr uint32_t kLoadingScreenVtable = 0x8203B0CC;
constexpr uint32_t kObjectSize = 1124;      // the reset writes up to +1120
constexpr uint32_t kActive = 4;             // byte, bit 0x80
constexpr uint32_t kPicture = 16;           // the paw picture (draw's r7)
constexpr uint32_t kTrails = 20;            // first trail
constexpr uint32_t kTrailSize = 548;
constexpr uint32_t kPrintSize = 52;
constexpr int kPrints = 10;
constexpr uint32_t kPrintAlpha = 48;
constexpr uint32_t kStepTimer = 1116, kShownTime = 1120;
constexpr uint32_t kTwoPlayerColours = 0x82507920;  // ARGB: player 1, player 2

uint8_t* Guest(uint32_t a) { return rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a); }
uint32_t Read32(uint32_t a) {
  const uint8_t* p = Guest(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Write32(uint32_t a, uint32_t v) {
  uint8_t* p = Guest(a);
  p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}
float ReadFloat(uint32_t a) {
  const uint32_t v = Read32(a);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
void WriteFloat(uint32_t a, float f) {
  uint32_t v;
  std::memcpy(&v, &f, 4);
  Write32(a, v);
}
uint32_t CallGame(void (*function)(PPCContext&, uint8_t*), PPCContext& ctx, uint8_t* base,
                  uint32_t r3, uint32_t r4 = 0, uint32_t r5 = 0, uint32_t r6 = 0,
                  uint32_t r7 = 0) {
  const PPCContext saved = ctx;
  ctx.r3.u64 = r3; ctx.r4.u64 = r4; ctx.r5.u64 = r5; ctx.r6.u64 = r6; ctx.r7.u64 = r7;
  function(ctx, base);
  const uint32_t result = ctx.r3.u32;
  ctx = saved;
  return result;
}

uint32_t g_shadow = 0;  // our loading screen: trail 0 = player 3, trail 1 = player 4
uint32_t g_uvs = 0;     // the draw's two foot UV sets (2 x 4 corners x (u, v) floats)
bool g_logged[2] = {};  // --debug_coop_trace: "paws shown" once per player per load

uint32_t FrontEnd() { return Read32(Read32(0x8259B190) + 52); }

// Does player p (0-3) have a controller, i.e. a trail? (The game's own test.)
bool HasController(PPCContext& ctx, uint8_t* base, int p) {
  return int32_t(CallGame(sub_82266130, ctx, base, FrontEnd(), uint32_t(p))) >= 0;
}
bool ExtraPlayersPresent(PPCContext& ctx, uint8_t* base) {
  if (more_players::LocalPlayerCount() <= 2) return false;
  return HasController(ctx, base, 2) || HasController(ctx, base, 3);
}
// How many players (1-4) have a controller = a trail of their own.
int PlayersWithTrails(PPCContext& ctx, uint8_t* base) {
  int n = 0;
  for (int p = 0; p < std::min(4, more_players::LocalPlayerCount()); ++p) n += HasController(ctx, base, p);
  return n;
}
constexpr uint32_t kWhite = 0x00FFFFFF;  // the original's "alone" colour (RGB)

// The marker colour (0xAARRGGBB) of player 3 / 4 (p = 2, 3).
uint32_t MarkerColour(int p) {
  return p == 2 ? REXCVAR_GET(marker_colour_player3) : REXCVAR_GET(marker_colour_player4);
}

// Our object, made once (lives as long as the game: the front end's loading
// screen does too). Only the fields the update / reset / our draw use matter;
// the page pointers (+8/+12/+16) stay 0: the update never reads them and the
// draw of the shadow is ours (the picture is the real screen's).
uint32_t Shadow(PPCContext& ctx, uint8_t* base) {
  if (g_shadow) return g_shadow;
  auto* memory = rex::system::kernel_memory();
  g_shadow = memory->SystemHeapAlloc(kObjectSize);
  std::memset(Guest(g_shadow), 0, kObjectSize);
  Write32(g_shadow, kLoadingScreenVtable);
  CallGame(__imp__sub_8226BF90, ctx, base, g_shadow);
  // The draw builds these on its stack (0x8226BE0C..): the corners' (u, v)
  // from 1 (constant 0x8201EE28) and 0 (0x82046720); set 1 is set 0
  // mirrored (left foot / right foot).
  g_uvs = memory->SystemHeapAlloc(64);
  const float one = ReadFloat(0x8201EE28), zero = ReadFloat(0x82046720);
  const float uv[16] = {one, zero, one, one, zero, zero, zero, one,   // set 0 (r1+112)
                        zero, zero, zero, one, one, zero, one, one};  // set 1 (r1+144)
  for (int i = 0; i < 16; ++i) WriteFloat(g_uvs + 4 * i, uv[i]);
  return g_shadow;
}

// --- Online: the trails follow the session (see the header comment) -----------
enum class Paw : uint8_t { kNone, kWalking, kLeaving, kGone };
Paw g_paws[4] = {};
bool g_online = false;        // this load is a shared one
int g_asking = 0;             // inside the game's update (1) / draw (2) of the paws
uint32_t g_own_controller = 0;  // the input object of this PC's player (their stick steers)
float g_stroll = 0.0f;        // time for the strolling curves

// Trail offsets (in a trail of 548 bytes; header comment).
constexpr uint32_t kPosition = 524, kHeading = 536;
constexpr float kStepSeconds = 0.5f;     // a step (the constant at 0x8201EF7C)
constexpr float kFadePerSecond = 0.24f;  // 0.12 per step of 0.5 s

uint32_t TrailOf(uint32_t screen, uint32_t shadow, int p) {
  return (p < 2 ? screen : shadow) + kTrails + kTrailSize * uint32_t(p & 1);
}

// The front end's lookup while the paws are updated / drawn: a controller
// number (any >= 0 = "has a trail"; the update reads its stick), -1 = none.
int32_t PawController(int p) {
  if (p < 0 || p > 3) return -1;
  const Paw paw = g_paws[p];
  if (g_asking == 1 ? (paw != Paw::kWalking && paw != Paw::kLeaving) : paw == Paw::kNone) return -1;
  // This PC's player: in a level their own socket, before one every device
  // answers on the first (input/players.h). The others: any other one, its
  // stick isn't read (RemotePawStick).
  const int own = more_players::InPlay() ? net::LocalSlot() : 0;
  return p == net::LocalSlot() ? own : (own == 0 ? 1 : 0);
}

// Turn a trail's heading (unit vector in the picture's plane) by `angle`.
void Turn(uint32_t trail, float angle) {
  const float x = ReadFloat(trail + kHeading), y = ReadFloat(trail + kHeading + 4);
  const float c = std::cos(angle), s = std::sin(angle);
  WriteFloat(trail + kHeading, x * c - y * s);
  WriteFloat(trail + kHeading + 4, x * s + y * c);
}

// Before the update: who walks, who leaves, and where to.
void SteerPaws(uint32_t screen, uint32_t shadow, float dt) {
  const uint32_t expected = net::loading_sync::Expected(), in = net::loading_sync::In();
  g_stroll += dt;
  for (int p = 0; p < 4; ++p) {
    const bool loading = ((expected & ~in) >> p) & 1;
    if (loading && g_paws[p] == Paw::kNone) g_paws[p] = Paw::kWalking;
    if (!loading && g_paws[p] == Paw::kWalking) g_paws[p] = Paw::kLeaving;
    const uint32_t trail = TrailOf(screen, shadow, p);
    if (g_paws[p] == Paw::kWalking && p != net::LocalSlot()) {
      Turn(trail, dt * 0.7f * std::sin(g_stroll * 0.8f + 2.1f * float(p)));
    } else if (g_paws[p] == Paw::kLeaving) {
      // Towards the nearest edge: the picture is 640 x 480 units (wider on a
      // wide one: the sides are then a little further than this thinks).
      const float x = ReadFloat(trail + kPosition), y = ReadFloat(trail + kPosition + 4);
      const float edges[4] = {x, 640.0f - x, y, 480.0f - y};
      const int nearest = int(std::min_element(edges, edges + 4) - edges);
      const float to_x = nearest == 0 ? -1.0f : nearest == 1 ? 1.0f : 0.0f;
      const float to_y = nearest == 2 ? -1.0f : nearest == 3 ? 1.0f : 0.0f;
      const float hx = ReadFloat(trail + kHeading), hy = ReadFloat(trail + kHeading + 4);
      const float off = std::atan2(hx * to_y - hy * to_x, hx * to_x + hy * to_y);
      Turn(trail, std::clamp(off, -5.0f * dt, 5.0f * dt));
    }
  }
}

// After the update: a leaving trail that jumped across the picture is gone.
// (A trail with no print left yet starts at a random edge: its first jump
// isn't one. A player already in when the screen came up never walked.)
void SeeWhoLeft(uint32_t screen, uint32_t shadow, const float (*before)[2]) {
  for (int p = 0; p < 4; ++p) {
    if (g_paws[p] != Paw::kLeaving) continue;
    const uint32_t trail = TrailOf(screen, shadow, p);
    const float x = ReadFloat(trail + kPosition), y = ReadFloat(trail + kPosition + 4);
    bool walked = false;
    for (int j = 0; j < kPrints; ++j) walked |= ReadFloat(trail + kPrintSize * j + kPrintAlpha) > 0.0f;
    if (walked && std::abs(x - before[p][0]) < 200.0f && std::abs(y - before[p][1]) < 200.0f) continue;
    g_paws[p] = Paw::kGone;
    REXLOG_INFO("Online: loading: player {}'s paws walked off", p + 1);
  }
}

// The prints a gone trail left behind fade away.
void FadeGone(uint32_t screen, uint32_t shadow, float dt) {
  for (int p = 0; p < 4; ++p) {
    if (g_paws[p] != Paw::kGone) continue;
    for (int j = 0; j < kPrints; ++j) {
      const uint32_t at = TrailOf(screen, shadow, p) + kPrintSize * j + kPrintAlpha;
      const float alpha = ReadFloat(at);
      if (alpha > 0.0f) WriteFloat(at, std::max(0.0f, alpha - kFadePerSecond * dt));
    }
  }
}

uint32_t OwnController() {
  const uint32_t uber = Read32(0x8259B190);
  const uint32_t input = uber ? Read32(uber + 56) : 0;
  const uint32_t list = input ? Read32(input + 8) : 0;
  const int own = PawController(net::LocalSlot());
  return list && own >= 0 ? Read32(list + 4 * uint32_t(own)) : 0;
}

// Update online: the game's own, on the real object and on the shadow.
void UpdateOnline(PPCContext& ctx, uint8_t* base, uint32_t screen, double frame_time) {
  const uint32_t shadow = Shadow(ctx, base);
  const float dt = float(frame_time);
  *Guest(shadow + kActive) |= 0x80;
  WriteFloat(shadow + kStepTimer, ReadFloat(screen + kStepTimer));
  WriteFloat(shadow + kShownTime, ReadFloat(screen + kShownTime));
  SteerPaws(screen, shadow, dt);
  float before[4][2];
  for (int p = 0; p < 4; ++p) {
    const uint32_t trail = TrailOf(screen, shadow, p);
    before[p][0] = ReadFloat(trail + kPosition);
    before[p][1] = ReadFloat(trail + kPosition + 4);
  }
  g_asking = 1;
  g_own_controller = OwnController();
  const PPCContext saved = ctx;
  for (int pass = 0; pass < 2; ++pass) {
    const uint32_t object = pass ? shadow : screen;
    const bool someone = PawController(2 * pass) >= 0 || PawController(2 * pass + 1) >= 0;
    if (!someone) {
      // Nobody on this object: the original would let its first trail wander
      // by itself. Only the clocks go on (the shadow takes its steps by the
      // real object's step timer: standing still, it froze player 3's paws).
      WriteFloat(object + kShownTime, ReadFloat(object + kShownTime) + dt);
      const float step = ReadFloat(object + kStepTimer) + dt;
      WriteFloat(object + kStepTimer, step > kStepSeconds ? 0.0f : step);
      continue;
    }
    ctx.r3.u64 = object;
    ctx.f1.f64 = frame_time;
    more_players::ShiftControllerLookup(2 * pass);
    __imp__sub_8226B2C8(ctx, base);
    more_players::ShiftControllerLookup(0);
    ctx = saved;
  }
  g_asking = 0;
  SeeWhoLeft(screen, shadow, before);
  FadeGone(screen, shadow, dt);
}

}  // namespace

bool AnswersLookup(int player, int32_t* controller) {
  if (!g_asking) return false;
  *controller = PawController(player);
  return true;
}
bool RemotePawStick(uint32_t controller) { return g_asking == 1 && controller != g_own_controller; }

}  // namespace more_players_loading

using namespace more_players_loading;

// Update: the real one, then players 3-4's trails on the shadow with the
// same step timing (the timer is copied from before the real update ran, so
// both take their steps on the same frame).
extern "C" REX_FUNC(sub_8226B2C8) {
  const uint32_t screen = ctx.r3.u32;
  const double frame_time = ctx.f1.f64;
  const float step_timer = ReadFloat(screen + kStepTimer);
  const float shown_time = ReadFloat(screen + kShownTime);
  if (net::Active() && (*Guest(screen + kActive) & 0x80)) {
    // The loading screen's frames are the only ones the game runs now.
    net::PollWhileLoading(base);
    net::loading_sync::Tick(ctx, base);
  }
  if (!g_online && (*Guest(screen + kActive) & 0x80) && std::popcount(net::loading_sync::Expected()) > 1) {
    g_online = true;  // (until the next load's reset: the picture still fades once everyone is in)
  }
  if (g_online && !net::Active()) g_online = false;
  if (g_online) {
    if (*Guest(screen + kActive) & 0x80) UpdateOnline(ctx, base, screen, frame_time);
    return;
  }
  __imp__sub_8226B2C8(ctx, base);
  if (!(*Guest(screen + kActive) & 0x80) || !ExtraPlayersPresent(ctx, base)) return;
  const uint32_t shadow = Shadow(ctx, base);
  *Guest(shadow + kActive) |= 0x80;
  WriteFloat(shadow + kStepTimer, step_timer);
  WriteFloat(shadow + kShownTime, shown_time);
  const PPCContext saved = ctx;
  ctx.r3.u64 = shadow;
  ctx.f1.f64 = frame_time;
  more_players::ShiftControllerLookup(2);  // "player 0 / 1" = player 3 / 4
  __imp__sub_8226B2C8(ctx, base);
  more_players::ShiftControllerLookup(0);
  ctx = saved;
}

// When the loading screen was last drawn (steady clock, ms): Loading().
static std::atomic<int64_t> g_loading_drawn_ms{-1000000};
static int64_t SteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
bool more_players::Loading() { return SteadyMs() - g_loading_drawn_ms.load() < 250; }

// Draw: the real one (page + players 1-2's paws), then players 3-4's.
extern "C" REX_FUNC(sub_8226BDA0) {
  const uint32_t screen = ctx.r3.u32;
  g_loading_drawn_ms = SteadyMs();
  g_asking = g_online ? 2 : 0;
  __imp__sub_8226BDA0(ctx, base);
  g_asking = 0;
  if (!g_shadow || (!g_online && !ExtraPlayersPresent(ctx, base))) return;
  const float alpha_scale = ReadFloat(0x8201F94C);  // 255 (the draw's f30)
  const bool alone = !g_online && PlayersWithTrails(ctx, base) == 1;  // the only one: white, like the original alone
  for (int t = 0; t < 2; ++t) {
    const int p = 2 + t;
    if (g_online ? g_paws[p] == Paw::kNone : !HasController(ctx, base, p)) continue;
    if (REXCVAR_GET(debug_coop_trace) && !g_logged[t]) {
      g_logged[t] = true;
      REXLOG_INFO("Co-op: loading screen: player {}'s paw prints shown", p + 1);
    }
    for (int j = 0; j < kPrints; ++j) {
      const uint32_t print = g_shadow + kTrails + kTrailSize * t + kPrintSize * j;
      const float alpha = ReadFloat(print + kPrintAlpha);
      if (!(alpha > 0.0f)) continue;
      // As the original: alpha byte = (int)(alpha x 255), feet alternate UV sets.
      const uint32_t a = uint32_t(int32_t(alpha * alpha_scale)) & 0xFF;
      const uint32_t colour = a << 24 | (alone ? kWhite : (MarkerColour(p) & 0x00FFFFFF));
      CallGame(__imp__sub_8225F108, ctx, base, screen, print, g_uvs + 32 * ((j + 1) % 2),
               colour, Read32(screen + kPicture));
    }
  }
}

// Reset (a new load starts): the shadow too.
extern "C" REX_FUNC(sub_8226BF90) {
  const uint32_t screen = ctx.r3.u32;
  __imp__sub_8226BF90(ctx, base);
  if (g_shadow && screen != g_shadow) {
    CallGame(__imp__sub_8226BF90, ctx, base, g_shadow);
    g_logged[0] = g_logged[1] = false;
  }
  if (screen != g_shadow) {  // a new load: nobody has walked off yet
    std::fill(std::begin(g_paws), std::end(g_paws), Paw::kNone);
    g_online = false;
  }
}

// A paw drawn by the REAL loading screen (players 1-2's trails). The original
// counts players 1-2 only: alone = white, two = their colours; with nobody
// it draws trail 0 as a white trail that WANDERS by itself. With player 3 or
// 4 in (2026-10-25, findings/26 s.50: "only player 4 = player 1's orange
// paws"), every player 1-4 counts:
//   * a trail whose player has no controller (the wanderer) isn't drawn:
//     players 3-4 have their own trails;
//   * exactly one player with a trail: white (theirs, whoever it is);
//   * two or more: the trail's player's colour (player 1 orange, 2 blue).
extern "C" REX_FUNC(sub_8225F108) {
  const uint32_t element = ctx.r3.u32, print = ctx.r4.u32;
  if (Read32(element) == kLoadingScreenVtable && print >= element + kTrails &&
      print < element + kTrails + 2 * kTrailSize && (g_online || ExtraPlayersPresent(ctx, base))) {
    const int t = int((print - element - kTrails) / kTrailSize);
    if (g_online) {  // the session's players 1-2 (the shadow's prints are drawn with their colour already)
      if (element != g_shadow) {
        if (g_paws[t] == Paw::kNone) return;
        ctx.r6.u64 = (ctx.r6.u32 & 0xFF000000) | (Read32(kTwoPlayerColours + 4 * t) & 0x00FFFFFF);
      }
      __imp__sub_8225F108(ctx, base);
      return;
    }
    if (!HasController(ctx, base, t)) return;  // nobody's wandering trail
    const uint32_t rgb = PlayersWithTrails(ctx, base) == 1 ? kWhite : Read32(kTwoPlayerColours + 4 * t) & 0x00FFFFFF;
    ctx.r6.u64 = (ctx.r6.u32 & 0xFF000000) | rgb;
  }
  marker_names::BeforeQuad(ctx, base);  // (online: a marker's number -> the player's name)
  __imp__sub_8225F108(ctx, base);
}
