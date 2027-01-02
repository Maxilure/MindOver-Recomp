// =============================================================================
// SPLIT SCREEN, the game side (see split_screen.h for the whole picture).
//
// How it was found (2026-11-21): a PDDI frame trace (findings/08 tracer) shows
// xnContext::BeginFrame, then the camera set-up from 0x822B3A58 / 0x822B3F18
// and the whole scene + post effects called from functions 0x822Bxxxx. The
// set-up's caller is sub_822B37D0 = CRenderManager vtable 0x8204195C slot 10
// (tools/rtti_vtables.py). Ghidra (tools/ghidra_decompile.sh) reads it as:
//   +0x230 += f1 (time step); draws only once that reaches 0.5 (warm-up);
//   camera = *(this + 0x1BC): near 0.5 / far 1000, sub_822B3ED8 sets it up;
//   then the scene (reflection, shadows, world, characters, water,
//   particles...) and the post effects; f1 also drives animated parts
//   (sub_822C2720(f1, ...), sub_822B4568(f1, ...)) -> extra views get f1 = 0.
//
// CAMERAS (2026-11-21): each player's own = the game's one-player volume
// camera run once per player per frame (the volume camera's wrapper at the
// end of this file; its state swapped per player), with every player's
// interest answering that player (coop_camera.cpp). The co-op camera stands
// aside. Fallback when a player has no camera yet: the game's camera shifted
// to them.
// =============================================================================

#include "split_screen.h"
#include "../gameplay/talk_skip.h"
#include "../guest_memory.h"

#include <cmath>
#include <chrono>
#include <set>
#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <optional>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../data/fight_tree.h"
#include "../input/prompt_icons.h"
#include "../input_record.h"
#include "../debug/guest_stack.h"
#include "../native/recorder.h"
#include "../native/seen_scenery.h"
#include "../native/widescreen.h"
#include "coop_camera.h"
#include "free_look.h"
#include "more_players.h"
#include "../system/game_memory.h"
#include "../system/guest_pool.h"
#include "../net/state_sync.h"
#include "../net/objective_sync.h"
#include "../net/world_sync.h"
#include "../debug/memory_survey.h"

REXCVAR_DECLARE(bool, coop_camera);  // players/coop_camera.cpp

REXCVAR_DEFINE_BOOL(debug_split_camera_trace, false, "CrashMoM",
                    "Debug: log every player's split-screen camera every frame");

REXCVAR_DEFINE_BOOL(debug_split_port_jump_hold, false, "CrashMoM",
                    "Split screen: the port's own jump hold for players 2-4 (old; the game's own hold works per player now)");
REXCVAR_DEFINE_BOOL(debug_camera_outside_trace, false, "CrashMoM",
                    "Split screen research: log what changes the volume camera between its per-player runs");
REXCVAR_DEFINE_BOOL(debug_split_fade_trace, false, "CrashMoM",
                    "Split screen research: log objects whose distance fade jumps between walks");
REXCVAR_DEFINE_BOOL(debug_split_zone_trace, false, "CrashMoM", "Split screen research: log zone state changes");
REXCVAR_DEFINE_BOOL(split_screen_actor_cameras, false, "CrashMoM",
                    "Split screen: enemies and props update with the camera of the view nearest to them (off = player 1's; "
                    "off by default: measured, it changed player 1's own climb slightly, findings/70 s.24.3)");
REXCVAR_DEFINE_BOOL(debug_split_sound_trace, false, "CrashMoM",
                    "Split screen research: log each sound's mix per view (volume, pan) and every view's ears once a second");
REXCVAR_DEFINE_BOOL(debug_split_buried_trace, false, "CrashMoM",
                    "Debug: log the buried objects' fades (split screen, list +0x7C of every zone) whenever one "
                    "jumps, per view: the hunt for orbs fading out and in at a pickup (2026-12-04)");
REXCVAR_DEFINE_BOOL(split_screen, false, "CrashMoM",
                    "Split screen (native renderer only): one view per player in game (2 = halves, "
                    "3 = two on top and one in the middle below, 4 = quarters)");
// A LITTLE MORE ROOM IN THE HALVES (2026-11-22, playtest: "zoom the camera out
// slightly, give them some space"). A half shows the MIDDLE half of a 16:9
// picture: the same height as alone, half the width, so it feels close. Each
// half is drawn with its lens widened by this much (tan of half the field of
// view times it; the setting is the camera settings' +4, the field of view in
// radians, see THE LENS PER PLAYER). 1 = the game's lens. Quarters show the
// whole picture (smaller) and keep it. 2026-12-03 (a playtest: "it can barely
// be played" in either layout): default 1.15 -> 1.5, up to 2; Options ->
// Gameplay "Two Players Lens" (1 / 1.25 / 1.5 / 1.75), chosen from photos of
// both layouts at each value.
REXCVAR_DEFINE_DOUBLE(split_screen_wider_view, 1.5, "CrashMoM",
                      "Split screen: halves drawn with a wider lens (tan(fov/2) x this; 1 = the game's)")
    .range(1.0, 2.0);
// TWO PLAYERS: SIDE BY SIDE OR TOP AND BOTTOM (2026-12-03, a player's request:
// an option to switch the two-player split). 0 = side by side (each half the
// MIDDLE half of its 16:9 picture's width, full height: the first layout);
// 1 = top and bottom (each half the middle half of its picture's HEIGHT, full
// width: a 32:9 band). Both are crops of the same picture, so the game's lens
// and HUD maths stay the same; the halves' wider lens above applies to both.
// Read once per frame by the world draw (g_layout) so the composed picture,
// the HUD corners and the reticle limits agree within a frame. 3-4 players:
// quarters either way. Options -> Gameplay "Two Players View".
REXCVAR_DEFINE_INT32(split_screen_layout, 0, "CrashMoM",
                     "Split screen with two players: 0 = side by side, 1 = top and bottom")
    .range(0, 1);
REXCVAR_DEFINE_INT32(split_screen_player_one, 0, "CrashMoM",
                     "Split screen: player 1's view: 0 = left / top, 1 = right / bottom (player 2 gets the other)")
    .range(0, 1);
// THREE PLAYERS (2026-12-09, a player's request: "three players: how does
// the third screen look?"): players 1-2 share one row (two quarters), player
// 3 has the other row alone. Until then player 3 was a quarter in the middle
// of the bottom row with black on both sides. Now a choice:
//   0 WIDE (default): player 3's view covers the whole row, a 32:9 band like
//     the top / bottom halves of two players (the middle half of its
//     picture's height, the halves' wider lens);
//   1 BLURRED SIDES: the quarter in the middle, the sides filled with it
//     zoomed, blurred and darkened (the look of the cutscenes' blurred sides,
//     movie_sides.glsl; drawn by the native renderer's present pass);
//   2 BLACK SIDES: the quarter in the middle, black beside it (the first
//     layout).
// split_screen_three_alone: which row player 3's view takes: 0 the bottom
// (players 1-2 on top), 1 the top (players 1-2 at the bottom).
// Options -> Gameplay "Three Players View" / "Third Player's Row".
REXCVAR_DEFINE_INT32(split_screen_three_view, 0, "CrashMoM",
                     "Split screen with three players, the lone view: 0 = wide (whole row), 1 = centred with "
                     "blurred sides, 2 = centred with black sides")
    .range(0, 2);
REXCVAR_DEFINE_INT32(split_screen_three_alone, 0, "CrashMoM",
                     "Split screen with three players: the third player's view on 0 = the bottom row, 1 = the top row")
    .range(0, 1);

namespace split_screen {
namespace {

constexpr uint32_t kCameraOfRenderManager = 0x1BC;  // CRenderManager +0x1BC
// Pure3D VectorCamera (findings/27, cheats/free_camera.cpp).
constexpr uint32_t kVectorCameraVtable = 0x8200BE84;
constexpr uint32_t kPosition = 216, kDirection = 228, kUp = 240;  // 3 floats each
constexpr uint32_t kMatricesCurrent = 208;  // byte: 0 = the getters rebuild them

bool g_extra_view = false;
// This frame's views: how many, and which player each one shows.
int g_view_count = 0;
int g_view_player[4] = {-1, -1, -1, -1};
Layout g_layout;  // this frame's arrangement (split_screen_layout / _three_view / _three_alone)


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

struct Vec {
  float x = 0, y = 0, z = 0;
};

// Where player p's body is (the titan they ride, else their Crash).
bool BodyOf(int p, Vec& at) {
  const uint32_t t = more_players::TitanOfPlayer(p);
  const uint32_t actor = t ? t : more_players::CharacterOfPlayer(p);
  if (!actor) return false;
  const uint32_t matrix = Read32(actor + 44);  // the actor's world matrix (position at +48)
  if (!matrix) return false;
  at = {ReadFloat(matrix + 48), ReadFloat(matrix + 52), ReadFloat(matrix + 56)};
  return std::isfinite(at.x) && std::isfinite(at.y) && std::isfinite(at.z);
}

// The game's renderer context (xnContext, global 0x82571B7C) and the parts of
// it the scene start reads (Ghidra of BeginFrame sub_82431470).
constexpr uint32_t kXnContextGlobal = 0x82571B7C;
constexpr uint32_t kCtxGlobals = 0x88;    // +8 float: the depth clear value side (1 - it)
constexpr uint32_t kCtxDisplay = 0x180;   // xnDisplay
constexpr uint32_t kCtxDevice = 0x190;    // D3D device
constexpr uint32_t kCtxViewport = 0x194;  // D3D viewport (x, y, w, h, ...) set at BeginFrame
constexpr uint32_t kCtxTileRects = 0x454; // the tiling rectangles

// EACH PLAYER'S OWN CAMERA (2026-11-21). The gameplay camera is the volume
// camera, CCameraVolumeBehaviour (vtable 0x8202998C, Update = slot 4
// sub_82106C38). Its whole state lives in its own 0x1FC-byte object (heap
// chunk size 0x200; dumped live, Wumpa Island): target +0xE4, the volume
// +0x108, the zoom +0x128, the camera and look-at points +0x5C / +0x68 and
// their smoothing, the final matrix at +0x1C (rows: right, up, forward,
// position = EXACTLY the render camera's up / direction / position). Its only
// pointers: two lists +0xC4..+0xCC (the interest records, 36 bytes each, in
// an allocation of their own) and +0xD4..+0xDC, and the focus list from
// +0x1EC. So a player's camera = the two number ranges below + the contents
// of their interest records, swapped in around one more run of the update.
constexpr uint32_t kVolumeVtable = 0x8202998C;
constexpr uint32_t kStateA = 0x1C, kStateAEnd = 0xC4;    // matrix .. before the lists
constexpr uint32_t kStateB = 0xE0, kStateBEnd = 0x1EC;   // after the lists .. focus list
constexpr uint32_t kRecordsBegin = 0xC4, kRecordsEnd = 0xC8;
constexpr uint32_t kRecordsRoom = 0xCC;  // the list's capacity end (adds past it are DROPPED: sub_82109850)
constexpr uint32_t kMatrix = 0x1C;
// The transition (+0xA4 time in it, +0xA8 kind: 0 = cut, the smoothers jump;
// +0xAC.. its numbers; set by sub_821091D8 / message 0xF; +0xC0 a byte).
constexpr uint32_t kTransition = 0xA4, kTransitionEnd = 0xC4, kTransitionKind = 0xA8;
struct CameraOf {
  uint32_t behaviour = 0;       // whose state this is (another level = another object)
  bool valid = false;
  uint8_t a[kStateAEnd - kStateA];
  uint8_t b[kStateBEnd - kStateB];
  std::vector<uint8_t> records;  // the interest records' bytes
  float view[9];                 // position, direction, up (the render camera's +216..)
  uint32_t lens[2] = {};         // the camera settings' +4 / +0xC words after this player's run (field of view...)
  bool lens_valid = false;
  uint64_t view_frame = 0;       // the camera frame it was made in
};
CameraOf g_cameras[4];
uint64_t g_camera_frame = 1;  // counts volume camera updates
uint32_t g_settings = 0;      // the camera settings, sub_822C8358() + 16 (THE LENS PER PLAYER, below)
constexpr uint32_t kFocusList = 492;          // volume camera: focus list (2 entries + end pointer at +500)
constexpr uint32_t kGameObject = 0x825B0008;  // the game object (sub_82270608)
constexpr uint32_t kGameFocus = 40;           // its focus player

// THE LENS WORD IS FOR A 4:3 PICTURE (2026-12-29, findings/28 s.15): the camera
// settings' +4 is the horizontal field of view a 4:3 screen would have (0.873
// = 50 degrees); the VectorCamera's +16 is the picture's own (1.113 = 64
// degrees at 16:9): tan(fov / 2) = tan(lens / 2) x aspect / (4 / 3), aspect =
// its +28. Written into +16 as it was, the lens made RunCamera's and
// AimCamera's view a third too narrow. Returns 0 for a word that is no lens.
float FovOfLens(uint32_t lens_word, uint32_t camera) {
  float lens;
  std::memcpy(&lens, &lens_word, 4);  // (Read32's host value of the float's bits)
  if (!std::isfinite(lens) || lens < 0.1f || lens > 2.8f) return 0.0f;
  const float aspect = camera ? ReadFloat(camera + 28) : 0.0f;
  const float wide = aspect > 1.0f && aspect < 4.0f ? aspect / (4.0f / 3.0f) : 4.0f / 3.0f;
  return 2.0f * std::atan(std::tan(0.5f * lens) * wide);
}

void SaveCamera(uint32_t self, CameraOf& c) {
  c.behaviour = self;
  std::memcpy(c.a, Guest(self + kStateA), sizeof(c.a));
  std::memcpy(c.b, Guest(self + kStateB), sizeof(c.b));
  const uint32_t r0 = Read32(self + kRecordsBegin), r1 = Read32(self + kRecordsEnd);
  c.records.assign(Guest(r0), Guest(r0) + (r1 > r0 && r1 - r0 < 0x1000 ? r1 - r0 : 0));
  c.valid = true;
}
// Interest records are 36 bytes, the interest at +4 (players/coop_camera.cpp).
constexpr uint32_t kRecordSize = 36, kRecordInterestAt = 4;
uint64_t g_records_changed = 0;  // (trace: frames where the record list changed)
void LoadCamera(uint32_t self, const CameraOf& c) {
  std::memcpy(Guest(self + kStateA), c.a, sizeof(c.a));
  std::memcpy(Guest(self + kStateB), c.b, sizeof(c.b));
  // The records, MATCHED BY INTEREST (2026-11-22, playtest: "camera jittering
  // when crossing new loaded areas, for both players"). The first version
  // copied them back only when the list had as many records as when saved:
  // a newly loaded area adds interests (its enemies, props), and in that
  // frame every player's camera ran with the records the previous run left
  // (another player's smoothing, jump hold): a jolt in every view. Now each
  // live record gets this player's saved record of the same interest; a new
  // interest keeps what it has (fresh, nobody's yet).
  const uint32_t r0 = Read32(self + kRecordsBegin), r1 = Read32(self + kRecordsEnd);
  if (r1 <= r0 || r1 - r0 >= 0x1000 || (r1 - r0) % kRecordSize) return;
  if (r1 - r0 == c.records.size()) {
    bool same = true;  // the usual case: same interests in the same order
    for (uint32_t k = 0; k < c.records.size() && same; k += kRecordSize) {
      same = std::memcmp(Guest(r0 + k + kRecordInterestAt), c.records.data() + k + kRecordInterestAt, 4) == 0;
    }
    if (same) {
      std::memcpy(Guest(r0), c.records.data(), c.records.size());
      return;
    }
  }
  ++g_records_changed;
  for (uint32_t a = r0; a < r1; a += kRecordSize) {
    for (size_t k = 0; k + kRecordSize <= c.records.size(); k += kRecordSize) {
      if (std::memcmp(Guest(a + kRecordInterestAt), c.records.data() + k + kRecordInterestAt, 4) == 0) {
        std::memcpy(Guest(a), c.records.data() + k, kRecordSize);
        break;
      }
    }
  }
}
void ViewFromMatrix(uint32_t self, CameraOf& c) {
  for (int i = 0; i < 3; ++i) {
    c.view[i] = ReadFloat(self + kMatrix + 48 + 4 * i);     // position (row 3)
    c.view[3 + i] = ReadFloat(self + kMatrix + 32 + 4 * i); // forward (row 2)
    c.view[6 + i] = ReadFloat(self + kMatrix + 16 + 4 * i); // up (row 1)
  }
  c.view_frame = g_camera_frame;
}

// The front end's cutscene / camera-shot states (Frontend.bfig node 517 and
// all under it, 518..729: the per-level groups of nis_* / cam_* states;
// checked with fig_tree.py on the online branch).
bool InCinematic() {
  const int32_t state = fight_tree::CurrentFrontEnd().state;
  return state >= 517 && state <= 729;
}

// THE FULL-SCREEN MENU PAGES (2026-12-25, playtest: at the outfit chest the
// outfits "didn't load or didn't appear"). These front-end states cover the
// whole picture with a page of their own and show no level behind it, some of
// them with a 3D MODEL the menu's own camera looks at: the chest's outfits,
// the tiki face's enemies, the level-up's character. Split screen went on
// drawing one view per player under them: the models were there, but seen
// through each player's camera, wider lens and part of the picture. With two
// players at the chest one outfit stood on player 1's text and the other
// outside the picture; the same page with split_screen off was right. (Found
// with a photo of each, same run, 2026-12-25.) They are one full-screen
// picture, like a cutscene. Node numbers: Frontend.bfig (fig_tree.py).
bool OnMenuPage() {
  const int32_t state = fight_tree::CurrentFrontEnd().state;
  switch (state) {
    case 839:  // the level-up screen (UpgradeScreen)
    case 847:  // the chest (SkinSelectionScreen)
    case 858:  // enemy info: its package loading, then the page
    case 860:
    case 863:  // concept art: loading, then the page
    case 865:
    case 970:  // the minigames' level picker
    case 973:  // game complete
    case 988:  // the television's movies
      return true;
    default:
      return false;
  }
}
}  // namespace

bool DrawingExtraView() { return g_extra_view; }

int g_drawing_player = -1;  // whose view the world is being drawn for (-1 = none)
int DrawingPlayer() { return g_drawing_player; }

int g_camera_player = -1;  // whose camera the volume camera is running for (-1 = nobody's)
int CameraPlayer() { return g_camera_player; }

// The setting, and not online (2026-12-18 test: with split_screen on, an
// online host's screen split into its own player and a view for the player
// at the other PC). Online each PC has one player of its own and its own
// camera, so there's nothing to split; the far players' zones split screen
// keeps loaded are kept online too, always (KeepsEveryPlayersZone).
bool Wanted() { return REXCVAR_GET(split_screen) && !net::Active(); }

// Who gets a view now: players in the game with a body, in player order.
int ViewPlayers(int players[4], Vec at[4]) {
  // Off: in cutscenes and camera shots (one full-screen view, the game's
  // camera), and whenever the port's renderer isn't recording (the views are
  // put together by it: the emulated picture alone would show the last one).
  if (!Wanted() || !more_players::InPlay() || more_players::Loading() || InCinematic() ||
      !native::recorder::Recording()) {
    return 0;
  }
  int count = 0;
  for (int p = 0; p < 4; ++p) {
    if (menu_input::PlayerPlays(p) && BodyOf(p, at[count])) players[count++] = p;
  }
  return count >= 2 ? count : 0;
}

// Split screen is on in this level (the flag, in play, no loading screen, no
// cutscene, the port's renderer recording), however many players have a view
// right now. For the "off screen" answers: a player who just died has no view
// any more, but their death must still count as on screen (more_players.cpp).
bool On() {
  return Wanted() && more_players::InPlay() && !more_players::Loading() && !InCinematic() &&
         native::recorder::Recording();
}

bool Active() {
  int players[4];
  Vec at[4];
  return ViewPlayers(players, at) > 0;
}

int ViewCount() { return g_view_count; }

int CameraPositions(float out[4][3], int* who) {
  int players[4];
  Vec at[4];
  const int count = ViewPlayers(players, at);
  int n = 0;
  for (int v = 0; v < count; ++v) {
    const CameraOf& c = g_cameras[players[v]];
    // Made in the last two camera frames (the fade runs before or after the
    // camera in a frame: either way the latest one).
    if (!c.valid || c.view_frame + 2 < g_camera_frame) continue;
    if (!std::isfinite(c.view[0]) || !std::isfinite(c.view[1]) || !std::isfinite(c.view[2])) continue;
    for (int i = 0; i < 3; ++i) out[n][i] = c.view[i];
    if (who) who[n] = players[v];
    ++n;
  }
  return n >= 2 ? n : 0;
}

bool ViewOfPlayer(int player, float& x0, float& y0, float& x1, float& y1) {
  for (int v = 0; v < g_view_count; ++v) {
    if (g_view_player[v] == player) return ViewArea(g_view_count, v, g_layout, x0, y0, x1, y1);
  }
  return false;
}

const Layout& CurrentLayout() { return g_layout; }

bool ShapeOfPlayer(int player, Shape& shape) {
  for (int v = 0; v < g_view_count; ++v) {
    if (g_view_player[v] == player) {
      shape = ViewShape(g_view_count, v, g_layout);
      return true;
    }
  }
  return false;
}

}  // namespace split_screen

// The scene start of xnContext::BeginFrame (sub_82431470), used between views.
// Render() ends its scene with sub_82431600 (resolve depth, END TILING, switch
// to the post surface), so a second Render() needs the scene started again:
// scene render target + depth (display sub_824334A8), the per-scene state
// reset (sub_8243E0D8), BEGIN TILING (D3D sub_823193D0, 3 strips), the
// viewport, and BeginFrame's flags. Left out: BeginFrame's swap / frame
// counter part and its "+300 ^= 1" (alternates a per-frame buffer: once a
// frame). Called through the sub_X symbols, so the PDDI intercepts and the
// native recorder see these calls like BeginFrame's own.
extern "C" REX_FUNC(sub_824334A8);
extern "C" REX_FUNC(sub_8243E0D8);
extern "C" REX_FUNC(sub_823193D0);
extern "C" REX_FUNC(sub_8230D5D8);
extern "C" REX_FUNC(sub_823131D0);
extern "C" REX_FUNC(sub_8230C010);

namespace split_screen {
namespace {

bool RestartScene(PPCContext& ctx, uint8_t* base) {
  const uint32_t xn = Read32(kXnContextGlobal);
  if (!xn) return false;
  const uint32_t display = Read32(xn + kCtxDisplay), device = Read32(xn + kCtxDevice);
  const uint32_t globals = Read32(xn + kCtxGlobals);
  if (!display || !device || !globals) return false;
  ctx.r3.u32 = display;
  sub_824334A8(ctx, base);
  ctx.r3.u32 = xn;
  sub_8243E0D8(ctx, base);
  ctx.f1.f64 = 1.0 - double(ReadFloat(globals + 8));
  ctx.r3.u32 = device;
  ctx.r4.u32 = 0;
  ctx.r5.u32 = 3;
  ctx.r6.u32 = xn + kCtxTileRects;
  ctx.r7.u32 = 0;
  sub_823193D0(ctx, base);
  ctx.r3.u32 = device;
  ctx.r4.u32 = xn + kCtxViewport;
  sub_8230D5D8(ctx, base);
  ctx.r3.u32 = device;
  ctx.r4.u32 = 0;
  ctx.r5.u32 = 0x20;
  ctx.r6.u32 = 0x60;
  sub_823131D0(ctx, base);
  ctx.r3.u32 = device;
  ctx.r4.u32 = 1;
  sub_8230C010(ctx, base);
  Guest(xn + 0x4AD)[0] = 0;  // not in the post pass any more
  Guest(xn + 0x4AC)[0] = 0;
  Guest(xn + 0x4AE)[0] = 0;
  Guest(xn + 0x4BC)[0] = 1;
  return true;
}

}  // namespace

}  // namespace split_screen

namespace split_screen {
namespace {

// MASKS (2026-11-21 -> 2026-11-22). The first prototype kept everybody on
// foot (each player has a view of their own, nobody HAS to ride a partner):
// B on foot refused, and a player who ended up a mask any other way was
// pushed out after 0.4 s. Playtest: masks are wanted back as in the original
// (B on foot rides a partner, B on the mask comes out, a join arrives as a
// mask). Only the "off screen" tests stay answered "on screen" in split screen
// (more_players.cpp sub_82235978: the one game camera is the first view's
// player's, so it said "off screen" for everybody else). The game's co-op
// state per player, for reference: 0x8259B11C 0 not joined, 1 a mask, 2 on
// foot, 3 turning into a mask; sub-state 0x824F3C38 9 nothing pending, 4
// forced out of the mask.
constexpr uint32_t kCoopState = 0x8259B11C;

}  // namespace
}  // namespace split_screen

// EACH VIEW DRAWN FROM ITS OWN PLAYER'S ZONE (2026-11-22, playtest: player 1
// at the courtyard gate, player 2 out on the frozen lake: player 2's view
// showed a flat water lake, a floating piece of ice shelf and a big dark box
// where the castle is; with player 1 near (or dead) the SAME camera showed the
// real snow path and castle). Not the camera: player 2's camera was the same,
// to the last digit, in both pictures. WHICH ZONES ARE DRAWN:
//   * the world draw (Render -> sub_822B2B60 -> sub_822B2E00) clears bit 0x40
//     of byte +0x2A8 (word +680) on every zone, then keeps the LOADED zones
//     (+0x254 == 2) that are visible from ONE zone: sub_822B1EA0(from, zone)
//     = the same zone, or listed in from's visible list +0x1B8..+0x1BC; those
//     get drawn (sub_822F2498 with the view's frustum) and the bit set
//     (sub_822F2A68);
//   * "from" = sub_822E7A70(zone manager) = the zone of the game's FOCUS
//     player's body (game object +40, players 1-2; else the manager's +0x28).
// So every view drew what is visible from player 1's spot: from the
// courtyard, player 2's own lake zone isn't in the list and the level's
// far-away stand-ins of that area were all player 2 saw. Found with the debug
// console: `snap` + `diff` while the focus moved (player 1 died far away:
// player 2's zone +680 gained 0x40000000), then `who` on that word (writers
// sub_822B2E00+0x54 clear / sub_822F2A68+0x50 set, both inside Render), then
// Ghidra of the two. (Swapping the render manager's +0x204 and zone +4 around
// the draw changed nothing: tried first.)
// In split screen sub_822E7A70 answers the VIEW's player's zone while that
// view is drawn: each player sees what they would see alone. (The streaming
// keeps every player's zone loaded: "FAR PLAYERS DIED" below.)
namespace split_screen {
namespace {
uint32_t g_view_zone = 0;  // while a view is drawn: its player's zone (0 = the game's own answer)
bool g_meters_in_view = false;  // the jacking meters drawn by a view (THE JACKING METERS)
constexpr uint32_t kGameGlobalR = 0x8259B190;  // (kGameGlobal, before its own block)
// Player p's zone (their titan's when riding one), only a zone of this level.
uint32_t ZoneOfPlayer(int p) {
  const uint32_t t = more_players::TitanOfPlayer(p);
  const uint32_t body = t ? t : more_players::CharacterOfPlayer(p);
  const uint32_t zone = body ? Read32(body + 40) : 0;
  if (zone < 0x40000000) return 0;
  const uint32_t game = Read32(kGameGlobalR);
  const uint32_t manager = game ? Read32(game + 100) : 0;
  const uint32_t z0 = manager ? Read32(manager + 0x14) : 0, z1 = manager ? Read32(manager + 0x18) : 0;
  if (z0 < 0x40000000 || z1 < z0 || (z1 - z0) / 4 > 256) return 0;
  for (uint32_t a = z0; a < z1; a += 4) {
    if (Read32(a) == zone) return zone;
  }
  return 0;
}
}  // namespace
}  // namespace split_screen

// FLOATING BUTTONS PER VIEW (2026-11-22, playtest: in player 2's half the
// coin showed edge-on, doubled and offset, moving whenever player 1's camera
// moved; in player 1's half the green glow showed while player 2 stood at
// the thing). The coin is CIconBehaviour (vtable 0x8203248C); its update
// (slot 4, sub_82178ED8, f1 = time step) builds its matrix at +0x20 (the
// drawable +0x74 is tied to it: sub_822B6AF0(drawable, icon + 0x20)) facing
// THE game camera's direction (*(*(*(0x8259B190)+76)+444)+228, read at
// 0x82178FF0..0x8217900C) plus its spin (+0x6C += 3 x step). Before each
// view is drawn, every shown icon's update runs again with a time step of 0
// (no extra spin) while the game camera holds that view's camera: the coin
// faces the viewer. Where that view's player alone would not see the button
// (prompt_icons::IconShownFor: not in the thing's list, out of range), the
// matrix's 3x3 is zeroed: the coin and everything drawn with it (the glow)
// shrink to nothing for that view. The next frame's own update rebuilds it.
extern "C" REX_FUNC(__imp__sub_82178ED8);
extern "C" REX_FUNC(__imp__sub_8214DEA0);  // the jacking meters' quads, facing the camera
extern "C" REX_FUNC(sub_822E6AA0);  // the zone holding a point (world/zone_lists.cpp)
namespace split_screen {
namespace {
constexpr uint32_t kIconMatrix = 0x20;
void FaceIconsForView(PPCContext& ctx, uint8_t* base, int player) {
  for (const uint32_t icon : prompt_icons::ShownIcons(base)) {
    const PPCContext saved = ctx;
    ctx.r3.u64 = icon;
    ctx.f1.f64 = 0.0;
    __imp__sub_82178ED8(ctx, base);
    ctx = saved;
    if (!prompt_icons::IconShownFor(base, icon, player)) {
      for (uint32_t row = 0; row < 3; ++row) {
        for (uint32_t col = 0; col < 3; ++col) WriteFloat(icon + kIconMatrix + 16 * row + 4 * col, 0.0f);
      }
    }
  }
}
// The loaded zone holding a point (guest address of 3 floats), 0 if none.
uint32_t ZoneAtPoint(PPCContext& ctx, uint8_t* base, uint32_t point) {
  const uint32_t game = Read32(0x8259B190);
  const uint32_t manager = game ? Read32(game + 100) : 0;
  if (manager < 0x40000000) return 0;
  const PPCContext saved = ctx;
  ctx.r3.u64 = manager;
  ctx.r4.u64 = point;
  ctx.r5.u64 = 0;
  sub_822E6AA0(ctx, base);
  const uint32_t zone = ctx.r3.u32;
  ctx = saved;
  return zone >= 0x40000000 && Read32(zone + 0x254) == 2 ? zone : 0;
}
}  // namespace
}  // namespace split_screen

