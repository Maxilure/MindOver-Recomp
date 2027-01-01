// =============================================================================
// ui/wii_cursor.cpp -- see wii_cursor.h (findings/47 s.4)
// =============================================================================
#include "wii_cursor.h"
#include "../native/camera_motion.h"
#include "../native/frame.h"
#include "../native/guest_picture.h"
#include "../native/native_renderer.h"
#include "../native/recorder.h"
#include "../native/widescreen.h"
#include "../players/free_look.h"
#include "../players/split_screen.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>  // the context's window list (InteractiveWindowOpen)
#include <rex/cvar.h>
#include <rex/graphics/xenos.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/logging.h>
#include <rex/memory.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/immediate_drawer.h>

#include "../guest_memory.h"
#include "../cheats/cheats.h"
#include "../data/fight_tree.h"
#include "../input/keyboard_mouse.h"
#include "../input/mouse_menus.h"
#include "../input/mouse_reticle.h"
#include "../input/prompt_icons.h"
#include "../input/players.h"
#include "../pddi/intercept.h"
#include "../players/more_players.h"
#include "../players/reticle_idle.h"
#include "../net/aim_sync.h"

// THE BUBBLE SLEEPS (2026-11-08, playtest: it sat in every menu and cutscene
// for a player on a controller). It wakes when the MOUSE MOVES and goes away
// again: at once when a controller is used after it (the keyboard's socket),
// or faded out after this long without a mouse move. Index into kFadeAfterMs.
REXCVAR_DEFINE_INT32(wii_cursor_fade, 2, "CrashMoM",
                     "Wii cursor (the mouse pointer in the game) fades out when the mouse stops: 0 = never, "
                     "1 = after 1 s, 2 = after 3 s, 3 = after 5 s. A controller press hides it at once")
    .range(0, 3);

REXCVAR_DEFINE_BOOL(debug_wii_cursor_trace, false, "CrashMoM",
                    "Log the in-game Wii cursor's ray distance and drawn size twice a second (calibration)");

extern "C" REX_FUNC(__imp__sub_82102F28);  // CBehaviour: switch on / off (r3 it, r5 on): slot 15 / 16

