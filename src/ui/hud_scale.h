// =============================================================================
// ui/hud_scale.h -- HUD SIZE: the whole HUD smaller, each part toward its own
// screen corner
// =============================================================================
//
// WHAT (2026-10-30): two settings (Options -> Display -> HUD):
//   * hud_size (30-100 %, default 80 (2026-10-30); 100 = the
//     original): every HUD part drawn smaller, shrunk toward the screen corner it belongs to (player 1 top
//     left, player 2 top right, players 3-4 bottom left / right), so its
//     margin from the edges shrinks with it;
//   * hud_smaller_four_players (default on): while players 3-4 are in the
//     game (more_players::FourPlayerLayout) the HUD is AT MOST 80 %, so
//     four corners fit: a HUD Size already at or under 80 % is kept as it is
//     (a ceiling, not a further shrink). With 1-2 players and 100 % nothing changes at all.
//   GLOBAL settings (user/settings.toml like every Options row), never stored
//   in a save: the same HUD with every save.
//
// WHAT IT COVERS: each player's corner (portrait, health / special bars,
// level-up ring, mojo count, multiplier, the "Join Game" text), the combo
// meters, the "counter now" prompts (star + its Y), the pocketed mutant's
// display (toward the top centre), the collectable counter and a timed
// challenge's clock under it (toward the top RIGHT corner: the original lays
// them out as a column right under player 2's corner, as far from the right
// edge as player 1's portrait is from the left; 2026-10-30, they shrank toward
// the top centre at first, which pulled them toward the middle), the
// announcement prompt ("Attack" + button, a dig spot's prompt: toward the
// screen's left edge at its own height). NOT: the markers over the players'
// heads (they're in the world), the message bar, hints, the mission title
// and menus.
//
// HOW: the game draws all of the HUD through PDDI's MODELVIEW matrix stack
// (type 0; findings/53). The context's slot 15 pushes a copy of the top,
// slot 16 pops it, slot 14 loads one. Every 2D frame (the front end's, each
// Scrooby page's) starts from identity and scales canvas units by 1.5 / 1280
// around the canvas centre, so the stack's OUTPUT is the same for all of them:
// the screen spans x -0.5 .. 0.5, y -0.28 .. 0.28 there. Around a part's draw
// we push, load "the top, then scale by s toward the corner" (worked out in
// that output space, so a text's own units don't matter) and pop afterwards:
// everything the part draws (immediate quads, Scrooby texts with their own
// matrices on top) shrinks toward that corner, in BOTH renderers, without
// touching any of the game's positions (layouts, pulses and the players 3-4
// mirroring keep working as they are).
//
// The pieces are wrapped where they're drawn: CHealthDisplay / combo meter /
// counter prompt / stored actor / timer draws in ui/hud_hide.cpp, Scrooby
// texts (Text slot 6) in ui/marquee.cpp, Scrooby pages (Parent slot 6) in
// ui/hud_hide.cpp. A player's TEXTS on the shared page InGame (mojo count,
// multiplier, counter Y) are told apart by pointer: the displays and prompts
// note theirs when they draw (NoteText).
// =============================================================================
#pragma once

#include <cstdint>

#include <rex/ppc/context.h>