// EACH VIEW WITH ITS OWN ZONE'S SKY AND FOG (2026-11-22, playtest: player 2
// went far away and player 1's sky turned black; player 2's view had one).
// The render manager keeps a CURRENT ZONE at +0x204 (written by sub_822B4568:
// asks sub_822E7A70, and on a change AddRef/Release the zones (vtable slots
// 0/1) and copies the new zone's fog settings +0x260..+0x268 into its fog
// object +0x1D4 when zone byte +0x2A8 has 0x04 and 0x02). Render
// (sub_822B37D0) reads that zone EARLY (its +0x2A8 bit 0x02 picks the fog
// object +468 or the default +464, sub_822C2688; the zone's own sky drawable
// +0x204 goes with it) and calls sub_822B4568 only near its END (+0x564).
// Alone that is a one-frame lag nobody sees. With a view per player, every
// view was drawn with the PREVIOUS view's zone: player 1's view with player
// 2's (whose zone had no sky drawable made yet: black), player 2's with
// player 1's. (`who` on the render manager's +0x204: 71 writes in 0.4 s, all
// sub_822B4568 from Render.)
// Now, before each view, the render manager is switched to that view's zone
// by the game's own sub_822B4568 (its listener list +0xC..+0x10 emptied for
// the call: those are once-a-frame steps Render runs itself), after giving the
// zone its sky drawable if it has none yet: sub_822F1C00(zone), what the world
// manager's update (CWorldManager slot 10, sub_822F9620) does for the focus
// player's zone when it changes. After the views, the game's own focus zone
// is put back (what the original leaves there).
extern "C" REX_FUNC(sub_822B4568);  // render manager: take sub_822E7A70's zone as current
extern "C" REX_FUNC(sub_822F1C00);  // zone: make its sky / environment drawable (+0x204)
extern "C" REX_FUNC(__imp__sub_822E7A70);  // the game's own focus zone (wrapped below)
namespace split_screen {
namespace {
constexpr uint32_t kRenderZone = 0x204;                   // render manager: current zone
constexpr uint32_t kRenderListeners = 0xC;                // render manager: {begin, end} listeners
constexpr uint32_t kZoneSky = 0x204;                      // zone: its sky / environment drawable
void SwitchRenderZone(PPCContext& ctx, uint8_t* base, uint32_t manager, uint32_t zone) {
  if (manager < 0x40000000 || zone < 0x40000000 || Read32(zone + 0x254) != 2) return;
  const PPCContext saved = ctx;
  if (Read32(zone + kZoneSky) == 0) {
    ctx.r3.u64 = zone;
    sub_822F1C00(ctx, base);
    ctx = saved;
    static int told = 0;
    if (told < 20) {
      ++told;
      REXLOG_INFO("Split screen: zone {:08X} got its sky drawable ({:08X}) for a view", zone,
                  Read32(zone + kZoneSky));
    }
  }
  if (Read32(manager + kRenderZone) == zone) return;
  const uint32_t end = Read32(manager + kRenderListeners + 4);
  Write32(manager + kRenderListeners + 4, Read32(manager + kRenderListeners));
  const uint32_t view_zone = g_view_zone;
  g_view_zone = zone;  // what sub_822E7A70 answers (its wrapper below)
  ctx.r3.u64 = manager;
  ctx.f1.f64 = 0.0;
  sub_822B4568(ctx, base);
  g_view_zone = view_zone;
  Write32(manager + kRenderListeners + 4, end);
  ctx = saved;
}
// The game's own answer to "which zone is the world drawn from" (the focus
// player's), without the views' override.
uint32_t FocusZone(PPCContext& ctx, uint8_t* base) {
  const uint32_t game = Read32(0x8259B190);
  const uint32_t zones = game ? Read32(game + 100) : 0;
  if (zones < 0x40000000) return 0;
  const PPCContext saved = ctx;
  ctx.r3.u64 = zones;
  __imp__sub_822E7A70(ctx, base);
  const uint32_t zone = ctx.r3.u32;
  ctx = saved;
  return zone;
}
// Whose camera player p's view shows: their own, or their host's while they
// ride as a mask.
int CameraSourceOf(int p) {
  if (Read32(kCoopState + 4 * uint32_t(p)) != 1) return p;
  const int host = more_players::HostPlayerOf(p);
  return host >= 0 && g_cameras[host].view_frame == g_camera_frame ? host : p;
}
}  // namespace
}  // namespace split_screen

// The zone the world is drawn from (block above): the view's player's while a
// view is drawn.
extern "C" REX_FUNC(__imp__sub_822E7A70);
extern "C" REX_FUNC(sub_822E7A70) {
  if (split_screen::g_view_zone) {
    ctx.r3.u64 = split_screen::g_view_zone;
    return;
  }
  if (net::Active()) {  // (the focus player's character just left the level: nobody, as the original has it then)
    const int32_t focus = int32_t(split_screen::Read32(split_screen::kGameObject + split_screen::kGameFocus));
    if (focus >= 0 && focus < 4 && !more_players::CharacterOfPlayer(focus)) {
      split_screen::Write32(split_screen::kGameObject + split_screen::kGameFocus, 0xFFFFFFFFu);
    }
  }
  __imp__sub_822E7A70(ctx, base);
}

// A COLLECTED MOJO FLIES TO ITS COLLECTOR'S PORTRAIT, IN THEIR VIEW
// (2026-11-22, playtest: mojo picked up by player 2 flew to PLAYER 1's
// portrait, then hung in the air in player 2's half). The collectable's
// update (sub_82198738, state 5, HUD kinds) places the flying mojo every
// frame 4 units in front of THE game camera, toward the collector's portrait
// corner (r27 = *(*(*(0x8259B190)+76)+444), read for +16 field of view,
// +216 position, +228 forward, +240 up between 0x82198E50 and 0x82198F9C;
// r27 isn't read again in the function). In split screen that camera is one
// player's: the flight happened in the wrong view. Now, at 0x82198E04 (kind
// r23 and collector r25 known, before the first camera read), r27 points at
// a COPY of the game camera with the collector's own view camera's position,
// forward and up (their host's while a mask): the mojo flies in front of
// THEIR camera, and more_players_hud.cpp's portrait aim (0x82198ED8 /
// 0x82198F6C) aims at their portrait inside their view. The kinds placed
// from a point on the stack (3, 4, 7, 8: not a HUD flight) keep the game's.
// The mojo is a world object, so the other views could see it hanging in
// front of the collector's camera: each flying mojo (r22, the collectable
// actor; matrix pointer +44, 3x3 rows at +0/+16/+32) is shrunk to nothing
// for every other view's draw (the coin trick of FaceIconsForView), its
// matrix put back right after.
namespace split_screen {
namespace {
uint32_t g_flight_camera = 0;   // guest copy of the game camera (SystemHeapAlloc)
constexpr uint32_t kFlightCameraBytes = 0x100;  // covers +0 .. +252
struct Flight {
  uint32_t actor;
  uint32_t collectable;  // the Collectable controller (r31) and the actor's matrix when noted:
  uint32_t matrix;       // both checked again before the draw (FlightStillThere)
  int player;      // whose view it flies in (the collector's camera source)
  uint64_t frame;  // g_render_frame when noted (the next world draw's number)
};
std::vector<Flight> g_flights;
uint64_t g_render_frame = 0;  // world draws so far
}  // namespace
}  // namespace split_screen
void SplitScreenMojoFlightCamera(PPCRegister& r22, PPCRegister& r23, PPCRegister& r25, PPCRegister& r27,
                                  PPCRegister& r31) {
  using namespace split_screen;
  const int32_t type = int32_t(r23.u32), p = int32_t(r25.u32);
  static uint32_t seen = 0;  // (log: each kind and collector once)
  if (p >= 0 && p < 4 && type >= 0 && type <= 10 && !(seen & (1u << (p * 11 + type) % 32))) {
    seen |= 1u << (p * 11 + type) % 32;
    REXLOG_INFO("Split screen: mojo flight of kind {} for player {} (split {})", type, p + 1, On());
  }
  if (p < 0 || p >= 4 || type == 3 || type == 4 || type == 7 || type == 8) return;
  if (!On() || g_view_count < 2 || r27.u32 < 0x40000000u || Read32(r27.u32) != kVectorCameraVtable) return;
  float x0, y0, x1, y1;
  if (!ViewOfPlayer(p, x0, y0, x1, y1)) return;
  const int source = CameraSourceOf(p);
  const CameraOf& c = g_cameras[source];
  if (!c.valid || c.view_frame + 2 < g_camera_frame) return;
  for (int i = 0; i < 9; ++i) {
    if (!std::isfinite(c.view[i])) return;
  }
  if (!g_flight_camera) g_flight_camera = rex::system::kernel_memory()->SystemHeapAlloc(kFlightCameraBytes);
  if (!g_flight_camera) return;  // (a system-heap address: 0x30000000+)
  std::memcpy(Guest(g_flight_camera), Guest(r27.u32), kFlightCameraBytes);
  for (int i = 0; i < 9; ++i) WriteFloat(g_flight_camera + kPosition + 4 * i, c.view[i]);
  // The lens it's drawn with: the halves' wider one (split_screen_wider_view),
  // so the portrait aim (more_players_hud.cpp) lands where the half shows it.
  Shape shape = Shape::kQuarter;
  const double widen =
      ShapeOfPlayer(p, shape) && shape != Shape::kQuarter ? REXCVAR_GET(split_screen_wider_view) : 1.0;
  const float fov = ReadFloat(g_flight_camera + 16);
  if (widen > 1.0001 && fov > 0.1f && fov < 2.8f) {
    WriteFloat(g_flight_camera + 16, float(2.0 * std::atan(widen * std::tan(0.5 * double(fov)))));
  }
  r27.u64 = g_flight_camera;
  if (g_flights.size() < 64) g_flights.push_back({r22.u32, r31.u32, Read32(r22.u32 + 44), p, g_render_frame});
  static uint64_t told = 0;
  if (told++ % 300 == 0) {
    REXLOG_INFO("Split screen: player {}'s mojo flies in their own view ({} frames so far)", p + 1, told);
  }
}
namespace split_screen {
namespace {
// Before view `v`'s world draw: every mojo flying in ANOTHER player's view
// shrunk to nothing (3x3 saved in `saved`); after it: put back.
// THE GLOW TOO (2026-12-14, playtest: player 2 riding player 1 as a mask,
// player 1 picks up mojo: in player 2's half a pink glow flew off toward a
// spot that meant nothing there). Shrinking the 3x3 hid the mojo's mesh only.
// For another player's view two more things are hidden now:
//   * the mojo's whole drawn object: it is drawn through its
//     CStatePropBehaviour (vtable 0x82033BAC; found with the console on a
//     spawned c_mojoXL: CCollectableBehaviour, CPhysicsBehaviour,
//     CIntersectionBehaviour, CStatePropBehaviour in the actor), whose +0x50
//     is its CRenderObject3D; the zone draw's cull test sees an empty box for
//     it (CulledInThisView, asked by state_prop_bounds.cpp's hook);
//   * its GLOW: a ribbon of additive quads (simple material, palettized,
//     one batch for all flying mojo, vertices in CAMERA space), drawn apart
//     from the mojo. Found by leaving out player 2's draws in ranges until
//     the glow went (the batch's quads sat 0.15-0.2 units from the mojo);
//     the recorder (native/recorder.cpp OnEndPrims) zeroes the colour of
//     each such quad near a mojo hidden in that view (NearHiddenFlightInView).
// Ruled out on the way (each tested): moving the mojo's matrix away, point
// lights (none), particles, the ice's refraction copy, depth of field,
// leftover pixels of the first view, the shadow pass.
// In another player's view a collected mojo just vanishes, like a remote
// player's pickup online; the collector's own view keeps the whole flight.
struct HiddenFlight {
  uint32_t matrix;
  float m[9];
};
std::vector<uint32_t> g_culled_drawables;  // this view's draw: flying mojo of other players
std::vector<uint32_t> g_culled_positions;  // their world positions (matrix +48: x y z), for their glow
float g_view_camera[9] = {};  // the drawing view's camera: position, forward, up (for NearHiddenFlightInView)
constexpr uint32_t kStatePropBehaviourVtable = 0x82033BAC;
constexpr uint32_t kBehaviourDrawable = 0x50;
// The actor's CStatePropBehaviour's drawable, or 0. The behaviour pointers
// sit among the actor's first words (+0xF4.. in a c_mojoXL): scanned, every
// pointer checked readable first.
uint32_t FlightDrawableOf(uint32_t actor) {
  if (!guest_memory::Readable(actor, 0x140)) return 0;
  for (uint32_t off = 0; off < 0x140; off += 4) {
    const uint32_t b = Read32(actor + off);
    if (b < 0x40000000u || !guest_memory::Readable(b, kBehaviourDrawable + 4)) continue;
    if (Read32(b) != kStatePropBehaviourVtable) continue;
    const uint32_t d = Read32(b + kBehaviourDrawable);
    return d >= 0x40000000u ? d : 0;
  }
  return 0;
}
// A FINISHED MOJO IS GONE BY THE DRAW (2026-12-16, a crash found by a
// parity test on the desert climbing wall: CompositeDrawable's destructor
// sub_82389588 read a vtable of 0, in an effect being let go by the effect
// queue, sub_82390300). Flights are noted during the frame's logic and hidden
// at its draw. A mojo whose flight ended later in that same logic frame was
// deleted before the draw, its memory went to a new effect, and the hiding
// below then zeroed the "matrix" at the old address: the new effect's first
// words (`who` on that address: the mojo's own matrix writes, then ours
// writing 0, then the crash at the effect's release). Now a flight counts
// only while its Collectable controller is still one (vtable 0x82034DF4),
// still flying (state +200 = 5) and its actor still has the noted matrix.
constexpr uint32_t kCollectableVtable = 0x82034DF4;
constexpr uint32_t kCollectableState = 200, kCollectableFlying = 5;
bool FlightStillThere(const Flight& f) {
  if (!guest_memory::Readable(f.collectable, kCollectableState + 4) || !guest_memory::Readable(f.actor, 48)) return false;
  return Read32(f.collectable) == kCollectableVtable && Read32(f.collectable + kCollectableState) == kCollectableFlying &&
         Read32(f.actor + 44) == f.matrix && f.matrix >= 0x40000000u && guest_memory::Readable(f.matrix, 64);
}
void HideOthersFlights(int player, std::vector<HiddenFlight>& saved) {
  saved.clear();
  g_culled_drawables.clear();
  g_culled_positions.clear();
  const CameraOf& cam = g_cameras[CameraSourceOf(player)];
  if (!cam.valid) return;  // (no camera to place their glow with: leave them)
  for (int i = 0; i < 9; ++i) g_view_camera[i] = cam.view[i];
  for (const Flight& f : g_flights) {
    if (f.frame != g_render_frame || f.player == player || !FlightStillThere(f)) continue;
    if (const uint32_t d = FlightDrawableOf(f.actor)) g_culled_drawables.push_back(d);
    const uint32_t matrix = Read32(f.actor + 44);
    if (matrix < 0x40000000u) continue;
    g_culled_positions.push_back(matrix + 48);
    HiddenFlight h{matrix, {}};
    for (uint32_t row = 0; row < 3; ++row) {
      for (uint32_t col = 0; col < 3; ++col) {
        h.m[3 * row + col] = ReadFloat(matrix + 16 * row + 4 * col);
        WriteFloat(matrix + 16 * row + 4 * col, 0.0f);
      }
    }
    saved.push_back(h);
  }
}
void ShowFlights(const std::vector<HiddenFlight>& saved) {
  g_culled_drawables.clear();
  g_culled_positions.clear();
  for (const HiddenFlight& h : saved) {
    for (uint32_t row = 0; row < 3; ++row) {
      for (uint32_t col = 0; col < 3; ++col) WriteFloat(h.matrix + 16 * row + 4 * col, h.m[3 * row + col]);
    }
  }
}
}  // namespace
}  // namespace split_screen

namespace split_screen {
bool HidingFlights() { return !g_culled_positions.empty(); }
bool NearHiddenFlightInView(float x, float y, float z, float reach) {
  // (x, y, z) is in the drawing view's CAMERA space (particles: z = ahead,
  // y = up, x = sideways; the side's sign is not assumed: both tried). Each
  // hidden mojo is brought there with the view camera's position, forward
  // and up (g_view_camera, set with the list).
  const float* c = g_view_camera;
  const float right[3] = {c[4] * c[8] - c[5] * c[7], c[5] * c[6] - c[3] * c[8], c[3] * c[7] - c[4] * c[6]};
  for (const uint32_t at : g_culled_positions) {
    const float d[3] = {ReadFloat(at) - c[0], ReadFloat(at + 4) - c[1], ReadFloat(at + 8) - c[2]};
    const float fz = d[0] * c[3] + d[1] * c[4] + d[2] * c[5];
    const float fy = d[0] * c[6] + d[1] * c[7] + d[2] * c[8];
    const float fx = d[0] * right[0] + d[1] * right[1] + d[2] * right[2];
    float best = 1e30f;  // the side and up axes' signs are not assumed: all four tried
    for (const float sx : {1.0f, -1.0f}) {
      for (const float sy : {1.0f, -1.0f}) {
        const float dx = x - sx * fx, dy = y - sy * fy, dz = z - fz;
        best = std::min(best, dx * dx + dy * dy + dz * dz);
      }
    }
    if (best < reach * reach) return true;
  }
  return false;
}
bool CulledInThisView(uint32_t drawable) {
  return !g_culled_drawables.empty() &&
         std::find(g_culled_drawables.begin(), g_culled_drawables.end(), drawable) != g_culled_drawables.end();
}
}  // namespace split_screen

// WHICH ZONE A CUTSCENE IS DRAWN FROM, with split screen on (2026-12-23). The
// original draws it from the FOCUS player's zone (sub_822E7A70), wherever the
// camera goes. That is wrong only when another player, far away, started it.
// The first rule here (2026-11-22) drew from the zone holding the CAMERA. In
// a jungle cutscene the camera backs half a unit out of the player's zone
// while still looking into it: the world was then drawn from the neighbour
// zone alone, and the whole view became sky with the enemies floating in it
// (the neighbour does not list the player's zone as visible, +0x1B8). It also
// happened with one player, for whom the original is always right.
//
// Now the zone is always a PLAYER's, as in the original:
//   * one player in the game: the original's answer, untouched;
//   * the camera is in the focus player's zone or one drawn from it: theirs;
//   * else the player whose zone holds the camera, or draws the zone that does;
//   * else the nearest player.
// Picked at the start and at every camera CUT, and held while the camera
// moves: crossing a zone's edge inside a shot changes nothing.
namespace split_screen {
namespace {
uint32_t g_cutscene_zone = 0;       // the running shot's pick (0 = pick again)
Vec g_cutscene_camera{};            // the camera's position a frame ago
constexpr float kCutsceneCut = 8.0f;  // units in one frame: a cut, not a move

// `zone` is drawn when the world is drawn from `from` (the game's own test,
// sub_822B1EA0: the zone itself or one in its visible list).
bool DrawnFrom(uint32_t from, uint32_t zone) {
  if (from == zone) return true;
  const uint32_t begin = Read32(from + 0x1B8), end = Read32(from + 0x1BC);
  if (begin < 0x40000000 || end < begin || end - begin > 0x400) return false;
  for (uint32_t a = begin; a < end; a += 4) {
    if (Read32(a) == zone) return true;
  }
  return false;
}

// `point` = guest address of the camera's position. 0 = the original's answer.
uint32_t CutsceneZone(PPCContext& ctx, uint8_t* base, uint32_t point) {
  const Vec eye = {ReadFloat(point), ReadFloat(point + 4), ReadFloat(point + 8)};
  auto distance = [](const Vec& a, const Vec& b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
  };
  const bool cut = !(distance(eye, g_cutscene_camera) < kCutsceneCut);
  g_cutscene_camera = eye;
  if (g_cutscene_zone && !cut && Read32(g_cutscene_zone + 0x254) == 2) return g_cutscene_zone;
  const uint32_t focus = FocusZone(ctx, base);
  g_cutscene_zone = 0;
  if (focus < 0x40000000) return 0;
  // The players in the game: their zone (their titan's while riding) if loaded.
  struct Candidate {
    int player;
    uint32_t zone;
    float away;
  } found[4];
  int count = 0;
  for (int p = 0; p < 4; ++p) {
    Vec at;
    if (!menu_input::PlayerPlays(p) || !BodyOf(p, at)) continue;
    const uint32_t titan = more_players::TitanOfPlayer(p);
    const uint32_t body = titan ? titan : more_players::CharacterOfPlayer(p);
    const uint32_t zone = body ? Read32(body + 0x28) : 0;  // actor +40 = its zone
    if (zone < 0x40000000 || Read32(zone + 0x254) != 2) continue;
    found[count++] = {p, zone, distance(at, eye)};
  }
  if (count < 2) return 0;
  const uint32_t holds = ZoneAtPoint(ctx, base, point);
  int pick = -1;
  if (!holds || !DrawnFrom(focus, holds)) {
    for (int i = 0; i < count; ++i) {  // a player whose zone shows the camera's
      if (holds && DrawnFrom(found[i].zone, holds) && (pick < 0 || found[i].away < found[pick].away)) pick = i;
    }
    if (pick < 0) {
      pick = 0;
      for (int i = 1; i < count; ++i) {
        if (found[i].away < found[pick].away) pick = i;
      }
    }
  }
  g_cutscene_zone = pick < 0 ? focus : found[pick].zone;
  REXLOG_INFO("Split screen: cutscene shot (camera in zone {:08X}) drawn from zone {:08X} ({})", holds, g_cutscene_zone,
              pick < 0 ? std::string("the focus player's") : fmt::format("player {}'s", found[pick].player + 1));
  return g_cutscene_zone;
}
// For THE FREE CAMERA'S PLACE (below):
bool g_shot_since_run = false;     // a cutscene's shot was drawn since the volume camera last ran
uint64_t g_volume_run_frame = 0;   // the draw (g_render_frame) the volume camera last ran before
}  // namespace
}  // namespace split_screen

// CRenderManager::Render (r3 = the manager, f1 = the time step).
extern "C" REX_FUNC(__imp__sub_822B37D0);
extern "C" REX_FUNC(sub_822B37D0) {
  using namespace split_screen;
  if (REXCVAR_GET(debug_split_zone_trace)) {
    // (debug, 2026-12-16) Every zone's state bytes once a draw: a change is
    // logged (+0x254 state, +0x2A8 / +0x2A9 flags, +0x204 its sky drawable,
    // which players' bodies are in it).
    static std::unordered_map<uint32_t, uint64_t> last;
    const uint32_t game = Read32(0x8259B190);
    const uint32_t zm = game ? Read32(game + 100) : 0;
    if (zm >= 0x40000000) {
      const uint32_t z0 = Read32(zm + 0x14), z1 = Read32(zm + 0x18);
      for (uint32_t a = z0; z0 >= 0x40000000 && a < z1 && a < z0 + 0x400; a += 4) {
        const uint32_t z = Read32(a);
        if (z < 0x40000000) continue;
        const uint64_t key = (uint64_t(Read32(z + 0x254)) << 32) | (uint64_t(*Guest(z + 0x2A8)) << 8) | *Guest(z + 0x2A9);
        const auto it = last.find(z);
        if (it == last.end() || it->second != key) {
          REXLOG_INFO("Split zone: {:08X} state {} flags {:02X} {:02X} (was {})", z, Read32(z + 0x254), *Guest(z + 0x2A8),
                      *Guest(z + 0x2A9), it == last.end() ? std::string("new") : fmt::format("{:016X}", it->second));
          last[z] = key;
        }
      }
    }
  }
  g_view_count = 0;  // until this frame's views are drawn
  // A cutscene's shot on screen (the volume camera didn't make this picture):
  // the free camera starts anew after it (TakeFreeCut).
  if (InCinematic() && g_render_frame > g_volume_run_frame + 1) {
    g_shot_since_run = true;
    for (int p = 0; p < 4; ++p) seen_scenery::Stop(p);  // (no holes in a cutscene's picture)
  }
  // Mojo flights noted for THIS draw stay until it's done; the counter moves
  // on at every exit (flights noted next belong to the next draw).
  struct NextDraw {
    ~NextDraw() {
      ++g_render_frame;
      g_flights.erase(std::remove_if(g_flights.begin(), g_flights.end(),
                                     [](const Flight& f) { return f.frame < g_render_frame; }),
                      g_flights.end());
    }
  } next_draw;
  int players[4];
  Vec at[4];
  // (A full-screen menu page with its own 3D model: one picture, the game's
  // camera: OnMenuPage above.)
  const int count = OnMenuPage() ? 0 : ViewPlayers(players, at);
  const uint32_t manager = ctx.r3.u32;
  const uint32_t camera = Read32(manager + kCameraOfRenderManager);
  if (count < 2 || !camera || Read32(camera) != kVectorCameraVtable) {
    // CUTSCENES (2026-11-22, playtest: player 2 started a cutscene far from
    // player 1 and its area wasn't drawn). A cutscene is one full-screen view,
    // drawn as seen from the focus player's zone (sub_822E7A70, block above):
    // player 1's, while the cutscene camera shows player 2's area. With split
    // screen on, a cutscene is drawn from the zone of the player it is ABOUT
    // (CutsceneZone, above). Every player's area is kept loaded, so the
    // cutscene's is too.
    // (Online too since 2026-12-24: the focus player is each PC's own, and a
    // cutscene a partner started may play in his area.)
    if ((split_screen::Wanted() || net::Active()) && camera && Read32(camera) == kVectorCameraVtable && more_players::InPlay() &&
        InCinematic()) {
      g_view_zone = CutsceneZone(ctx, base, camera + kPosition);
      SwitchRenderZone(ctx, base, manager, g_view_zone);
    } else {
      g_cutscene_zone = 0;  // the next cutscene picks again
    }
    // THE FIRST FRAME OF A LEVEL HAD NO SKY (2026-12-25, playtest: "the world
    // vanishes for a moment when a level loads", online too; one frame of black
    // where the sky should be). One full-screen view was left to the game, which
    // takes its zone's sky at the END of a frame: a new level's first frame is
    // drawn without. The zone it is about to be drawn from is taken now instead
    // (nothing to do on any other frame: it's the same zone already).
    if (!g_view_zone && camera && Read32(camera) == kVectorCameraVtable && more_players::InPlay()) {
      SwitchRenderZone(ctx, base, manager, FocusZone(ctx, base));
    }
    const bool own_zone = g_view_zone != 0;
    // ONLINE: ONE VIEW, THE SAME RULE (2026-12-25 playtest: a player back on
    // the surface still saw the see-through ground around the partner who was
    // digging). The other PCs' players dig here too (their copies), and this
    // one picture is this PC's player's, exactly like a split screen view: a
    // player on the surface sees nobody's hole. Offline with one picture for
    // everybody it stays the original's: that picture shows every dig.
    const bool own_digs = net::Active() && more_players::InPlay();
    if (own_digs) more_players::HideOtherUndergroundViewers(more_players::OnlineViewPlayer());
    __imp__sub_822B37D0(ctx, base);
    if (own_digs) more_players::ShowUndergroundViewersAgain();
    g_view_zone = 0;
    if (own_zone) SwitchRenderZone(ctx, base, manager, FocusZone(ctx, base));
    return;
  }
  // Where the game's camera aims: the players' centre with the co-op camera,
  // else the first player (the original camera follows one player).
  Vec centre;
  if (REXCVAR_GET(coop_camera)) {
    for (int i = 0; i < count; ++i) {
      centre.x += at[i].x / count;
      centre.y += at[i].y / count;
      centre.z += at[i].z / count;
    }
  } else {
    centre = at[0];
  }
  float saved[9];
  for (int i = 0; i < 9; ++i) saved[i] = ReadFloat(camera + kPosition + 4 * i);  // pos, dir, up
  const double step = ctx.f1.f64;
  static bool told = false;
  if (!told) {
    told = true;
    REXLOG_INFO("Split screen: {} views (manager {:08X}, camera {:08X})", count, manager, camera);
  }
  g_view_count = count;
  g_layout.stacked = count == 2 && REXCVAR_GET(split_screen_layout) == 1;
  g_layout.three = std::clamp(int(REXCVAR_GET(split_screen_three_view)), 0, 2);
  g_layout.three_top = REXCVAR_GET(split_screen_three_alone) == 1;
  g_layout.swapped = REXCVAR_GET(split_screen_player_one) == 1;
  for (int v = 0; v < 4; ++v) g_view_player[v] = v < count ? players[v] : -1;
  for (int v = 0; v < count; ++v) {
    // This view's camera: the player's own (the volume camera run for them
    // this frame, see the volume camera's wrapper below), else the game's
    // moved so this player stands where the players' centre would.
    // A MASK sees its host's view (2026-11-22 playtest: "when a player is
    // following a specific player, shift their camera to that player's"):
    // riding along, the mask's own camera was a near copy that lagged and
    // wobbled beside the host's.
    const int cam_player = CameraSourceOf(players[v]);
    const CameraOf& own = g_cameras[cam_player];
    if (own.view_frame == g_camera_frame) {
      for (int i = 0; i < 9; ++i) WriteFloat(camera + kPosition + 4 * i, own.view[i]);
    } else {
      static int told = 0;
      if (told < 50) {
        ++told;
        REXLOG_INFO("Split screen: player {}'s camera not made this frame (camera frame {}, theirs {}): "
                    "fallback", players[v] + 1, g_camera_frame, own.view_frame);
      }
      WriteFloat(camera + kPosition + 0, saved[0] + at[v].x - centre.x);
      WriteFloat(camera + kPosition + 4, saved[1] + at[v].y - centre.y);
      WriteFloat(camera + kPosition + 8, saved[2] + at[v].z - centre.z);
    }
    *Guest(camera + kMatricesCurrent) = 0;  // rebuilt from the new position
    g_extra_view = v > 0;
    if (v > 0 && !RestartScene(ctx, base)) {
      g_extra_view = false;
      g_view_count = 0;
      break;
    }
    ctx.r3.u32 = manager;
    ctx.f1.f64 = v == 0 ? step : 0.0;  // animated parts step once per frame
    // The zone this view is drawn FROM (block above): the view player's own.
    g_view_zone = ZoneOfPlayer(cam_player);
    SwitchRenderZone(ctx, base, manager, g_view_zone);  // its sky and fog (EACH VIEW WITH ITS OWN ZONE'S SKY)
    g_drawing_player = players[v];
    FaceIconsForView(ctx, base, players[v]);
    std::vector<HiddenFlight> hidden_flights;  // other players' flying mojo (block above the wrapper)
    HideOthersFlights(players[v], hidden_flights);
    // This player's lens (THE LENS PER PLAYER, above).
    uint32_t lens_before[2] = {};
    const bool own_lens = g_settings && own.lens_valid && own.view_frame == g_camera_frame;
    // (the crops: halves and three players' wide band; quarters show the whole picture)
    const double widen =
        ViewShape(count, v, g_layout) != Shape::kQuarter ? REXCVAR_GET(split_screen_wider_view) : 1.0;
    const bool lens = own_lens || (g_settings && widen > 1.0001);
    if (lens) {
      lens_before[0] = Read32(g_settings + 4), lens_before[1] = Read32(g_settings + 0xC);
      if (own_lens) {
        Write32(g_settings + 4, own.lens[0]);
        Write32(g_settings + 0xC, own.lens[1]);
      }
      // The halves' wider lens (split_screen_wider_view above).
      const float fov = ReadFloat(g_settings + 4);
      if (widen > 1.0001 && fov > 0.1f && fov < 2.8f) {
        WriteFloat(g_settings + 4, float(2.0 * std::atan(widen * std::tan(0.5 * double(fov)))));
      }
    }
    // A dig shows only in its digger's view. A MASK's view is its host's
    // (2026-12-14 playtest: player 2 riding player 1 as a mask saw no dig
    // circle while player 1 dug; out of the mask = a digger of their own =
    // it showed): asked as the camera's player, not the view's.
    more_players::HideOtherUndergroundViewers(cam_player);
    __imp__sub_822B37D0(ctx, base);
    more_players::ShowUndergroundViewersAgain();
    if (REXCVAR_GET(debug_split_zone_trace)) {
      // (debug) this view's own zone: its listed objects culled by the draw
      // (+0x194 bit 0x40) and faded below 0.5 (+0x170), logged on change.
      static int last[4][2] = {{-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}};
      const uint32_t z = ZoneOfPlayer(cam_player);
      int culled = 0, faded = 0, total = 0;
      for (const uint32_t l : {0x4Cu, 0x5Cu, 0x6Cu}) {
        const uint32_t b = z ? Read32(z + l) : 0, e = z ? Read32(z + l + 4) : 0;
        for (uint32_t a = b; b >= 0x40000000 && a < e && a < b + 0x800; a += 4) {
          const uint32_t o = Read32(a);
          if (o < 0x40000000) continue;
          ++total;
          culled += (*Guest(o + 0x194) & 0x40) != 0;
          faded += ReadFloat(o + 0x170) < 0.5f;
        }
      }
      const int pv = players[v] & 3;
      if (last[pv][0] != culled || last[pv][1] != faded) {
        REXLOG_INFO("Split zone: view p{} zone {:08X}: {} listed objects, {} culled, {} faded", players[v] + 1, z, total,
                    culled, faded);
        last[pv][0] = culled, last[pv][1] = faded;
      }
    }
    // THE JACKING METERS (2026-11-22, playtest: the stars over a stunned
    // mutant were turned and NOT ABOVE THE MUTANT, in both halves).
    // sub_8214DEA0 builds AND DRAWS every meter (the list at 0x82506410:
    // quads facing the render camera +0x1BC: position +0xD8, direction +0xE4,
    // up +0xF0; immediate prims) from the frame function, right AFTER the
    // world draw (sub_8227C5D8: Render at 0x8227C72C, then sub_822B3D60 ->
    // sub_822B29B8 -> sub_8214DEA0 at 0x8227C75C), over the finished picture.
    // In split screen that was after the views were put side by side: one
    // set of stars over the whole screen, placed with the last view's camera.
    // Now each view draws them right after its own world draw (its camera
    // still in place), before its picture is saved; the frame function's own
    // call is skipped while views are split (the wrapper below).
    {
      const PPCContext before_meters = ctx;
      g_meters_in_view = true;
      __imp__sub_8214DEA0(ctx, base);
      g_meters_in_view = false;
      ctx = before_meters;
    }
    ShowFlights(hidden_flights);
    // Trace: where this view's own flying mojo is on the view's picture
    // (x, y in -1..1 of the full 16:9 picture, y up; a half shows x -0.5..0.5).
    if (REXCVAR_GET(debug_split_camera_trace)) {
      for (const Flight& f : g_flights) {
        if (f.frame != g_render_frame || f.player != players[v] || !FlightStillThere(f)) continue;
        const uint32_t m = Read32(f.actor + 44);
        if (m < 0x40000000u) continue;
        float d[3], F[3], U[3];
        for (int i = 0; i < 3; ++i) {
          d[i] = ReadFloat(m + 48 + 4 * i) - ReadFloat(camera + kPosition + 4 * i);
          F[i] = ReadFloat(camera + kDirection + 4 * i), U[i] = ReadFloat(camera + kUp + 4 * i);
        }
        const float R[3] = {F[1] * U[2] - F[2] * U[1], F[2] * U[0] - F[0] * U[2], F[0] * U[1] - F[1] * U[0]};
        const float z = d[0] * F[0] + d[1] * F[1] + d[2] * F[2];
        const float tx = std::tan(0.5f * ReadFloat(camera + 16)), ty = tx / (16.0f / 9.0f);
        if (z > 0.01f) {
          REXLOG_INFO("Split screen trace: player {}'s mojo {:08X} in their view at x {:.2f} y {:.2f} ({:.1f} units ahead)",
                      f.player + 1, f.actor, (d[0] * R[0] + d[1] * R[1] + d[2] * R[2]) / (z * tx),
                      (d[0] * U[0] + d[1] * U[1] + d[2] * U[2]) / (z * ty), z);
        }
      }
    }
    if (lens) {
      Write32(g_settings + 4, lens_before[0]);
      Write32(g_settings + 0xC, lens_before[1]);
    }
    g_drawing_player = -1;
    g_view_zone = 0;
    g_extra_view = false;
    native::recorder::MarkView(v == count - 1, v, count, g_layout.stacked, uint8_t(g_layout.three),
                               g_layout.three_top, g_layout.swapped);
  }
  // The game's own camera back (rebuilt on its next use).
  for (int i = 0; i < 9; ++i) WriteFloat(camera + kPosition + 4 * i, saved[i]);
  *Guest(camera + kMatricesCurrent) = 0;
  // And its current zone: the focus player's, as the original leaves it.
  SwitchRenderZone(ctx, base, manager, FocusZone(ctx, base));
}


