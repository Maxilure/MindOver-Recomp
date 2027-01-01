// =============================================================================
// input/prompt_icons.h -- keyboard and mouse pictures in the game's own button
// prompts ("Jump ±" shows the Space key instead of the 360's A button)
// =============================================================================
//
// WHAT THE PLAYER SEES: whenever the keyboard or mouse was used last, every
// button prompt the game draws (HUD tips, menus' button bar, "Press ² to
// Jack", the loading screens...) shows the KEY bound to that move, as a
// picture of a keyboard key or a mouse; when a controller was used last, the
// game's own 360 buttons come back. A new binding (F6) shows up at once.
//
// THE PICTURES: Xelu's free controller and key prompts ("Light" keyboard and
// mouse set), by Nicolae "Xelu" Berbece, https://thoseawesomeguys.com/prompts/
// -- Creative Commons 0 (public domain). In assets/prompts/keyboard-mouse/,
// copied next to the exe by CMake. Not game data.
//
// HOW THE GAME DRAWS A PROMPT (findings/23 s.1.2, findings/37): the text bank
// writes prompts with private characters (U+00A5..U+00BE). The game's two
// fonts (Pure3D TextureFont "Titans_Large" / "Titans_Small", in
// package\b4c85fe7.p3d) have one glyph for each of those characters whose
// "page" is a whole PICTURE of its own (bit 31 of the glyph's page number):
// the A button, the RT trigger, the left stick... So the prompt pictures are
// 13 ordinary font pages per font, each an 8-bit palettized texture.
//
// WHAT WE CHANGE: those pages' PIXELS, in the game's memory, nothing else.
// A page is 8-bit indices (64 x 64 for buttons, 128 x 128 for the sticks,
// 128 x 64 for the "rotate" arrow), stored LINEAR (rows of 256 bytes), plus a
// 256-colour palette texture (k_8_8_8_8, one row). We draw the key picture at
// the page's size, reduce it to 256 colours, and write indices + palette in
// place; the game's own code then draws prompts as always, so both pictures
// (emulated and native), F10 photos and every screen show the keys, with no
// change to the game's text or layout. The original bytes are kept and put
// back when a controller is used again.
//
// FINDING THE PAGES: Pure3D's TextureFontLoader (vtable 0x8200E420, slot 5 =
// LoadObject sub_823C5DA0) builds the font and stores it through its r4
// argument. The font (vtable 0x8200E394) keeps its page count at +60 and an
// array of pure3d::Texture pointers at +64; a Texture's +24 is its
// pddiTexture (xnTexture, native/guest.h). Before writing anything, every page
// is CHECKED against the same page read from the disc (indices and palette
// must match exactly): a page we can't recognise is left alone (logged).
//
// WHICH KEY FOR WHICH PICTURE (bindings.h actions; the first key of each):
//   ± A    Jump             ² B    Jack / use
//   ³ X    Light attack     ´ Y    Heavy attack
//   µ Back Map              ¶ Start Pause
//   · RT   Block            ¸ RB   Pocket
//   ½ LT   Titan special    ¾ LB   Left bumper
//   ¹ left stick  = the four Move keys (W above A S D)
//   ¥ right stick = the four Right stick keys
//   ¼ "rotate"    = the Spin key and a circling arrow (the prompts write a
//                   spin as "¹¼": stick + rotate)
//   º » (the menus' red arrows) stay as they are.
// An action without a key keeps the 360 picture.
//
// MENUS: on a controller, A both jumps and confirms; on the keyboard those
// are two keys (Space / Enter, E / Escape for B, Q / E for LB / RB...: the
// menus have keys of their own, input/bindings.h "PLAY AND MENUS"). The menus' prompt
// bar (page FE_Buttons: "Back ²  Select ±") and the texts in the same menus
// ("Stun an enemy and Press ² to Jack", Pause -> Tutorials) are on screen
// TOGETHER, so one picture per character can't be right for both. A data
// patch of the font package (data/data_patcher.h) adds six glyphs to both
// fonts, the menus' A B X Y LB RB (U+E0B1 E0B2 E0B3 E0B4 E0BE E0B8, Unicode's
// private use area), with pages of their own (copies of those pictures);
// each frame, the prompt bar's button texts get them instead of the play
// glyphs (FrontEndFrame), and our own menus write them (MenuGlyph). So the
// bar shows Enter / Escape while the texts show Space / E; on a controller
// both are the 360's A and B.
//
// EACH PLAYER'S OWN (2026-10-17, findings/37 s.6): the game's own glyphs
// follow the FIRST PLAYER STILL IN THE GAME (shared texts; SharedLookPlayer); the texts that belong to one
// player (the "Join Game" corners, the counter prompts, the menu owner's
// prompt bar and tutorials) get that player's pictures through PLAYER SLOTS
// (10 glyphs of the small font, lent per look and glyph). A font holds at
// most 64 pages (the draw's per-page tables), which sets the slot count.
//
// --button_prompts: 0 = automatic (the device used last), 1 = always keys,
// 2 = always the controller's buttons.
//
// STYLES (2026-10-15): --keyboard_icons 0 / 1 = Xelu's Light / Dark keys;
// --controller_icons = which controller's buttons: 0 automatic (by the maker
// and model of the controller used last, read from its SDL GUID: Sony
// DualSense = PlayStation 5, other Sony = PlayStation 4, Nintendo = Switch,
// Xbox One / Series = Xbox Series; a 360 pad or any other maker = the game's
// own pictures), 1 the game's own Xbox 360 buttons, 2 Xbox Series, 3
// PlayStation 5, 4 PlayStation 4, 5 Switch (Xelu's sets, assets/prompts/).
// The controller sets go into the same pages the keys do, by button
// POSITION (the 360's A, the bottom button, is Cross / Switch's B).
// =============================================================================
#pragma once