namespace wii_cursor {
namespace {

using Clock = std::chrono::steady_clock;

// THE LOOK (round 4, 2026-12-19: Wii footage rendered at 1080p, measured
// frame by frame, findings/47 s.13; rounds 1-3 used a blurred 480p
// recording): a hollow "guitar pick", a rounded triangle, point DOWN, its
// sides bowed outward (a Reuleaux triangle: three arcs, each centred on the
// opposite corner) with softened corners, as tall as wide. ONE LINE: white in
// its middle, a cyan GLOW on both sides of it fading out fast, nothing in
// the middle (the cyan "fill" a still cursor shows is its TRAIL stacking on
// one spot, below). It never turns or stretches. The picture is the PORT'S
// OWN drawing, made at start-up from that description (MakePickRgba, below):
// no Wii file is used, the 360 disc has none (findings/47 s.3).
// Shape: in a square from -1 to 1 (y down), the Reuleaux triangle's corners
// at kPickCorner from the middle (one straight down), its outline pushed out
// by kPickRound (rounds the corners): that line is the cursor's LINE (its
// centre). Sizes across it are in units of the line's WIDEST WIDTH, centre
// to centre ("across"), the measure used everywhere below. Footage, a 30 px
// wide cursor on a plain wall: white within 0.03 of the centre, cyan by
// 0.09; the cyan's strength (alpha) 1 to 0.06 out, then 0.67 at 0.12, 0.41
// at 0.18, 0.15 at 0.25, 0.03 at 0.32: exp(-((t - 0.06) / 0.14)^2) (kGlow*).
constexpr float kPickCorner = 0.29f, kPickRound = 0.25f;
constexpr float kWhiteTo = 0.03f, kWhiteFade = 0.06f;            // white core, then cyan
constexpr float kSolidTo = 0.06f, kGlowWidth = 0.14f, kGlowEnd = 0.40f;  // alpha
constexpr uint8_t kCoreColour[3] = {228, 252, 255};  // the line's middle: white, a touch of cyan
constexpr uint8_t kEdgeColour[3] = {45, 205, 240};   // the glow: the Wii cursor's cyan (footage)
// THE SIZE, as the LINE'S WIDTH ("across", above). In PLAY the cursor is an
// object of fixed size lying at the pointed spot (the Wii cursor was one: the
// MOJO_VAC collector placed where the pointer's ray lands, findings/47 s.5),
// drawn in perspective: footage at 720p, 7 px on far terrain, 16-18 on the
// ground next to Crash (0.12 x Crash's height), about 22 on near walls; it
// jumps between near and far in one frame. In the game's picture (native
// renderer) its size comes from the frame's own camera: kWorldAcross world
// units across at the spot (DrawInGame). Elsewhere (the overlay: emulated
// picture, split screen) from the ray's distance: kAcrossAtUnit / distance
// pixels at 720p. NOT AS ON THE WII since 2026-12-26 (playtest): the size is kept
// between kMinAcross and kMaxAcross (a far view made it tiny, an invisible wall
// in front of the camera huge) and EASED there (SizeEase, below), so a wall the
// player can't see is no jump. MENUS: one size, kMenuAcross
// (footage: 25 in the in-game menus, constant wherever it points; 26 in the
// main menu). Before round 4 the port drew it at ~0.6 x these (its "size"
// counted the old glow's margin, and round 3 took the glow out).
constexpr float kWorldAcross = 0.20f;   // world units: 0.12 x Crash's 1.66 (checked in game: 17.4 px next to him, 11.7 units off)
constexpr float kAcrossAtUnit = 205.0f;  // 720p px x ray distance = kWorldAcross x the camera's 1024 px per unit at 1 unit
constexpr float kMinAcross = 13.0f;      // 720p px: its smallest in play (far terrain and sky; 7 and 3 without it)
constexpr float kMaxAcross = 28.0f;      // 720p px: and its biggest (near walls: 22)
constexpr float kSizeSeconds = 0.18f;    // SizeEase: about how long a change of size takes to settle by 2/3
constexpr float kMenuAcross = 25.0f;     // 720p px
// A measure older than this (the game's cursor stopped: a menu, a mask) is
// forgotten: the menu size.
constexpr auto kAimFresh = std::chrono::milliseconds(200);
// THE TRAIL (footage, a fast swipe, each copy followed at its known spot):
// a copy is left EVERY GAME FRAME (the Wii's 30 a second: kTrailEvery, by
// the clock, the same at any frame rate), ALSO when the pointer barely moves
// or stands still: still, the shrinking copies stack on one spot and fill the
// ring with cyan, weakest in the middle (the "dark dot" the footage shows;
// cyan excess inside: still +132, moving slowly +81, a fast swipe none).
// Each copy stays where it was left ON THE SCREEN, in play too: only moving the
// mouse draws a trail. (Until 2026-12-26 a copy stayed at its spot in the WORLD:
// walking or a turning camera pulled a long trail out of a mouse at rest.) It is
// the ring alone in cyan (no white core: the picture tinted kTrailTint),
// starts at kTrailStart x the cursor's size and shrinks steadily to
// kTrailEnd; its strength kTrailAlpha holds for kTrailHold of its life, then
// fades out: gone after kTrailLife (10-11 frames). Drawn under the cursor.
constexpr auto kTrailEvery = std::chrono::microseconds(33333);
constexpr auto kTrailLife = std::chrono::milliseconds(367);
constexpr float kTrailStart = 0.9f, kTrailEnd = 0.35f;
constexpr float kTrailAlpha = 0.45f, kTrailHold = 0.7f;
constexpr uint8_t kTrailTint[3] = {70, 215, 250};  // the white line tinted cyan

constexpr int kMaxPlayers = 4;

// Sleeping (REXCVAR wii_cursor_fade above): the idle time per setting, and how
// long the fade itself takes.
constexpr int kFadeAfterMs[] = {0, 1000, 3000, 5000};
constexpr float kFadeSeconds = 0.35f;
// The socket the keyboard plays on (its controller presses put the cursor
// to sleep); -1 = none. Written per game frame, read by the overlay.
std::atomic<int> g_keyboard_socket{0};

// Decided per game frame (OnFrameEnd), read by the overlay (UI thread): show
// it at all, and whether a menu is up (the menu size, not the distance's).
std::atomic<bool> g_show{false};
std::atomic<bool> g_in_menu{true};
// SPLIT SCREEN (2026-12-15, playtest: aiming the cursor at mojo "doesn't work
// well"): in play the cursor stays inside the keyboard player's own view
// (0..1 of the game's screen, y down; written each frame end, game thread),
// the spot their reticle and the mojo pull use (split_screen::PointerInView).
// Menus: free over the whole screen, like without split screen.
std::atomic<bool> g_view_held{false};
std::atomic<float> g_view_x0{0}, g_view_y0{0}, g_view_x1{1}, g_view_y1{1};
// An ImGui window of ours (F5 cheats...) wants the mouse: the system pointer
// stays itself there (written by the overlay, UI thread).
std::atomic<bool> g_imgui_mouse{false};
// One of our INTERACTIVE ImGui windows is open (F5, F6, F2, the SDK's F4 /
// console / achievements...), hovered or not: the system pointer shows and
// the cursor steps aside (two pointers at once looked wrong). Overlays that
// take no input (banners, toasts, the build stamp) all carry NoInputs and
// don't count. Written by the overlay (UI thread).
std::atomic<bool> g_imgui_window{false};

// THE GAME'S OWN CURSOR (findings/47 s.5): every Crash is built with a
// CGameplayCursorBehaviour (players 1-4 alike), set up (slot 2, sub_8213FEA0:
// r3 it, r4 the Crash) but never switched on on the 360: its scripts call
// SetDesiredActive only under RAD_WII. SetDesiredActive (sub_82102BB0) = the
// behaviour's +24 bit 0x20; the behaviour manager then runs its activation
// (slot 15: registers its collector object +56 with the game's +48 and turns
// the player's reticle on) and its Update (slot 4, 0x82140038: a ray through
// the reticle's spot, sub_8224C6C0, and its "MOJO_VAC" collector placed where
// it lands = the Wii pointer's mojo vacuum). Here: switched on for the
// keyboard player's Crash on foot in crosshair mode, off otherwise (as a
// mask: the Wii scripts switched it off there too).
// A behaviour's +24: bit 0x40 = active, 0x20 = desired. SetDesiredActive only
// sets the wish; sub_82102FA0 compares the two and calls sub_82102F28(it, on),
// which runs slot 15 / 16 and sets both bits; nothing on the 360 does that for
// the cursor (a first version set the wish alone: its Update never ran). We
// call sub_82102F28 ourselves.
constexpr uint32_t kFlagsByte = 24;
constexpr uint8_t kActive = 0x40;
constexpr uint32_t kCoOpState = 0x8259B11C;  // per player: 2 = in a level, on foot
// Crash -> his cursor behaviour (set-up wrapper below; gone with its destructor).
std::unordered_map<uint32_t, uint32_t> g_cursor_of;
// The behaviours WE switched on (only those get switched off again).
std::unordered_map<uint32_t, bool> g_switched_on;
// HOW FAR the pointed spot is (world units from the camera's near point),
// from the game cursor's ray, and when it was last measured (steady clock
// ticks): the cursor's size in play (THE SIZE above). Written by the ray
// wrapper (game thread), read by the overlay.
std::atomic<float> g_aim_distance{0.0f};
// NO PICKUPS WHILE HIDDEN (playtest, 2026-12-09): the cursor drew this frame
// (awake, not faded out, allowed to show). While it doesn't (asleep after the
// mouse stopped, a controller press, death, a cutscene), the game cursor's
// mojo vacuum is parked out of the world (the ray wrapper below), so nothing
// is picked up by a pointer nobody sees. Written by the overlay (UI thread).
std::atomic<bool> g_drawn{false};
std::atomic<int64_t> g_aim_when{0};

uint32_t Read32(uint32_t a) {
  const uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

// Is player p playing on the keyboard and mouse right now? Player 1 always
// has the keyboard and may also have a controller (players_setup.h): the
// device used LAST decides, as for the button pictures (prompt_icons.h
// KeysLookFor). Another player the keyboard answers for has
// no other device.
bool OnKeyboardNow(int p) { return p != 0 || prompt_icons::KeysLookFor(0); }

// The player the keyboard plays as, if they're on foot in a level and the
// keyboard is their device right now; else -1 (2026-10-30: player 1 on a
// controller, or not in the game, has no in-play cursor).
int KeyboardPlayerOnFoot() {
  const kbm::PlayerAssignment* players = kbm::PlayerAssignment::Get();
  if (!players) return -1;
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (players->KeyboardAnswersFor(uint32_t(p)) && Read32(kCoOpState + 4 * p) == 2 && OnKeyboardNow(p)) return p;
  }
  return -1;
}


// GONE WHILE THE PLAYER CAN'T PLAY (Wii footage, 2026-12-09): the cursor
// vanished at once, no fade, the moment Crash died, and came back as he
// beamed back in; and at the cut into a cutscene, back two frames after
// play resumed. Dead = no hitpoints left (CDamageableBehaviour +64, read for
// the F5 menu's copy every frame: cheats.h PlayerInfo): from the killing
// blow, through the death animation, until the respawn refills them; or the
// game object's alive byte +36 + player at 0 (more_players.cpp,
// CRequirementActorIsDead sub_822A01E8 reads it; tested: it is 0 only for
// ~1 s at the END of the death, so hitpoints are the main test); a
// cutscene = the front end in its cutscene / camera-shot states 517..729
// (Frontend.bfig, as split_screen.cpp's InCinematic).
constexpr uint32_t kGameObject = 0x825B0008;  // sub_82270608's singleton
constexpr uint32_t kGameObjectAlive = 36;     // byte per player: 0 = dead
bool PlayingNow(int p) {
  const uint8_t alive = *rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(kGameObject + kGameObjectAlive + p);
  const int32_t state = fight_tree::CurrentFrontEnd().state;
  const cheats::PlayerInfo info = cheats::GetSnapshot().players[p];
  const bool no_hitpoints = info.max_hitpoints > 0 && info.hitpoints <= 0;
  return alive != 0 && !no_hitpoints && !(state >= 517 && state <= 729);
}

// Should the cursor show (game thread)? In MENUS always, whatever Mouse Aiming
// says (on the Wii the menus are pointed at with the same cursor): the front
// end, and in a level any of the game's menus on screen (pause, totem, save
// list...). In PLAY only in crosshair mode, only for the keyboard's player
// ON FOOT and playing on the keyboard right now: not as a mask (they aim:
// the reticle shows, the Wii version hid its cursor then), not while out of
// the game, not while player 1 plays on a controller (2026-10-30, playtest:
// the cursor floated over play for nobody); back as soon as the keyboard or
// mouse is used again. Never while our own ImGui windows (F6 Controls, F5
// cheats) want the pointer.
bool ShouldShow() {
  const bool menu = !more_players::InPlay() || menu_input::MenuOnScreen();
  // THE FREE CAMERA (2027-01-01): the mouse turns the view in play then, so
  // there is no cursor and no mojo pull; menus have it as always.
  if (!menu && free_look::MouseTurns()) return false;
  if ((!menu && mouse_reticle::Mode() != 2) || g_imgui_mouse.load() || g_imgui_window.load() ||
      (menu && mouse_menus::MouseBlocked())) {  // another player's menu: the mouse does nothing there
    return false;
  }
  const kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get();
  const kbm::PlayerAssignment* players = kbm::PlayerAssignment::Get();
  if (!driver || driver->menu_open() || !players) return false;
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (!players->KeyboardAnswersFor(uint32_t(p))) continue;
    // Menus (the pause menu's Join Game included): always. In play: the
    // keyboard's player on foot (2) on the keyboard; not joined (0), a mask
    // (or getting there), or on a controller = none.
    if (menu) return true;
    return Read32(kCoOpState + 4 * p) == 2 && OnKeyboardNow(p) && PlayingNow(p);
  }
  return false;
}

void OnFrameEnd(void*) {
  const bool show = ShouldShow();
  g_show.store(show);
  g_in_menu.store(!more_players::InPlay() || menu_input::MenuOnScreen());
  // Whose controller presses put the cursor to sleep: the socket the keyboard
  // answers for (player 1 normally; outside play every device is socket 0).
  int socket = 0;
  if (const kbm::PlayerAssignment* players = kbm::PlayerAssignment::Get()) {
    socket = -1;
    for (int p = 0; p < kMaxPlayers && socket < 0; ++p) {
      if (players->KeyboardAnswersFor(uint32_t(p))) socket = p;
    }
    if (socket < 0 || !more_players::InPlay()) socket = 0;
  }
  g_keyboard_socket.store(socket);
  {
    float x0 = 0, y0 = 0, x1 = 1, y1 = 1;
    const bool held = !g_in_menu.load() && split_screen::On() && split_screen::ViewOnGameScreen(socket, x0, y0, x1, y1);
    g_view_x0.store(x0), g_view_y0.store(y0), g_view_x1.store(x1), g_view_y1.store(y1);
    g_view_held.store(held);
  }
  // The system pointer's rule (keyboard_mouse.h SetPointerRule): shown while
  // an ImGui window of ours is open, hidden in play (whatever Mouse Aiming
  // says: Off had it back with every move), and hidden in a menu the mouse
  // doesn't work in (another player's: mouse_menus MouseBlocked). The cursor
  // hides there too; the system pointer took its place (2026-10-30, playtest:
  // player 1 out, player 2 paused = the plain pointer over player 2's menu).
  if (kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get()) {
    const bool menu = !more_players::InPlay() || menu_input::MenuOnScreen();
    const bool hide = !menu || mouse_menus::MouseBlocked();
    driver->SetPointerRule(g_imgui_window.load(), hide);
    // ... and locked to the window while it turns the free camera (let go in
    // every menu and for our own windows).
    driver->SetMouseLook(!menu && !g_imgui_window.load() && !driver->menu_open() && free_look::MouseTurns());
  }
  // The cursor stands in for the system pointer: hidden while it shows (it
  // comes back ~0.2 s after the last frame that asked, keyboard_mouse.h).
  if (show) {
    if (kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get()) driver->HidePointerWhileAiming();
  }
}

// The pick's shape (THE LOOK, above), measured once: its line's widest width
// centre to centre (`across`) and its box, in shape units. The picture is a
// square centred on that box (the footage's pointed spot = the box's middle:
// the trail's copies shrink around it), reaching kGlowEnd x across beyond
// the line on every side. `frac` = across / the square's side: a picture
// drawn `s` pixels square shows a cursor s x frac across.
struct PickShape {
  float across = 1, cx = 0, cy = 0, half = 1, frac = 0.5f;
};
// Signed distance (about) to the line's centre: the Reuleaux triangle = the
// intersection of three discs (radius = its side, each centred on a corner),
// so the largest of the three "distance to that circle" values; minus
// kPickRound = the rounded outline.
float PickLine(float x, float y) {
  const float a = kPickCorner, side = kPickCorner * std::sqrt(3.0f), h = a * std::sqrt(3.0f) / 2;
  const float corners[3][2] = {{0.0f, a}, {-h, -a / 2}, {h, -a / 2}};  // y down: corner 0 = bottom
  float outline = -1e9f;
  for (const auto& c : corners) outline = std::max(outline, std::hypot(x - c[0], y - c[1]) - side);
  return outline - kPickRound;
}
const PickShape& Shape() {
  static const PickShape shape = [] {
    PickShape s;
    constexpr int n = 1200;
    constexpr float range = 1.5f, step = 2 * range / n;
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, widest = 0;
    for (int j = 0; j <= n; ++j) {
      const float y = -range + j * step;
      float rx0 = 1e9f, rx1 = -1e9f;
      for (int i = 0; i <= n; ++i) {
        const float x = -range + i * step;
        if (std::fabs(PickLine(x, y)) > step * 0.75f) continue;  // on the line's centre
        rx0 = std::min(rx0, x), rx1 = std::max(rx1, x);
      }
      if (rx1 < rx0) continue;
      widest = std::max(widest, rx1 - rx0);
      x0 = std::min(x0, rx0), x1 = std::max(x1, rx1), y0 = std::min(y0, y), y1 = std::max(y1, y);
    }
    s.across = widest;
    s.cx = (x0 + x1) / 2, s.cy = (y0 + y1) / 2;
    s.half = std::max(x1 - x0, y1 - y0) / 2 + kGlowEnd * widest;
    s.frac = widest / (2 * s.half);
    return s;
  }();
  return shape;
}

// The pick as straight-alpha RGBA, `n` texels square (made at each size it
// is drawn from, so small ones stay clean: no mip maps needed). t = distance
// from the line's centre in units of `across`: white within kWhiteTo, cyan
// by kWhiteTo + kWhiteFade; solid within kSolidTo, then the glow's curve,
// cut softly at kGlowEnd. The square's border texels stay empty (clamped
// sampling at the quad's edges).
std::vector<uint8_t> MakePickRgba(int n) {
  const PickShape& s = Shape();
  std::vector<uint8_t> rgba(size_t(n) * n * 4, 0);
  for (int py = 0; py < n; ++py) {
    for (int px = 0; px < n; ++px) {
      const float x = s.cx + ((px + 0.5f) / n * 2 - 1) * s.half;
      const float y = s.cy + ((py + 0.5f) / n * 2 - 1) * s.half;
      const float t = std::fabs(PickLine(x, y)) / s.across;
      const float white = std::clamp(1.0f - (t - kWhiteTo) / kWhiteFade, 0.0f, 1.0f);
      const float g = std::max(t - kSolidTo, 0.0f) / kGlowWidth;
      const float alpha = std::exp(-g * g) * std::clamp((kGlowEnd - t) / 0.06f, 0.0f, 1.0f);
      uint8_t* o = &rgba[(size_t(py) * n + px) * 4];
      for (int i = 0; i < 3; ++i) o[i] = uint8_t(kCoreColour[i] * white + kEdgeColour[i] * (1 - white) + 0.5f);
      o[3] = uint8_t(alpha * 255 + 0.5f);
    }
  }
  return rgba;
}

// Is one of our interactive ImGui windows open? Asked while drawing: a window
// counts if it was shown last frame or is shown this one (the dialogs draw in
// turn, so ones after ours haven't begun yet). Skipped: windows that take no
// input (NoMouseInputs: banners, toasts, the build stamp), children,
// tooltips, and ImGui's own fallback window "Debug##Default" (begun by every
// frame, shown only if something draws outside a window).
bool InteractiveWindowOpen() {
  const ImGuiContext* g = ImGui::GetCurrentContext();
  if (!g) return false;
  for (const ImGuiWindow* w : g->Windows) {
    if (!(w->Active || w->WasActive) || w->Hidden) continue;
    if (w->Flags & (ImGuiWindowFlags_NoMouseInputs | ImGuiWindowFlags_ChildWindow |
                    ImGuiWindowFlags_Tooltip)) {
      continue;
    }
    if (w->IsFallbackWindow) continue;
    return true;
  }
  return false;
}

// --- THE TRAIL (both ways of drawing) -------------------------------------------
// One copy: a spot on the screen and its size (pixels).
struct Copy {
  float x = 0, y = 0;
  float across = 0;
  Clock::time_point when{};
};
// THE SIZE, EASED (2026-12-26): a critically damped spring on the size's
// logarithm (growing and shrinking feel alike): it starts gently, settles gently,
// never overshoots, and a wall touched for a few frames hardly shows. The same
// at any frame rate (the exact solution, not a step).
class SizeEase {
 public:
  void Reset() { size_ = 0; }
  float Step(Clock::time_point now, float target) {
    const float to = std::log(std::max(target, 1.0f));
    const float dt = std::chrono::duration<float>(now - last_).count();
    last_ = now;
    if (size_ <= 0 || dt > 0.5f) {  // (just appeared: at its size at once)
      size_ = to, speed_ = 0;
      return std::exp(size_);
    }
    const float w = 2.0f / kSizeSeconds, away = size_ - to;
    const float b = speed_ + w * away, fall = std::exp(-w * dt);
    size_ = to + (away + b * dt) * fall;
    speed_ = (speed_ - w * b * dt) * fall;
    return std::exp(size_);
  }