namespace split_screen {
void NoteFacing(PPCContext& ctx, uint8_t* base, bool on, int p, const float* forward);  // (below)
namespace {
void RefreshRoots(PPCContext& ctx, uint8_t* base);  // (below)
}
}

// The volume camera's Update (r3 = the behaviour, f1 = the time step): in
// split screen once PER PLAYER, each run with that player's own saved state
// and with every player's interest answering that player's position
// (coop_camera.cpp asks CameraPlayer()): the game's own one-player camera,
// per player. The first view's player runs LAST, so the live object (what
// the rest of the game reads: aiming, markers, the stick's direction) is
// that player's camera, as it would be alone.
// THE LENS PER PLAYER (2026-11-22, playtest: "the camera still changes when
// they cross areas, a sudden shift"). Camera volumes carry their own field of
// view (volume record +0x18C: 60 degrees in most, 50 or 55 in seven of
// Ratcicle Kingdom's 115), and the world draw takes the camera's field of
// view (+20, written with +16 by sub_82381E78 from sub_82381B38) from ONE
// settings object: sub_822B3ED8(f1 = settings +4, f2 = settings +0xC) inside
// Render, settings = sub_822C8358() + 16 (sub_822C8578). Every view drew
// with the lens of the last camera run: when player 1 walked into a narrower
// volume, player 2's view zoomed too. Found with `who` on the VectorCamera's
// +16 and +20 (written every frame inside Render, sub_822B37D0+0x290 ->
// sub_823793C8 -> sub_82381B38 -> sub_82381E78) and Ghidra of Render. The
// two words are saved after each player's camera run and put in for their
// view's draw.
extern "C" REX_FUNC(sub_822C8358);
namespace split_screen {
namespace {
uint32_t CameraSettings(PPCContext& ctx, uint8_t* base) {
  const PPCContext saved = ctx;
  sub_822C8358(ctx, base);
  const uint32_t r = ctx.r3.u32;
  ctx = saved;
  return r >= 0x40000000 ? r + 16 : 0;
}
}  // namespace
}  // namespace split_screen

// EVENTS BETWEEN CAMERA UPDATES REACH EVERY PLAYER'S CAMERA (2026-11-22,
// playtest: player 2's camera "goes up with the player when jumping, jitters
// when climbing"; measured: player 1's camera target held at 31.0 through a
// 3-unit jump, player 2's rose 2.7 units with theirs). The JUMP HOLD lives in
// the player's interest record (+8 blend, 0 = hold; +0x10 the held height;
// sub_82105538 eases it back) and is STARTED by sub_82105758 when the player
// takes off: outside the camera's update, on the LIVE records. The per-player
// swap then loaded player 2's saved records from before the jump: the start
// was lost (player 1's run starts from the live state, so player 1 kept it).
// Now, at the start of each camera frame, every live record that changed
// since the last frame's end (an event) is copied into every player's saved
// records of the same interest. (A record only matters in its own player's
// run: in the others it answers that player's point, coop_camera.cpp.)
namespace split_screen {
namespace {
std::vector<uint8_t> g_live_after;  // the live records as the last camera frame left them
void CarryRecordEvents(uint32_t self) {
  const uint32_t r0 = Read32(self + kRecordsBegin), r1 = Read32(self + kRecordsEnd);
  if (r1 <= r0 || r1 - r0 >= 0x1000 || (r1 - r0) % kRecordSize) return;
  for (uint32_t a = r0; a < r1; a += kRecordSize) {
    const uint8_t* live = Guest(a);
    bool changed = true;
    for (size_t k = 0; k + kRecordSize <= g_live_after.size(); k += kRecordSize) {
      if (std::memcmp(live + kRecordInterestAt, g_live_after.data() + k + kRecordInterestAt, 4) == 0) {
        changed = std::memcmp(live, g_live_after.data() + k, kRecordSize) != 0;
        break;
      }
    }
    if (!changed) continue;
    for (CameraOf& c : g_cameras) {
      for (size_t k = 0; k + kRecordSize <= c.records.size(); k += kRecordSize) {
        if (std::memcmp(live + kRecordInterestAt, c.records.data() + k + kRecordInterestAt, 4) == 0) {
          std::memcpy(c.records.data() + k, live, kRecordSize);
        }
      }
    }
  }
}
// (trace) Player body's own interest record in the live list: its interest's
// flags byte (+56: 0x80 in the air, 0x40 landed) and the record's hold blend
// (+8: 0 = holding the take-off height, 1 = following).
uint32_t OwnRecord(uint32_t self, uint32_t body) {
  const uint32_t r0 = Read32(self + kRecordsBegin), r1 = Read32(self + kRecordsEnd);
  for (uint32_t a = r0; body && a < r1 && r1 - r0 < 0x1000; a += kRecordSize) {
    const uint32_t interest = Read32(a + kRecordInterestAt);
    if (interest >= 0x40000000 && Read32(interest + 28) == body) return a;
  }
  return 0;
}
uint32_t OwnInterestFlags(uint32_t self, uint32_t body, int) {
  const uint32_t r = OwnRecord(self, body);
  return r ? *Guest(Read32(r + kRecordInterestAt) + 56) : 0xFFu;
}
float OwnInterestHold(uint32_t self, uint32_t body) {
  const uint32_t r = OwnRecord(self, body);
  return r ? ReadFloat(r + 8) : -1.0f;
}
// THE JUMP HOLD FOR EVERY PLAYER (2026-11-22). Alone, the camera's height
// doesn't move through a jump (findings/28 s.1): the game holds it from the
// interest's flag 0x80 ("in the air", +56; per record sub_82105628 ->
// sub_82105758, eased back by sub_82105538). Crash's script sets that flag
// (setter sub_821052F8, through the Lua VM, from his message handler
// sub_821ACAD8; `who`) for the camera's FOCUS player only: player 2's flag
// stayed 0x20 through ordinary jumps. Setting it ourselves (and giving the
// interest player 1's set-up bits 0x0E) made the game start the hold, but
// the same run's "landed lower" step (sub_82105538 from sub_82107290,
// `who` on player 2's flags byte) cleared it again at once, for a reason
// not found. So for players in a view who are not the focus (on foot), the
// height of their own interest's answer gets the documented behaviour from
// the port (HoldJumpHeight, applied in coop_camera.cpp's answer): taking off
// (IsOnGround, stub sub_82182B18, on the physics behaviour at actor +308,
// yes -> no) holds the height, dropping below it follows at once, landing
// higher eases up in 0.25 s (squared), landing lower follows at once.
extern "C" REX_FUNC(__imp__sub_82182B18);
bool g_was_on_ground[4] = {true, true, true, true};
struct JumpHold {
  enum State { kFollowing, kTakingOff, kHolding, kEasing } state = kFollowing;
  bool managed = false;  // this player's hold is ours this frame (not the focus, on foot)
  float held = 0;        // the camera point's height at take-off
  std::chrono::steady_clock::time_point since{};
};
JumpHold g_hold[4];
void MirrorJumpFlags(PPCContext& ctx, uint8_t* base, uint32_t self, const int* players, int count) {
  const int32_t focus = int32_t(Read32(kGameObject + kGameFocus));
  for (JumpHold& h : g_hold) h.managed = false;
  for (int v = 0; v < count; ++v) {
    const int p = players[v];
    const uint32_t crash = more_players::CharacterOfPlayer(p);
    if (p == focus || more_players::TitanOfPlayer(p) || crash < 0x40000000) {
      g_was_on_ground[p] = true;
      continue;
    }
    const uint32_t physics = Read32(crash + 308);
    const uint32_t record = OwnRecord(self, crash);
    // ONLY A WORKING PHYSICS PART (2026-12-17, crash report: split screen,
    // player 2's controller moved to player 3 on the Players screen, player 3
    // joined, ~4 s later IsOnGround read guest 0 at 0x82182AA0). IsOnGround
    // looks its ground variable up through the physics' actor (+88) and
    // index byte (+39), and reads the answer without a null check; the
    // joining Crash's +308 held something else (index byte 0xC8 = no such
    // variable -> lookup sub_821830E8 gave 0). Same check as more_players'
    // (class vtable + its actor pointing back at this Crash) plus the
    // ground variable's slot itself, found the lookup's way (the actor in
    // global 0x8259ACE0 uses the static table 0x82597B30, others their
    // storage *(actor+32); slot = 4 x index byte): it must hold a pointer.
    // Otherwise this frame counts as "on the ground" (no jump hold).
    bool working = physics >= 0x40000000 && guest_memory::Readable(physics, 92) && Read32(physics) == 0x82032FC4 &&
                   Read32(physics + 88) == crash;
    if (working) {
      const uint32_t index = *Guest(physics + 39);
      const uint32_t table = Read32(0x8259ACE0) == crash ? 0x82597B30u : Read32(crash + 32);
      working = table >= 0x40000000 && guest_memory::Readable(table + 4 * index, 4) && Read32(table + 4 * index) != 0;
    }
    if (!working) {
      // Once per body: what was there (a healthy Crash: vtable 0x82032FC4,
      // actor = this Crash, index byte 38). The 2026-12-17 crash had index
      // 200 = +308 pointing at something else; not reproduced yet.
      static uint32_t s_reported[4] = {};
      if (s_reported[p] != crash) {
        s_reported[p] = crash;
        const bool readable = physics >= 0x40000000 && guest_memory::Readable(physics, 92);
        REXLOG_WARN("Split camera: player {}'s Crash {:08X} has no working physics part (+308 = {:08X}, vtable {:08X}, "
                    "actor {:08X}, index {}, state {}): no jump hold for it",
                    p + 1, crash, physics, readable ? Read32(physics) : 0u, readable ? Read32(physics + 88) : 0u,
                    readable ? uint32_t(*Guest(physics + 39)) : 0u, Read32(kCoopState + 4 * uint32_t(p)));
      }
    }
    if (!working) {
      g_was_on_ground[p] = true;
      continue;
    }
    if (!record) continue;
    const uint32_t interest = Read32(record + kRecordInterestAt);
    const PPCContext saved = ctx;
    ctx.r3.u64 = physics;
    __imp__sub_82182B18(ctx, base);
    const bool on_ground = (ctx.r3.u32 & 0xFF) != 0;
    ctx = saved;
    (void)interest;
    if (REXCVAR_GET(debug_split_camera_trace) && on_ground != g_was_on_ground[p]) {
      REXLOG_INFO("Split camera: player {} {}", p + 1, on_ground ? "landed" : "took off");
    }
    JumpHold& h = g_hold[p];
    h.managed = true;
    if (!on_ground && g_was_on_ground[p]) h.state = JumpHold::kTakingOff;  // height taken at the next answer
    if (on_ground && !g_was_on_ground[p] && h.state == JumpHold::kHolding) {
      h.state = JumpHold::kEasing;
      h.since = std::chrono::steady_clock::now();
    }
    g_was_on_ground[p] = on_ground;
  }
}

// The interest (of the records in a saved copy of the list) whose actor is
// `body`; 0 if none. (`rb` unused: kept for the call's shape.)
uint32_t OwnRecordIn(const std::vector<uint8_t>& list, uint32_t rb, uint32_t body) {
  for (size_t k = 0; body && k + kRecordSize <= list.size(); k += kRecordSize) {
    uint32_t interest;
    std::memcpy(&interest, list.data() + k + kRecordInterestAt, 4);
    interest = __builtin_bswap32(interest);
    if (interest >= 0x40000000 && Read32(interest + 28) == body) return interest;
  }
  return 0;
}
void RememberLiveRecords(uint32_t self) {
  const uint32_t r0 = Read32(self + kRecordsBegin), r1 = Read32(self + kRecordsEnd);
  if (r1 <= r0 || r1 - r0 >= 0x1000) {
    g_live_after.clear();
    return;
  }
  g_live_after.assign(Guest(r0), Guest(r0) + (r1 - r0));
}
}  // namespace
}  // namespace split_screen

namespace split_screen {
namespace {
// PARITY TRACE (2026-12-16): one line per camera run, the numbers needed to
// compare one player's camera with another's doing the same moves: the
// game-frame replay's frame (-1 = no replay), the camera player's body, the
// camera's position and forward, its target (+0xE4), volume (+0x108), zoom
// (+0x128, the distance from the target), the look point (+0x68) and the
// camera point (+0x5C) before the zoom. "Cam <kind> rf .. p .. body .. cam .."
void TraceCamera(uint32_t self, int p, const char* kind) {
  const uint32_t t = more_players::TitanOfPlayer(p);
  const uint32_t body = t ? t : more_players::CharacterOfPlayer(p);
  const uint32_t m = body >= 0x40000000 ? Read32(body + 44) : 0;
  float b[3] = {};
  for (int i = 0; m && i < 3; ++i) b[i] = ReadFloat(m + 48 + 4 * i);
  float c[6];
  for (int i = 0; i < 3; ++i) {
    c[i] = ReadFloat(self + kMatrix + 48 + 4 * i);
    c[3 + i] = ReadFloat(self + kMatrix + 32 + 4 * i);
  }
  REXLOG_INFO("Cam {} rf {} p {} body {:.3f} {:.3f} {:.3f} cam {:.3f} {:.3f} {:.3f} dir {:.4f} {:.4f} {:.4f} "
              "target {:.3f} {:.3f} {:.3f} vol {} zoom {:.3f} look {:.3f} {:.3f} {:.3f} cpt {:.3f} {:.3f} {:.3f} "
              "f1f8 {:02X} lead {:.3f} {:.3f} {:.3f}",
              kind, input_record::ReplayFrame(), p + 1, b[0], b[1], b[2], c[0], c[1], c[2], c[3], c[4], c[5],
              ReadFloat(self + 0xE4), ReadFloat(self + 0xE8), ReadFloat(self + 0xEC), int32_t(Read32(self + 0x108)),
              ReadFloat(self + 0x128), ReadFloat(self + 0x68), ReadFloat(self + 0x6C), ReadFloat(self + 0x70),
              ReadFloat(self + 0x5C), ReadFloat(self + 0x60), ReadFloat(self + 0x64), *Guest(self + 0x1F8),
              ReadFloat(self + 0x1A4), ReadFloat(self + 0x1A8), ReadFloat(self + 0x1AC));
}
}  // namespace
}  // namespace split_screen

namespace split_screen {
namespace {
// THE GAME CAMERA DURING A PLAYER'S CAMERA RUN (2026-12-16, parity test on
// the desert climbing wall: the focus player's camera dropped its jump hold
// the frame it started). Inside the volume camera's Update, the per-record
// step sub_82107000 calls sub_82105830 for a record that has just started
// holding: it projects the player through THE GAME'S VIEW (render manager
// +0x1B8, View@pure3d, whose +24 is the VectorCamera of +0x1BC) and, if they
// are leaving the top of the picture, raises the held height a little. The
// same run's "landed lower" step then saw the player below the raised height
// and ended the hold. With one player that view is the player's own camera
// of the frame before; in split screen it was player 1's view for every
// run. Now each run sees its player's own view of the frame before
// (position, forward, up and the lens from their run, NOT the halves' wider
// lens: the original's tests assume its full-screen picture), put back after.
class RunCamera {
 public:
  // ONLINE: a partner's camera (PARTNERS' CAMERAS below): position, forward, up.
  explicit RunCamera(const float view[9]) {
    const uint32_t game = Read32(kGameGlobalR);
    const uint32_t holder = game ? Read32(game + 76) : 0;
    const uint32_t camera = holder ? Read32(holder + kCameraOfRenderManager) : 0;
    if (camera < 0x40000000 || Read32(camera) != kVectorCameraVtable) return;
    camera_ = camera;
    std::memcpy(saved_, Guest(camera + kMatricesCurrent), sizeof(saved_));
    saved_fov_ = Read32(camera + 16);
    for (int i = 0; i < 9; ++i) WriteFloat(camera + kPosition + 4 * i, view[i]);
    *Guest(camera + kMatricesCurrent) = 0;
  }
  RunCamera(int player) {
    const uint32_t game = Read32(kGameGlobalR);
    const uint32_t holder = game ? Read32(game + 76) : 0;
    const uint32_t camera = holder ? Read32(holder + kCameraOfRenderManager) : 0;
    if (player < 0 || player > 3 || camera < 0x40000000 || Read32(camera) != kVectorCameraVtable) return;
    const CameraOf& c = g_cameras[player];
    if (!c.valid || c.view_frame + 2 < g_camera_frame) return;
    for (int i = 0; i < 9; ++i) {
      if (!std::isfinite(c.view[i])) return;
    }
    camera_ = camera;
    std::memcpy(saved_, Guest(camera + kMatricesCurrent), sizeof(saved_));
    saved_fov_ = Read32(camera + 16);
    for (int i = 0; i < 9; ++i) WriteFloat(camera + kPosition + 4 * i, c.view[i]);
    if (c.lens_valid) {
      if (const float own = FovOfLens(c.lens[0], camera); own > 0) WriteFloat(camera + 16, own);
    }
    *Guest(camera + kMatricesCurrent) = 0;  // its matrices rebuilt from this view
  }
  ~RunCamera() {
    if (!camera_) return;
    std::memcpy(Guest(camera_ + kMatricesCurrent), saved_, sizeof(saved_));
    Write32(camera_ + 16, saved_fov_);  // (Read32's host value: written back big-endian)
    // Its cached matrices were rebuilt for the swapped view: "not current"
    // makes the next reader rebuild them from the camera put back (restoring
    // the flag's old "current" left the other view's matrices in use).
    *Guest(camera_ + kMatricesCurrent) = 0;
  }
 private:
  uint32_t camera_ = 0;
  uint8_t saved_[44];  // +208 .. +251 (flag, position, forward, up)
  uint32_t saved_fov_ = 0;  // +16 (field of view), as Read32 gave it
};
}  // namespace
}  // namespace split_screen

namespace split_screen {
namespace {
// (debug, 2026-12-16) OUTSIDE CHANGES: the live camera's two state ranges as
// the last split frame left them; at the next frame's start every word that
// changed meanwhile (messages, the controller switching behaviours, scripts)
// is logged once per offset and value kind. debug_camera_outside_trace.
uint8_t g_live_a[kStateAEnd - kStateA], g_live_b[kStateBEnd - kStateB];
uint32_t g_live_self = 0;
void RememberLiveState(uint32_t self) {
  g_live_self = self;
  std::memcpy(g_live_a, Guest(self + kStateA), sizeof(g_live_a));
  std::memcpy(g_live_b, Guest(self + kStateB), sizeof(g_live_b));
}
void ReportOutsideChanges(uint32_t self) {
  if (!REXCVAR_GET(debug_camera_outside_trace) || self != g_live_self) return;
  std::string out;
  auto scan = [&](uint32_t first, const uint8_t* old_bytes, size_t n) {
    for (size_t k = 0; k + 4 <= n; k += 4) {
      if (std::memcmp(old_bytes + k, Guest(self + first + uint32_t(k)), 4) == 0) continue;
      uint32_t was;
      std::memcpy(&was, old_bytes + k, 4);
      out += fmt::format(" +{:03X} {:08X}->{:08X}", first + uint32_t(k), __builtin_bswap32(was),
                         Read32(self + first + uint32_t(k)));
    }
  };
  scan(kStateA, g_live_a, sizeof(g_live_a));
  scan(kStateB, g_live_b, sizeof(g_live_b));
  if (!out.empty()) REXLOG_INFO("Camera changed between frames (frame {}):{}", g_camera_frame, out);
}
}  // namespace
}  // namespace split_screen

namespace split_screen {
namespace {
int g_masked_by[4] = {-1, -1, -1, -1};  // whose view a mask player was shown last frame (-1 = none)
struct HandOff {
  bool active = false;
  float from[3] = {};
  std::chrono::steady_clock::time_point since{};
};
HandOff g_handoff[4];
constexpr float kHandOffSeconds = 0.35f;
}  // namespace
bool HandOffPoint(int p, float xyz[3]) {
  if (p < 0 || p > 3 || !g_handoff[p].active) return false;
  HandOff& h = g_handoff[p];
  const float t = std::chrono::duration<float>(std::chrono::steady_clock::now() - h.since).count() / kHandOffSeconds;
  if (t >= 1.0f) {
    h.active = false;
    return false;
  }
  const float k = 1.0f - (1.0f - t) * (1.0f - t);  // eased out
  for (int i = 0; i < 3; ++i) xyz[i] = h.from[i] + (xyz[i] - h.from[i]) * k;
  return true;
}
}  // namespace split_screen

namespace split_screen {
namespace {
// BLANK RECORDS PILED UP (2026-12-17, playtest: after a long run of titan
// jacks across the desert, player 3's view stopped following player 3;
// pocketing a titan re-adjusted it but it never followed again).
// A body leaving the camera (sub_82109D88: a Crash jacking a titan, a titan
// left or gone) does not take its interest record out of the list: it
// BLANKS it (sub_82105420(record, 0, 0): body +0 and interest +4 = 0) and
// the camera's update fades it and takes it out later. In split screen each
// player's run sees only that player's record (ONE PRIMARY RECORD below), so
// no update ever saw the blanks: they piled up. The list has a fixed room
// (+0xCC; 20 records in the desert) and the add (sub_82109850) DROPS an
// interest when it is full: measured, 19 blanks (one per jack / get-off along
// the route) + player 1's titan, and player 3's Crash, back on foot, was never
// added: their camera kept aiming at the last thing it had (16 units off).
// Now each split camera frame starts with the blank records taken out (they
// are never part of a run; a blank holds no reference: sub_82105420 let go).
void DropBlankRecords(uint32_t self) {
  const uint32_t r0 = Read32(self + kRecordsBegin), r1 = Read32(self + kRecordsEnd);
  if (r1 <= r0 || r1 - r0 >= 0x1000 || (r1 - r0) % kRecordSize) return;
  uint32_t out = r0;
  int dropped = 0;
  for (uint32_t a = r0; a < r1; a += kRecordSize) {
    if (Read32(a) == 0 && Read32(a + kRecordInterestAt) == 0) {
      ++dropped;
      continue;
    }
    if (out != a) std::memmove(Guest(out), Guest(a), kRecordSize);
    out += kRecordSize;
  }
  if (!dropped) return;
  std::memset(Guest(out), 0, r1 - out);
  Write32(self + kRecordsEnd, out);
  static int told = 0;
  if (told < 10) {
    ++told;
    REXLOG_INFO("Split camera: {} blank interest record(s) taken out of the camera's list ({} left, room {})", dropped,
                (out - r0) / kRecordSize, (Read32(self + kRecordsRoom) - r0) / kRecordSize);
  }
}
}  // namespace
}  // namespace split_screen

REXCVAR_DECLARE(bool, debug_camera_message_trace);  // (below)
extern "C" REX_FUNC(sub_82109EE0);  // volume camera: wanted size class from its records
namespace split_screen {
void NotePartnerCameras(PPCContext& ctx, uint8_t* base);  // PARTNERS' CAMERAS (below)
}
extern "C" REX_FUNC(__imp__sub_82106C38);
// =============================================================================
// ONLINE: THE ONE-PLAYER CAMERA, ALWAYS (2026-12-23 playtest, 200+ ms: the
// camera shifted suddenly and jittered when a player died). Online,
// every PC's camera aims at its own player (coop_camera.cpp), but the volume
// camera's step still walked EVERY player's interest record: with two it took
// its MULTI-PLAYER path (see ONE PRIMARY RECORD below: +0x1C0, +0x1C4 1.85,
// the players' spread +0x1E8), and when a partner died (their record leaves
// the list: "camera focus list after ... left") it switched to its
// one-player path in one frame. The same trick as a split-screen view's run:
// for the camera update the list holds only the record of the player this
// PC's camera follows (ours, or our carrier while we're a mask), the size
// class worked out for it alone (sub_82109EE0); every other record comes back
// after, the run's changes to ours kept. A partner joining, dying or leaving
// can't change this camera's rules any more.
// =============================================================================
namespace split_screen {
namespace {
// THE FOCUS PLAYER IS THIS PC'S (2026-12-24, findings/72 s.27). The game has
// one "focus player" (game object +40): the zone it draws the world from
// (sub_822E7A70), the zones it keeps, the listener, the camera's record.
// Online it was player 1 on every PC. Measured with two copies, the guest's
// player 54 units from the host's: the guest's ears were 9 units from the HOST
// and 46 from their own player; and in the playtest the guest's own area
// vanished the moment the host was somewhere else. Now it is the player this
// PC shows, for good, not only during the camera's step. (The game sets it
// from the camera's focus list, sub_821099C0: answered below too.)
void KeepOnlineFocus(uint32_t self, int follow) {
  (void)self;
  if (int32_t(Read32(kGameObject + kGameFocus)) == follow || !more_players::CharacterOfPlayer(follow)) return;
  REXLOG_INFO("Online: the game's focus player is {} (was {})", follow + 1, int32_t(Read32(kGameObject + kGameFocus)) + 1);
  Write32(kGameObject + kGameFocus, uint32_t(follow));
}

void RunOnlineCamera(PPCContext& ctx, uint8_t* base, uint32_t self) {
  const int follow = more_players::OnlineViewPlayer();
  if (follow < 0 || follow >= 4) {
    __imp__sub_82106C38(ctx, base);
    return;
  }
  KeepOnlineFocus(self, follow);
  const uint32_t titan = more_players::TitanOfPlayer(follow);
  const uint32_t body = titan ? titan : more_players::CharacterOfPlayer(follow);
  const uint32_t rb = Read32(self + kRecordsBegin), re = Read32(self + kRecordsEnd);
  const uint32_t own = body ? OwnRecord(self, body) : 0;
  if (REXCVAR_GET(debug_camera_message_trace)) {  // the list, whenever it changes
    static std::string told;
    std::string now = fmt::format("follow {} state {} body {:08X} own {} room {}:", follow + 1,
                                  Read32(kCoopState + 4 * uint32_t(follow)), body, own ? int((own - rb) / kRecordSize) : -1,
                                  (Read32(self + kRecordsRoom) - rb) / kRecordSize);
    for (uint32_t a = rb; a < re && re - rb < 0x1000; a += kRecordSize) {
      const uint32_t i = Read32(a + kRecordInterestAt);
      now += fmt::format(" [{:08X} interest {:08X} of {:08X} flags {:02X}]", Read32(a), i, i >= 0x40000000 ? Read32(i + 28) : 0,
                         i >= 0x40000000 ? *Guest(i + 56) : 0);
    }
    if (now != told) REXLOG_INFO("Online camera list {:08X}: {}", self, now);
    told = now;
  }
  // One record (or none of ours): nothing to hide, the original as it is.
  if (!own || re <= rb || re - rb >= 0x1000 || re - rb <= kRecordSize) {
    __imp__sub_82106C38(ctx, base);
    return;
  }
  // THE FOCUS IS THIS PLAYER TOO (2026-12-24 playtest: player 2's camera stopped
  // following them once they left their mask). The camera's target step
  // sub_82107290 takes the record of the game's FOCUS player (sub_82109770:
  // the focus list +492, game object +40), which is player 1 on every PC. With
  // only our own record in the list it found none and left the target where it
  // was: a guest's camera stood still for good from the moment they were on
  // foot (as a mask it follows its carrier, mostly player 1 = the focus, so it
  // looked fine). Same as a split-screen run (THE SOLO CAMERA'S FOCUS): for
  // the run both name our player, then they come back.
  uint8_t focus_saved[12];
  std::memcpy(focus_saved, Guest(self + kFocusList), sizeof(focus_saved));
  Write32(self + kFocusList, body);
  Write32(self + kFocusList + 4, 0);
  Write32(self + kFocusList + 8, self + kFocusList + 4);  // end pointer: one entry
  Write32(kGameObject + kGameFocus, uint32_t(follow));
  const std::vector<uint8_t> all(Guest(rb), Guest(rb) + (re - rb));
  const size_t own_at = own - rb;
  if (own != rb) std::memcpy(Guest(rb), all.data() + own_at, kRecordSize);
  Write32(self + kRecordsEnd, rb + kRecordSize);
  {
    const PPCContext before = ctx;
    ctx.r3.u64 = self;
    sub_82109EE0(ctx, base);  // the size class for this one player
    ctx = before;
  }
  __imp__sub_82106C38(ctx, base);
  std::memcpy(Guest(self + kFocusList), focus_saved, sizeof(focus_saved));
  // (The game's focus player stays ours: KeepOnlineFocus.)
  // The list back (as after a split-screen run): the others as they were, our
  // record as the run left it (if it's still there), records the run added.
  const uint32_t now_end = Read32(self + kRecordsEnd);
  const uint32_t room = Read32(self + kRecordsRoom);
  const uint32_t left = now_end >= rb && now_end - rb < 0x1000 ? (now_end - rb) / kRecordSize : 0;
  const std::vector<uint8_t> run(Guest(rb), Guest(rb) + left * kRecordSize);
  std::vector<uint8_t> list;
  for (size_t k = 0; k + kRecordSize <= all.size(); k += kRecordSize) {
    if (k == own_at) {
      if (left >= 1) list.insert(list.end(), run.begin(), run.begin() + kRecordSize);
      continue;
    }
    list.insert(list.end(), all.begin() + k, all.begin() + k + kRecordSize);
  }
  for (uint32_t k = 1; k < left; ++k) list.insert(list.end(), run.begin() + k * kRecordSize, run.begin() + (k + 1) * kRecordSize);
  if (room >= rb && rb + list.size() <= room) {
    std::memcpy(Guest(rb), list.data(), list.size());
    Write32(self + kRecordsEnd, rb + uint32_t(list.size()));
  }
  static int told_follow = -2;
  if (told_follow != follow) {
    told_follow = follow;
    REXLOG_INFO("Online camera: the one-player camera follows player {} (other players' records hidden from it)",
                follow + 1);
  }
}
}  // namespace
}  // namespace split_screen