#include <cstdint>
#include <vector>
#include <string>
#include <string_view>

#include <rex/cvar.h>
#include <rex/ppc/context.h>

struct PPCContext;

REXCVAR_DECLARE(int32_t, button_prompts);
REXCVAR_DECLARE(int32_t, keyboard_icons);
REXCVAR_DECLARE(int32_t, controller_icons);

namespace prompt_icons {

// Registers the font patch (the two menu glyphs). Before data_patcher::Install().
void Register();

// Registers the frame-end listener that keeps the pages up to date. Once,
// before the game starts (CrashMomApp).
void Install();

// Every front-end update (players/more_players_frontend.cpp, sub_82261C40;
// main thread, in menus and in game): the prompt bar's ± and ² become the
// menu glyphs.
void FrontEndFrame(PPCContext& ctx, uint8_t* base);

// After every HUD update (players/more_players_hud.cpp, sub_8226A998; main
// thread): the HUD's per-player texts get their player's prompt pictures
// again (the HUD rewrites some of them every frame).
void HudFrame(PPCContext& ctx, uint8_t* base);

// THE FLOATING B, ONE PER PLAYER (2026-10-17): while `object` (a drawable
// being drawn) is the coin of a floating button an owner was found for,
// the shader's texture `from_xn` (the game's B) is to be drawn as `to_xn`
// (the owner's copy). For players/outfits.cpp's per-object texture swap
// (the same one that gives each outfit its hair). Game main thread.
struct CoinGroup {
  int count = 0;       // coins to draw side by side (0 = just the game's one)
  uint32_t xn[4] = {};  // each one's texture (an xnTexture: the player's copy of the B)
  // Drawn this much bigger, around the coin's centre (1 = the game's size).
  // The jack symbol only: a tall shape in the coin's square face read too
  // small next to the buttons (playtest, 2026-10-24). Native renderer only.
  float scale = 1.0f;
  // Drawn FLAT: the coin's thickness squashed to nothing, so its two faces
  // lie in one plane (the jack symbol only). The coin has a front and a back
  // face with the same picture; the B is opaque, so the back never shows,
  // but the jack symbol is see-through around the mask and the back face's
  // copy showed through it, offset (2026-10-30 playtest). Flat, the back
  // face draws the very same pixels at the same depth: one symbol. The
  // game's own coin is untouched (native renderer only, like `scale`).
  bool flat = false;
};
// What WorldButtonSwap decided for the coin being set up now, until the
// frame ends (the native renderer reads it at the draw: recorder.cpp).
const CoinGroup& CurrentCoinGroup();
// Split screen (players/split_screen.cpp): the floating buttons (CIconBehaviour)
// shown now, and whether player p alone would see that one. Game main thread.
std::vector<uint32_t> ShownIcons(uint8_t* base);
bool IconShownFor(uint8_t* base, uint32_t icon, int p);
// Is `material` (a mesh draw's xnSimpleShader) a floating button's coin? Then
// the draw must run its set-up again (recorder.cpp, OnDrawPrimBuffer): see
// FORGET THE LAST MATERIAL in prompt_icons.cpp. Any thread; cheap.
bool IsCoinMaterial(uint8_t* base, uint32_t material);
void WorldButtonRestore(uint8_t* base);  // each frame end: the material gets its own texture back
bool WorldButtonSwap(uint8_t* base, uint32_t shader, uint32_t xn_context, uint32_t& from_xn,
                     uint32_t& to_xn);

// The menus' own glyph for a prompt character (± -> menu A, ² -> menu B, ³ ´
// ¾ ¸ likewise), or `c` itself (another character, or the font patch isn't
// in). For menus the port builds (options/options_menu.cpp). Any thread.
char16_t MenuGlyph(char16_t c);

// How big a slot picture is drawn (the font patch's three kinds of slots):
//   kText = A-sized (16 slots, U+E100..): a key or button among words;
//   kBig  = as large as the left stick's picture (4 slots, U+E110..): the
//           spin rows' button under "stick + arrow";
//   kCard = the left stick's whole page, the picture filling it (6 slots,
//           U+E114..): pictures inside the Options cards' small print.
enum class SlotSize { kText, kBig, kCard };

// A picture of `key` (a keyboard key / mouse button, kbm::Input) as a
// character of the game's fonts, for texts the port writes (the Options
// screen's key rows and cards): a SLOT our font patch adds, lent to the key
// until enough others of its size were asked for since; its page shows the
// key in the chosen key set from the next frame on. 0 = no slots (the font
// patch isn't in): write the key's name instead. Game main thread.
char16_t KeyGlyph(uint16_t key, SlotSize size = SlotSize::kText);
// The same for a CONTROLLER button, by its 360 name as input/bindings.h
// writes it ("A", "RT", "Back", "Left stick"...): drawn in the Controller
// Icons style (Automatic: the controller used last; the game's own 360
// picture when that's the style or nothing better is known). 0 = no slots
// or an unknown name. Game main thread.
char16_t ButtonGlyph(std::string_view pad, SlotSize size = SlotSize::kText);
// One of the four FACE buttons ('A', 'B', 'X', 'Y': the 360's places) in a
// CHOSEN style, whatever the Controller Icons setting says: `style` numbered
// like --controller_icons (1 = the game's own 360 pictures, 2 Xbox Series,
// 3 PlayStation 5, 4 PlayStation 4, 5 Switch). The Players screen's preview
// while a player picks their button pictures (players/players_setup.h).
// 0 = no slots or another letter. Game main thread.
char16_t ButtonGlyphInStyle(char16_t face, int style, SlotSize size = SlotSize::kText);

// Are the prompts showing keys right now (the keyboard / mouse was used last,
// or --button_prompts says so)? For screens that pick their own prompts
// (input/name_typing.h). Any thread.
bool KeysShown();
// The xnTexture is one of the font pages holding button pictures (the
// game's own prompt pages and ours: slots, player slots, the world's B).
bool IsPicturePage(uint32_t xn_texture);

// Whose buttons the shared texts show now (0-3): the first player still in the
// game, player 1 in the menus outside a level; online this PC's own. KeysShown
// is about them. Any thread.
int SharedLookPlayer();

// When a controller was last used on socket `p` (0-3), as steady_clock ticks
// (time_since_epoch().count()); 0 = never. Socket 0 = player 1, and outside
// play every device answers there. The Wii cursor hides the moment a
// controller is used after the mouse (ui/wii_cursor.cpp). Any thread.
int64_t PadActivity(int p);

// A text the port writes for ONE player (0-3): its prompt characters (± ²...
// and the menu glyphs) drawn as that player's own device's pictures (player
// slots, as the co-op corners get them); a player whose look the shared
// texts have now keeps the game's own characters. Call it every frame the text
// is shown: a slot not asked for is lent to another picture. Game main thread.
std::u16string TextForPlayer(std::u16string text, int p);

// NO MASK NOW (2027-01-01): player p pressed the mask button and may not: for
// a moment their HUD corner shows that button crossed out, in their own look,
// with the game's own "no" sound. Game main thread.
void ShowNoMask(PPCContext& ctx, uint8_t* base, int p);

// A PROMPT PICTURE FOR TEXT THE PORT DRAWS ITSELF (2026-11-16, the subtitles:
// subtitles/subtitles.cpp, findings/63). The subtitles are drawn over the
// finished picture with OUR copy of the game's font (ui/game_font.h), not
// through the game's own font, so the prompt pages this file keeps in the
// game's memory never reach them. Instead they ask here for the picture
// itself, as host RGBA:
//   `glyph` = one of the disc's prompt characters (± ² ³ ´ µ ¶ · ¸ ½ ¾ =
//   A B X Y Back Start RT RB LT LB, ¹ left stick, ¥ right stick, ¼ rotate);
//   `p` = whose look (0-3: keys or which controller set, as LookOf decides
//   for the game's own prompts).
// PromptPictureKey is cheap (call it every frame): what the picture shows
// now ("" = not ready: the fonts aren't read yet, or not a prompt glyph);
// a new key = the picture changed (another device was used, a key rebound,
// another Controller Icons style). PromptPicture draws it (a resize or two:
// call it only when the key changed). Sizes in the FONT's pixels (the size
// the game draws the picture at, next to letters of the same font):
// `width` x `height` = the picture (the page's used part), `draw_width` =
// how wide to draw it (the rotate arrow on keys is drawn square: the font
// narrows its record then, and the pen step after it shrinks by as much).
// Any thread.
struct PromptPictureData {
  std::string key;
  uint32_t width = 0, height = 0;  // pixels of `rgba`, rows top first, not premultiplied
  std::vector<uint8_t> rgba;
  float draw_width = 0, draw_height = 0;  // font pixels
};
std::string PromptPictureKey(char16_t glyph, int p);
bool PromptPicture(char16_t glyph, int p, PromptPictureData* out);
// Is `c` one of the disc's prompt characters above? Any thread.
bool IsPromptGlyph(char16_t c);

// The name ("Titans_Large", "Titans_Small") of the game's font object at
// `font` (a pure3d::TextureFont the loader built), "" if it isn't one of
// them. For measuring texts (input/mouse_menus.h). Any thread.
std::string FontNameAt(uint32_t font);

// The pad state the game just got for `user` (guest X_INPUT_GAMEPAD, 12
// big-endian bytes), from the XInputGetState wrapper (saves/save_library.cpp):
// input the keyboard didn't make = a controller was used. `ours` = buttons a
// filter of ours added (title_any_button's START for a key press): not a
// controller either. Game threads.
void SeePad(uint32_t user, const uint8_t* gamepad, uint16_t ours = 0);

// The button picture style a controller's maker and model call for
// (Automatic's detection, from its device key "pad:<guid>[:n]" or a fake
// pad's "debug-pad-N"), numbered like --controller_icons: 1 = the game's own
// Xbox 360 pictures (a 360 pad, or any maker we don't know), 2 Xbox Series,
// 3 PlayStation 5, 4 PlayStation 4, 5 Switch. For the Players screen's
// controller pictures (players/players_setup.h).
int DetectedPadStyle(const std::string& key);

// Does player p (0-3) see keys right now (the keyboard used last of p's
// devices, or --button_prompts says keys)? The Players screen shows player
// 1's device in use by it.
bool KeysLookFor(int p);

// Player p's (0-3) Controller Icons setting, numbered like --controller_icons
// (0 Automatic, 1 Xbox 360 .. 5 Switch): player 1's is that flag, players
// 2-4's controls.toml's icons.player2-4 (input/bindings.h; set on the
// Players screen, players/players_setup.h SetPadIcons). Any thread.
int PadIconsSetting(int p);

// The interactables seen so far (CInteractableBehaviour objects whose
// Update ran; some may have gone away: check before reading). For the debug
// console's `interactables` (where are the things a player can use?).
std::vector<uint32_t> KnownInteractables();
// The interactable (CInteractableBehaviour) on a world object, 0 = none known.
uint32_t InteractableOf(uint8_t* base, uint32_t object);

// The titan player p's B would jack right now (0 = none): the game's own pick
// (its jack scripts' checks, nearest first). Online: net/session_sync.cpp lets
// that titan's copy decide for itself during a local jack.
uint32_t JackTarget(uint8_t* base, int p);

// Online: zero a shown floating button's matrix when this PC's player isn't
// the one near it (its glow too); call right after the icon's update.
void HideOthersButton(uint8_t* base, uint32_t icon);

// SPLIT SCREEN (2026-12-15): the side prompt beside the HUD (the
// announcement page) in EACH VIEW, for that view's player only (when they're
// in the spot), in their own pictures, no "P1:" label: the page's draw
// (ui/hud_hide.cpp) draws it once per player in `mask`, the text set to
// line[p] and placed in p's view (hud_scale kAnnouncementView + p), then
// puts `shown` back. False = not split screen / nothing to show per view.
struct SideViews {
  uint32_t text = 0;  // the AnnouncementText element
  unsigned mask = 0;  // players (bit p) who get it in their view
  std::u16string line[4];
  std::u16string shown;  // what the element holds between draws
  float progress[4] = {-1.0f, -1.0f, -1.0f, -1.0f};  // each view's slide (0..1; < 0 = the game's)
};
bool SidePromptViews(SideViews& out);
// Online: the side prompt belongs to another PC's player (this PC's player
// isn't in its spot): not drawn on this screen (ui/hud_hide.cpp).
bool SidePromptHiddenHere(uint8_t* base);
// Online: an announcement about to show for another PC's player (muted).
bool OnlineMuteSideShow(uint8_t* base);
// One view's slide of the side prompt's page (its progress; -1 = the game's
// own look, put back after the last view). Game main thread.
void SideViewLook(PPCContext& ctx, uint8_t* base, float progress);

}  // namespace prompt_icons