 private:
  float size_ = 0, speed_ = 0;  // log of the pixels (0 = not shown yet), and per second
  Clock::time_point last_{};
};
// THE TRAIL (above): Step once per drawn frame with where the cursor is; a
// copy is left there every kTrailEvery (by the clock). ForEach hands each
// live copy, oldest first, with its size factor and strength.
class Trail {
 public:
  void Clear() {
    copies_.clear();
    last_ = {};
  }
  void Step(Clock::time_point now, Copy here) {
    if (last_.time_since_epoch().count() == 0 || now - last_ > kTrailEvery * 3) {
      last_ = now;  // (re)starting: the next copy a step from now
      return;
    }
    if (now - last_ < kTrailEvery) return;
    last_ += kTrailEvery;
    here.when = now;
    copies_.push_back(here);
  }
  template <typename F>
  void ForEach(Clock::time_point now, F&& f) {
    const float life = std::chrono::duration<float>(kTrailLife).count();
    while (!copies_.empty() && std::chrono::duration<float>(now - copies_.front().when).count() >= life) {
      copies_.pop_front();
    }
    for (const Copy& c : copies_) {
      const float k = std::clamp(std::chrono::duration<float>(now - c.when).count() / life, 0.0f, 1.0f);
      const float scale = kTrailStart + (kTrailEnd - kTrailStart) * k;
      const float strength = kTrailAlpha * (k < kTrailHold ? 1.0f : (1.0f - k) / (1.0f - kTrailHold));
      f(c, scale, strength);
    }
  }