namespace split_screen {
namespace {
// ONE PLAYER'S CAMERA RUN: the game's own one-player camera for player p. The
// live camera object (self) must hold p's state already (LoadCamera); after it
// g_cameras[p] holds the new state, view and lens, and the live object too.
// `players` = everybody whose camera runs this frame; `saved` = the registers
// at the Update's entry; `cut` = this camera starts afresh (it held another's
// state): its first run jumps instead of gliding. Used for every split-screen
// view and, since 2026-12-29, for the shared co-op camera (below).
void RunPlayerCamera(PPCContext& ctx, uint8_t* base, const PPCContext& saved, uint32_t self, int p, const int* players,
                     int count, bool cut) {
  CameraOf& c = g_cameras[p];
  uint8_t transition_saved[kTransitionEnd - kTransition];
  if (cut) {
    std::memcpy(transition_saved, Guest(self + kTransition), sizeof(transition_saved));
    Write32(self + kTransitionKind, 0);
    if (REXCVAR_GET(debug_split_camera_trace)) REXLOG_INFO("Split camera: player {}'s camera starts with a cut", p + 1);
  }
  ctx = saved;
  g_camera_player = p;
  // THE SOLO CAMERA'S FOCUS (2026-11-22, playtest: player 2's camera "still
  // tracks the other players", rises with player 2's jumps, jitters while
  // climbing). The volume camera follows its FOCUS: the first entry of its
  // focus list (camera +492 / +496, end pointer +500; more_players.cpp
  // "THE CAMERA'S FOCUS LIST") and the game object's +40 (the focus player,
  // sub_821099C0). Both stayed player 1 during player 2's run, so whatever
  // the camera works out from its focus (the jump hold, the lead ahead of a
  // running target) came from player 1. For each player's run the list
  // holds only that player's body (their titan when riding one) and +40 is
  // that player; both are put back after the run.
  uint8_t focus_saved[12];
  std::memcpy(focus_saved, Guest(self + kFocusList), sizeof(focus_saved));
  const uint32_t focus_player_saved = Read32(kGameObject + kGameFocus);
  const uint32_t titan = more_players::TitanOfPlayer(p);
  const uint32_t body = titan ? titan : more_players::CharacterOfPlayer(p);
  const bool refocus = body >= 0x40000000;
  if (refocus) {
    Write32(self + kFocusList, body);
    Write32(self + kFocusList + 4, 0);
    Write32(self + kFocusList + 8, self + kFocusList + 4);  // end pointer: one entry
    Write32(kGameObject + kGameFocus, uint32_t(p));
  }
  // Other players' interest flags (+56: 0x80 in the air ...) are one shared
  // byte each; this run must not change them (measured with `who`: player
  // 2's "in the air" set by the script at take-off was cleared 2 ms later
  // inside a camera run by sub_82105538's "landed lower" step, before
  // player 2's own run used it). Put back after the run.
  uint32_t other_interest[4] = {};
  uint8_t other_flags[4] = {};
  for (int q = 0; q < count; ++q) {
    const int o = players[q];
    if (o == p) continue;
    const uint32_t ot = more_players::TitanOfPlayer(o);
    const uint32_t ob = ot ? ot : more_players::CharacterOfPlayer(o);
    const uint32_t rec = ob ? OwnRecord(self, ob) : 0;
    if (rec) {
      other_interest[q] = Read32(rec + kRecordInterestAt);
      other_flags[q] = *Guest(other_interest[q] + 56);
    }
  }
  if (REXCVAR_GET(debug_split_camera_trace)) {
    const uint32_t mt = more_players::TitanOfPlayer(p);
    const uint32_t mb = mt ? mt : more_players::CharacterOfPlayer(p);
    const uint32_t rec = mb ? OwnRecord(self, mb) : 0;
    if (rec) {
      const uint32_t m = Read32(mb + 44);
      REXLOG_INFO("Split camera: before player {}'s run (list {:08X}): flags {:02X} blend {:.2f} held {:.2f} body y {:.2f}",
                  p + 1, Read32(self + kRecordsBegin), *Guest(Read32(rec + kRecordInterestAt) + 56), ReadFloat(rec + 8), ReadFloat(rec + 16),
                  m ? ReadFloat(m + 52) : 0.0f);
    }
  }
  // ONE PRIMARY RECORD: THE REAL SOLO CAMERA (2026-11-22, playtest: the
  // other players' cameras still "finicky, with extras"). The volume
  // camera's per-record step sub_82107000 counts the primary (group 0)
  // interest records it walks (+0x1E4); when that count isn't 1 it takes
  // its MULTI-PLAYER path (+0x1C0 = 1, +0x1C4 = 1.85, flag +0x1F8 0x80
  // cleared) and measures the players' spread (+0x1E8). Every run walked
  // all players' records (and the hidden players 3-4's), so no player's
  // camera was ever the one-player camera. For the run the list (+0xC4
  // begin, +0xC8 end, 36-byte records) holds ONLY this player's record (put
  // first); afterwards the list's bytes and end come back, with this
  // player's record as the run left it. (Read with Ghidra: sub_82107000.)
  const uint32_t rb = Read32(self + kRecordsBegin), re = Read32(self + kRecordsEnd);
  std::vector<uint8_t> all_records;
  uint32_t own_slot = 0;
  bool solo_list = false;
  {
    const uint32_t mt = more_players::TitanOfPlayer(p);
    const uint32_t mb = mt ? mt : more_players::CharacterOfPlayer(p);
    own_slot = mb ? OwnRecord(self, mb) : 0;
    if (own_slot && re > rb && re - rb < 0x1000 && re - rb > kRecordSize) {
      all_records.assign(Guest(rb), Guest(rb) + (re - rb));
      if (own_slot != rb) std::memcpy(Guest(rb), all_records.data() + (own_slot - rb), kRecordSize);
      Write32(self + kRecordsEnd, rb + kRecordSize);
      solo_list = true;
    }
  }
  // THE CAMERA'S SIZE CLASS, PER PLAYER (2026-12-16, parity test: player
  // 2 on the desert climbing wall sat 15.8 units back where player 1 sat
  // 14, the whole climb). Each interest carries a size class (CRASH,
  // STRONG, BEAR, CAPTAIN, BOSS, PROJECTILE: sub_82105518); a volume with
  // combat data (record +0x194 bit 7) pushes the zoom out for the biggest
  // class among the camera's interests (sub_821076B0 reads the current
  // class +0x1CC, primary list, and +0x1D8, secondary). The wanted class
  // (+0x1D0 / +0x1DC, current after 2 frames: +0x1D4 / +0x1E0 timers in the
  // Update) is worked out by sub_82109EE0 over the whole list, and only
  // when an interest is added, removed or re-prioritised: outside the
  // runs, over EVERY player's record. Player 1 riding a titan gave every
  // player's camera the titan's class, kept for good in the others' saved
  // state. Worked out again here with this player's one record in the list:
  // what the original computes with one player.
  if (solo_list) {
    const PPCContext before = ctx;
    ctx.r3.u64 = self;
    sub_82109EE0(ctx, base);
    ctx = before;
  }
  {
    RunCamera own_view(p);  // (THE GAME CAMERA DURING A PLAYER'S CAMERA RUN, above)
    __imp__sub_82106C38(ctx, base);
  }
  if (solo_list) {
    // The list back: every other record as it was, this player's as the
    // run left it. THE RUN MAY HAVE CHANGED THE LIST (2026-12-17): it may
    // have taken this player's record out (0 left) or added records (the
    // game appends at the end). The first version wrote the list back only
    // when exactly one record was left, so a change lost every OTHER
    // player's record for good. Now: the others always come back; this
    // player's record only if it is still there; records the run added
    // follow (as long as the list's room, +0xCC, allows).
    const uint32_t now_end = Read32(self + kRecordsEnd);
    const uint32_t room = Read32(self + kRecordsRoom);
    const uint32_t left = now_end >= rb && now_end - rb < 0x1000 ? (now_end - rb) / kRecordSize : 0;
    std::vector<uint8_t> run(Guest(rb), Guest(rb) + left * kRecordSize);
    std::vector<uint8_t> list;
    const size_t own_at = own_slot - rb;
    for (size_t k = 0; k + kRecordSize <= all_records.size(); k += kRecordSize) {
      if (k == own_at) {
        if (left >= 1) list.insert(list.end(), run.begin(), run.begin() + kRecordSize);
        continue;
      }
      list.insert(list.end(), all_records.begin() + k, all_records.begin() + k + kRecordSize);
    }
    for (uint32_t k = 1; k < left; ++k) {  // added by the run
      list.insert(list.end(), run.begin() + k * kRecordSize, run.begin() + (k + 1) * kRecordSize);
    }
    if (room >= rb && rb + list.size() <= room) {
      std::memcpy(Guest(rb), list.data(), list.size());
      Write32(self + kRecordsEnd, rb + uint32_t(list.size()));
    }
  }
  for (int q = 0; q < count; ++q) {
    if (other_interest[q]) *Guest(other_interest[q] + 56) = other_flags[q];
  }
  if (refocus) {
    std::memcpy(Guest(self + kFocusList), focus_saved, sizeof(focus_saved));
    Write32(kGameObject + kGameFocus, focus_player_saved);
  }
  g_camera_player = -1;
  if (cut) std::memcpy(Guest(self + kTransition), transition_saved, sizeof(transition_saved));
  if (REXCVAR_GET(debug_split_camera_trace)) TraceCamera(self, p, "split");
  SaveCamera(self, c);
  ViewFromMatrix(self, c);
  c.lens_valid = g_settings != 0;
  if (c.lens_valid) c.lens[0] = Read32(g_settings + 4), c.lens[1] = Read32(g_settings + 0xC);
  NoteFacing(ctx, base, true, p, c.view + 3);  // the stick's meaning for this player
  if (REXCVAR_GET(debug_split_camera_trace)) {
    // + the volume the camera picked (+264, -1 = none) and the player's zone.
    const uint32_t t = more_players::TitanOfPlayer(p);
    const uint32_t body = t ? t : more_players::CharacterOfPlayer(p);
    REXLOG_INFO("Split camera: frame {} player {} pos {:.3f} {:.3f} {:.3f} dir {:.3f} {:.3f} {:.3f} volume {} "
                "zone {:08X} target {:.2f} {:.2f} {:.2f} lens {:08X} {:08X} records {} changed {} own flags {:02X} "
                "hold {:.2f} interest {:08X}",
                g_camera_frame, p + 1, c.view[0], c.view[1], c.view[2], c.view[3], c.view[4], c.view[5],
                int32_t(Read32(self + 264)), body ? Read32(body + 40) : 0, ReadFloat(self + 0xE4),
                ReadFloat(self + 0xE8), ReadFloat(self + 0xEC), c.lens[0], c.lens[1],
                c.records.size() / kRecordSize, g_records_changed, OwnInterestFlags(self, body, 0),
                OwnInterestHold(self, body),
                OwnRecord(self, body) ? Read32(OwnRecord(self, body) + kRecordInterestAt) : 0);
  }
}
}  // namespace
}  // namespace split_screen

// =============================================================================
// THE SHARED CO-OP CAMERA (2026-12-29, findings/28 s.15): one picture made
// from every player's own camera. The same per-player runs as split screen,
// then coop_camera::Compose blends their views, and the blend goes into the
// live camera object's final matrix (+0x1C: right, up, forward, position =
// exactly what the render camera is set from) and the lens settings.
//
// The live object keeps being ONE player's real camera, the lead's
// (g_shared_live): the blend is written over its matrix only after the
// lead's run and taken out again before the next frame's, so the game's own
// smoothing never sees it. When everybody but one has faded out, the blend is
// that player's camera to the digit and the original simply goes on from the
// live object (Settled).
// =============================================================================
namespace split_screen {
namespace {
bool g_shared_on = false;     // the shared camera made the last volume view
int g_shared_live = -1;       // whose camera the live object holds
uint32_t g_shared_self = 0;   // the volume camera it runs on (another level = another object)
uint8_t g_shared_pure[64];    // the live object's own matrix, before the blend went in
uint8_t g_shared_shown[64];   // the blend as written

// The live object's own matrix and lens back (if nobody else wrote it since).
void TakeOutBlend(uint32_t self) {
  if (std::memcmp(Guest(self + kMatrix), g_shared_shown, 64) == 0) std::memcpy(Guest(self + kMatrix), g_shared_pure, 64);
  if (g_settings && g_shared_live >= 0 && g_cameras[g_shared_live].lens_valid) {
    Write32(g_settings + 4, g_cameras[g_shared_live].lens[0]);
    Write32(g_settings + 0xC, g_cameras[g_shared_live].lens[1]);
  }
}
bool g_solo_before = false;   // the original's own volume camera made the view just before this one
void StopShared() {
  g_shared_on = false;
  g_shared_live = -1;
}

// Everybody on foot or riding a titan now, in player order.
int SharedPlayers(int players[4]) {
  int count = 0;
  Vec at;
  for (int p = 0; p < 4; ++p) {
    if (Read32(kCoopState + 4 * uint32_t(p)) == 2 && BodyOf(p, at)) players[count++] = p;
  }
  return count;
}

// The volume camera's Update for the shared picture (r3 = self, f1 = the time
// step). False = not ours this frame (one player, a cutscene, the setting off).
bool RunSharedCamera(PPCContext& ctx, uint8_t* base, uint32_t self) {
  const bool wanted = coop_camera::Wanted() && more_players::InPlay() && !more_players::Loading() && !InCinematic();
  int players[4];
  const int count = wanted ? SharedPlayers(players) : 0;
  if (g_shared_on && (!wanted || g_shared_self != self)) {
    if (g_shared_self == self) TakeOutBlend(self);
    StopShared();
  }
  const bool scene_cut = coop_camera::TakeSceneCut();
  if (!wanted || (count < 2 && !g_shared_on)) {
    g_solo_before = wanted && self == g_shared_self;
    g_shared_self = self;
    return false;
  }
  if (scene_cut) {
    // Back from a scripted shot: the picture cut, so everybody starts afresh.
    g_solo_before = false;
    if (g_shared_on) TakeOutBlend(self);
    StopShared();
    if (count < 2) return false;
  }
  if (g_shared_on) TakeOutBlend(self);
  if (g_shared_on && count == 1 && players[0] == g_shared_live && coop_camera::Settled()) {
    StopShared();  // one player left, nothing to ease: the original goes on from here
    g_solo_before = true;
    return false;
  }
  ++g_camera_frame;
  DropBlankRecords(self);
  CarryRecordEvents(self);
  g_settings = CameraSettings(ctx, base);
  bool afresh = false;
  if (!g_shared_on) {
    // THE PICTURE CUT (a new level, back from a cutscene): every camera starts
    // with a cut, the live one too. For a frame or two around a cutscene the
    // original ran with both players' records = its two-player distance (20
    // where one player's is 12), and the shared picture then crept in from
    // there for a second (measured after N. Gin's lab).
    afresh = !g_solo_before;
    // Starting: the live object is the original's camera, on its focus player.
    for (CameraOf& c : g_cameras) c.valid = false;
    const int32_t focus = int32_t(Read32(kGameObject + kGameFocus));
    g_shared_live = players[0];
    for (int v = 0; v < count; ++v) {
      if (players[v] == focus) g_shared_live = focus;
    }
    g_shared_self = self;
    coop_camera::Reset(!g_solo_before);
  }
  const PPCContext saved = ctx;
  // What happened to the live object since its last run (messages, scripts)
  // belongs to the player it holds.
  CameraOf live;
  SaveCamera(self, live);
  if (g_shared_live >= 0) {
    CameraOf& c = g_cameras[g_shared_live];
    const bool known = c.valid;
    SaveCamera(self, c);
    if (!known && g_settings) c.lens[0] = Read32(g_settings + 4), c.lens[1] = Read32(g_settings + 0xC), c.lens_valid = true;
  }
  coop_camera::SoloView views[4];
  for (int v = 0; v < count; ++v) {
    views[players[v]].in_game = true;
    views[players[v]].titan = more_players::TitanOfPlayer(players[v]) != 0;
  }
  const int lead = coop_camera::LeadPlayer(views);
  const float dt = float(ctx.f1.f64);
  // NOBODY ON FOOT (all dead at once, both hopping): the original's own step,
  // shown as the last lead's camera.
  if (count == 0) {
    __imp__sub_82106C38(ctx, base);
    if (g_shared_live < 0) return true;
    CameraOf& c = g_cameras[g_shared_live];
    SaveCamera(self, c);
    ViewFromMatrix(self, c);
    players[0] = g_shared_live;
    views[g_shared_live].in_game = true;
  }
  const int runs = std::max(count, 1), shown_lead = count ? lead : g_shared_live;
  for (int v = 0; v < count; ++v) {
    // The lead last: the live object stays their camera.
    int order[4], n = 0;
    for (int k = 0; k < count; ++k) {
      if (players[k] != lead) order[n++] = players[k];
    }
    order[n++] = lead;
    const int p = order[v];
    CameraOf& c = g_cameras[p];
    const bool known = c.valid && c.behaviour == self && !afresh;
    LoadCamera(self, known ? c : live);
    if (known && c.lens_valid && g_settings) Write32(g_settings + 4, c.lens[0]), Write32(g_settings + 0xC, c.lens[1]);
    views[p].cut = !known;
    RunPlayerCamera(ctx, base, saved, self, p, players, count, !known);
    // A FRESH CAMERA RUNS TWICE: the Update places the camera (sub_82108780)
    // with the distance of the frame BEFORE and only then works out the new
    // one (sub_821076B0), so after a cut its first frame is as far away as the
    // camera it was copied from (20 instead of 12 after a cutscene).
    if (!known) RunPlayerCamera(ctx, base, saved, self, p, players, count, true);
  }
  for (int v = 0; v < runs; ++v) {
    const int p = players[v];
    const CameraOf& c = g_cameras[p];
    coop_camera::SoloView& view = views[p];
    auto number = [&c](uint32_t at) {  // a float of the saved state, by its offset in the object
      uint32_t w;
      std::memcpy(&w, at >= kStateB ? c.b + (at - kStateB) : c.a + (at - kStateA), 4);
      w = __builtin_bswap32(w);
      float f;
      std::memcpy(&f, &w, 4);
      return f;
    };
    for (int i = 0; i < 3; ++i) {
      view.eye[i] = c.view[i], view.forward[i] = c.view[3 + i], view.up[i] = c.view[6 + i];
      view.target[i] = number(0xE4 + 4 * uint32_t(i));
    }
    if (!coop_camera::SoloPoint(p, view.feet)) std::memcpy(view.feet, view.target, sizeof(view.feet));
    view.zoom = number(0x128);
    view.fov = c.lens_valid ? FovOfLens(c.lens[0], 0) : 0.0f;  // (for a 16:9 picture)
    if (view.fov < 0.2f || view.fov > 2.6f) view.fov = 1.113f;
    // Their volume's designed range: the index as their run left it.
    const uint32_t volume_now = Read32(self + 0x108);
    uint32_t index;
    std::memcpy(&index, c.b + (0x108 - kStateB), 4);
    Write32(self + 0x108, __builtin_bswap32(index));
    coop_camera::VolumeZoomRange(self, view.zoom_min, view.zoom_max);
    Write32(self + 0x108, volume_now);
  }
  g_shared_live = shown_lead;
  coop_camera::SharedView shown;
  const bool good = coop_camera::Compose(ctx, base, views, shown_lead, dt, shown);
  std::memcpy(g_shared_pure, Guest(self + kMatrix), 64);
  if (good) {
    // Right-handed or left-handed as the game's own matrix is.
    float right[3], own = 0;
    for (int i = 0; i < 3; ++i) {
      const int j = (i + 1) % 3, k = (i + 2) % 3;
      right[i] = shown.up[j] * shown.forward[k] - shown.up[k] * shown.forward[j];
      own += right[i] * ReadFloat(self + kMatrix + 4 * uint32_t(i));
    }
    for (int i = 0; i < 3; ++i) {
      const uint32_t at = self + kMatrix + 4 * uint32_t(i);
      WriteFloat(at, own < 0 ? -right[i] : right[i]);
      WriteFloat(at + 16, shown.up[i]);
      WriteFloat(at + 32, shown.forward[i]);
      WriteFloat(at + 48, shown.eye[i]);
    }
    // Back to the settings' 4:3 lens (FovOfLens the other way round).
    if (g_settings) WriteFloat(g_settings + 4, 2.0f * std::atan(std::tan(0.5f * shown.fov) * 0.75f));
  }
  std::memcpy(g_shared_shown, Guest(self + kMatrix), 64);
  g_shared_on = true;
  NoteFacing(ctx, base, false, -1, nullptr);  // the stick means what the shared picture shows
  RememberLiveRecords(self);
  RememberLiveState(self);
  return true;
}
}  // namespace
}  // namespace split_screen

// =============================================================================
// THE FREE CAMERA'S PLACE (2027-01-01, players/free_look.h, findings/78). The
// original camera runs as always; then free_look::Drive turns its view into
// the one to show. Same way in as the shared co-op camera above: the view is
// written over the live object's final matrix (+0x1C) and lens, and taken out
// again before the next run, so the original's own smoothing never sees it.
// =============================================================================
namespace split_screen {
namespace {
uint32_t g_free_self = 0;      // the volume camera the free view is written into (0 = none)
uint8_t g_free_pure[64], g_free_shown[64];
uint32_t g_free_lens = 0, g_free_lens_shown = 0;  // the settings' +4 word before / as written (0 = not written)
uint32_t g_free_last_self = 0;     // the volume camera of the last run: another one = another level

void TakeOutFreeView() {
  if (!g_free_self) return;
  if (std::memcmp(Guest(g_free_self + kMatrix), g_free_shown, 64) == 0) std::memcpy(Guest(g_free_self + kMatrix), g_free_pure, 64);
  if (g_free_lens && g_settings && Read32(g_settings + 4) == g_free_lens_shown) Write32(g_settings + 4, g_free_lens);
  g_free_self = 0, g_free_lens = 0;
}
// The picture was cut since the last volume camera run (asked once per frame):
// a new level's camera, or a cutscene's / scripted shot in between.
bool TakeFreeCut(uint32_t self) {
  const bool cut = g_shot_since_run || self != g_free_last_self;
  if (self != g_free_last_self) seen_scenery::Forget();
  g_shot_since_run = false, g_free_last_self = self, g_volume_run_frame = g_render_frame;
  return cut;
}
// Player p's view through free_look, around player `body`: themself, or online
// the one carrying them while they are a mask (the camera stays theirs: their
// stick, their mouse, their settings). `view` = position, direction, up (in and
// out), `lens` = the camera settings' +4 word (in and out).
bool FreeView(PPCContext& ctx, uint8_t* base, uint32_t self, int p, int body, bool cut, bool own_picture, float dt, float view[9],
              uint32_t& lens) {
  Vec at;
  if (!BodyOf(body, at)) return false;
  free_look::Subject s;
  for (int i = 0; i < 3; ++i) s.target[i] = ReadFloat(self + 0xE4 + 4 * uint32_t(i));
  s.feet[0] = at.x, s.feet[1] = at.y, s.feet[2] = at.z;
  s.titan = more_players::TitanOfPlayer(body) != 0;
  s.underground = more_players::Underground(body);
  // A room whose camera never moves: its volume's nearest and farthest distance
  // are the same AND close (the house: 6). The same alone isn't enough: one
  // outdoor volume in ten has a fixed distance, all of 12 and more (counted in
  // four levels, 2027-01-01). (`self` holds this player's own run here.)
  float zoom_min = 0, zoom_max = 0;
  s.pinned = coop_camera::VolumeZoomRange(self, zoom_min, zoom_max) && zoom_max - zoom_min < 0.01f && zoom_max < 9.0f;
  s.cut = cut, s.own_picture = own_picture;
  free_look::View v;
  std::memcpy(v.eye, view, 12), std::memcpy(v.forward, view + 3, 12), std::memcpy(v.up, view + 6, 12);
  v.fov = FovOfLens(lens, 0);  // (for a 16:9 picture)
  if (v.fov < 0.2f || v.fov > 2.6f) v.fov = 1.113f;
  if (!free_look::Drive(ctx, base, p, s, dt, v)) return false;
  std::memcpy(view, v.eye, 12), std::memcpy(view + 3, v.forward, 12), std::memcpy(view + 6, v.up, 12);
  const float four_three = 2.0f * std::atan(std::tan(0.5f * v.fov) * 0.75f);  // FovOfLens the other way round
  std::memcpy(&lens, &four_three, 4);
  return true;
}
// `view` into the live object's matrix (its own kept for TakeOutFreeView).
void ShowFreeView(uint32_t self, const float view[9], uint32_t lens, bool write_lens) {
  const float* f = view + 3;
  const float* u = view + 6;
  std::memcpy(g_free_pure, Guest(self + kMatrix), 64);
  float right[3];
  for (int i = 0; i < 3; ++i) {
    const int j = (i + 1) % 3, k = (i + 2) % 3;
    right[i] = u[j] * f[k] - u[k] * f[j];
  }
  // Right- or left-handed as the game's own matrix is: right . (up x forward).
  float m[9];
  for (int i = 0; i < 9; ++i) m[i] = ReadFloat(self + kMatrix + 16 * uint32_t(i / 3) + 4 * uint32_t(i % 3));
  const float hand = (m[4] * m[8] - m[5] * m[7]) * m[0] + (m[5] * m[6] - m[3] * m[8]) * m[1] + (m[3] * m[7] - m[4] * m[6]) * m[2];
  for (int i = 0; i < 3; ++i) {
    const uint32_t at = self + kMatrix + 4 * uint32_t(i);
    WriteFloat(at, hand < 0 ? -right[i] : right[i]);
    WriteFloat(at + 16, u[i]);
    WriteFloat(at + 32, f[i]);
    WriteFloat(at + 48, view[i]);
  }
  std::memcpy(g_free_shown, Guest(self + kMatrix), 64);
  g_free_self = self;
  if (write_lens && g_settings) {
    g_free_lens = Read32(g_settings + 4), g_free_lens_shown = lens;
    Write32(g_settings + 4, lens);
  }
}
// ONE PICTURE (alone, online, and the glide into the shared co-op picture):
// whatever the live object shows now, through player p's free camera.
void FreeViewOnLive(PPCContext& ctx, uint8_t* base, uint32_t self, int p, int body, bool cut, bool own_picture, float dt) {
  if (p < 0 || p > 3 || body < 0 || body > 3) return;
  if (!g_settings) g_settings = CameraSettings(ctx, base);
  CameraOf live;
  ViewFromMatrix(self, live);
  uint32_t lens = g_settings ? Read32(g_settings + 4) : 0;
  if (!FreeView(ctx, base, self, p, body, cut, own_picture, dt, live.view, lens)) return;
  ShowFreeView(self, live.view, lens, true);
}
}  // namespace
}  // namespace split_screen

extern "C" REX_FUNC(sub_82106C38) {
  using namespace split_screen;
  const uint32_t self = ctx.r3.u32;
  const float step = float(ctx.f1.f64);
  TakeOutFreeView();  // the original goes on from its own view
  const bool free_cut = Read32(self) == kVolumeVtable && TakeFreeCut(self);
  int players[4];
  Vec at[4];
  const int count = Read32(self) == kVolumeVtable ? ViewPlayers(players, at) : 0;
  if (count >= 2 && g_shared_on) {  // split screen just came on: the live object back to one player's camera
    if (g_shared_self == self) TakeOutBlend(self);
    StopShared();
    for (CameraOf& c : g_cameras) c.valid = false;
  }
  // THE SHARED CO-OP CAMERA (above): split screen off, 2+ players in one picture.
  if (count < 2 && Read32(self) == kVolumeVtable && RunSharedCamera(ctx, base, self)) {
    // A partner just joined a player with the free camera: it glides into the
    // shared picture (and the others' are off already).
    for (int p = 0; p < 4; ++p) {
      if (free_look::Steering(p) || p == g_shared_live) FreeViewOnLive(ctx, base, self, p, p, free_cut, false, step);
      if (g_free_self) break;
    }
    return;
  }
  if (count < 2) {
    for (CameraOf& c : g_cameras) c.valid = false;  // start again from the shared camera
    NoteFacing(ctx, base, false, -1, nullptr);
    if (net::Active() && Read32(self) == kVolumeVtable) {
      NotePartnerCameras(ctx, base);
      RunOnlineCamera(ctx, base, self);  // ONLINE: THE ONE-PLAYER CAMERA, ALWAYS (above)
    } else {
      __imp__sub_82106C38(ctx, base);
    }
    if (REXCVAR_GET(debug_split_camera_trace) && Read32(self) == kVolumeVtable) {
      // PARITY TRACE (2026-12-16): the same "Cam" line as the split runs'
      // below, for the ONE shared camera (one player, or split screen off),
      // so a solo run and a split run of the same input can be compared
      // frame by frame (scratch tool parity.py).
      const int32_t focus = int32_t(Read32(kGameObject + kGameFocus));
      TraceCamera(self, focus >= 0 && focus < 4 ? focus : 0, "solo");
    }
    if (Read32(self) == kVolumeVtable && more_players::InPlay()) {  // THE FREE CAMERA'S PLACE (above)
      const int32_t focus = int32_t(Read32(kGameObject + kGameFocus));
      const int body = net::Active() ? more_players::OnlineViewPlayer() : focus;
      const int p = net::Active() ? net::LocalSlot() : focus;
      FreeViewOnLive(ctx, base, self, p, body, free_cut, p >= 0 && p < 4 && free_look::Why(p) != free_look::Blocked::kSharedPicture, step);
      if (!net::Active() && free_look::Steering(p)) RefreshRoots(ctx, base);  // (whose stick: CrashMomSplitHeldFacing)
    }
    return;
  }
  ++g_camera_frame;
  DropBlankRecords(self);
  ReportOutsideChanges(self);  // (debug: what changed the live camera between frames)
  CarryRecordEvents(self);
  MirrorJumpFlags(ctx, base, self, players, count);
  NoteFacing(ctx, base, true, -1, nullptr);  // this frame's root controllers
  g_settings = CameraSettings(ctx, base);
  const PPCContext saved = ctx;
  CameraOf main_state;
  SaveCamera(self, main_state);  // the live state = the first view's player's camera
  for (int v = 1; v <= count; ++v) {
    const int p = players[v % count];  // the others first, the first view's player last
    CameraOf& c = g_cameras[p];
    // A CAMERA THAT STARTS FROM ANOTHER'S STARTS WITH A CUT (2026-12-16, test:
    // N. Gin's lab cutscene with player 2 waiting 25 units away: after it,
    // player 2's view started at player 1's camera and flew 45 units across
    // the level in half a second, up to 4.9 units a frame). Split screen is
    // off during cutscenes (and with one view), and the other players'
    // cameras then start again from the shared one. The original, after a
    // cutscene or any switch back to the volume camera, CUTS to the player:
    // its transition kind +0xA8 = 0 makes every smoother of the run jump to
    // its target (sub_82108780: the camera point +0x194 and the lead +0x1A4;
    // sub_821076B0: the zoom +296; sub_821078A8: the lens) instead of
    // gliding. So a camera made from the shared one gets its first run with
    // kind 0; the transition words +0xA4..+0xC0 are the shared camera's again
    // after it.
    if (g_masked_by[p] >= 0 && (Read32(kCoopState + 4 * uint32_t(p)) != 1 || more_players::HostPlayerOf(p) < 0)) {
      // OUT OF THE MASK this frame (the game detaches the mask, no host any
      // more, a frame before the player's state leaves 1): from this run on
      // their camera's target eases from the host's camera target (the view
      // they were shown; their saved camera is still the host's copy) to
      // their own (HandOffPoint): the mask sits ~2 units off its host, and
      // the camera follows its target rigidly (a 2.5-unit snap measured).
      HandOff& h = g_handoff[p];
      std::memcpy(h.from, c.b + (0xE4 - kStateB), 12);
      for (float& f : h.from) {
        uint32_t w;
        std::memcpy(&w, &f, 4);
        w = __builtin_bswap32(w);
        std::memcpy(&f, &w, 4);
      }
      h.since = std::chrono::steady_clock::now();
      h.active = std::isfinite(h.from[0]) && std::isfinite(h.from[1]) && std::isfinite(h.from[2]);
      g_masked_by[p] = -1;
      if (REXCVAR_GET(debug_split_camera_trace)) REXLOG_INFO("Split camera: player {} out of the mask: hand-off", p + 1);
    }
    bool cut = false;
    if (v == count) {
      LoadCamera(self, main_state);
    } else if (c.valid && c.behaviour == self) {
      LoadCamera(self, c);
    } else {
      LoadCamera(self, main_state);  // a new camera starts where the shared one is
      cut = true;
    }
    RunPlayerCamera(ctx, base, saved, self, p, players, count, cut);
    // THE FREE CAMERA'S PLACE (above): what this player's view shows; the saved
    // state stays the original's. A mask is shown its carrier's view.
    if (CameraSourceOf(p) == p) {
      uint32_t lens = c.lens_valid ? c.lens[0] : 0;
      if (FreeView(ctx, base, self, p, p, free_cut || cut, true, step, c.view, lens)) {
        if (c.lens_valid) c.lens[0] = lens;
        NoteFacing(ctx, base, true, p, c.view + 3);
        if (v == count) ShowFreeView(self, c.view, lens, false);  // the live object = the first view's player
      }
    }
  }
  // A MASK'S OWN CAMERA FOLLOWS ITS HOST'S (2026-12-16, a replay of a real
  // two-player session: player 2 jumped out of the mask and their view flew
  // 3 units a frame for a quarter of a second). A mask is shown its host's
  // view (CameraSourceOf), but its own camera kept running on the mask, out
  // of sight, and was 6 minutes stale when they stepped out. Now a mask's own
  // saved camera is its host's after every frame (not the first view's: that
  // one is the live object): stepping out continues from exactly what they
  // were seeing, and their camera then follows them off the shoulders.
  for (int v = 1; v < count; ++v) {
    const int p = players[v];
    const int host = CameraSourceOf(p);
    const int was = g_masked_by[p];
    if (host != p && host >= 0 && host < 4 && g_cameras[host].valid) {
      g_cameras[p] = g_cameras[host];
      g_masked_by[p] = host;
      free_look::FollowHost(p, host);
    } else {
      g_masked_by[p] = -1;
    }
    if (was != g_masked_by[p] && REXCVAR_GET(debug_split_camera_trace)) {
      REXLOG_INFO("Split camera: player {}'s view is {} (state {})", p + 1,
                  g_masked_by[p] >= 0 ? fmt::format("player {}'s (a mask)", g_masked_by[p] + 1) : std::string("their own"),
                  Read32(kCoopState + 4 * uint32_t(p)));
    }
  }
  RememberLiveRecords(self);  // (events since this point reach every player next frame)
  RememberLiveState(self);
}