namespace hud_scale {

// Where a part shrinks toward: a player's corner (0-3) or the top centre.
constexpr int kTopCentre = 10;
constexpr int kTopRight = 1;       // = player 2's corner
constexpr int kAnnouncement = 11;  // the left edge, at the announcement's height
// WIDESCREEN (native/widescreen.h): not shrunk but STRETCHED sideways from
// the game's 16:9 to the whole wide picture (the cutscene letterbox's black
// bars, laid out for 16:9 only). At 16:9: untouched.
constexpr int kStretchWide = 12;
// THE GAME'S 4:3 MODE (native/widescreen.h Original43): the message bar
// (InGame_MessageBar, bottom centre; our achievement / message cards ride
// on it) LIFTED above players 3-4's bottom corners while they're shown:
// a 4:3 screen is too narrow for the card between their health bars.
// At 16:9 the corners are farther apart: lifted only while a text in one of them
// is long enough to reach the card (2026-12-25: "Join Game" in German, Spanish,
// Dutch, Norwegian, Swedish and Portuguese ran into it): NoteBottomCornerText.
// SPLIT SCREEN with half-height views (Top and Bottom, 3-4 players): the bar
// shrunk to 75 % around its bottom edge (2026-12-18).
constexpr int kMessageBarLift = 13;
constexpr int kNone = -1;
// SPLIT SCREEN: a whole-screen 2D drawing (a mask's aiming reticle) placed
// into player (where - kWholeView)'s view, the way the world is: halves show
// the middle half of their picture (shifted by a quarter screen), thirds /
// quarters the whole picture halved. kWholeView + 0..3.
constexpr int kWholeView = 100;
// SPLIT SCREEN: the announcement (the side prompt) in player
// (where - kAnnouncementView)'s view: at the same place of the view as on
// the whole screen (its left edge, the same share of its height), at the
// view's HUD size. kAnnouncementView + 0..3 (input/prompt_icons.h SideViews).
constexpr int kAnnouncementView = 200;
// SPLIT SCREEN: the "Skip" prompt of a conversation (InGame_MovieSkip) in
// player (where - kSkipView)'s view, at the same share of it as on the whole
// screen. kSkipView + 0..3 (gameplay/talk_skip.h PromptView).
constexpr int kSkipView = 300;
// The game's "Skip" prompt (InGame_MovieSkip: movies, cutscenes,
// conversations) IN THE CORNER. The page ends its text at x 550, the corner of
// a 4:3 TV; on a 16:9 screen it floated at three quarters of the way across.
// Moved at its draw to the corner margin the HUD keeps, where the online
// loading screen's count stands too (net/loading_sync.cpp).
constexpr int kSkipCorner = 14;
// The collectable counter ("1/6" + its icon, InGame_CollectableCounter): kTopRight, and
// moved along when 4:3 <-> 16:9 changed since the level's HUD was built.
constexpr int kCollectables = 15;
// A BOSS'S HEALTH BAR (2027-01-01, playtest: it ignored the HUD size and lay over
// the subtitles and the message card). Drawn by CBossFightBehaviour itself
// (sub_821296F8, its global 0x8259AEF4; how visible: +88, 0..255), at the bottom:
// canvas x 80-548, y 44-104 = 720p rows 564-654. It shrinks toward the bottom
// edge's middle; the card, and the subtitles over that, stand above it.
constexpr int kBottomCentre = 18;
void NoteBossBar(float visible);  // 0..1, each frame it is drawn
// The 720p row it reaches up to (0 = no boss bar on screen), and how far in it has faded.
float BossBarTop720(float* visible = nullptr);
// ... except while players 3-4's HUD is up during a conversation: player 4's
// portrait has that corner, "Skip" stays beside it (row 612 of 720 and down).
bool SkipBesideHud();

// Every frame: the width (canvas units at full size, 0 = none) of the longest
// text shown in player 3's or 4's corner.
void NoteBottomCornerText(float width);
// How far the message bar is lifted now, in pixels of a 720-high picture. Any thread.
float MessageBarLiftPx();

// The scale in use now (1 = untouched).
float Scale();

// How a HUD part at `where` is moved on screen, in the 2D stack's OUTPUT
// space (x -0.5 .. 0.5 across the picture, y up; hud_scale.cpp ViewHalf*):
// x' = sx x + dx, y' = s y + dy. False = untouched. For the game's own aims at
// HUD parts (a collected mojo's flight to its portrait, more_players_hud.cpp).
bool CornerMove(int where, float* s, float* sx, float* dx, float* dy);
// The output space's half height (0.28125 at 16:9) and the game's 16:9 half
// width in it (0.5 at 16:9, less in a wider picture).
float ViewHalfHeight();
float ViewHalfWidth();

// Pushes the matrix and scales toward `where` when the scale isn't 1 (and
// `where` isn't kNone). Pop only if Push returned true.
bool Push(PPCContext& ctx, uint8_t* base, int where);
void Pop(PPCContext& ctx, uint8_t* base);

// Push / pop around a scope.
class Scope {
 public:
  Scope(PPCContext& ctx, uint8_t* base, int where)
      : ctx_(ctx), base_(base), pushed_(Push(ctx, base, where)) {}
  ~Scope() {
    if (pushed_) Pop(ctx_, base_);
  }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

 private:
  PPCContext& ctx_;
  uint8_t* base_;
  bool pushed_;
};

// A player's Scrooby text on a shared page (noted by its display / prompt
// every frame) -> the player, else kNone.
void NoteText(uint32_t text, int player);
int WhereOfText(uint32_t text);

// DEBUG (console "cheat hudtest counter|timer|announce|all", game thread):
// shows the HUD parts that only appear in certain places, through the game's
// own functions: a collectable counter "0/6" (frontend +1628: add
// sub_8225C520, show sub_8225C7E8), a timed challenge's clock (*(frontend
// +260): seconds +12, start sub_8226EC40), the announcement (frontend +72:
// seconds +16, text +12).
void ShowTestParts(PPCContext& ctx, uint8_t* base, int what);
constexpr int kTestCounter = 1, kTestTimer = 2, kTestAnnouncement = 4;

}  // namespace hud_scale