 private:
  std::deque<Copy> copies_;
  Clock::time_point last_{};
};

// --- IN THE GAME'S PICTURE (round 4, 2026-12-19) ---------------------------------
// The cursor as a thing in the game's own frame: a few quads drawn with the
// game's simple material (texture x vertex colour, alpha blended) right
// before the finished picture is copied out (native/recorder.h
// AddBeforeFrontbuffer: over the HUD and menus, like a pointer), so it is in
// F10 photos and everything the renderer does. It stands at the pointer. In PLAY
// its size is that of an object kWorldAcross world units across at the spot the
// game cursor's ray hit, seen by the frame's own camera (camera_motion.h
// CurrentCamera), within limits and eased (THE SIZE, above); in MENUS (no world)
// kMenuAcross. Only while the native renderer's picture is in
// the main window and not in split screen (the views have their own
// cameras): otherwise the overlay draws it as before.
//
// Its picture lives in GUEST memory as an ordinary texture (k_8_8_8_8,
// linear, no byte swap), so the renderer's texture cache reads it like the
// game's own: at 3 sizes (kGuestTexels), each drawn analytically
// (MakePickRgba), the smallest one at least as big as the quad is drawn.
constexpr int kOverlayTexels = 128;
constexpr int kGuestTexels[3] = {32, 64, 128};
struct GuestPick {
  bool ready = false;
  native::GuestTexture texture;
};
GuestPick g_guest_picks[3];
bool g_guest_failed = false;

bool GuestPicksReady() {
  if (g_guest_picks[2].ready) return true;
  if (g_guest_failed) return false;
  for (int i = 0; i < 3; ++i) {
    const int n = kGuestTexels[i];
    GuestPick& pick = g_guest_picks[i];
    if (!native::MakeGuestPicture(uint32_t(n), uint32_t(n), MakePickRgba(n).data(), &pick.texture)) {
      g_guest_failed = true;
      REXLOG_WARN("Wii cursor: no guest memory for the in-game cursor's picture; the overlay draws it");
      return false;
    }
    pick.ready = true;
  }
  REXLOG_INFO("Wii cursor: in-game picture ready ({} / {} / {} texels)", kGuestTexels[0], kGuestTexels[1],
              kGuestTexels[2]);
  return true;
}

// The pointed spot in the world (the game cursor's ray, its wrapper below)
// and when it was measured; read by DrawInGame.
std::atomic<float> g_aim_x{0}, g_aim_y{0}, g_aim_z{0};
Trail g_game_trail;  // game thread
SizeEase g_game_size;  // the same
// When the cursor was last drawn in the game's picture (steady clock
// ticks): the overlay stays away for kInGameFresh after it.
std::atomic<int64_t> g_in_game_when{0};
constexpr auto kInGameFresh = std::chrono::milliseconds(150);
// The overlay's strength this frame (awake, fading: CursorDialog), 0 =
// hidden; the in-game cursor draws with it.
std::atomic<float> g_alpha{0.0f};

// A world spot -> surface pixels + pixels per world unit there (for a thing
// facing the camera): false if behind the camera. vp column-major, D3D clip
// (y up). Pixels per unit = (height / 2) x |d ndc_y / d world| along the
// steepest world direction: |row1 - ndc_y row3| / w.
bool Project(const float vp[16], float x, float y, float z, float sw, float sh, float& sx, float& sy, float& per_unit) {
  float c[4];
  for (int r = 0; r < 4; ++r) c[r] = vp[r] * x + vp[4 + r] * y + vp[8 + r] * z + vp[12 + r];
  if (!(c[3] > 1e-4f)) return false;
  const float nx = c[0] / c[3], ny = c[1] / c[3];
  sx = (nx + 1.0f) * 0.5f * sw;
  sy = (1.0f - ny) * 0.5f * sh;
  const float gx = vp[1] - ny * vp[3], gy = vp[5] - ny * vp[7], gz = vp[9] - ny * vp[11];
  per_unit = std::sqrt(gx * gx + gy * gy + gz * gz) / c[3] * 0.5f * sh;
  return std::isfinite(sx) && std::isfinite(sy) && std::isfinite(per_unit);
}

// recorder::AddBeforeFrontbuffer's callback (game thread, once per recorded
// frame): the trail's copies, then the cursor.
void DrawInGame(uint8_t* base, uint32_t surface_width, uint32_t surface_height) {
  (void)base;
  const float alpha = g_alpha.load();
  const kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get();
  float px = 0, py = 0;
  uint32_t moves = 0;
  if (alpha <= 0 || !native::MainWindowShowsNative() || split_screen::On() || !driver ||
      !driver->Pointer(&px, &py, &moves) || !GuestPicksReady()) {
    g_game_trail.Clear();
    g_game_size.Reset();
    return;
  }
  const Clock::time_point now = Clock::now();
  g_in_game_when.store(now.time_since_epoch().count());
  // (Square pixels: the game's 4:3 mode shows its buffer 3/4 as wide, and squashed
  // the cursor with it.)
  const float sh = float(surface_height), sw = widescreen::SquareWidth(float(surface_width), sh);
  const float unit = sh / 720.0f;

  // Its size: the pointed spot's in the world (play, while the game's cursor
  // measures it and the frame has a camera), else the menus'.
  const int64_t when = g_aim_when.load();
  const bool fresh = when != 0 && now.time_since_epoch().count() - when <
                                      std::chrono::duration_cast<Clock::duration>(kAimFresh).count();
  float vp[16];
  const bool camera = !g_in_menu.load() && fresh && native::camera_motion::CurrentCamera(vp);
  float sx = 0, sy = 0, per_unit = 0;
  float wanted = kMenuAcross;  // 720p px
  if (camera && Project(vp, g_aim_x.load(), g_aim_y.load(), g_aim_z.load(), sw, sh, sx, sy, per_unit)) {
    wanted = std::clamp(kWorldAcross * per_unit / unit, kMinAcross, kMaxAcross);
  } else if (fresh && !g_in_menu.load()) {
    const float distance = g_aim_distance.load();
    if (distance > 0) wanted = std::clamp(kAcrossAtUnit / distance, kMinAcross, kMaxAcross);
  }
  // The pointer: 0..1 over the game's screen (its middle part of a wide
  // picture, widescreen.h), the surface = the whole picture.
  const float fx = 0.5f + (px - 0.5f) / widescreen::Wide();
  const Copy here{fx * sw, py * sh, g_game_size.Step(now, wanted) * unit};
  g_game_trail.Step(now, here);

  // CALIBRATION (debug_wii_cursor_trace): the ray's distance and the size it
  // came out, to compare with the footage (findings/47 s.13).
  if (REXCVAR_GET(debug_wii_cursor_trace) && per_unit > 0) {
    static Clock::time_point last{};
    if (now - last > std::chrono::milliseconds(500)) {
      last = now;
      REXLOG_INFO("Wii cursor: in game at ({:.1f} {:.1f}) px, its spot at ({:.1f} {:.1f}), ray {:.1f} units, {:.1f} px across at 720p, drawn {:.1f}",
                  here.x, here.y, sx, sy, g_aim_distance.load(), kWorldAcross * per_unit / unit, here.across / unit);
    }
  }

  // The quads: pixels -> D3D clip (y up), column-major.
  native::DrawCommand d;
  d.material = native::Material::kSimple;
  d.topology = native::Topology::kTriangleList;
  d.layout.stride = 24;  // position 3 floats, colour (D3DCOLOR), uv 2 floats
  d.layout.colour = 12;
  d.layout.uv = 16;
  std::fill(std::begin(d.mvp), std::end(d.mvp), 0.0f);
  d.mvp[0] = 2.0f / sw;
  d.mvp[5] = -2.0f / sh;
  d.mvp[10] = 1.0f;
  d.mvp[12] = -1.0f;
  d.mvp[13] = 1.0f;
  d.mvp[15] = 1.0f;
  d.textured = true;
  d.blend = native::Blend{true, 0, 6, 7};  // src alpha, 1 - src alpha
  d.colour_mask = 0x7;
  d.texture_sampler.address_u = d.texture_sampler.address_v = 2;  // clamp to edge
  d.texture_sampler.linear = d.texture_sampler.min_linear = true;
  const float frac = Shape().frac;
  auto quad = [&](const Copy& c, float scale, float a, const uint8_t rgb[3]) {
    const float cx = c.x, cy = c.y;
    const float side = c.across * scale / frac, r = side * 0.5f;
    if (!(r > 0.25f) || r > sh) return;
    // The smallest picture at least 1.5 x the drawn size (render scale up to 1.5x without blur).
    int t = 0;
    while (t < 2 && float(kGuestTexels[t]) < side * 1.5f) ++t;
    d.texture = g_guest_picks[t].texture;
    const uint32_t colour = uint32_t(std::clamp(a, 0.0f, 1.0f) * 255 + 0.5f) << 24 | uint32_t(rgb[0]) << 16 |
                            uint32_t(rgb[1]) << 8 | rgb[2];
    const float corners[6][4] = {{-1, -1, 0, 0}, {1, -1, 1, 0}, {1, 1, 1, 1},
                                 {-1, -1, 0, 0}, {1, 1, 1, 1}, {-1, 1, 0, 1}};
    uint32_t words[6 * 6];
    for (int v = 0; v < 6; ++v) {
      const float p[3] = {cx + corners[v][0] * r, cy + corners[v][1] * r, 0.5f};
      std::memcpy(&words[v * 6], p, 12);
      words[v * 6 + 3] = colour;
      std::memcpy(&words[v * 6 + 4], &corners[v][2], 8);
    }
    native::recorder::AddOwnDraw(d, words, 6);
  };
  static constexpr uint8_t kWhite[3] = {255, 255, 255};
  g_game_trail.ForEach(now, [&](const Copy& c, float scale, float a) { quad(c, scale, a * alpha, kTrailTint); });
  quad(here, 1.0f, alpha, kWhite);
}

class CursorDialog : public rex::ui::ImGuiDialog {
 public:
  CursorDialog(rex::ui::ImGuiDrawer* drawer, rex::ui::ImmediateDrawer* immediate)
      : ImGuiDialog(drawer), immediate_(immediate) {}