// =============================================================================
// FAR PLAYERS DIED (2026-11-21). In split screen a player who walked far enough
// from player 1 died on the spot: no fall, no hit. Found with the debug console
// (`who` on the game object's alive bytes +36..+39 = the death message reached
// Crash from CPhysicsBehaviour's Update sub_8217D0A0 +0x3B4) and Ghidra:
//
// THE GAME'S RULE (physics Update): every step it looks up the zone at the
// body's new position (sub_822E6AA0). No zone, or a zone that isn't LOADED
// (+0x254 != 2): the body is put back and stopped; then, unless the body is
// the camera's FOCUS player (game +0x28), it gets a DEATH message (kind 1, the
// one kill volumes send). The focus player instead just waits for the zone
// (zone manager +0x34 = 1).
//
// WHICH ZONES ARE LOADED: the zone manager (*(0x8259B190) + 100) streams the
// level around ONE zone, +0x28 = the focus player's: sub_822E7298 (r3 manager,
// r4 that zone) makes the wanted set +0x6C = the zone + its neighbours (zone
// +0x198, a sorted list; sub_822E57D0 = sorted union), then common = old
// (+0x68) AND new -> +0x58 (sub_822E5750), unload = old - common -> +0x48,
// load = new - common -> +0x38 (sub_822E5688, a - b). Its idle state runs that
// every frame and starts loading when the load list isn't empty. Lists are
// {begin, end, capacity} of zone pointers sorted by address.
//
// With one shared camera a partner never gets past the focus player's
// neighbours (the camera keeps them together, the catch-up pulls them back);
// with a view each, they do, and the first step into an unloaded zone kills
// them (seen live: player 1 walked ~130 units away, the zone player 2 stood
// in was unloaded, player 2's next step = death).
//
// THE FIX, while split screen is on in a level:
//  1. EVERY PLAYER'S SURROUNDINGS STAY LOADED: each player's zone and its
//     neighbours are merged into the wanted set (wrapper below: the original
//     first, then the game's own sorted union, then the three set operations
//     again) = the original's set around the focus player, once per player.
//     The lists hold 10 zones; they get bigger arrays from the game's `new`
//     first (room for every zone of the level). NOT the whole level: Wumpa
//     Island's 26 zones at once ran the texture loader out of memory (crash).
//  2. safety net: a player in game stepping into a zone that isn't loaded YET
//     (a neighbour still loading, or more players' sets than fit) is put back
//     like the focus player, without the death message (CrashMomSplitFarStep,
//     mid-function hook at the focus comparison 0x8217D404). A position in NO
//     zone at all still kills (that path skips the comparison): the
//     original's way out of the level's bounds.
// =============================================================================
REXCVAR_DEFINE_INT32(debug_zone_guard_pretend_free_mb, -1, "CrashMoM",
                     "Debug: the far players' zone guard believes this many MB of graphics memory are free "
                     "(-1 = the real number); tests the guard without running out");
// (2026-12-18, user: online features are not switches: "it's always on, that's the point
// of online". The flag online_far_players was removed; this is always on online.)

namespace split_screen {
namespace {

constexpr uint32_t kGameGlobal = 0x8259B190;        // *(it) = the game's world object
constexpr uint32_t kZoneManagerOfGame = 100;        // +100 = the zone manager
constexpr uint32_t kOldSet = 0x68, kNewSet = 0x6C;  // manager: list pointers
constexpr uint32_t kCommon = 0x58, kUnload = 0x48, kLoad = 0x38;  // manager: lists in place

// Every player in a level: co-op state 2 (on foot or riding a titan) or 3
// (turning into a mask). Masks ride a partner: their partner's zone counts.
bool InGame(int p) {
  const uint32_t state = Read32(kCoopState + 4 * p);
  return state == 2 || state == 3;
}

}  // namespace

// Keep every player's surroundings loaded: split screen on, in a level, not
// loading.
// Cutscenes INCLUDED (the views are full screen there, but the far players
// are still far: unloading their ground would kill them afterwards).
// ONLINE TOO (2026-12-18, always on online): each PC's camera follows only
// ITS player, so the original streamed zones around that player alone. A
// partner on another PC who walked off stood in ground this PC never loaded:
// their copy was killed by the physics' "unloaded zone" rule, and the host
// (which runs the enemies for everyone) had no enemies or props around them.
// The split-screen answer is the same here: every player's zone + its
// neighbours stay loaded on every PC, and a copy stepping into a zone still
// on its way in is held back, not killed.
bool KeepsEveryPlayersZone() {
  const bool wanted = Wanted() || net::Active();
  return wanted && more_players::InPlay() && !more_players::Loading();
}

bool IsPlayerBody(uint32_t actor) {
  if (!actor) return false;
  for (int p = 0; p < 4; ++p) {
    if (InGame(p) && (more_players::CharacterOfPlayer(p) == actor || more_players::TitanOfPlayer(p) == actor)) {
      return true;
    }
  }
  return false;
}

}  // namespace split_screen

extern "C" REX_FUNC(__imp__sub_822E7298);
extern "C" REX_FUNC(sub_822E57D0);  // sorted union: r3 list += r4 list
extern "C" REX_FUNC(sub_822E5750);  // r3 = r4 AND r5
extern "C" REX_FUNC(sub_822E5688);  // r3 = r4 - r5
extern "C" REX_FUNC(__imp__sub_8227E9C8);  // the game's `new` (r3 = bytes; current heap)
extern "C" REX_FUNC(__imp__sub_82357128);  // the heap REGION an address lies in (-1 = none)

namespace split_screen {
namespace {

// The game's heaps (as world/zone_lists.cpp): region i's heap id at
// 0x8256D1B4 + 8i, the heap `new` takes from at 0x825711EC.
constexpr uint32_t kRegionHeaps = 0x8256D1B4, kCurrentHeap = 0x825711EC;
constexpr uint32_t kLevelHeapAllocated = 0x8259B182;  // byte: s_LevelHeapAllocated (byMemory.cpp)
constexpr uint32_t kZonesBegin = 0x14, kZonesEnd = 0x18;  // manager: every zone of the level
constexpr uint32_t kZoneNeighbours = 0x198;  // zone: sorted {begin, end} of the zones next to it
constexpr uint32_t kActorZone = 40;          // actor: its zone

// List `list` ({begin, end, capacity}) gets room for `entries`: a bigger
// array, entries copied. The old array is left alone (the manager may still
// be walking it this frame): a few dozen bytes, once.
//
// WHERE THE ARRAY COMES FROM (2026-12-15, the freeze after a level change):
// these lists belong to the zone manager, made at boot in the PERMANENT heap
// (heap 3). That heap is a plain STACK allocator (sub_8227E290: a moving
// "next free" pointer, nothing is ever given back), and once a level's heap
// is carved out there is almost no room left in it. The first version grew
// the lists there at every level change (10 -> 17 at the first level, 17 ->
// 26 entering Wumpa Island): the 5th list's 104 bytes no longer fitted, the
// allocator ASSERTED (DbgBreakPoint) and the game stopped under the loading
// screen (black views, frozen). So now:
//   - the port's own pool (system/guest_pool.h) gives the array when it is
//     answering for the game's heaps (the default, no emulated GPU): the
//     game's `delete` frees pool blocks too, so even a list the manager frees
//     itself stays safe; the original heaps are not touched at all;
//   - only with the emulated GPU (no pool) the game's `new` is asked, after
//     checking the stack allocator's room first (no assert any more: no room
//     = the lists are left as they are and split screen keeps the original's
//     zones, far players held back at unloaded ground instead of a freeze);
//   - the lists grow to at least kMinRoom entries at once (more than any
//     level's zone count seen: Wumpa Island 26), so a session grows them ONCE.
constexpr uint32_t kMinRoom = 64;
constexpr uint32_t kPoolOwner = 0x53504C54;  // 'SPLT': never a heap object
constexpr uint32_t kHeapTable = 0x8256F1D0;  // game heap id i: object at +16i
constexpr uint32_t kPermanentHeap = 3;

// Room left in a stack-style heap object (sub_8227E290's fields: +8 end,
// +12 next free). 0 = unknown shape: treat as full.
uint32_t StackHeapRoom(uint32_t heap_id) {
  const uint32_t object = Read32(kHeapTable + 16 * heap_id);
  if (object < 0x40000000) return 0;
  const uint32_t end = Read32(object + 8), next = Read32(object + 12);
  return (next && end > next && end - next < 0x10000000) ? end - next : 0;
}

bool EnsureRoom(PPCContext& ctx, uint8_t* base, uint32_t list, uint32_t entries) {
  const uint32_t begin = Read32(list), end = Read32(list + 4), cap = Read32(list + 8);
  if (begin < 0x40000000 || end < begin || cap < end) return false;
  if ((cap - begin) / 4 >= entries) return true;
  const uint32_t want = std::max(entries, kMinRoom);
  uint32_t array = 0;
  if (game_memory::PoolActive()) {
    array = guest_pool::Alloc(want * 4, 16, kPoolOwner);
  } else {
    const PPCContext saved = ctx;
    ctx.r3.u64 = begin;
    __imp__sub_82357128(ctx, base);
    const int32_t region = int32_t(ctx.r3.u32);
    ctx = saved;
    if (region < 0) return false;  // not the game's heaps: leave it
    const uint32_t heap_id = Read32(kRegionHeaps + 8 * uint32_t(region));
    // The permanent heap: only with room to spare (its allocator asserts
    // when full). Other heaps (dlmalloc) just answer 0 when full.
    if (heap_id == kPermanentHeap && StackHeapRoom(heap_id) < want * 4 + 4096) {
      static bool told = false;
      if (!told) {
        told = true;
        REXLOG_WARN("Split screen: no room in the permanent heap for zone list {:08X}: far players' "
                    "zones follow the original's rule", list);
      }
      return false;
    }
    const uint32_t current = Read32(kCurrentHeap);
    Write32(kCurrentHeap, heap_id);
    // `new` asserts on permanent allocations once a level's heap exists
    // (byMemory.cpp "( allocator != GAME_ALLOCATOR_PERMANENT ) ||
    // s_LevelHeapAllocated == false"): the flag (byte 0x8259B182) is
    // lifted for this one call (room checked above).
    const uint8_t level_heap_flag = *Guest(kLevelHeapAllocated);
    *Guest(kLevelHeapAllocated) = 0;
    ctx.r3.u64 = want * 4;
    __imp__sub_8227E9C8(ctx, base);
    array = ctx.r3.u32;
    ctx = saved;
    *Guest(kLevelHeapAllocated) = level_heap_flag;
    Write32(kCurrentHeap, current);
  }
  if (array < 0x40000000) return false;
  const uint32_t used = (end - begin) / 4;
  std::memcpy(Guest(array), Guest(begin), used * 4);
  Write32(list, array);
  Write32(list + 4, array + used * 4);
  Write32(list + 8, array + want * 4);
  REXLOG_INFO("Split screen: zone list {:08X} grown from {} to {} entries ({})", list, (cap - begin) / 4, want,
              game_memory::PoolActive() ? "port's pool" : "game's heap");
  return true;
}

uint32_t g_all_zones = 0;     // guest {begin, end, capacity} + the zones, sorted
uint32_t g_all_room = 0;      // entries it has room for
}  // namespace
}  // namespace split_screen

// The zone manager's "what should be loaded" (see the block above): in split
// screen every player's zone + neighbours, so nobody's ground unloads under
// them. The original runs first (its own set around the focus zone), then the
// players' zones are merged into the wanted set with the game's own sorted
// union, and the three set operations run again. The five lists involved hold
// 10 zones, so they are grown first to the level's zone count (EnsureRoom).
namespace split_screen {
namespace {
void MergeEveryPlayersZones(PPCContext& ctx, uint8_t* base, const PPCContext& saved, uint32_t manager);
void NoUnloadWithoutLoad(uint8_t* base, uint32_t manager, uint32_t around);
}  // namespace
}  // namespace split_screen

extern "C" REX_FUNC(sub_822E7298) {
  using namespace split_screen;
  const uint32_t manager = ctx.r3.u32, around = ctx.r4.u32;
  const PPCContext saved = ctx;
  __imp__sub_822E7298(ctx, base);
  if (!manager) return;
  if (KeepsEveryPlayersZone()) MergeEveryPlayersZones(ctx, base, saved, manager);
  // Always (also the frame split screen stops): see ZONES STUCK "UNLOADING".
  NoUnloadWithoutLoad(base, manager, around);
}

namespace split_screen {
namespace {
// The zone of this level holding a point, LOADED OR NOT (the game's own
// lookup sub_822E6AA0: r3 the manager, r4 the point, r5 a hint = 0), 0 if none.
uint32_t ZoneHoldingPoint(PPCContext& ctx, uint8_t* base, uint32_t manager, const float at[3], uint32_t z0,
                          uint32_t z1) {
  static uint32_t point = 0;
  if (!point) point = rex::system::kernel_memory()->SystemHeapAlloc(16);  // ours, never the game's
  if (!point) return 0;
  for (int i = 0; i < 3; ++i) WriteFloat(point + 4 * uint32_t(i), at[i]);
  const PPCContext saved = ctx;
  ctx.r3.u64 = manager;
  ctx.r4.u64 = point;
  ctx.r5.u64 = 0;
  sub_822E6AA0(ctx, base);
  const uint32_t zone = ctx.r3.u32;
  ctx = saved;
  for (uint32_t a = z0; a < z1; a += 4) {
    if (Read32(a) == zone) return zone;  // only zones of this level
  }
  return 0;
}

void MergeEveryPlayersZones(PPCContext& ctx, uint8_t* base, const PPCContext& saved, uint32_t manager) {
  const uint32_t z0 = Read32(manager + kZonesBegin), z1 = Read32(manager + kZonesEnd);
  if (z0 < 0x40000000 || z1 <= z0 || (z1 - z0) / 4 > 256) return;
  const uint32_t count = (z1 - z0) / 4;
  // The zones to keep: every player's own zone + its neighbours (zone
  // +0x198, {begin, end}): what the original keeps around the focus player,
  // once per player. (Tried first: THE WHOLE LEVEL. Ratcicle Kingdom's 16
  // zones fit, Wumpa Island's 26 did not: the texture loader crashed on a
  // failed allocation, sub_82305140 reading 0x20, while the last 8 loaded.)
  // Sorted by address (the lists are kept sorted that way).
  std::vector<uint32_t> zones;
  // MEMORY GUARD (2026-12-18, the user: "we need a definitive solution" for
  // memory with players far apart). Every zone is graphics in the console's
  // 512 MB of physical memory; the game streams around ONE player because the
  // whole level was never meant to be in at once. Measured with every zone of
  // a level loaded (memory neighbours-all, main heap already out of physical
  // memory, findings/71 s.4): see findings/71 s.4b for the table; all fit, the
  // tightest left ~120 MB. Players far apart can never want MORE than the
  // whole level, so this is a safety net, not the normal case: a zone not in
  // memory yet is only ADDED while there is room for it:
  //   * below kRoomForNeighbours free: neighbours of players' zones stay out
  //     (each player's own zone still comes in);
  //   * below kRoomForOwnZone free: no new zone at all; a far player then
  //     waits at the border (held back, CrashMomSplitFarStep) instead of the
  //     texture loader crashing on a refused allocation (the Wumpa Island
  //     whole-level crash before the main heap moved, findings/71 s.3).
  // Zones already in memory (state != 0) are always kept; the game's own set
  // around the focus player is the original's and is never touched.
  constexpr uint64_t kRoomForNeighbours = 96ull << 20, kRoomForOwnZone = 40ull << 20;
  static std::chrono::steady_clock::time_point checked{};
  static uint64_t free_bytes = ~0ull;
  int refused = 0;
  auto room_for = [&](bool own) {
    const auto now = std::chrono::steady_clock::now();
    if (now - checked > std::chrono::milliseconds(500)) {  // (a region walk: not every frame)
      uint64_t largest = 0;
      memory_survey::PhysicalFree(free_bytes, largest);
      const int32_t pretend = REXCVAR_GET(debug_zone_guard_pretend_free_mb);
      if (pretend >= 0) free_bytes = uint64_t(pretend) << 20;
      checked = now;
    }
    return free_bytes >= (own ? kRoomForOwnZone : kRoomForNeighbours);
  };
  auto add = [&](uint32_t z, bool own) {
    if (z < 0x40000000 || std::find(zones.begin(), zones.end(), z) != zones.end()) return;
    if (Read32(z + 0x254) == 0 && !room_for(own)) {  // not in memory yet + no room
      ++refused;
      return;
    }
    zones.push_back(z);
  };
  // A zone of this level (+ its neighbours: zone +0x198, {begin, end}).
  auto add_around = [&](uint32_t zone) {
    if (zone < 0x40000000) return;
    add(zone, true);
    const uint32_t n0 = Read32(zone + kZoneNeighbours), n1 = Read32(zone + kZoneNeighbours + 4);
    if (n0 >= 0x40000000 && n1 >= n0 && (n1 - n0) / 4 <= 64) {
      for (uint32_t a = n0; a < n1; a += 4) add(Read32(a), false);
    }
  };
  for (int p = 0; p < 4; ++p) {
    if (!InGame(p)) continue;
    const uint32_t t = more_players::TitanOfPlayer(p);
    const uint32_t body = t ? t : more_players::CharacterOfPlayer(p);
    const uint32_t zone = body ? Read32(body + kActorZone) : 0;
    if (zone < 0x40000000) continue;
    // Only zones of this level (a stale zone of the last one: findings/27 s.9.2).
    bool current = false;
    for (uint32_t a = z0; a < z1 && !current; a += 4) current = Read32(a) == zone;
    if (!current) continue;
    add_around(zone);
    // ONLINE: a REMOTE player's copy can't walk into ground this PC hasn't
    // loaded (the physics puts it back), so its own zone never moves on and
    // nothing new loads around it (2026-12-18 test: the host's P1 went three
    // zones away, the guest's copy of P1 stayed 89 units behind at the old
    // border). The owner's last reported spot decides too.
    float owner[3];
    if (net::Active() && p != net::LocalSlot() && net::GetRemoteOwnerPosition(p, owner)) {
      add_around(ZoneHoldingPoint(ctx, base, manager, owner, z0, z1));
    }
  }
  if (refused) {
    static auto told = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (now - told > std::chrono::seconds(10)) {
      told = now;
      REXLOG_WARN("Zones: {} zone(s) near far players NOT loaded: graphics memory low ({} MB free); "
                  "players wait at the border until there is room", refused, free_bytes >> 20);
    }
  }
  if (zones.empty()) return;
  std::sort(zones.begin(), zones.end());
  if (!g_all_zones || g_all_room < zones.size()) {
    g_all_room = std::max<uint32_t>(64, uint32_t(zones.size()));
    g_all_zones = rex::system::kernel_memory()->SystemHeapAlloc(12 + 4 * g_all_room);  // ours, never the game's
    if (!g_all_zones) return;
  }
  Write32(g_all_zones + 0, g_all_zones + 12);
  Write32(g_all_zones + 4, g_all_zones + 12 + 4 * uint32_t(zones.size()));
  Write32(g_all_zones + 8, g_all_zones + 12 + 4 * g_all_room);
  for (size_t i = 0; i < zones.size(); ++i) Write32(g_all_zones + 12 + 4 * uint32_t(i), zones[i]);
  // Room in every list the set operations write (and the old set, which
  // becomes the wanted set's storage on the next swap).
  const uint32_t wanted = Read32(manager + kNewSet), old_set = Read32(manager + kOldSet);
  for (const uint32_t list : {wanted, old_set, manager + kCommon, manager + kUnload, manager + kLoad}) {
    PPCContext c = saved;
    if (!EnsureRoom(c, base, list, count)) return;
  }
  PPCContext c = saved;
  c.r3.u32 = wanted;
  c.r4.u32 = g_all_zones;
  sub_822E57D0(c, base);
  c = saved;
  c.r3.u32 = manager + kCommon;
  c.r4.u32 = old_set;
  c.r5.u32 = wanted;
  sub_822E5750(c, base);
  c = saved;
  c.r3.u32 = manager + kUnload;
  c.r4.u32 = old_set;
  c.r5.u32 = manager + kCommon;
  sub_822E5688(c, base);
  c = saved;
  c.r3.u32 = manager + kLoad;
  c.r4.u32 = wanted;
  c.r5.u32 = manager + kCommon;
  sub_822E5688(c, base);
  const uint32_t loads = (Read32(manager + kLoad + 4) - Read32(manager + kLoad)) / 4;
  static int told = 0;
  if (loads && told < 20) {
    ++told;
    REXLOG_INFO("Split screen: zones kept loaded around every player: {} wanted, {} to load",
                (Read32(wanted + 4) - Read32(wanted)) / 4, loads);
  }
}

// ZONES STUCK "UNLOADING" (2026-11-22, playtest: player 2 went far away, then
// areas stopped loading, player 2's view showed the far stand-ins again and
// player 2 was held back at an area border). Seen live with the debug
// console: one zone in the wanted set had state 4 (+0x254), the load and
// unload lists were empty, and nothing ever changed it again.
//
// THE GAME'S STREAMER (sub_822E64E8, the zone manager's state +0x2C; read
// with Ghidra): state 1 (idle) runs sub_822E7358 every frame:
//   * sub_822E7298 makes the lists (block above);
//   * only if the LOAD list isn't empty (or the focus zone changed): the
//     wanted set becomes the old one (sub_822E7340 swaps +0x68/+0x6C) and the
//     state goes to 3 = unload (sub_822E7460 walks the unload list: state 4 ->
//     sub_822EFAC8, 5 -> sub_822EFD40, 0 = done), then 2 = load (sub_822E7510);
//   * every zone in the UNLOAD list is marked state 4 (sub_822EF9C8), in
//     either case.
// Around ONE zone, "something to unload but nothing to load, same zone" never
// happens: the same zone gives the same set. With the merged sets it does: a
// player walks off and their old neighbours drop out of the wanted set with
// nothing new to load. The zones get marked 4, no unload step ever runs (no
// state 3), the old set isn't replaced; the next frame they are back in the
// common part (old AND wanted) and out of the unload list. Left in state 4
// for good: not drawn (only state 2 zones are), "not loaded" for the physics,
// never loaded again (in the common part, not the load list).
//
// Fix, two parts (every call, split screen or not: also the frame it stops):
//   1. that case doesn't happen any more: same zone and nothing to load ->
//      the unload list is emptied (the zones stay loaded until the next real
//      load, whose swap and unload step then take them out the game's way);
//   2. repair: a zone of the WANTED set still in state 4 here was only marked
//      (the planner runs in states 0 and 1, never during an unload: a real
//      unload finishes in state 3 before the streamer goes idle again; the
//      zone's objects were checked still there) -> state 2 again (the mark is
//      a plain write of 4, sub_822F3078: putting 2 back undoes it).
void NoUnloadWithoutLoad(uint8_t* base, uint32_t manager, uint32_t around) {
  (void)base;
  constexpr uint32_t kFocusZone = 0x28, kZoneState = 0x254;
  const uint32_t l0 = Read32(manager + kLoad), l1 = Read32(manager + kLoad + 4);
  const uint32_t u0 = Read32(manager + kUnload), u1 = Read32(manager + kUnload + 4);
  if (around == Read32(manager + kFocusZone) && l1 == l0 && u1 > u0) {
    Write32(manager + kUnload + 4, u0);  // emptied: nothing gets marked
    static int told = 0;
    if (told < 20) {
      ++told;
      REXLOG_INFO("Split screen: {} zone(s) to unload with nothing to load: kept loaded until the next load",
                  (u1 - u0) / 4);
    }
  }
  const uint32_t wanted = Read32(manager + kNewSet);
  if (wanted < 0x40000000) return;
  const uint32_t w0 = Read32(wanted), w1 = Read32(wanted + 4);
  if (w0 < 0x40000000 || w1 < w0 || (w1 - w0) / 4 > 256) return;
  for (uint32_t a = w0; a < w1; a += 4) {
    const uint32_t zone = Read32(a);
    if (zone < 0x40000000 || Read32(zone + kZoneState) != 4) continue;
    Write32(zone + kZoneState, 2);
    static int told = 0;
    if (told < 20) {
      ++told;
      REXLOG_WARN("Split screen: zone {:08X} was left marked for unloading while still wanted: loaded again",
                  zone);
    }
  }
}
}  // namespace
}  // namespace split_screen

// Mid-function hook at 0x8217D404 (physics Update: `cmplw r23, r3`, r23 = the
// body that stepped into an unloaded zone, r3 = the focus player's body).
// True = jump to 0x8217D46C: put back, no death (see the block above).
bool CrashMomSplitFarStep(PPCRegister& r23, PPCRegister& r3) {
  using namespace split_screen;
  // ONE SHARED PICTURE TOO, and while a loading fade is up (2027-01-01, a
  // playtest: sometimes player 1's or 2's titan dies going from one place to
  // another): the original kills ANY body but the camera's own player that
  // gets a step into an area still on its way in. A player is held back until
  // it is there, always; only with one player is there nobody else to hold.
  if (r23.u32 == r3.u32 || !IsPlayerBody(r23.u32)) return false;
  static int told = 0;
  if (told < 10) {
    ++told;
    REXLOG_INFO("Co-op: player body {:08X} stepped into a zone not loaded yet: held back, not killed",
                r23.u32);
  }
  return true;
}


// =============================================================================
// THE STICK IS MEANT IN ITS OWN PLAYER'S CAMERA (2026-11-22, playtest: with
// player 1's camera looking from the side, player 2 pushing "up" walked
// sideways in their own view). Every "which way does the player push?"
// question goes through the input controller's sub_82271E38, which turns the
// stick by THE game camera's forward on the ground (VectorCamera +228; the
// same research and the same three places as the online branch's
// net/online_sticks.cpp, findings/68 s.6f):
//   * 0x82271F58: the camera's forward was just stored at r1+88 / +92 / +96
//     (x, y, z; y is zeroed after). r28 = the controller. Reached by the held
//     path too (controller +520 bit 0x80): then the held forward is left alone.
//   * 0x8227192C, in sub_822718E8 ("keep the stick's meaning steady through a
//     camera cut"): the camera's direction copied to r1+88..96 before it is
//     normalised and compared with the held forward (+464..+472). r31 = the
//     controller.
//   * 0x8221DE00, in sub_8221DD70 (the stick's direction SECTOR for the fight
//     trees: which way an attack / move goes): r5 = the camera's direction
//     (+228) passed to sub_822E7F30. r31 = an object whose +156 is the actor.
// In split screen each place gets the forward of the camera of the player
// the controller (or actor) belongs to: the one their view shows this frame
// (the volume camera's per-player run above). The first view's player's
// camera IS the game camera, so for them nothing changes.
// =============================================================================
extern "C" REX_FUNC(sub_82266130);  // front end: controller number of player r4 (four: more_players.cpp)

namespace split_screen {
namespace {
constexpr uint32_t kFrontEndOfGame = 52, kInputManagerOfGame = 56, kControllersOfManager = 8;
constexpr uint32_t kControllerParent = 36;  // input controller: its parent (0 = a root)
constexpr uint32_t kControllerHeld = 520;   // byte: bit 0x80 = holding an old forward
uint32_t g_roots[4] = {};                   // each player's ROOT input controller, this frame
bool g_facing_valid[4] = {};                // a camera forward for player p this frame
float g_facing[4][3] = {};                  // it (x, y, z)
uint32_t g_sector_dirs = 0;                 // guest: 4 x 16 bytes, one direction per player

// Every player's root controller (front end's controller number -> the input
// manager's list), refreshed once per camera frame (it needs a game call).
void RefreshRoots(PPCContext& ctx, uint8_t* base) {
  const uint32_t game = Read32(kGameGlobal);
  const uint32_t fe = game ? Read32(game + kFrontEndOfGame) : 0;
  const uint32_t manager = game ? Read32(game + kInputManagerOfGame) : 0;
  for (int p = 0; p < 4; ++p) {
    g_roots[p] = 0;
    if (!fe || !manager) continue;
    const PPCContext saved = ctx;
    ctx.r3.u64 = fe;
    ctx.r4.u64 = uint32_t(p);
    sub_82266130(ctx, base);
    const int32_t index = int32_t(ctx.r3.u32);
    ctx = saved;
    const uint32_t list = Read32(manager + kControllersOfManager);
    if (index >= 0 && index <= 3 && list) g_roots[p] = Read32(list + 4 * uint32_t(index));
  }
}

// The player a controller belongs to: up its parents to a root.
int PlayerOfController(uint32_t controller) {
  for (int depth = 0; controller >= 0x40000000 && depth < 8; ++depth) {
    for (int p = 0; p < 4; ++p) {
      if (g_roots[p] && g_roots[p] == controller) return p;
    }
    controller = Read32(controller + kControllerParent);
  }
  return -1;
}

// Player p's camera forward, when split screen gave them their own camera (or,
// online, their own PC told us theirs: PARTNERS' CAMERAS).
const float* FacingOf(int p) {
  if (p < 0 || p > 3 || !g_facing_valid[p] || (!Active() && !net::Active())) return nullptr;
  const float* f = g_facing[p];
  return std::isfinite(f[0]) && std::isfinite(f[2]) && (f[0] != 0.0f || f[2] != 0.0f) ? f : nullptr;
}
}  // namespace

// Called from the volume camera's wrapper after every player's run.
void NoteFacing(PPCContext& ctx, uint8_t* base, bool on, int p, const float* forward) {
  if (!on) {
    for (bool& v : g_facing_valid) v = false;
    return;
  }
  if (p < 0) {
    RefreshRoots(ctx, base);
    for (bool& v : g_facing_valid) v = false;
    return;
  }
  for (int i = 0; i < 3; ++i) g_facing[p][i] = forward[i];
  g_facing_valid[p] = true;
}
}  // namespace split_screen

// =============================================================================
// PARTNERS' CAMERAS, ONLINE (2026-12-24, findings/72 s.27). A partner moving
// sideways on a ledge stood still in one frame, and some of their attacks went
// the wrong way. The same problem as split screen's,
// one PC further away: a copy gets its owner's stick, but the game reads it in
// THIS PC's picture. Their PC sends its camera with the controls
// (net::GetRemoteCamera), and the copy is handled exactly like a split-screen
// player: the three stick readers above answer with that camera, and the
// copy's own update (BeginActorUpdate) runs with it in the game camera (the
// wall climb and others read it directly).
// =============================================================================
namespace split_screen {
namespace {
bool g_partner_valid[4] = {};
float g_partner_view[4][9] = {};  // position, forward, up
}  // namespace
void NotePartnerCameras(PPCContext& ctx, uint8_t* base) {
  RefreshRoots(ctx, base);
  for (int p = 0; p < 4; ++p) {
    float* v = g_partner_view[p];
    g_partner_valid[p] = net::GetRemoteCamera(p, v, v + 3);
    if (!g_partner_valid[p]) continue;
    // Up: the world's, made square to the forward (this camera never rolls).
    const float f[3] = {v[3], v[4], v[5]};
    float up[3] = {-f[1] * f[0], 1.0f - f[1] * f[1], -f[1] * f[2]};
    const float l = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
    for (int i = 0; i < 3; ++i) v[6 + i] = l > 1e-3f ? up[i] / l : (i == 2 ? 1.0f : 0.0f);
    for (int i = 0; i < 3; ++i) g_facing[p][i] = f[i];
    g_facing_valid[p] = true;
  }
}
// The partner whose copy (their Crash, their titan) this actor is, with a
// camera of theirs known; -1 = none.
int PartnerOfActor(uint32_t actor) {
  for (int p = 0; p < 4; ++p) {
    if (g_partner_valid[p] && actor && (actor == more_players::CharacterOfPlayer(p) || actor == more_players::TitanOfPlayer(p))) return p;
  }
  return -1;
}
bool GameCamera(float eye[3], float forward[3]) {
  const uint32_t game = Read32(kGameGlobalR), holder = game ? Read32(game + 76) : 0;
  const uint32_t camera = holder ? Read32(holder + kCameraOfRenderManager) : 0;
  if (camera < 0x40000000 || Read32(camera) != kVectorCameraVtable) return false;
  for (int i = 0; i < 3; ++i) {
    eye[i] = ReadFloat(camera + kPosition + 4 * i);
    forward[i] = ReadFloat(camera + kPosition + 12 + 4 * i);
    if (!std::isfinite(eye[i]) || !std::isfinite(forward[i])) return false;
  }
  return true;
}
}  // namespace split_screen

// 0x82271F58 (manifest): the camera path's forward at r1+88 / +96.
void CrashMomSplitStickFacing(PPCRegister& r1, PPCRegister& r28) {
  using namespace split_screen;
  const uint32_t controller = r28.u32;
  if (controller < 0x40000000 || (*Guest(controller + kControllerHeld) & 0x80)) return;  // held: its own forward
  const float* f = FacingOf(PlayerOfController(controller));
  if (!f) return;
  WriteFloat(r1.u32 + 88, f[0]);
  WriteFloat(r1.u32 + 96, f[2]);
}

// 0x8227192C (manifest): the camera's direction copied for the hold logic.
void CrashMomSplitHeldFacing(PPCRegister& r1, PPCRegister& r31) {
  using namespace split_screen;
  const int player = PlayerOfController(r31.u32);
  // THE FREE CAMERA TURNS FAST (2027-01-01): this step compares the camera's
  // forward with the one of the frame before (+464..+472) and, turned more
  // than 20 degrees (cosine 0.9397 at 0x82271DF0), takes it for a CUT: the
  // stick keeps its old meaning until it moves. A flick of the mouse does that
  // in one frame, and Crash then ran on the old way, past where the player now
  // looks. Turned by the player it is no cut: the old forward is handed in.
  if (free_look::OwnsStick(player)) {
    std::memcpy(Guest(r1.u32 + 88), Guest(r31.u32 + 464), 12);
    return;
  }
  const float* f = FacingOf(player);
  if (!f) return;
  WriteFloat(r1.u32 + 88, f[0]);
  WriteFloat(r1.u32 + 92, f[1]);
  WriteFloat(r1.u32 + 96, f[2]);
}

// A FREE CAMERA IS NEVER "HELD" (2027-01-01, playtest: moves Crash towards
// where the normal camera is looking). sub_822718E8 (r3 = the controller) also
// holds the stick's old meaning after every TELEPORT (a door, an area's start,
// a respawn: message 39 kind 2 to the actor at +504 answers "just moved", bit
// 0x20): he then walks the way the door faces, and the camera's forward of that
// moment (+464) counts until the stick moves by a tenth. A key held down never
// does: with the camera turned meanwhile, W kept leading the old way, for as
// long as it was pressed. Right for a camera nobody turns (he leaves the door
// straight), so it stays until the player turns theirs: then the "just moved"
// mark is taken off (kind 1, the game's own way to do it) and the hold let go.
// The remembered forward is kept fresh too: hooked above, it would stay the one
// from when the free camera came on, and a hold or a switch back would use it.
extern "C" REX_FUNC(sub_820B7ED8);  // r3 = a message, r4 = 1: "the teleport has been dealt with"
extern "C" REX_FUNC(sub_820B0B70);  // r3 = an actor, r4 = a message: send it
extern "C" REX_FUNC(sub_820B7F50);  // the message's destructor
extern "C" REX_FUNC(__imp__sub_822718E8);
extern "C" REX_FUNC(sub_822718E8) {
  using namespace split_screen;
  const uint32_t controller = ctx.r3.u32;
  const int player = PlayerOfController(controller);
  if (!free_look::OwnsStick(player)) {
    __imp__sub_822718E8(ctx, base);
    return;
  }
  if (free_look::EndsWalkingOn(player) && (*Guest(controller + kControllerHeld) & 0x80)) {
    if (const uint32_t actor = Read32(controller + 504); actor >= 0x40000000) {
      PPCContext call = ctx;
      call.r1.u64 = ctx.r1.u32 - 512;  // (a frame of its own; the message needs 92 bytes)
      const uint32_t message = call.r1.u32 + 256;
      call.r3.u64 = message, call.r4.u64 = 1;
      sub_820B7ED8(call, base);
      call.r3.u64 = actor, call.r4.u64 = message;
      sub_820B0B70(call, base);
      call.r3.u64 = message;
      sub_820B7F50(call, base);
    }
    *Guest(controller + kControllerHeld) &= 0x7F;
  }
  __imp__sub_822718E8(ctx, base);
  if (*Guest(controller + kControllerHeld) & 0x80) return;
  float eye[3], forward[3];
  const float* own = FacingOf(player);
  if (!own && GameCamera(eye, forward)) own = forward;
  for (uint32_t i = 0; own && i < 3; ++i) WriteFloat(controller + 464 + 4 * i, own[i]);
}

// 0x8221DE00 (manifest): the camera direction for the stick's sector.
void CrashMomSplitStickSector(PPCRegister& r5, PPCRegister& r31) {
  using namespace split_screen;
  if (r31.u32 < 0x40000000) return;
  const uint32_t actor = Read32(r31.u32 + 156);
  int player = -1;
  for (int p = 0; p < 4 && player < 0; ++p) {
    if (actor && (actor == more_players::CharacterOfPlayer(p) || actor == more_players::TitanOfPlayer(p))) player = p;
  }
  const float* f = FacingOf(player);
  if (!f) return;
  if (!g_sector_dirs) g_sector_dirs = rex::system::kernel_memory()->SystemHeapAlloc(64);  // ours, never the game's
  if (!g_sector_dirs) return;
  const uint32_t at = g_sector_dirs + 16 * uint32_t(player);
  for (int i = 0; i < 3; ++i) WriteFloat(at + 4 * i, f[i]);
  r5.u64 = at;
}

// "AM I OFF SCREEN?" for the fight trees (sub_821BA090, r3 = the asking
// object, its actor at +156): the actor's position against THE game camera
// (virtual slot 17), 1 = off screen. In split screen a player's body is on
// screen in its own view: answered 0 for players' bodies (everything else:
// the original). Same reason as more_players.cpp's sub_82235978 in split
// screen; the online branch answers it the same way (findings/68 s.6f).
extern "C" REX_FUNC(__imp__sub_821BA090);
extern "C" REX_FUNC(sub_821BA090) {
  using namespace split_screen;
  if (On() && ctx.r3.u32 >= 0x40000000) {
    const uint32_t actor = Read32(ctx.r3.u32 + 156);
    for (int p = 0; p < 4; ++p) {
      if (actor && (actor == more_players::CharacterOfPlayer(p) || actor == more_players::TitanOfPlayer(p))) {
        ctx.r3.u64 = 0;
        return;
      }
    }
  }
  __imp__sub_821BA090(ctx, base);
}


// =============================================================================
// THE DISTANCE FADES (2026-11-22, playtest: "I went far away from player 2,
// then suddenly their area unloaded; they can still move around"). The ground
// stayed (the zones are kept loaded, above), but what is DRAWN near a player
// faded out of their own view.
//
// THE GAME'S RULE: once a frame sub_822B4B08 (r3 = the render manager, f1 =
// the time step) walks every loaded zone (zone manager *(0x8259B190)+100, list
// +0x14..+0x18) with ONE point, the render manager's camera position (+444 =
// the VectorCamera, +216 its position), and calls per zone (read with Ghidra
// and xexdis 0x822B4B08..0x822B4B7C):
//   * sub_822F4268: the zone's objects (+184..+188), a (fade, speed) pair each
//     in the array at zone +200: fade toward 1 while the point is within the
//     object's range (+84), toward 0 otherwise (decomp/zone_fade.cpp);
//   * sub_822F4CE0: the same for the objects of the lists +0x4C, +0x5C and
//     +0x6C (the characters' list among them), pair at object +0x170, range
//     +0x16C (sub_822F4760); and the list +0x7C, pair at object +0x178, by a
//     distance asked of the render manager's camera (sub_822F4908);
//   * sub_822F4698: the point is remembered at zone +0xAC..+0xB4; when it
//     moved more than 5 units since the last frame (a camera cut) every fade
//     jumps straight to its end (0 or 1).
// With one camera for player 1 only, everything far from player 1 faded out
// of every other player's view.
//
// IN SPLIT SCREEN the step runs once per view camera: each run from the same
// starting pairs, with the VectorCamera's position set to that view's camera
// and the zone's remembered point set to that view's own last one (so the
// "camera cut" jump only happens when THAT camera jumps); afterwards every
// pair keeps the run where its fade is highest (an object is shown when it is
// near ANY player's camera), the zones remember the first view's point (the
// game camera's, as without split screen) and the camera is put back.
// =============================================================================
namespace split_screen {
namespace {
constexpr uint32_t kZoneFadePairs = 200, kZoneObjects = 184, kZoneObjectsEnd = 188;
constexpr uint32_t kZoneLastPoint = 0xAC;
constexpr uint32_t kListPairOffsets[4][2] = {{0x4C, 0x170}, {0x5C, 0x170}, {0x6C, 0x170}, {0x7C, 0x178}};
struct ZonePoints {
  float p[4][3];
  bool known[4] = {};
};
std::vector<std::pair<uint32_t, ZonePoints>> g_zone_points;  // zone -> each view's last point
uint64_t g_fade_calls = 0, g_fade_kept = 0;                  // (the trace line)

ZonePoints& PointsOf(uint32_t zone) {
  for (auto& [z, pts] : g_zone_points) {
    if (z == zone) return pts;
  }
  g_zone_points.push_back({zone, ZonePoints{}});
  return g_zone_points.back().second;
}

// Every 8-byte (fade, speed) pair the step may write for this zone; the
// buried objects' pairs (list +0x7C) are also listed in `buried`.
void PairsOf(uint32_t zone, std::vector<uint32_t>& pairs, std::vector<size_t>& buried) {
  const uint32_t o0 = Read32(zone + kZoneObjects), o1 = Read32(zone + kZoneObjectsEnd);
  const uint32_t arr = Read32(zone + kZoneFadePairs);
  if (o1 > o0 && (o1 - o0) / 4 < 65536 && arr >= 0x40000000) {
    for (uint32_t k = 0; k < (o1 - o0) / 4; ++k) pairs.push_back(arr + 8 * k);
  }
  for (const auto& lp : kListPairOffsets) {
    const uint32_t b = Read32(zone + lp[0]), e = Read32(zone + lp[0] + 4);
    if (b < 0x40000000 || e < b || (e - b) / 4 > 65536) continue;
    for (uint32_t a = b; a < e; a += 4) {
      const uint32_t obj = Read32(a);
      if (obj < 0x40000000) continue;
      if (lp[0] == 0x7C) buried.push_back(pairs.size());
      pairs.push_back(obj + lp[1]);
    }
  }
}

// THE BURIED ORBS' FADE PER VIEW (2026-12-04, playtest at the Ratcicle Kingdom
// dig spot: (1) the mojo orbs a digger uncovers also showed in the view of a
// player standing on the surface; (2) picking up one orb, or uncovering more,
// made the others fade out and in quickly). The underground list's objects
// (+0x7C, pair at +0x178) fade in near the underground renderer's DIGGERS
// (sub_822F4908), and that one pair is drawn in every view: shared, so what
// one player uncovered showed in everyone's half. Now each view player keeps
// its own pair per buried object (host side, below): in the frame's first
// walk (the one with the time step) each camera's run sees the renderer as if
// only that camera's player dug (more_players::UndergroundViewersForFadeRun)
// and starts from that player's own pairs; its results are that player's.
// Every walk then leaves the pairs of the player whose view is being drawn.
struct BuriedFade {
  uint64_t pair[4];
  bool known[4] = {};
};
std::unordered_map<uint32_t, BuriedFade> g_buried;  // pair address -> per player
BuriedFade& BuriedOf(uint32_t at) { return g_buried[at]; }
}  // namespace
}  // namespace split_screen

extern "C" REX_FUNC(__imp__sub_822B4B08);
extern "C" REX_FUNC(sub_822B4B08) {
  using namespace split_screen;
  // (the underground objects' fades follow every digger, not only this view's:
  // more_players.cpp "THE FADES SEE EVERY DIGGER")
  struct Resume {
    Resume() { more_players::SuspendViewerHiding(); }
    ~Resume() { more_players::ResumeViewerHiding(); }
  } resume;
  float cams[4][3];
  int who[4] = {-1, -1, -1, -1};
  const int n = CameraPositions(cams, who);
  const uint32_t manager = ctx.r3.u32;
  const uint32_t camera = manager >= 0x40000000 ? Read32(manager + kCameraOfRenderManager) : 0;
  const uint32_t game = Read32(kGameGlobal);
  const uint32_t zones = game ? Read32(game + kZoneManagerOfGame) : 0;
  if (n < 2 || !camera || Read32(camera) != kVectorCameraVtable || zones < 0x40000000) {
    if (REXCVAR_GET(debug_split_buried_trace) && On()) {  // why the per-view walk is skipped, once a second
      static std::chrono::steady_clock::time_point last;
      const auto now = std::chrono::steady_clock::now();
      if (now - last > std::chrono::seconds(1)) {
        last = now;
        int vp[4];
        Vec at[4];
        REXLOG_INFO("Split buried: per-view walk skipped: {} camera(s) of {} view player(s), render camera {:08X} "
                    "(vtable {:08X}), zones {:08X}, drawing p{}",
                    n, ViewPlayers(vp, at), camera, camera ? Read32(camera) : 0, zones, g_drawing_player + 1);
      }
    }
    // ONLINE: buried orbs appear around THIS PC's digger only (the draw above
    // hides the partners' holes; their orbs would lie bare on the ground).
    const int w = net::Active() && more_players::InPlay() ? more_players::OnlineViewPlayer() : -1;
    if (w >= 0) more_players::UndergroundViewersForFadeRun(w);
    __imp__sub_822B4B08(ctx, base);
    if (w >= 0) more_players::EndUndergroundFadeRun();
    return;
  }
  const uint32_t z0 = Read32(zones + kZonesBegin), z1 = Read32(zones + kZonesEnd);
  if (z0 < 0x40000000 || z1 < z0 || (z1 - z0) / 4 > 256) {
    __imp__sub_822B4B08(ctx, base);
    return;
  }
  std::vector<uint32_t> zone_list;
  std::vector<uint32_t> pairs;
  std::vector<size_t> buried;
  for (uint32_t a = z0; a < z1; a += 4) {
    const uint32_t z = Read32(a);
    if (z < 0x40000000) continue;
    zone_list.push_back(z);
    PairsOf(z, pairs, buried);
  }
  const bool stepping = ctx.f1.f64 > 0.0;  // the frame's first walk (the first view's draw)
  std::vector<bool> is_buried(pairs.size(), false);
  for (const size_t i : buried) is_buried[i] = true;
  // The starting pairs, and the best so far.
  std::vector<uint64_t> start(pairs.size()), best(pairs.size());
  for (size_t i = 0; i < pairs.size(); ++i) std::memcpy(&start[i], Guest(pairs[i]), 8);
  uint8_t saved_camera[252 - 208];
  std::memcpy(saved_camera, Guest(camera + kMatricesCurrent), sizeof(saved_camera));  // +208..+251
  const PPCContext entry = ctx;
  for (int v = 0; v < n; ++v) {
    for (size_t i = 0; i < pairs.size(); ++i) std::memcpy(Guest(pairs[i]), &start[i], 8);
    const int w = who[v];
    if (stepping && w >= 0 && w < 4) {  // this player's own buried pairs (block above)
      for (const size_t i : buried) {
        BuriedFade& f = BuriedOf(pairs[i]);
        if (f.known[w]) std::memcpy(Guest(pairs[i]), &f.pair[w], 8);
      }
      more_players::UndergroundViewersForFadeRun(CameraSourceOf(w));  // a mask: its host's (as the draw)
    }
    for (const uint32_t z : zone_list) {  // this view's remembered point (its own camera cuts only)
      ZonePoints& pts = PointsOf(z);
      if (!pts.known[v]) {
        // A CAMERA'S FIRST LOOK AT A ZONE IS A CUT (2026-12-25, playtest: "when a
        // level loads the world vanishes for a moment"). This said "the last
        // point = where the camera is now", so the game saw no jump and faded
        // the whole new level in from nothing, over a bare sky, for half a
        // second. The original's zones are new too, their point far away: the
        // first frame jumps every fade to its end. So does ours now.
        constexpr float kFarAway = 1000.0f;  // (the jump: more than 5 units)
        for (int i = 0; i < 3; ++i) pts.p[v][i] = cams[v][i] + kFarAway;
        pts.known[v] = true;
      }
      for (int i = 0; i < 3; ++i) WriteFloat(z + kZoneLastPoint + 4 * i, pts.p[v][i]);
    }
    for (int i = 0; i < 3; ++i) WriteFloat(camera + kPosition + 4 * i, cams[v][i]);
    *Guest(camera + kMatricesCurrent) = 0;  // anything asking the camera rebuilds from this position
    ctx = entry;
    __imp__sub_822B4B08(ctx, base);
    if (stepping && w >= 0 && w < 4) {
      more_players::EndUndergroundFadeRun();
      for (const size_t i : buried) {
        BuriedFade& f = BuriedOf(pairs[i]);
        std::memcpy(&f.pair[w], Guest(pairs[i]), 8);
        f.known[w] = true;
      }
    }
    for (const uint32_t z : zone_list) {
      ZonePoints& pts = PointsOf(z);
      for (int i = 0; i < 3; ++i) pts.p[v][i] = ReadFloat(z + kZoneLastPoint + 4 * i);
    }
    for (size_t i = 0; i < pairs.size(); ++i) {
      uint64_t now;
      std::memcpy(&now, Guest(pairs[i]), 8);
      if (v == 0) {
        best[i] = now;
        continue;
      }
      const float f_now = ReadFloat(pairs[i]);
      float f_best;
      uint32_t w = __builtin_bswap32(uint32_t(best[i]));  // (the pair's first word, as stored)
      std::memcpy(&f_best, &w, 4);
      if (f_now > f_best) {
        best[i] = now;
        ++g_fade_kept;
      }
    }
  }
  for (size_t i = 0; i < pairs.size(); ++i) {
    // A buried object: the drawn view's player's own pair (block above), when
    // known; else the shared one (no view being drawn, a new object).
    const int d = g_drawing_player;
    if (is_buried[i] && d >= 0 && d < 4) {
      const BuriedFade& f = BuriedOf(pairs[i]);
      if (f.known[d]) {
        std::memcpy(Guest(pairs[i]), &f.pair[d], 8);
        continue;
      }
    }
    std::memcpy(Guest(pairs[i]), &best[i], 8);
  }
  if (g_buried.size() > 4096) g_buried.clear();  // objects of old levels
  if (REXCVAR_GET(debug_split_buried_trace)) {
    // Every buried pair as it is left for the view being drawn: a jump of
    // 0.15 or more since the same view's last walk is logged, with each
    // player's own pair and the shared best (what the old code would draw).
    static std::unordered_map<uint64_t, float> last;  // (pair address, view player) -> fade left
    static size_t last_count = 0;
    static uint64_t walk = 0;
    ++walk;
    const int d = g_drawing_player;
    if (buried.size() != last_count) {
      REXLOG_INFO("Split buried: walk {} (view p{}{}): {} buried objects (was {})", walk, d + 1,
                  stepping ? ", stepping" : "", buried.size(), last_count);
      last_count = buried.size();
    }
    for (size_t i = 0; i < pairs.size(); ++i) {
      const float now = ReadFloat(pairs[i]);
      const uint64_t key = (uint64_t(pairs[i]) << 8) | uint8_t(d + 1);
      const auto it = last.find(key);
      const float before = it == last.end() ? -1.0f : it->second;
      if (it == last.end() || std::fabs(now - before) >= 0.15f) {
        const BuriedFade& f = BuriedOf(pairs[i]);
        std::string own;
        for (int w = 0; w < 4; ++w) {
          if (!f.known[w]) continue;
          uint32_t hi = __builtin_bswap32(uint32_t(f.pair[w]));
          float v;
          std::memcpy(&v, &hi, 4);
          own += fmt::format(" p{} {:.2f}", w + 1, v);
        }
        uint32_t hb = __builtin_bswap32(uint32_t(best[i]));
        float vb;
        std::memcpy(&vb, &hb, 4);
        const uint32_t obj = is_buried[i] ? pairs[i] - 0x178 : pairs[i];
        REXLOG_INFO("Split buried: walk {} (view p{}{}) {} {:08X} at ({:.1f} {:.1f} {:.1f}): fade {:.2f} -> {:.2f} "
                    "| own:{} | shared {:.2f}",
                    walk, d + 1, stepping ? ", stepping" : "", is_buried[i] ? "buried object" : "other pair", obj,
                    ReadFloat(obj + 44), ReadFloat(obj + 48),
                    ReadFloat(obj + 52), before, now, own, vb);
      }
      last[key] = now;
    }
    if (last.size() > 20000) last.clear();
  }
  if (REXCVAR_GET(debug_split_fade_trace)) {
    // (debug, 2026-12-16) Every pair whose fade, as left for drawing, moved
    // by 0.3 or more since the last walk: the statue research ("objects near
    // player 1 fade out and in while player 2 loads areas").
    static std::unordered_map<uint32_t, float> last;
    static uint64_t walk = 0;
    ++walk;
    size_t k = 0;
    for (const uint32_t z : zone_list) {
      std::vector<uint32_t> zp;
      std::vector<size_t> zb;
      PairsOf(z, zp, zb);
      for (const uint32_t pa : zp) {
        const float now = ReadFloat(pa);
        const auto it = last.find(pa);
        if (it != last.end() && std::fabs(now - it->second) >= 0.3f) {
          uint32_t hb = __builtin_bswap32(uint32_t(start[k]));
          float st;
          std::memcpy(&st, &hb, 4);
          REXLOG_INFO("Split fade: walk {} (view p{}{}) zone {:08X} (state {}) pair {:08X}: {:.2f} -> {:.2f} (start {:.2f}) "
                      "point p0 {:.1f} {:.1f} {:.1f}",
                      walk, g_drawing_player + 1, stepping ? ", stepping" : "", z, Read32(z + 0x254), pa, it->second,
                      now, st, ReadFloat(z + kZoneLastPoint), ReadFloat(z + kZoneLastPoint + 4),
                      ReadFloat(z + kZoneLastPoint + 8));
        }
        last[pa] = now;
        ++k;
      }
    }
    if (last.size() > 50000) last.clear();
  }
  for (const uint32_t z : zone_list) {  // the zones remember the game camera's (first view's) point
    const ZonePoints& pts = PointsOf(z);
    for (int i = 0; i < 3; ++i) WriteFloat(z + kZoneLastPoint + 4 * i, pts.p[0][i]);
  }
  std::memcpy(Guest(camera + kMatricesCurrent), saved_camera, sizeof(saved_camera));
  if (g_zone_points.size() > 512) g_zone_points.clear();  // zones of old levels
  if (++g_fade_calls % 600 == 0) {
    REXLOG_INFO("Split screen: distance fades run per view ({} views, {} zones, {} pairs): {} pair updates in "
                "the last 600 frames kept shown by another player's camera",
                n, zone_list.size(), pairs.size(), g_fade_kept);
    g_fade_kept = 0;
  }
}


// =============================================================================
// SOUNDS NEAR EVERY PLAYER (2026-11-22, playtest: "the sounds with the other
// players cannot be heard"). The game has ONE sound listener: the object at
// *0x82526324 (made by sub_8232C870: +0 position, +24 forward (0,0,1), +36 up
// (0,1,0) at the start; the online branch noted it follows the camera), and
// every positional sound's mix is worked out against it in sub_8232CFC0
// (r3 = the listener, r4 = the sound, r5 = ease toward the new values):
// volume = its cone (sub_8232CA28) x sub_8232CB18 x DISTANCE (sub_8232C970:
// full within the sound's +0x3C (default 20 units), silent past +0x40
// (default 120), a curve between), pan from the listener's facing
// (sub_8232CD88); results at the sound's +0x58 (volume), +0x5C, +0x60, +0x64.
// (Read with Ghidra; found from the listener global's readers and writers in
// the recompiled code.) So a sound 120 units from player 1's camera was
// silent, whoever stood next to it.
//
// IN SPLIT SCREEN that function runs once per view: the listener moved to
// where it would be for that view (ViewEars below: on that view's camera-to-
// player line like the game's own, facing that camera's way), the
// sound's four results reset to their starting values before each run, and
// the LOUDEST run kept (its pan included: the sound comes from where it is
// for the player who hears it best). The listener is put back afterwards.
// =============================================================================
namespace split_screen {
namespace {
constexpr uint32_t kListenerGlobal = 0x82526324;
constexpr uint32_t kListenerPos = 0, kListenerForward = 24, kListenerUp = 36;
constexpr uint32_t kSoundResults = 0x58, kSoundResultsSize = 16;  // +0x58 volume .. +0x64

// Every view's camera this frame: position, forward, up (9 floats). The
// first is the first view's = the game camera.
int ViewCameras(float out[4][9], int* who = nullptr) {
  int players[4];
  Vec at[4];
  const int count = ViewPlayers(players, at);
  int n = 0;
  for (int v = 0; v < count; ++v) {
    // The camera the view SHOWS: a mask's view is its host's (CameraSourceOf,
    // like the world draw). Until 2026-12-18 the mask's own camera record was
    // used: never moved while they ride, it stayed where they turned into a
    // mask, so with the host far away every sound was judged from there.
    const CameraOf& c = g_cameras[CameraSourceOf(players[v])];
    if (!c.valid || c.view_frame + 2 < g_camera_frame) {  // all or nothing: views stay in order
      static uint64_t missed = 0;
      if (++missed == 1 || missed % 20000 == 0) {
        REXLOG_INFO("Split screen: sounds heard from player 1's spot only ({} times so far): player {}'s view camera "
                    "is {} frames old (valid {})", missed, players[v] + 1, g_camera_frame - c.view_frame, c.valid);
      }
      return 0;
    }
    for (int i = 0; i < 9; ++i) out[n][i] = c.view[i];
    if (who) who[n] = players[v];
    ++n;
  }
  return n >= 2 ? n : 0;
}

struct V3 {
  float x, y, z;
};
V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 Norm(V3 a) {
  const float l = std::sqrt(Dot(a, a));
  return l > 1e-6f ? V3{a.x / l, a.y / l, a.z / l} : a;
}
// Camera basis: forward, up (made square to forward), right.
void Basis(const float* cam, V3 b[3]) {
  const V3 f = Norm({cam[3], cam[4], cam[5]});
  V3 u = {cam[6], cam[7], cam[8]};
  const float d = Dot(u, f);
  u = Norm({u.x - d * f.x, u.y - d * f.y, u.z - d * f.z});
  b[0] = f, b[1] = u, b[2] = Cross(u, f);
}
V3 ReadV3(uint32_t a) { return {ReadFloat(a), ReadFloat(a + 4), ReadFloat(a + 8)}; }
void WriteV3(uint32_t a, V3 v) {
  WriteFloat(a, v.x);
  WriteFloat(a + 4, v.y);
  WriteFloat(a + 8, v.z);
}
// EVERY VIEW'S EARS (2026-12-18, playtest: "far apart I can barely hear
// anything, and what I hear is on one side"). The game puts its listener
// (sub_822D6798, every frame in play) on the line from the camera to the
// focus player: camera + t x (player - camera), t = the float at
// *(0x825A74F4) + 0x28 (0.8 measured: 80 % of the way to the player; 0 =
// the camera itself when that object is missing), facing the camera's way
// (its forward and up). Every view's listener is now placed the same way, on
// ITS camera-to-player line: the camera the view shows and the player whose
// camera it is (a mask's host). Until 2026-12-18 the live listener's OFFSET
// from the first view's camera was copied onto the other cameras instead,
// which broke whenever the live listener wasn't where the first view's
// player is: measured with player 1 riding as a mask on a far player 2 and
// a third player on foot, the game's listener (and player 1's view record)
// stayed where player 1 became a mask, and the copies put player 2's ears 28
// units from them and player 3's 26: sounds next to them came out quiet and
// to one side. Cameras farther from their player than player 1's (titans,
// big areas) moved the copies off too, by less.
// `out` = position, forward, up per view; returns the views placed (0 = none:
// fewer than 2 views, no live listener, or a view without a body to aim at;
// the callers then leave the game's one listener alone).
int ViewEars(const float cams[4][9], const int* who, int n, uint32_t listener, V3 out[4][3]) {
  if (n < 2 || listener < 0x40000000 || !who) return 0;
  constexpr uint32_t kListenerBlendGlobal = 0x825A74F4, kListenerBlend = 0x28;
  const uint32_t blend = Read32(kListenerBlendGlobal);
  float t = blend >= 0x40000000 ? ReadFloat(blend + kListenerBlend) : 0.0f;
  if (!std::isfinite(t)) t = 0.0f;
  t = std::clamp(t, 0.0f, 1.0f);
  Vec body[4];
  for (int v = 0; v < n; ++v) {
    if (who[v] < 0 || !BodyOf(CameraSourceOf(who[v]), body[v])) return 0;
  }
  // NEVER FAR FROM THEIR PLAYER (same day, titan test: right after player 2
  // jumped 300 units away their camera was still 135 units behind, flying
  // over, and the line put their ears 27 units off; the level's teleporters
  // and respawns do the same). The game's own placement leaves the ears 2-3
  // units from the player (the camera 10-14 units away); held within
  // kMaxEarsFromPlayer of the player along the same line.
  constexpr float kMaxEarsFromPlayer = 4.0f;
  for (int v = 0; v < n; ++v) {
    const float* c = cams[v];
    out[v][0] = {c[0] + t * (body[v].x - c[0]), c[1] + t * (body[v].y - c[1]), c[2] + t * (body[v].z - c[2])};
    const V3 away = {out[v][0].x - body[v].x, out[v][0].y - body[v].y, out[v][0].z - body[v].z};
    const float d = std::sqrt(Dot(away, away));
    if (d > kMaxEarsFromPlayer) {
      const float k = kMaxEarsFromPlayer / d;
      out[v][0] = {body[v].x + away.x * k, body[v].y + away.y * k, body[v].z + away.z * k};
    }
    V3 b[3];
    Basis(c, b);
    out[v][1] = b[0], out[v][2] = b[1];  // the camera's forward and (squared-up) up, like the game's
  }
  if (REXCVAR_GET(debug_split_sound_trace)) {
    static std::chrono::steady_clock::time_point last{};
    const auto now = std::chrono::steady_clock::now();
    if (now - last > std::chrono::seconds(1)) {
      last = now;
      auto dist = [](V3 a, Vec b) {
        return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
      };
      std::string line;
      for (int v = 0; v < n; ++v) {
        line += fmt::format(" | v{} p{} (camera of p{}{}) at ({:.0f} {:.0f} {:.0f}) camera {:.1f} ears {:.1f} from the player",
                            v, who[v] + 1, CameraSourceOf(who[v]) + 1,
                            more_players::TitanOfPlayer(CameraSourceOf(who[v])) ? ", titan" : "", body[v].x, body[v].y,
                            body[v].z, dist({cams[v][0], cams[v][1], cams[v][2]}, body[v]), dist(out[v][0], body[v]));
      }
      REXLOG_INFO("Split ears: t {:.2f}, the game's own listener {:.1f} from view 1's ears{}", t,
                  std::sqrt(Dot({ReadFloat(listener) - out[0][0].x, ReadFloat(listener + 4) - out[0][0].y,
                                 ReadFloat(listener + 8) - out[0][0].z},
                                {ReadFloat(listener) - out[0][0].x, ReadFloat(listener + 4) - out[0][0].y,
                                 ReadFloat(listener + 8) - out[0][0].z})),
                  line);
    }
  }
  return n;
}
uint64_t g_sound_runs = 0, g_sound_louder = 0;  // (the trace line)
// debug_split_sound_trace: every sound's mix per view, a line per sound
// per second (research for the 2026-12-18 playtest: "far apart I can barely
// hear anything, and what I hear is on one side").
struct SoundSeen {
  std::chrono::steady_clock::time_point logged{};
};
std::unordered_map<uint32_t, SoundSeen> g_sound_seen;
}  // namespace
}  // namespace split_screen