  // The window repaints with every game frame anyway.
  bool WantsContinuousRepaint() const override { return false; }

 protected:
  void OnDraw(ImGuiIO& io) override {
    const Clock::time_point now = Clock::now();
    g_imgui_mouse.store(io.WantCaptureMouse);
    g_imgui_window.store(InteractiveWindowOpen());
    const kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get();
    float px = 0, py = 0;
    uint32_t moves = 0;
    const bool pointer = driver && driver->Pointer(&px, &py, &moves);

    // AWAKE OR ASLEEP: a mouse move wakes it (the first count seen is only
    // remembered: asleep from the start, so a controller player never sees
    // it); a controller press after the last move puts it to sleep at once;
    // no move for the chosen time fades it out. Moves are followed while it
    // isn't shown too (a move in play wakes it in the pause menu after).
    if (pointer) {
      if (!seen_moves_) {
        seen_moves_ = true;
        last_moves_ = moves;
      } else if (moves != last_moves_) {
        last_moves_ = moves;
        last_move_ = now;
        awake_ = true;
      }
    }
    if (awake_ && prompt_icons::PadActivity(g_keyboard_socket.load()) > last_move_.time_since_epoch().count()) {
      awake_ = false;
    }
    float alpha = awake_ ? 1.0f : 0.0f;
    const int fade_ms = kFadeAfterMs[std::clamp(int(REXCVAR_GET(wii_cursor_fade)), 0, 3)];
    if (awake_ && fade_ms > 0) {
      const float idle = std::chrono::duration<float>(now - last_move_).count() - fade_ms / 1000.0f;
      if (idle > 0) alpha = std::max(0.0f, 1.0f - idle / kFadeSeconds);
      if (alpha <= 0) awake_ = false;
    }
    const bool drawn = g_show.load() && pointer && alpha > 0 && TextureReady();
    g_drawn.store(drawn);
    g_alpha.store(drawn ? alpha : 0.0f);
    // In the game's picture this frame (DrawInGame, the native renderer's main
    // window): the overlay steps aside; it stays the way for the emulated
    // picture, split screen and dual mode.
    const bool in_game = now.time_since_epoch().count() - g_in_game_when.load() <
                         std::chrono::duration_cast<Clock::duration>(kInGameFresh).count();
    if (!drawn || in_game) {
      trail_.Clear();
      size_.Reset();
      return;
    }

    // The game's 16:9 screen in the window (the presenter's fit; in a
    // WIDESCREEN picture its middle part, native/widescreen.h), and one pixel
    // of its 720p.
    const float window_w = io.DisplaySize.x, window_h = io.DisplaySize.y;
    if (window_w <= 0 || window_h <= 0) return;
    const widescreen::Rect game = widescreen::Game(window_w, window_h);
    const float unit = game.h / 720.0f;
    if (!g_in_menu.load() && g_view_held.load()) {  // split screen, in play: held in its view (above)
      // by the pointer's movement, the same spot the reticle uses (no sticky
      // edges: split_screen.h HoldInView)
      float hx = px, hy = py;
      split_screen::HoldInView(g_keyboard_socket.load(), g_view_x0.load(), g_view_y0.load(), g_view_x1.load(),
                               g_view_y1.load(), px, py, hx, hy);
      px = hx, py = hy;
    }
    const float x = game.x + px * game.w, y = game.y + py * game.h;

    // THE SIZE (above): from the pointed spot's distance while the game's
    // cursor measures it (play, crosshair mode), else the menu size; eased.
    float across = kMenuAcross;
    const int64_t when = g_aim_when.load();
    const bool fresh = when != 0 && now.time_since_epoch().count() - when <
                                        std::chrono::duration_cast<Clock::duration>(kAimFresh).count();
    if (fresh && !g_in_menu.load()) {
      const float distance = g_aim_distance.load();
      if (distance > 0) across = std::clamp(kAcrossAtUnit / distance, kMinAcross, kMaxAcross);
    }
    across = size_.Step(now, across) * unit;

    // THE TRAIL (above), in window pixels.
    trail_.Step(now, Copy{x, y, across});
    ImDrawList* list = ImGui::GetForegroundDrawList();
    const ImTextureID id = ImTextureID(reinterpret_cast<uintptr_t>(texture_.get()));
    const float frac = Shape().frac;
    auto pick = [&](float cx, float cy, float a_across, float a, const uint8_t rgb[3]) {
      const float r = a_across / frac * 0.5f;
      const ImU32 col = IM_COL32(rgb[0], rgb[1], rgb[2], int(std::clamp(a, 0.0f, 1.0f) * 255 + 0.5f));
      list->AddImage(id, ImVec2(cx - r, cy - r), ImVec2(cx + r, cy + r), ImVec2(0, 0), ImVec2(1, 1), col);
    };
    static constexpr uint8_t kWhite[3] = {255, 255, 255};
    trail_.ForEach(now, [&](const Copy& c, float scale, float a) { pick(c.x, c.y, c.across * scale, a * alpha, kTrailTint); });
    pick(x, y, across, alpha, kWhite);
  }

 private:
  // The pick's texture, drawn the first time it's needed (UI thread).
  bool TextureReady() {
    if (texture_) return true;
    if (failed_ || !immediate_) return false;
    const std::vector<uint8_t> rgba = MakePickRgba(kOverlayTexels);
    texture_ = immediate_->CreateTexture(uint32_t(kOverlayTexels), uint32_t(kOverlayTexels),
                                         rex::ui::ImmediateTextureFilter::kLinear, false, rgba.data());
    failed_ = !texture_;
    if (failed_) REXLOG_WARN("Wii cursor: couldn't make the cursor's texture");
    return !failed_;
  }

  rex::ui::ImmediateDrawer* immediate_;
  std::unique_ptr<rex::ui::ImmediateTexture> texture_;
  bool failed_ = false;
  Trail trail_;
  SizeEase size_;
  // Sleeping: the pointer's move counter last seen, when it last changed,
  // and whether the cursor is awake (only the overlay touches these).
  bool seen_moves_ = false;
  uint32_t last_moves_ = 0;
  Clock::time_point last_move_{};
  bool awake_ = false;
};

// The one dialog, kept for the whole session (like fps_overlay's).
CursorDialog* g_dialog = nullptr;

}  // namespace

void Install() {
  pddi::AddFrameEndListener(&OnFrameEnd, nullptr);
  native::recorder::AddBeforeFrontbuffer(&DrawInGame, /*on_top=*/true);
}