extern "C" REX_FUNC(__imp__sub_8232CFC0);
extern "C" REX_FUNC(sub_8232CFC0) {
  using namespace split_screen;
  float cams[4][9];
  int who[4] = {-1, -1, -1, -1};
  const uint32_t listener = ctx.r3.u32, sound = ctx.r4.u32;
  const int n = On() ? ViewCameras(cams, who) : 0;
  if (n < 2 || listener < 0x40000000 || sound < 0x40000000 || Read32(kListenerGlobal) != listener) {
    __imp__sub_8232CFC0(ctx, base);
    return;
  }
  uint8_t saved_listener[48], start[kSoundResultsSize], best[kSoundResultsSize];
  std::memcpy(saved_listener, Guest(listener), sizeof(saved_listener));
  std::memcpy(start, Guest(sound + kSoundResults), sizeof(start));
  V3 ears[4][3];
  if (ViewEars(cams, who, n, listener, ears) < 2) {
    __imp__sub_8232CFC0(ctx, base);
    return;
  }
  const PPCContext entry = ctx;
  float best_volume = -1.0f;
  int best_view = 0;
  float vol_of[4] = {}, pan_of[4] = {}, fb_of[4] = {};
  for (int v = 0; v < n; ++v) {
    WriteV3(listener + kListenerPos, ears[v][0]);
    WriteV3(listener + kListenerForward, ears[v][1]);
    WriteV3(listener + kListenerUp, ears[v][2]);
    std::memcpy(Guest(sound + kSoundResults), start, sizeof(start));
    ctx = entry;
    __imp__sub_8232CFC0(ctx, base);
    const float volume = ReadFloat(sound + kSoundResults);
    vol_of[v] = volume, pan_of[v] = ReadFloat(sound + kSoundResults + 4), fb_of[v] = ReadFloat(sound + kSoundResults + 8);
    if (volume > best_volume) {
      best_volume = volume, best_view = v;
      std::memcpy(best, Guest(sound + kSoundResults), sizeof(best));
    }
    std::memcpy(Guest(listener), saved_listener, sizeof(saved_listener));
  }
  std::memcpy(Guest(sound + kSoundResults), best, sizeof(best));
  // WHERE IT COMES FROM (2026-12-18, playtest: "far apart ... when I do hear
  // it, it sounds like it's on one side, left or right of the headphones").
  // The loudest view's own left / right (+0x5C, -1 left .. +1 right) and
  // front / back (+0x60, -1 back .. +1 front) were kept as they were: worked
  // out from ONE player's camera, they are heard by everyone on one pair of
  // speakers (a river behind player 2's camera on the right played from the
  // back right for both, all the time), and a sound heard about as well in
  // two views jumped between two cameras' sides. Now:
  //   * every view's answer counts by its volume squared (the loudest view
  //     still decides, a close second shares: no jumps);
  //   * its side is NARROWED to kSplitPanWidth of the game's and leaned
  //     toward its view's side of the screen (kSplitViewLean: side by side,
  //     the right half's sounds a little to the right; top / bottom and the
  //     middle quarters: no lean);
  //   * front / back is NOT narrowed, only blended: the game's mixer plays a
  //     sound with front / back 0 at full strength on the front AND the back
  //     speakers (+3 dB on headphones, measured: narrowing it made every
  //     placed sound louder). Left / right works the same way (0 = full on
  //     both), so a narrowed side is up to 3 dB louder: a side sound moved
  //     toward the middle, like the game's own sounds straight ahead.
  // The volume stays the loudest view's (+0x58). The game eases these values
  // by at most 0.1 per update from the last ones (the per-view runs all start
  // from those), so the blend can't jump either.
  {
    constexpr float kSplitPanWidth = 0.5f, kSplitViewLean = 0.35f;
    float sum_w = 0.0f, pan = 0.0f, fb = 0.0f;
    for (int v = 0; v < n; ++v) {
      const float w = vol_of[v] * vol_of[v];
      float lean = 0.0f, vx0, vy0, vx1, vy1;
      if (who[v] >= 0 && ViewOfPlayer(who[v], vx0, vy0, vx1, vy1)) lean = ((vx0 + vx1) - 1.0f) * kSplitViewLean;
      pan += w * std::clamp(lean + pan_of[v] * kSplitPanWidth, -1.0f, 1.0f);
      fb += w * fb_of[v];
      sum_w += w;
    }
    if (sum_w > 1e-6f) {
      WriteFloat(sound + kSoundResults + 4, pan / sum_w);
      WriteFloat(sound + kSoundResults + 8, fb / sum_w);
    }
  }
  if (REXCVAR_GET(debug_split_sound_trace)) {
    SoundSeen& seen = g_sound_seen[sound];
    const auto now = std::chrono::steady_clock::now();
    if (now - seen.logged > std::chrono::seconds(1)) {
      seen.logged = now;
      const V3 at = ReadV3(sound);
      std::string views;
      for (int v = 0; v < n; ++v) {
        const float dx = at.x - ears[v][0].x, dy = at.y - ears[v][0].y, dz = at.z - ears[v][0].z;
        views += fmt::format(" | v{} d {:.0f} vol {:.2f} pan {:+.2f} fb {:+.2f}", v, std::sqrt(dx * dx + dy * dy + dz * dz),
                             vol_of[v], pan_of[v], fb_of[v]);
      }
      REXLOG_INFO("Split sound {:08X} at ({:.0f} {:.0f} {:.0f}) range {:.0f}..{:.0f} ease {} -> v{} vol {:.2f} pan {:+.2f} "
                  "fb {:+.2f}{}", sound, at.x, at.y, at.z, ReadFloat(sound + 0x3C), ReadFloat(sound + 0x40),
                  entry.r5.u32 & 0xFF, best_view, ReadFloat(sound + kSoundResults),
                  ReadFloat(sound + kSoundResults + 4), ReadFloat(sound + kSoundResults + 8), views);
    }
  }
  ++g_sound_runs;
  if (best_view > 0) ++g_sound_louder;
  if (g_sound_runs == 1 || g_sound_runs % 5000 == 0) {
    REXLOG_INFO("Split screen: sounds mixed per view: {} of the last 5000 sound updates louder for another "
                "player's view", g_sound_louder);
    g_sound_louder = 0;
  }
}


// =============================================================================
// ONLINE: EVERY PC HAS ITS OWN PLAYER'S EARS (2026-12-24, findings/72 s.27).
// All players shared player 1's: far from him, a guest heard the world distant
// and from one side. sub_822D6798 puts the listener on the line
// from the camera to the first actor of ITS list (r29 +0x6C: positions of the
// camera's players), which is player 1 on every PC. At 0x822D68E0 (`lfs
// f11,0(r9)`, r9 = that position, read until 0x822D68F8 only) r9 becomes the
// position of the player this PC shows. Split screen's distance cap too (4
// units from them: a camera still flying over after a long jump).
// Everything else that asks "how far from the listener?" (which sounds start,
// voices, the mix) then agrees: they all read the one listener.
// =============================================================================
void CrashMomOnlineEars(PPCRegister& r9, PPCRegister& r8, PPCRegister& f0) {
  using namespace split_screen;
  if (!net::Active()) return;
  const int p = more_players::OnlineViewPlayer();
  Vec at;
  if (p < 0 || !BodyOf(p, at)) return;
  static uint32_t spot = 0;
  if (!spot) spot = rex::system::kernel_memory()->SystemHeapAlloc(32);
  if (!spot || r8.u32 < 0x40000000) return;
  const Vec eye = {ReadFloat(r8.u32), ReadFloat(r8.u32 + 4), ReadFloat(r8.u32 + 8)};
  const float t = float(f0.f64);
  const float d = std::sqrt((eye.x - at.x) * (eye.x - at.x) + (eye.y - at.y) * (eye.y - at.y) + (eye.z - at.z) * (eye.z - at.z));
  constexpr float kMaxEarsFromPlayer = 4.0f;
  if (t > 0.05f && (1.0f - t) * d > kMaxEarsFromPlayer) {
    // eye + t (spot - eye) = 4 units from the player, toward the camera.
    const float k = (1.0f - kMaxEarsFromPlayer / d) / t;
    at = {eye.x + (at.x - eye.x) * k, eye.y + (at.y - eye.y) * k, eye.z + (at.z - eye.z) * k};
  }
  WriteFloat(spot, at.x), WriteFloat(spot + 4, at.y), WriteFloat(spot + 8, at.z);
  r9.u64 = spot;
}

// The game picks its focus player from the camera's focus list (r3 the camera,
// r4 the actor; adding / removing a player calls it). Online: ours, always.
extern "C" REX_FUNC(__imp__sub_821099C0);
extern "C" REX_FUNC(sub_821099C0) {
  // (No actor = the list just became empty: a level on its way out. Then the
  // game wants "nobody" (-1), and gets it: a focus player whose character is
  // gone was a null read in sub_822E7A70 at the first level change tested.)
  if (net::Active() && more_players::InPlay() && ctx.r4.u32 != 0) {
    const int p = more_players::OnlineViewPlayer();
    const uint32_t titan = p >= 0 ? more_players::TitanOfPlayer(p) : 0;
    const uint32_t body = titan ? titan : p >= 0 ? more_players::CharacterOfPlayer(p) : 0;
    if (body) ctx.r4.u64 = body;
  }
  __imp__sub_821099C0(ctx, base);
}

// =============================================================================
// SOUNDS NEAR A FAR PLAYER NEVER STARTED (2026-11-22, playtest: "player 2 went
// far, I can't hear anything from their side at all"). Mixing per view (above)
// was working for sounds that played (the log counted thousands of updates
// louder for player 2's view), but the sounds by player 2 were never STARTED:
//   * the listener (sub_822D6798, every frame in play) sits near the FOCUS
//     PLAYER (a point between their position and another, not the camera);
//   * sub_8222A9A0 lists up to 30 sound sources, writes each one's squared
//     distance to the listener at +0x6C and SORTS them by it (sub_8222B0D0,
//     r3 = the list of sources, r4 = how many): the nearest win;
//   * sub_8222BB88 (r3 a sound component, r4 its actor) keeps the actor's
//     position at +0x2C and its squared distance to the listener at +0x24 and
//     in its voice (*(*(+0x1C)) + 0x10);
//   * sub_822CC978 (r3 a dialogue behaviour) answers the squared distance of
//     its speaker (*(*(+0x3C)+8)) to the listener.
// (Read with Ghidra: every function that reads the listener global.) A far
// player's sounds were "120 units away" and lost every one of those. In split
// screen each distance is to the NEAREST view's listener (ViewEars, like the
// mixing above): a sound next to any player counts as near.
// =============================================================================
namespace split_screen {
namespace {
// Every view's listener position this frame; 0 = no split screen now.
int ViewListeners(float out[4][3]) {
  float cams[4][9];
  int who[4] = {-1, -1, -1, -1};
  const int n = On() ? ViewCameras(cams, who) : 0;
  V3 ears[4][3];
  if (ViewEars(cams, who, n, Read32(kListenerGlobal), ears) < 2) return 0;
  for (int v = 0; v < n; ++v) out[v][0] = ears[v][0].x, out[v][1] = ears[v][0].y, out[v][2] = ears[v][0].z;
  return n;
}
float NearestSq(const float ls[4][3], int n, V3 p) {
  float best = 3.4e38f;
  for (int v = 0; v < n; ++v) {
    const float dx = p.x - ls[v][0], dy = p.y - ls[v][1], dz = p.z - ls[v][2];
    best = std::min(best, dx * dx + dy * dy + dz * dz);
  }
  return best;
}
}  // namespace
}  // namespace split_screen

extern "C" REX_FUNC(__imp__sub_8222B0D0);
extern "C" REX_FUNC(sub_8222B0D0) {
  using namespace split_screen;
  float ls[4][3];
  const int n = ViewListeners(ls);
  const uint32_t list = ctx.r3.u32, count = ctx.r4.u32;
  if (n >= 2 && list >= 0x40000000 && count <= 64) {
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t src = Read32(list + 4 * i);
      if (src < 0x40000000) continue;
      WriteFloat(src + 0x6C, NearestSq(ls, n, ReadV3(src + 44)));  // (sub_82281860: position = +44)
    }
  }
  __imp__sub_8222B0D0(ctx, base);
}

extern "C" REX_FUNC(__imp__sub_8222BB88);
extern "C" REX_FUNC(sub_8222BB88) {
  using namespace split_screen;
  const uint32_t comp = ctx.r3.u32;
  __imp__sub_8222BB88(ctx, base);
  float ls[4][3];
  const int n = ViewListeners(ls);
  if (n < 2 || comp < 0x40000000) return;
  const float d = NearestSq(ls, n, ReadV3(comp + 0x2C));
  WriteFloat(comp + 0x24, d);
  const uint32_t voice_ref = Read32(comp + 0x1C);
  const uint32_t voice = voice_ref >= 0x40000000 ? Read32(voice_ref) : 0;
  if (voice >= 0x40000000) WriteFloat(voice + 0x10, d);
}

extern "C" REX_FUNC(__imp__sub_822CC978);
extern "C" REX_FUNC(sub_822CC978) {
  using namespace split_screen;
  const uint32_t self = ctx.r3.u32;
  __imp__sub_822CC978(ctx, base);
  float ls[4][3];
  const int n = ViewListeners(ls);
  if (n < 2 || self < 0x40000000) return;
  const uint32_t who = Read32(self + 0x3C);
  const uint32_t pos = who >= 0x40000000 ? Read32(who + 8) : 0;
  if (pos < 0x40000000) return;
  ctx.f1.f64 = double(NearestSq(ls, n, ReadV3(pos)));
}

// THE PLAY GATE (found right after the three above, 2026-11-22: player 2's
// swings far from player 1 measured at silence level in an audio dump of the
// game's output, the same swings next to player 1 loud). Character sounds go
// through the actor's sound behaviour; its play step sub_8218D028 (r29 the
// behaviour, its position at *(+200); r30 the sound, its maximum squared
// distance at +76) skips the sound when its squared distance to the listener
// (f2 at 0x8218D0D4, `fcmpu cr6,f2,f0`) is beyond that maximum. Mid-function
// hook there: in split screen f2 = the distance to the nearest view's listener.
// sub_8218D6D8 (r3 the behaviour, r4 the actor: position *(+0x2C)+0x30)
// keeps the same distance at +0xB4: wrapped likewise.
void CrashMomSplitSoundGate(PPCRegister& f2, PPCRegister& r9) {
  using namespace split_screen;
  float ls[4][3];
  const int n = ViewListeners(ls);
  if (n < 2 || r9.u32 < 0x40000000) return;
  f2.f64 = double(NearestSq(ls, n, ReadV3(r9.u32)));
}

extern "C" REX_FUNC(__imp__sub_8218D6D8);
extern "C" REX_FUNC(sub_8218D6D8) {
  using namespace split_screen;
  const uint32_t self = ctx.r3.u32, actor = ctx.r4.u32;
  __imp__sub_8218D6D8(ctx, base);
  float ls[4][3];
  const int n = ViewListeners(ls);
  if (n < 2 || self < 0x40000000 || actor < 0x40000000) return;
  const uint32_t m = Read32(actor + 0x2C);
  if (m < 0x40000000) return;
  WriteFloat(self + 0xB4, NearestSq(ls, n, ReadV3(m + 0x30)));
}

// THE SECOND PLAY GATE (2026-11-22, playtest after the first: "player 2's
// walking, breaking, enemy sounds don't play in their view"). The sound
// manager's queue walk sub_822DCEE8 starts a queued sound only when its
// squared distance from its position (r30) to the listener (r23) is within
// its maximum (f5 = r29 +76): f2 at 0x822DD044 (`fcmpu cr6,f5,f2`), found as
// the last unexamined reader of the listener global (xexdis
// 0x822DD010..0x822DD04C). Same as the first gate: in split screen f2 is the
// distance to the nearest view's listener. No double sounds: one sound is
// still started once and mixed once (the loudest view, above).
void CrashMomSplitSoundGate2(PPCRegister& f2, PPCRegister& r30) { CrashMomSplitSoundGate(f2, r30); }

// The jacking meters' build-and-draw (THE JACKING METERS, in the world draw's
// wrapper): skipped when called from the frame function while this frame's
// views are split (each view drew them already).
extern "C" REX_FUNC(sub_8214DEA0) {
  if (split_screen::g_view_count > 0 && !split_screen::g_meters_in_view) return;
  __imp__sub_8214DEA0(ctx, base);
}

namespace split_screen {
float HoldJumpHeight(int p, float y) {
  if (p < 0 || p > 3 || !REXCVAR_GET(debug_split_port_jump_hold)) return y;
  JumpHold& h = g_hold[p];
  if (!h.managed) {
    h.state = JumpHold::kFollowing;
    return y;
  }
  switch (h.state) {
    case JumpHold::kFollowing:
      return y;
    case JumpHold::kTakingOff:
      h.held = y;
      h.state = JumpHold::kHolding;
      h.since = std::chrono::steady_clock::now();
      return y;
    case JumpHold::kHolding: {
      if (y < h.held) {
        h.state = JumpHold::kFollowing;
        return y;
      }
      // CLIMBING IS NOT A JUMP (2026-12-15, playtest: "climbing, for player
      // 1's view the camera follows; for other players' views it stays still
      // until they are on foot"). Climbing a wall or vine is "not on the
      // ground" for the whole climb, so the hold above kept the take-off
      // height. The game's own hold (player 1) starts only on a real jump.
      // Here: a rise past any jump's or longer in the air than any jump =
      // not a jump: ease up to follow (0.25 s, as after landing higher).
      constexpr float kMaxJumpRise = 4.5f;  // units (a double jump peaks ~3-4 above take-off)
      constexpr float kMaxJumpSeconds = 1.6f;
      const auto now = std::chrono::steady_clock::now();
      if (y > h.held + kMaxJumpRise || std::chrono::duration<float>(now - h.since).count() > kMaxJumpSeconds) {
        h.state = JumpHold::kEasing;
        h.since = now;
      }
      return h.held;
    }
    case JumpHold::kEasing: {
      if (y <= h.held) {
        h.state = JumpHold::kFollowing;
        return y;
      }
      const float t = std::chrono::duration<float>(std::chrono::steady_clock::now() - h.since).count() / 0.25f;
      if (t >= 1.0f) {
        h.state = JumpHold::kFollowing;
        return y;
      }
      const float k = 1.0f - (1.0f - t) * (1.0f - t);
      return h.held + (y - h.held) * k;
    }
  }
  return y;
}
}  // namespace split_screen

// =============================================================================
// THE MASK'S RETICLE AND AIM PER VIEW (2026-11-22, playtest: "if player 2 is a
// mask and their reticle appears, it goes through all the screens, the entire
// monitor; the aiming is finicky"). The reticle is a whole-screen 2D drawing:
// CReticleAimingBehaviour's draw sub_822ACB88 (r3 = the aim object) asks the
// aim's 2D spot (sub_822AD0A0(out, r4 = the aim object), from the front
// end's CReticleController of the player: canvas 640 x 480, screen x = 160 +
// 1.5 cx, y = 720 - 1.5 cy) and draws it (sub_822AD4D0 -> sub_822AD518, 22
// vertices, and sub_822AE410 -> sub_822AE4C0, 4). Found with a renderer trace
// of one frame (draws #454 / #455 at the reticle's screen spot, called from
// 0x822ADA84 / 0x822AE578). The aim ray (sub_822AC668) goes through THE game
// camera at that spot.
// In split screen:
//   * the draw runs inside a 2D transform that puts the whole screen into the
//     player's view like the world (ui/hud_scale.h kWholeView);
//   * the aim update runs with the game camera holding the player's view
//     camera (their host's: a mask shares the host's view), so the ray goes
//     where the reticle shows;
//   * the reticle is kept inside the part of the picture a half shows
//     (input/mouse_reticle.cpp asks ReticleRange).
// The player: the same lookup as reticle_idle.cpp (the aim object's +16 list,
// first entry, +36 controller object -> number (sub_8221D478) or +32 a
// number; the front end's player of that controller, sub_822661B8).
// =============================================================================
extern "C" REX_FUNC(__imp__sub_8221D478);
extern "C" REX_FUNC(sub_822661B8);
extern "C" REX_FUNC(__imp__sub_822AC668);
extern bool g_trace_aim_segment;  // net/aim_sync.cpp (test)
REXCVAR_DECLARE(bool, debug_free_look_trace);  // free_look.cpp
#include "../ui/hud_scale.h"
namespace split_screen {
namespace {
int AimPlayerOf(PPCContext& ctx, uint8_t* base, uint32_t object) {
  if (object < 0x40000000) return -1;
  const uint32_t list = Read32(object + 16);
  const uint32_t first = list >= 0x40000000 ? Read32(list) : 0;
  if (first < 0x40000000) return -1;
  const PPCContext saved = ctx;
  uint32_t controller;
  if (const uint32_t object36 = Read32(first + 36)) {
    ctx.r3.u64 = object36;
    __imp__sub_8221D478(ctx, base);
    controller = ctx.r3.u32;
  } else {
    controller = Read32(first + 32);
  }
  const uint32_t game = Read32(kGameGlobal);
  ctx.r3.u64 = game ? Read32(game + 52) : 0;
  ctx.r4.u64 = controller;
  int player = -1;
  if (ctx.r3.u32) {
    sub_822661B8(ctx, base);
    player = int32_t(ctx.r3.u32);
  }
  ctx = saved;
  return player >= 0 && player < 4 ? player : -1;
}
}  // namespace

// The part of its own picture a view shows (0..1 of the picture, y down).
void CropOf(Shape shape, float& cx0, float& cy0, float& cx1, float& cy1) {
  cx0 = 0.0f, cy0 = 0.0f, cx1 = 1.0f, cy1 = 1.0f;
  if (shape == Shape::kSideHalf) cx0 = 0.25f, cx1 = 0.75f;
  if (shape == Shape::kBand) cy0 = 0.25f, cy1 = 0.75f;
}

bool ReticleRange(int player, float& x_min, float& x_max, float& y_min, float& y_max) {
  float vx0, vy0, vx1, vy1;
  Shape shape = Shape::kQuarter;
  if (!ViewOfPlayer(player, vx0, vy0, vx1, vy1) || !ShapeOfPlayer(player, shape)) return false;
  // The view's crop on the canvas (widescreen::CanvasX: 853 units across a
  // 16:9 picture, 640 across the game's 4:3 one; until 2026-12-15 the 16:9
  // numbers were written in, so in 4:3 a left half's reticle could go 54
  // units into the black / the other player's half).
  float cx0, cy0, cx1, cy1;
  CropOf(shape, cx0, cy0, cx1, cy1);
  // KEPT A LITTLE INSIDE (same playtest: other players' reticles reached
  // slightly into a neighbour's view): the spot is the reticle's CENTRE,
  // its picture is ~24 canvas units across, so half of it stays in.
  // THE WHOLE CROP (2026-12-18, playtest: "the reticle stops at some edges,
  // even in split screen"): the range was also cut to the canvas' own 0..640,
  // the middle 4:3 of a 16:9 picture, so in a full-width view (Top and
  // Bottom, three players' wide view) the reticle stopped 107 canvas units
  // short of both screen edges. And the crop is a share of the WHOLE
  // picture, which can be wider than the canvas' 16:9 (Hor+ widescreen):
  // widescreen::PictureCanvasX. The game's own clamp (mouse_reticle.cpp's
  // sub_82255360) allows the whole picture too.
  constexpr float kInset = 12.0f;
  x_min = widescreen::PictureCanvasX(cx0) + kInset;
  x_max = widescreen::PictureCanvasX(cx1) - kInset;
  y_min = widescreen::CanvasY(cy1) + kInset;
  y_max = widescreen::CanvasY(cy0) - kInset;
  return true;
}

namespace {
struct HeldPointer {
  bool valid = false;
  float x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // the view it's held in
  float hx = 0, hy = 0;                  // the held spot (screen, 0..1)
  float last_px = 0, last_py = 0;        // the pointer at the last call
  std::chrono::steady_clock::time_point last{};
};
std::mutex g_held_mutex;
HeldPointer g_held[4];
}  // namespace

void HoldInView(int player, float x0, float y0, float x1, float y1, float px, float py, float& hx,
                float& hy) {
  hx = std::clamp(px, x0, x1), hy = std::clamp(py, y0, y1);
  if (player < 0 || player > 3) return;
  std::lock_guard lock(g_held_mutex);
  HeldPointer& h = g_held[player];
  const auto now = std::chrono::steady_clock::now();
  const bool resync = !h.valid || h.x0 != x0 || h.y0 != y0 || h.x1 != x1 || h.y1 != y1 ||
                      now - h.last > std::chrono::milliseconds(500);
  if (resync) {
    h.valid = true;
    h.x0 = x0, h.y0 = y0, h.x1 = x1, h.y1 = y1;
    h.hx = hx, h.hy = hy;
  } else {
    h.hx = std::clamp(h.hx + (px - h.last_px), x0, x1);
    h.hy = std::clamp(h.hy + (py - h.last_py), y0, y1);
  }
  h.last_px = px, h.last_py = py;
  h.last = now;
  hx = h.hx, hy = h.hy;
}

bool ViewOnGameScreen(int player, float& x0, float& y0, float& x1, float& y1) {
  if (!ViewOfPlayer(player, x0, y0, x1, y1)) return false;
  // Views are shares of the WHOLE picture; the mouse's 0..1 is the game's
  // screen, its middle part when the picture is wider (widescreen.h).
  x0 = widescreen::GameXOfPictureX(x0);
  x1 = widescreen::GameXOfPictureX(x1);
  return true;
}

bool PointerInView(int player, float px, float py, float& pic_x, float& pic_y, float& screen_x,
                   float& screen_y) {
  float vx0, vy0, vx1, vy1;
  Shape shape = Shape::kQuarter;
  // In the mouse's units (ViewOnGameScreen; until 2026-12-18 the picture's
  // shares were used as they are: on a picture wider than 16:9 the left
  // view's mouse area was off by the wide side's width).
  if (!On() || !ViewOnGameScreen(player, vx0, vy0, vx1, vy1) || !ShapeOfPlayer(player, shape)) return false;
  if (vx1 <= vx0 || vy1 <= vy0) return false;
  // Held by the pointer's movement (HoldInView: no sticky edges).
  float hx = px, hy = py;
  HoldInView(player, vx0, vy0, vx1, vy1, px, py, hx, hy);
  const float lx = std::clamp((hx - vx0) / (vx1 - vx0), 0.0f, 1.0f);
  const float ly = std::clamp((hy - vy0) / (vy1 - vy0), 0.0f, 1.0f);
  screen_x = vx0 + lx * (vx1 - vx0);
  screen_y = vy0 + ly * (vy1 - vy0);
  float cx0, cy0, cx1, cy1;
  CropOf(shape, cx0, cy0, cx1, cy1);
  pic_x = cx0 + lx * (cx1 - cx0);
  pic_y = cy0 + ly * (cy1 - cy0);
  return true;
}

AimCamera::AimCamera(uint8_t* base, int player) : base_(base) {
  if (player < 0 || player > 3 || g_view_count < 2) return;
  float x0, y0, x1, y1;
  Shape shape = Shape::kQuarter;
  if (!ViewOfPlayer(player, x0, y0, x1, y1) || !ShapeOfPlayer(player, shape)) return;
  const uint32_t game = Read32(kGameGlobal);
  const uint32_t holder = game ? Read32(game + 76) : 0;
  const uint32_t camera = holder ? Read32(holder + 444) : 0;
  if (camera < 0x40000000 || Read32(camera) != kVectorCameraVtable) return;
  const CameraOf& c = g_cameras[CameraSourceOf(player)];
  if (!c.valid || c.view_frame + 2 < g_camera_frame) return;
  for (int i = 0; i < 9; ++i) {
    if (!std::isfinite(c.view[i])) return;
  }
  camera_ = camera;
  std::memcpy(saved_, Guest(camera + kMatricesCurrent), sizeof(saved_));
  saved_fov_ = Read32(camera + 16);
  for (int i = 0; i < 9; ++i) WriteFloat(camera + kPosition + 4 * i, c.view[i]);
  // ITS LENS: the view's own field of view (the camera settings' +4 saved
  // after its run, THE LENS PER PLAYER) when there is one, widened for the
  // crops exactly like the view's draw (the world pass above, the mojo
  // flight's copy). The aim used the game's lens until 2026-12-15: in a
  // half drawn 1.5x wider, a reticle off the centre aimed past its target.
  float fov = ReadFloat(camera + 16);
  if (c.lens_valid) {
    if (const float own = FovOfLens(c.lens[0], camera); own > 0) fov = own;
  }
  const double widen = shape != Shape::kQuarter ? REXCVAR_GET(split_screen_wider_view) : 1.0;
  if (fov > 0.1f && fov < 2.8f) {
    WriteFloat(camera + 16, float(2.0 * std::atan(widen * std::tan(0.5 * double(fov)))));
  }
  *Guest(camera + kMatricesCurrent) = 0;  // its matrices rebuilt from this view
}

AimCamera::~AimCamera() {
  if (!camera_) return;
  std::memcpy(Guest(camera_ + kMatricesCurrent), saved_, sizeof(saved_));
  const uint32_t v = saved_fov_;
  uint8_t* p = Guest(camera_ + 16);
  p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
  *Guest(camera_ + kMatricesCurrent) = 0;  // rebuilt from the camera put back (RunCamera's note)
}

}  // namespace split_screen