void SwitchGameCursors(PPCContext& ctx, uint8_t* base) {
  const bool crosshair = mouse_reticle::Mode() == 2;
  const int keyboard = crosshair && more_players::InPlay() ? KeyboardPlayerOnFoot() : -1;
  const uint32_t want = keyboard >= 0 ? more_players::CharacterOfPlayer(keyboard) : 0;
  for (const auto& [actor, cursor] : g_cursor_of) {
    const bool active = *rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(cursor + kFlagsByte) & kActive;
    const bool on = actor == want;
    if (on == active || (!on && !g_switched_on.count(cursor))) continue;  // (never touch one we didn't switch on)
    const PPCContext saved = ctx;
    ctx.r3.u64 = cursor;
    ctx.r5.u64 = on ? 1 : 0;
    __imp__sub_82102F28(ctx, base);
    ctx = saved;
    if (on) {
      g_switched_on[cursor] = true;
      REXLOG_INFO("Wii cursor: the game's cursor switched on for player {}", keyboard + 1);
    } else {
      g_switched_on.erase(cursor);
      REXLOG_INFO("Wii cursor: the game's cursor switched off");
    }
  }
}

bool GameCursorActive(uint32_t crash) {
  const auto it = g_cursor_of.find(crash);
  return it != g_cursor_of.end() &&
         (*rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(it->second + kFlagsByte) & kActive);
}

void Create(rex::ui::ImGuiDrawer* drawer, rex::ui::ImmediateDrawer* immediate) {
  if (drawer && !g_dialog) g_dialog = new CursorDialog(drawer, immediate);
}

}  // namespace wii_cursor

// --- the game's cursor behaviour ------------------------------------------------

extern "C" REX_FUNC(__imp__sub_8213FEA0);  // CGameplayCursorBehaviour: set up (slot 2: r3 it, r4 its Crash)
extern "C" REX_FUNC(__imp__sub_8213FE40);  // CGameplayCursorBehaviour: destructor body
extern "C" REX_FUNC(__imp__sub_8224C6C0);  // ray through a screen spot (r3 world, r4 spot, r5 query, r6 hit)

extern "C" REX_FUNC(sub_8213FEA0) {
  wii_cursor::g_cursor_of[ctx.r4.u32] = ctx.r3.u32;
  __imp__sub_8213FEA0(ctx, base);
}
extern "C" REX_FUNC(sub_8213FE40) {
  const uint32_t cursor = ctx.r3.u32;
  for (auto it = wii_cursor::g_cursor_of.begin(); it != wii_cursor::g_cursor_of.end();) {
    it = it->second == cursor ? wii_cursor::g_cursor_of.erase(it) : std::next(it);
  }
  wii_cursor::g_switched_on.erase(cursor);
  __imp__sub_8213FE40(ctx, base);
}

// The ray: when the game's cursor casts it (its Update, call at 0x82140120,
// returns to 0x82140124), its answer also says HOW FAR the pointed spot is,
// which sizes the overlay (THE SIZE, above). sub_8224C6C0 (Ghidra): the
// camera unprojects the screen spot into a near point and a UNIT direction;
// the test (sub_8224C7F8) writes the hit's distance along it, in world units,
// to result +0 and returns 1; the spot (+0x10..+0x18) = near + direction x
// that. A miss returns 0 and puts the spot at the query's reach (+0x20, 60
// for the cursor). (Until 2026-12-09 a SECOND ray here looked for targets to
// grow the bubble over: not how the Wii cursor behaved, removed.)
constexpr uint32_t kQueryReach = 0x20;
constexpr uint32_t kResultDistance = 0x00;

// THE "ALL MOJO AT ONCE" BUG (playtest, 2026-10-24): now and then, leaving
// Crash's house, the keyboard player picked up EVERY mojo in the level the
// moment it loaded. Cause: the ray's hit spot (result +16/+20/+24) came back
// NaN. The ray (sub_8224C6C0) unprojects the screen spot with the camera
// (sub_82265C80) into a near and a far point and normalises far - near
// (sub_82424880); while the level loads the camera isn't set up yet (or the
// spot lands on a degenerate one), far - near = 0, and 0 / 0 = NaN. The
// cursor's Update then puts its MOJO_VAC collector there (sub_822515D8: a
// sphere, centre +0x3C, radius +0x48, box +4..+0x18 = centre -/+ radius).
// With a NaN centre the box is NaN, and every "is this mojo outside the
// box?" comparison is false (NaN compares false with everything): each mojo
// in the level counts as inside the vacuum. On the Wii the cursor only ran
// once the scripts switched it on in play; we switch it on as soon as the
// player is on foot, which can be under the loading screen.
// FIX: a hit spot that isn't a finite, sane number is replaced by one far
// below the world (kParked), where the vacuum touches nothing; the next good
// frame puts it back on the pointer.
constexpr uint32_t kResultSpot = 0x10;
constexpr float kSaneRange = 1.0e6f;  // world units; levels are a few thousand across
constexpr float kParked[3] = {0.0f, -1.0e5f, 0.0f};

float ReadFloat(uint8_t* base, uint32_t a) {
  const uint8_t* p = GuestPtr(base, a);
  const uint32_t v = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
void WriteFloat(uint8_t* base, uint32_t a, float f) {
  uint32_t v;
  std::memcpy(&v, &f, 4);
  uint8_t* p = GuestPtr(base, a);
  p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}

// The cursor ray's hit spot is usable (finite and inside kSaneRange); if
// not, it is parked (above) and the event logged (first one, then every
// 300th: a loading screen can produce one per frame).
void KeepSpotSane(uint8_t* base, uint32_t result) {
  bool sane = true;
  for (int i = 0; i < 3; ++i) {
    const float v = ReadFloat(base, result + kResultSpot + 4 * i);
    if (!std::isfinite(v) || std::fabs(v) > kSaneRange) sane = false;
  }
  if (sane) return;
  static uint32_t count = 0;
  if (count++ % 300 == 0) {
    REXLOG_WARN("Wii cursor: aim ray gave a bad spot ({}, {}, {}); mojo vacuum parked (x{})",
                ReadFloat(base, result + kResultSpot), ReadFloat(base, result + kResultSpot + 4),
                ReadFloat(base, result + kResultSpot + 8), count);
  }
  for (int i = 0; i < 3; ++i) WriteFloat(base, result + kResultSpot + 4 * i, kParked[i]);
}

// WHOSE CURSOR (2026-12-25, playtest: the mouse cursor stuck in the lower left
// corner from the moment player 2 became a mask). Every Crash has this
// behaviour, and the game switches a MASK's on by itself: two cursors cast
// their rays each frame, and ours was drawn where the last one pointed, at a
// mask's spot that never moved (0, 0 = that corner). The Update (sub_82140038,
// r4 = its Crash) says whose ray it is; only a player's on foot, which nobody
// but us switches on, tells the mouse cursor where to stand.
uint32_t g_updating_crash = 0;  // game thread
extern "C" REX_FUNC(__imp__sub_82140038);
extern "C" REX_FUNC(sub_82140038) {
  const uint32_t before = g_updating_crash;
  g_updating_crash = ctx.r4.u32;
  __imp__sub_82140038(ctx, base);
  g_updating_crash = before;
}

extern "C" REX_FUNC(sub_8224C6C0) {
  // Online: a mask's aim cast goes through the owner's WORLD segment (net/aim_sync.h).
  if (net::aim_sync::HandleAimRay(ctx, base)) return;
  const bool cursor = uint32_t(ctx.lr) == 0x82140124;
  const uint32_t query = ctx.r5.u32, cursor_result = ctx.r6.u32;
  int owner = -1;  // whose cursor (0-3)
  if (cursor) {
    for (int p = 0; p < 4 && owner < 0; ++p) {
      if (g_updating_crash && more_players::CharacterOfPlayer(p) == g_updating_crash) owner = p;
    }
  }
  // (On foot = co-op state 2: only the mouse cursor's is ever on there.)
  const bool ours = owner < 0 || wii_cursor::Read32(wii_cursor::kCoOpState + 4 * uint32_t(owner)) == 2;
  {
    // Split screen: the ray goes through its player's own view
    // camera and lens (split_screen::AimCamera), like their reticle's aim.
    split_screen::AimCamera aim(base, owner);
    __imp__sub_8224C6C0(ctx, base);
  }
  if (!cursor) return;
  KeepSpotSane(base, cursor_result);  // before the Update places its vacuum there
  if (!ours) {
    // A partner's (a mask's): the game's own, but it picks nothing up while its
    // reticle is hidden for not being used (players/reticle_idle.h).
    if (reticle_idle::Idle(owner)) {
      for (int i = 0; i < 3; ++i) WriteFloat(base, cursor_result + kResultSpot + 4 * i, kParked[i]);
    }
    return;
  }
  const bool hit = (ctx.r3.u32 & 0xFF) != 0;
  const float distance = ReadFloat(base, hit ? cursor_result + kResultDistance : query + kQueryReach);
  if (std::isfinite(distance) && distance > 0.0f) {
    wii_cursor::g_aim_x.store(ReadFloat(base, cursor_result + kResultSpot));
    wii_cursor::g_aim_y.store(ReadFloat(base, cursor_result + kResultSpot + 4));
    wii_cursor::g_aim_z.store(ReadFloat(base, cursor_result + kResultSpot + 8));
    wii_cursor::g_aim_distance.store(distance);
    wii_cursor::g_aim_when.store(std::chrono::steady_clock::now().time_since_epoch().count());
  }
  // Hidden cursor = no pickups (g_drawn above): the spot the Update puts its
  // vacuum on is parked where it touches nothing, as for a bad spot.
  const bool drawn = wii_cursor::g_drawn.load();
  static bool was_drawn = true;
  if (drawn != was_drawn) {  // one line per change (log: when pickups stopped / started)
    was_drawn = drawn;
    REXLOG_INFO("Wii cursor: mojo pull {} (cursor {})", drawn ? "on" : "paused", drawn ? "shown" : "hidden");
  }
  if (!drawn) {
    for (int i = 0; i < 3; ++i) WriteFloat(base, cursor_result + kResultSpot + 4 * i, kParked[i]);
  }
}