// The reticle's drawing (sub_822AD4D0, r3 = the aim object + 28: how
// sub_822ACB88 calls it; it is also reached through a function table, which
// is the way the frames seen took).
extern "C" REX_FUNC(__imp__sub_822AD4D0);
extern "C" REX_FUNC(sub_822AD4D0) {
  using namespace split_screen;
  const int p = g_view_count > 0 && ctx.r3.u32 >= 0x40000000 + 28 ? AimPlayerOf(ctx, base, ctx.r3.u32 - 28) : -1;
  static int told = 0;
  if (g_view_count > 0 && told < 4) {
    ++told;
    REXLOG_INFO("Split screen: reticle drawn for player {} (in their view)", p + 1);
  }
  float x0, y0, x1, y1;
  if (p < 0 || !ViewOfPlayer(p, x0, y0, x1, y1)) {
    __imp__sub_822AD4D0(ctx, base);
    return;
  }
  hud_scale::Scope scope(ctx, base, hud_scale::kWholeView + p);
  __imp__sub_822AD4D0(ctx, base);
}

extern "C" REX_FUNC(sub_822AC668) {
  using namespace split_screen;
  const int p = Active() ? AimPlayerOf(ctx, base, ctx.r3.u32) : -1;
  AimCamera aim(base, p);  // their view camera + lens, or nothing changed
  g_trace_aim_segment = REXCVAR_GET(debug_free_look_trace);
  __imp__sub_822AC668(ctx, base);
}

// =============================================================================
// THE CAMERA'S MESSAGES (2026-12-16, research for "the other players' cameras
// aren't like the original"). CCameraVolumeBehaviour's message handler (slot
// 5, sub_82108548) acts on camera messages (+4 == 7) by subtype (+0x10, data
// at *(+0x14)): 0 add interest, 1 priority change, 2 remove, 3 "records
// changed" (an immediate Update if the primary count changed), 6 / 7 / 8 the
// hold (+0x1C0..+0x1C8, flag +0x1F8 0x80), 9 query the transition kind,
// 0xF set the transition (+0xA8..+0xC0), 0x10 weight, 0x11 swap a focus.
// debug_camera_message_trace logs every one with its callers.
// =============================================================================
REXCVAR_DEFINE_BOOL(debug_camera_message_trace, false, "CrashMoM",
                    "Log every message the volume camera handles, with the game's call stack (split screen research)");
extern "C" REX_FUNC(__imp__sub_82108548);
extern "C" REX_FUNC(sub_82108548) {
  if (REXCVAR_GET(debug_camera_message_trace)) {
    using namespace split_screen;
    const uint32_t msg = ctx.r5.u32;
    if (msg >= 0x40000000 && Read32(msg + 4) == 7) {
      const uint32_t sub = Read32(msg + 0x10), data = Read32(msg + 0x14);
      uint32_t w[4] = {};
      for (int i = 0; i < 4 && data >= 0x40000000; ++i) w[i] = Read32(data + 4 + 4 * i);
      uint32_t callers[8];
      const int n = guest_stack::Callers(ctx.r1.u32, callers, 8);
      std::string chain;
      for (int i = 0; i < n; ++i) chain += fmt::format(" {:08X}", callers[i]);
      REXLOG_INFO("Camera message {} data {:08X} {:08X} {:08X} {:08X} (in run of player {}, lr {:08X}) from{}", sub, w[0],
                  w[1], w[2], w[3], split_screen::CameraPlayer() + 1, uint32_t(ctx.lr), chain);
    }
  }
  __imp__sub_82108548(ctx, base);
}

// (debug, 2026-12-16) THE HOLD'S STEPS, for the camera player's own record
// while its interest says "in the air" or the record holds: every call of
// the hold starter sub_82105758 and the position answer sub_82105538 with
// the record's blend (+8) / held height (+0x10) before and after and the
// actor's height. debug_split_hold_trace.
REXCVAR_DEFINE_BOOL(debug_split_hold_trace, false, "CrashMoM", "Log the camera hold's steps of the camera player's record");
extern "C" REX_FUNC(__imp__sub_82105758);
extern "C" REX_FUNC(sub_82105758) {
  using namespace split_screen;
  const uint32_t rec = ctx.r3.u32;
  const bool trace = REXCVAR_GET(debug_split_hold_trace) && rec >= 0x40000000;
  float b0 = 0, h0 = 0;
  uint32_t r4 = ctx.r4.u32, r5 = ctx.r5.u32, lr = uint32_t(ctx.lr);
  if (trace) b0 = ReadFloat(rec + 8), h0 = ReadFloat(rec + 16);
  __imp__sub_82105758(ctx, base);
  if (trace) {
    const uint32_t in = Read32(rec + 4);
    const uint32_t m = in >= 0x40000000 ? Read32(Read32(in + 28) + 44) : 0;
    if ((r4 & 0xFF) || b0 < 1.0f || ReadFloat(rec + 8) < 1.0f)
      REXLOG_INFO("Hold: 82105758 rec {:08X} run p{} air {} landed {} blend {:.3f}->{:.3f} held {:.3f}->{:.3f} y {:.3f} lr {:08X}",
                  rec, CameraPlayer() + 1, r4 & 0xFF, r5 & 0xFF, b0, ReadFloat(rec + 8), h0, ReadFloat(rec + 16),
                  m ? ReadFloat(m + 52) : 0.0f, lr);
  }
}

// =============================================================================
// EACH PLAYER'S OWN CAMERA FOR THEIR OWN UPDATE (2026-12-16, parity test on
// the desert climbing wall: player 2 climbed sideways at half player 1's
// speed with the same input and the same camera). Gameplay code reads THE
// game camera (render manager +0x1BC, VectorCamera: position +216, forward
// +228, up +240) to turn the stick into a direction: the wall climb's
// sub_821168A0 takes the camera's right from its forward (0x82116988);
// the stick's own function sub_82271E38 and its two siblings were already
// answered per player (CrashMomSplitStick*). With one player that camera is
// always the player's own view (of the frame before: the logic runs before
// the camera update and the draw); in split screen it was player 1's view for
// everyone. Now every behaviour update of a player's own actor (their Crash,
// their titan; a mask's is its host's view) runs with the game camera holding
// that player's view of the frame before, the way the original always had
// it: CBehaviourController's update sub_82103680 (r3 the controller, r4 the
// actor, f1 the time step; reached from the actor update sub_820B0A70 through
// its table) is wrapped. Put back after each call.
// =============================================================================
namespace split_screen {
namespace {
// Nested updates (a controller updating its child controllers) each get a
// slot; RunCamera puts back what the one before it put in.
std::optional<RunCamera> g_update_cameras[8];
int g_update_depth = 0;
}  // namespace
// Called by the controller update's wrapper (cheats.cpp, which also has the
// "No AI" cheat there): r4 = the actor being updated.
// EVERY OTHER ACTOR (enemies, villagers, props): the view camera NEAREST to
// it, the one whose player is closest to what it does (the original's camera
// is always where the action is). Read the same way: some enemy tasks
// place themselves around the player by the camera (findings/68 s.6f).
// The first view's player's camera is the live one: nothing to swap then.
bool BeginActorUpdate(uint32_t actor) {
  if (net::Active()) {  // PARTNERS' CAMERAS, ONLINE (above)
    const int p = g_update_depth < 8 ? PartnerOfActor(actor) : -1;
    if (p < 0) return false;
    g_update_cameras[g_update_depth++].emplace(g_partner_view[p]);
    return true;
  }
  if (g_view_count < 2 || actor < 0x40000000 || g_update_depth >= 8 || !On()) return false;
  int source = -1;
  for (int p = 0; p < 4 && source < 0; ++p) {
    if (actor == more_players::CharacterOfPlayer(p) || actor == more_players::TitanOfPlayer(p)) source = CameraSourceOf(p);
  }
  if (source < 0 && REXCVAR_GET(split_screen_actor_cameras)) {
    const uint32_t m = Read32(actor + 44);
    if (m < 0x40000000 || !guest_memory::Readable(m + 48, 12)) return false;
    const float x = ReadFloat(m + 48), y = ReadFloat(m + 52), z = ReadFloat(m + 56);
    float best = 1e30f;
    for (int v = 0; v < g_view_count; ++v) {
      const int p = g_view_player[v];
      if (p < 0 || p > 3) continue;
      const CameraOf& c = g_cameras[CameraSourceOf(p)];
      if (!c.valid) continue;
      const float d = (c.view[0] - x) * (c.view[0] - x) + (c.view[1] - y) * (c.view[1] - y) + (c.view[2] - z) * (c.view[2] - z);
      if (d < best) best = d, source = CameraSourceOf(p);
    }
    if (source < 0 || (g_view_count > 0 && source == CameraSourceOf(g_view_player[0]))) return false;  // the live one
    if (REXCVAR_GET(debug_split_camera_trace)) {
      static std::set<uint32_t> told;
      if (told.size() < 400 && told.insert(actor).second) {
        REXLOG_INFO("Split camera: actor {:08X} ({:08X} {:08X}) at {:.1f} {:.1f} {:.1f} updates with player {}'s camera",
                    actor, Read32(actor + 8), Read32(actor + 12), x, y, z, source + 1);
      }
    }
  }
  if (source < 0) return false;
  g_update_cameras[g_update_depth++].emplace(source);
  return true;
}
void EndActorUpdate() {
  if (g_update_depth > 0) g_update_cameras[--g_update_depth].reset();
}
}  // namespace split_screen

// (debug, 2026-12-16) OBJECTIVE RESTARTS: sub_82281F80(objective, 1) resets
// every event of an objective (spawn actions destroy what they spawned:
// CActionSpawnActor slot 8 sub_8229AE28); its runner sub_82281CC8 calls it
// when an event's step (slot 1) answers 3. Logged with the objective, its
// current event (+0x14) and that event's vtable. debug_objective_trace.
REXCVAR_DEFINE_BOOL(debug_objective_trace, false, "CrashMoM", "Log objective restarts (split screen research)");
namespace split_screen {
uint32_t ObjectiveActorInUse(uint32_t objective);  // AN AREA'S PROPS ARE NOT RESET UNDER A PLAYER (below)
}
// CActionRestartObjective's execute (slot 2; r3 = the event, r4 = the
// objective running it; event +8 = another objective's name, else its own):
// noted so a held-back restart can park its objective on this event.
namespace split_screen {
namespace {
uint32_t g_restart_event = 0, g_restart_runner = 0;
}
}  // namespace split_screen
extern "C" REX_FUNC(__imp__sub_82297D40);
extern "C" REX_FUNC(sub_82297D40) {
  split_screen::g_restart_event = ctx.r3.u32;
  split_screen::g_restart_runner = ctx.r4.u32;
  __imp__sub_82297D40(ctx, base);
  split_screen::g_restart_event = split_screen::g_restart_runner = 0;
}
extern "C" REX_FUNC(__imp__sub_82281F80);
extern "C" REX_FUNC(sub_82281F80) {
  // AN AREA'S PROPS ARE NOT RESET UNDER A PLAYER (2026-12-17): a restart
  // (r4 = 1) from the runner (an event answered 3: sub_82281CC8, return
  // address 0x82281D68) or from a CActionRestartObjective (sub_82297D40,
  // 0x82297D90) waits while something the objective spawned stands where a
  // player is. See ObjectiveActorInUse. The restart itself (this function):
  // every event reset (slot 8: spawn actions destroy their actor), the
  // objective's "keep going" bit +0x1C 0x10 cleared (the runner stops after
  // the current event) and its current event +0x14 = the first.
  const uint32_t from = static_cast<uint32_t>(ctx.lr);
  const uint32_t restarted = ctx.r3.u32;
  // (net::objective_sync::Mirroring: a guest repeating the host's restart; the
  // host already asked the question below.)
  if (ctx.r4.u32 == 1 && !net::objective_sync::Mirroring() && (from == 0x82281D68u || from == 0x82297D90u)) {
    const uint32_t objective = ctx.r3.u32;
    if (const uint32_t actor = split_screen::ObjectiveActorInUse(objective)) {
      static int told = 0;
      if (told < 40 || REXCVAR_GET(debug_objective_trace)) {
        ++told;
        REXLOG_INFO("Co-op: objective {:08X} not restarted: its actor {:08X} is in a zone a player uses", objective,
                    actor);
      }
      if (from == 0x82297D90u && objective == split_screen::g_restart_runner && split_screen::g_restart_event) {
        // Its own restart event: the runner would go on past it (the last
        // event = the objective done for good). Stop the runner here and
        // start from this event again next frame (it asks again).
        *split_screen::Guest(objective + 0x1C) &= uint8_t(~0x10);
        split_screen::Write32(objective + 0x14, split_screen::g_restart_event);
      }
      // (From the runner: it returns right after a restart; its current
      // event is the one it started this frame from.)
      return;
    }
  }
  // ONLINE: a partner walking into the villagers' area (or stepping off a
  // titan there) runs its "somebody came in" script, which restarts every
  // villager's script: a conversation going on broke off (gameplay/talk_skip.h).
  if (from == 0x82297D90u && !net::objective_sync::Mirroring() &&
      ctx.r3.u32 != split_screen::g_restart_runner && talk_skip::KeepsRunning(ctx.r3.u32)) {
    REXLOG_INFO("Co-op: objective {:08X} not restarted: a player is in its conversation", ctx.r3.u32);
    return;
  }
  if (REXCVAR_GET(debug_objective_trace)) {
    using namespace split_screen;
    const uint32_t obj = ctx.r3.u32;
    const uint32_t ev = obj >= 0x40000000 ? Read32(obj + 0x14) : 0;
    std::string events;
    for (uint32_t e = obj >= 0x40000000 ? Read32(obj + 0x10) : 0, n = 0; e >= 0x40000000 && n < 24; e = Read32(e + 4), ++n) {
      events += fmt::format(" {:08X}{}", Read32(e), e == ev ? "*" : "");
    }
    uint32_t callers[6];
    const int nc = guest_stack::Callers(ctx.r1.u32, callers, 6);
    std::string chain;
    for (int i = 0; i < nc; ++i) chain += fmt::format(" {:08X}", callers[i]);
    REXLOG_INFO("Objective restart: {:08X} words {:08X} {:08X} {:08X} r4 {} events (vtables, * = current):{} from{}", obj,
                Read32(obj + 4), Read32(obj + 8), Read32(obj + 12), ctx.r4.u32, events, chain);
  }
  // ONLINE (net/objective_sync.h): the host tells the guests which step this
  // round ended at (the script's own restart step, if that's what asks).
  net::objective_sync::BeforeRestart(
      restarted, from == 0x82297D90u && restarted == split_screen::g_restart_runner ? split_screen::g_restart_event : 0);
  __imp__sub_82281F80(ctx, base);
  net::objective_sync::AfterRestart(restarted);
}
// (debug) Every actor destroyed (sub_820B0C58, r3 = the actor), with its zone
// (+40), position and the game's callers, while debug_objective_trace is on.
extern "C" REX_FUNC(__imp__sub_820B0C58);
extern "C" REX_FUNC(sub_820B0C58) {
  // ONLINE: an enemy that goes on the host goes on every PC (net/world_sync.h).
  if (ctx.r4.u32 == 0) {
    net::world_sync::HostActorGone(base, ctx.r3.u32);
    net::world_sync::GuestActorGone(base, ctx.r3.u32);
  }
  if (REXCVAR_GET(debug_objective_trace)) {
    using namespace split_screen;
    const uint32_t a = ctx.r3.u32;
    const uint32_t m = a >= 0x40000000 ? Read32(a + 44) : 0;
    uint32_t callers[8];
    const int nc = guest_stack::Callers(ctx.r1.u32, callers, 8);
    std::string chain;
    for (int i = 0; i < nc; ++i) chain += fmt::format(" {:08X}", callers[i]);
    REXLOG_INFO("Actor destroyed: {:08X} name {:08X} {:08X} zone {:08X} at {:.1f} {:.1f} {:.1f} from {:08X}{}", a,
                Read32(a + 8), Read32(a + 12), a >= 0x40000000 ? Read32(a + 40) : 0, m ? ReadFloat(m + 48) : 0.0f,
                m ? ReadFloat(m + 52) : 0.0f, m ? ReadFloat(m + 56) : 0.0f, uint32_t(ctx.lr), chain);
  }
  __imp__sub_820B0C58(ctx, base);
}
// (debug) Which objective runs a CActionClearSpawnGroup (slot 2 sub_82293FF0:
// "clear spawn group +8"): the runner sub_82281CC8 (r4 = the objective) noted.
namespace split_screen {
namespace { uint32_t g_running_objective = 0; }
uint32_t SetRunningObjective(uint32_t objective) {
  const uint32_t before = g_running_objective;
  g_running_objective = objective;
  return before;
}
uint32_t RunningObjective() { return g_running_objective; }
}  // namespace split_screen
// =============================================================================
// AN AREA IN USE IS NOT CLEARED (2026-12-16, the "statue fades out and in"
// report: player 1 in Ratcicle Kingdom's courtyard, player 2 travelling to
// other areas; the statue, the sign beside it and the villagers vanished from
// player 1's view for ~0.2 s and faded back in, each time a new area of
// player 2's finished loading).
// What happens (debug_objective_trace, debug_split_zone_trace, `who` on the
// spawn-group table): each area of a level has a housekeeping objective, "a
// player enters this area's trigger volume (CRequirementTriggerVolume) ->
// CActionClearSpawnGroup x 8 (the other areas' villager / prop groups) ->
// wait until no player is in it -> again". Clearing a group (slot 2
// sub_82293FF0 -> sub_8229B110(group name)) resets every objective that
// spawned into it (sub_82281F80: CActionSpawnActor slot 8 sub_8229AE28
// destroys the actor), and the courtyard's own objective, seeing its group
// empty (CRequirementNumActorsInGroup: count <= N), restarts and spawns
// everyone again: new actors, fading in from 0. Alone that is invisible:
// you have just left the area being cleared. The trigger volumes ask for the
// camera's focus player (who -4); "any player starts the story"
// (coop_any_player_triggers, findings/26 s.69) lets every player fire them,
// and with split screen (or any co-op with a far partner) the area being
// cleared can be where another player stands.
// Now, with two or more players in game, a group is cleared only when none
// of its spawned actors is in a zone some player is in or next to (each
// player's zone + its neighbours, zone +0x198: the zones the streaming keeps
// for them). Group table (sub_8229B110): 0x825A5DF0..0x825A6270, 0x48 bytes
// per group: up to 16 spawn actions, +0x40 their end, +0x44 the name hash;
// a spawn action's actor at +0x10. Flag coop_keep_used_spawn_groups.
// =============================================================================
REXCVAR_DEFINE_BOOL(coop_keep_used_spawn_groups, true, "CrashMoM",
                    "Co-op: an area's villagers and props are not cleared while a player is in or next to their zone");
namespace split_screen {
namespace {
constexpr uint32_t kGroupTable = 0x825A5DF0, kGroupTableEnd = 0x825A6270, kGroupSize = 0x48;
constexpr uint32_t kGroupEnd = 0x40, kGroupName = 0x44, kSpawnedActor = 0x10;
// Every zone a player in game is in or next to.
std::vector<uint32_t> ZonesInUse() {
  std::vector<uint32_t> zones;
  for (int p = 0; p < 4; ++p) {
    if (!InGame(p)) continue;
    const uint32_t t = more_players::TitanOfPlayer(p);
    const uint32_t body = t ? t : more_players::CharacterOfPlayer(p);
    const uint32_t zone = body >= 0x40000000 ? Read32(body + kActorZone) : 0;
    if (zone < 0x40000000 || !guest_memory::Readable(zone + kZoneNeighbours, 8)) continue;
    zones.push_back(zone);
    const uint32_t n0 = Read32(zone + kZoneNeighbours), n1 = Read32(zone + kZoneNeighbours + 4);
    if (n0 >= 0x40000000 && n1 >= n0 && (n1 - n0) / 4 <= 64) {
      for (uint32_t a = n0; a < n1; a += 4) zones.push_back(Read32(a));
    }
  }
  return zones;
}
int PlayersInGame() {
  int n = 0;
  for (int p = 0; p < 4; ++p) n += InGame(p);
  return n;
}
// The group's spawned actor standing in a zone in use, or 0.
uint32_t GroupActorInUse(uint32_t name, const std::vector<uint32_t>& zones) {
  for (uint32_t g = kGroupTable; g < kGroupTableEnd; g += kGroupSize) {
    if (Read32(g + kGroupName) != name) continue;
    const uint32_t end = Read32(g + kGroupEnd);
    for (uint32_t a = g; a < end && a < g + kGroupEnd; a += 4) {
      const uint32_t action = Read32(a);
      const uint32_t actor = action >= 0x40000000 ? Read32(action + kSpawnedActor) : 0;
      if (actor < 0x40000000 || !guest_memory::Readable(actor, 48)) continue;
      if (std::find(zones.begin(), zones.end(), Read32(actor + kActorZone)) != zones.end()) return actor;
    }
    return 0;
  }
  return 0;
}
}  // namespace

// =============================================================================
// AN AREA'S PROPS ARE NOT RESET UNDER A PLAYER (2026-12-17, report: with the
// players far apart, a spring vanished, solid parts and all; desert level,
// player 1 on the ledge above a spring at (2, 20, 125), player 2 walking to
// (85.8, 3.2, 0.1): the spring went the moment player 2 arrived, and came
// back when player 2 returned).
// debug_objective_trace showed it was DESTROYED (sub_820B0C58 <- spawn
// action slot 8 sub_8229AE28 <- sub_82281F80 objective restart <- the runner
// sub_82281CC8). The level streams its props with objectives like
//   CActionClearSpawnGroup, CBooleanAnd(..), CActionSpawnActor x2,
//   CBooleanOr(..), CActionRestartObjective
// = spawn the area's props once the player is in area A, and once the
// player is in area B, restart = destroy them (B is far from A: alone that
// is out of sight). Their conditions are trigger volumes, which in co-op
// any player fires (coop_any_player_triggers, findings/26 s.69): player 2 in
// area B reset player 1's area. Near spot (85.8, 3.2, 0.1) two such
// objectives even looped, spawning and destroying their props every frame
// (one player satisfies the spawn condition, the other the restart).
// Now, with two or more players in game, the runner's automatic restart is
// held back while one of the objective's spawned props (spawn actions of
// the classes below; enemies and players NOT counted: fights keep the
// original's waves) stands in a zone a player is in or next to, the same
// rule as AN AREA IN USE IS NOT CLEARED above. Same flag.
// Objective: +0x10 first event, event +4 next; spawn action +0x10 its actor.
uint32_t ObjectiveActorInUse(uint32_t objective) {
  if (!REXCVAR_GET(coop_keep_used_spawn_groups) || PlayersInGame() < 2) return 0;
  if (objective < 0x40000000 || !guest_memory::Readable(objective + 0x10, 4)) return 0;
  constexpr uint32_t kSpawnProps[] = {
      0x82040264,  // CActionSpawnActor
      0x82040290,  // CActionSpawnCollectable
      0x820402BC,  // CActionSpawnDropper
      0x8204032C,  // CActionSpawnLauncher
      0x8204037C,  // CActionSpawnVillager
  };
  std::vector<uint32_t> zones;
  int n = 0;
  for (uint32_t e = Read32(objective + 0x10); e >= 0x40000000 && n < 64; ++n) {
    if (!guest_memory::Readable(e, 0x14)) break;
    const uint32_t vt = Read32(e);
    if (std::find(std::begin(kSpawnProps), std::end(kSpawnProps), vt) != std::end(kSpawnProps)) {
      const uint32_t actor = Read32(e + kSpawnedActor);
      if (actor >= 0x40000000 && guest_memory::Readable(actor, 48)) {
        if (zones.empty()) zones = ZonesInUse();
        if (std::find(zones.begin(), zones.end(), Read32(actor + kActorZone)) != zones.end()) return actor;
      }
    }
    e = Read32(e + 4);
  }
  return 0;
}
// =============================================================================
// A CUTSCENE'S CLEAN-UP ALWAYS HAPPENS (2026-12-24, report: two Yuktopuses in
// a cutscene, the world's own beside the scene's).
// The rule above (AN AREA IN USE IS NOT CLEARED) is meant for the areas'
// housekeeping scripts. The same action is also how a story script takes the
// world's actors away right before a cutscene that brings its own copies:
//   .., CActionPreSpawnActor x2, CRequirementTriggerVolume,
//   CActionClearSpawnGroup, CRequirementPlayCinematic, ..
// With a partner still near those actors the clean-up was refused, on every
// PC (online) and in split screen alike, and both copies were in the picture.
// It showed only when the players were apart: the group's zone (the drummer's
// ledge) isn't next to the zone the cutscene starts in, but is next to the
// one where the partner waits.
// Now: a script that plays a cutscene further on clears its groups like the
// original. Nobody is robbed of an area in use: a cutscene is everybody's.
// =============================================================================
bool CutsceneFollows(uint32_t event) {
  constexpr uint32_t kPlayCinematic = 0x8204103C;  // CRequirementPlayCinematic
  int n = 0;
  for (uint32_t e = event; e >= 0x40000000 && n < 256; ++n) {
    if (!guest_memory::Readable(e, 8)) return false;
    if (Read32(e) == kPlayCinematic) return true;
    e = Read32(e + 4);  // the script's next step
  }
  return false;
}
// =============================================================================
// A STORY SCRIPT'S CLEAN-UP ALWAYS HAPPENS (2026-12-29, report: two Ratcicles
// in the first Ratcicle's cutscene, one left standing there afterwards, no
// fight, the level stuck).
// The rule above looked for a cutscene in the SAME script. This one is told in
// two scripts at once:
//   A  .., CActionSpawnEnemy (the calm Ratcicle you see from afar, group G),
//      CActionSetNamedFlag, CRequirementCheckNamedFlag, CRequirementWait 0.15,
//      CActionClearSpawnGroup G        <- he goes as the scene begins
//   B  .., CRequirementPlayCinematic   (the scene, with its own Ratcicle)
// A holds no cutscene, so with two players its clean-up was refused.
// What the rule is FOR are the areas' housekeeping scripts: "a player is in
// this area: clear the other areas' villagers and props". Everything else that
// clears a group is telling the story. A script is one of those when it
//   * spawned into that very group earlier itself (what it brought it takes away), or
//   * spawns enemies, or plays a scene or a movie, anywhere: a fight's or a
//     quest's own set-up.
// Read from every script of Wumpa Island that clears groups (about 50): what
// stays "housekeeping" are those of trigger volumes, clears, props, villagers
// and restarts only.
// =============================================================================
bool StoryCleanUp(uint32_t objective, uint32_t event, uint32_t group) {
  constexpr uint32_t kSpawnEnemy = 0x82040300, kPlayCinematic = 0x8204103C, kPlayMovie = 0x8203FBE4;
  if (objective < 0x40000000 || !guest_memory::Readable(objective + 0x10, 4)) return false;
  // The group's spawn actions (kGroupTable), to know our own among them.
  std::vector<uint32_t> spawns;
  for (uint32_t g = kGroupTable; g < kGroupTableEnd; g += kGroupSize) {
    if (Read32(g + kGroupName) != group) continue;
    const uint32_t end = Read32(g + kGroupEnd);
    for (uint32_t a = g; a < end && a < g + kGroupEnd; a += 4) spawns.push_back(Read32(a));
  }
  bool before = true, holds_event = false, story = false;
  int n = 0;
  for (uint32_t e = Read32(objective + 0x10); e >= 0x40000000 && n < 256; ++n) {
    if (!guest_memory::Readable(e, 8)) break;
    const uint32_t vt = Read32(e);
    if (e == event) before = false, holds_event = true;
    if (vt == kSpawnEnemy || vt == kPlayCinematic || vt == kPlayMovie) story = true;
    if (before && std::find(spawns.begin(), spawns.end(), e) != spawns.end()) story = true;
    e = Read32(e + 4);
  }
  // (`event` not in it = the running script isn't the one that asks: unknown.)
  return holds_event && story;
}
// "Clear all groups" (below) doesn't hand its event on: noted here.
uint32_t g_clear_all_event = 0;
}  // namespace split_screen

extern "C" REX_FUNC(__imp__sub_82293E68);
extern "C" REX_FUNC(sub_82293E68) {
  split_screen::g_clear_all_event = ctx.r3.u32;
  __imp__sub_82293E68(ctx, base);
  split_screen::g_clear_all_event = 0;
}

extern "C" REX_FUNC(__imp__sub_82293FF0);
extern "C" REX_FUNC(sub_82293FF0) {
  using namespace split_screen;
  const uint32_t ev = ctx.r3.u32;
  const uint32_t name = ev >= 0x40000000 ? Read32(ev + 8) : 0;
  if (REXCVAR_GET(coop_keep_used_spawn_groups) && name && PlayersInGame() >= 2 && !CutsceneFollows(ev) &&
      !StoryCleanUp(g_running_objective, ev, name)) {
    if (const uint32_t actor = GroupActorInUse(name, ZonesInUse())) {
      static int told = 0;
      if (told < 40 || REXCVAR_GET(debug_objective_trace)) {
        ++told;
        REXLOG_INFO("Co-op: spawn group {:08X} kept: its actor {:08X} is in a zone a player uses (objective {:08X})", name,
                    actor, g_running_objective);
      }
      return;  // not cleared: a player is there
    }
  }
  if (REXCVAR_GET(debug_objective_trace)) {
    const uint32_t obj = g_running_objective;
    std::string events;
    for (uint32_t e = obj >= 0x40000000 ? Read32(obj + 0x10) : 0, n = 0; e >= 0x40000000 && n < 24; e = Read32(e + 4), ++n) {
      events += fmt::format(" {:08X}{}", Read32(e), e == ev ? "*" : "");
    }
    REXLOG_INFO("Clear spawn group {:08X} by objective {:08X} ({:08X} {:08X}):{}", name, obj, obj ? Read32(obj + 8) : 0,
                obj ? Read32(obj + 12) : 0, events);
  }
  __imp__sub_82293FF0(ctx, base);
}

// CActionClearAllSpawnGroups (slot 2 sub_82293E68 -> sub_8229B198): every
// group's spawn actions reset (sub_8229AF00 each). With two or more players
// in game: the same rule as one group (AN AREA IN USE IS NOT CLEARED, above),
// the groups with an actor in a zone a player uses are skipped. The loop is
// the original's (0x825A5DF0, 16 groups of 0x48 bytes, end at +0x40).
extern "C" REX_FUNC(sub_8229AF00);
extern "C" REX_FUNC(__imp__sub_8229B198);
extern "C" REX_FUNC(sub_8229B198) {
  using namespace split_screen;
  if (!REXCVAR_GET(coop_keep_used_spawn_groups) || PlayersInGame() < 2 || CutsceneFollows(g_clear_all_event)) {
    __imp__sub_8229B198(ctx, base);
    return;
  }
  const std::vector<uint32_t> zones = ZonesInUse();
  const PPCContext saved = ctx;
  for (uint32_t g = kGroupTable; g < kGroupTableEnd; g += kGroupSize) {
    const uint32_t name = Read32(g + kGroupName);
    if (name && GroupActorInUse(name, zones)) {
      REXLOG_INFO("Co-op: spawn group {:08X} kept (clear all): a player uses its zone", name);
      continue;
    }
    const uint32_t end = Read32(g + kGroupEnd);
    for (uint32_t a = g; a < end && a < g + kGroupEnd; a += 4) {
      ctx = saved;
      ctx.r3.u64 = Read32(a);
      sub_8229AF00(ctx, base);
    }
  }
  ctx = saved;
}
