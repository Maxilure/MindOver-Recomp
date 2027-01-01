// =============================================================================
// ui/mirror.h -- MENUS LAID OUT RIGHT TO LEFT (for Arabic)
// =============================================================================
//
// WHY: Arabic reads right to left, and a list for it is laid out right to left
// too: the names stand at the right, their values at the left. The game was
// only ever made one way round, with hundreds of places that know where
// "left" is.
//
// THE IDEA (2026-12-25, findings/75): move nothing in the game. Each flat (2D)
// draw of a menu PAGE is flipped left to right around the middle of the screen
// as the native renderer records it, so every menu comes out right to left at
// once. Nothing else is touched: the world, the HUD, movies, controls in play
// and sound are as they always were. An Arabic text on the HUD reads right to
// left in its usual place.
//
// Flipped back in their own place, or they'd read as in a mirror:
//   * LETTERS: each glyph's picture turned round (the texture's u swapped), so
//     a row of letters laid out left to right becomes a proper right-to-left
//     row; button pictures are glyphs too;
//   * pictures in a row that is read (a save's picture: kUpright, mirror.cpp).
// ARTWORK isn't flipped at all: the title's logo, the main menu's N. V. frame,
// gears, hinges, the screens built around a picture (kPagesInPlace, kInPlace).
// The reading order inside a line (numbers, Latin words): language/arabic.h.
// An Arabic text in a place that isn't flipped (the HUD, the emulated picture)
// gets its letters in right-to-left order directly.
//
// In a MENU, left and right on the stick, the D-pad and the arrow keys are
// swapped (the selection must move the way the player pushes), and so is the
// mouse pointer for the menus' own hit tests. In play: nothing.
//
// ON when the game runs in Arabic, or with the setting mirror_ui (tests, any
// language), while the native renderer's picture shows.
// =============================================================================
#pragma once

#include <cstdint>

#include <rex/ppc/context.h>

namespace mirror {

// Menus are laid out right to left (see above). Any thread, cheap.
bool On();
// The draws being made right now are flipped: On, inside a menu page, and not
// one of those that stay as they are. Game's main thread.
bool FlipsNow();

// A menu has the controls and is flipped: left and right are swapped for it.
bool FlipsMenuInput();
// A pad's left / right swapped (left stick and D-pad: what menus move with)
// if FlipsMenuInput().
// `gamepad` = the guest's X_INPUT_GAMEPAD (12 bytes, big-endian).
void FlipPad(uint8_t* gamepad);
// The same for button bits in host order.
uint16_t FlipButtons(uint16_t buttons);

// A recorded draw's matrix (column-major, VS c4-c7) and cull mode: flipped if
// it's a flat one and FlipsNow() (native/recorder.cpp CommitDraw).
void MirrorDraw(float mvp[16], uint8_t* cull);

// From the renderer hooks (native/recorder.cpp), like ui/marquee.h: right
// after BeginPrims set its stream up, and right before EndPrims closes it
// (after every other hook that edits vertices).
void OnBeginPrims(uint8_t* base, uint32_t xn_context, uint32_t prim_type, uint32_t material);
void OnEndPrims(uint8_t* base);

// Around the draw of a page or one of its layers (sub_82371270, hud_hide.cpp):
// what it draws is flipped, unless it's a page that stays as it was made
// (kPagesInPlace: the HUD's, artwork).
class PageScope {
 public:
  PageScope(PPCContext& ctx, uint8_t* base, uint32_t element);
  ~PageScope();
  PageScope(const PageScope&) = delete;

 private:
  bool counted_ = false, in_place_ = false, follows_ = false, as_typed_ = false;
};

// Around a 3D MODEL drawn on a flipped page (ui/voodoo_card.cpp): it isn't
// flipped, or it would be its own mirror image (a doll's stitches on the other
// side). Whoever draws it puts it where the page's flip puts its place instead:
// Flipped() = negate its x in the page's output space (0 = the screen's middle).
class ModelScope {
 public:
  ModelScope();
  ~ModelScope();
  ModelScope(const ModelScope&) = delete;
  bool Flipped() const { return flipped_; }

 private:
  bool flipped_ = false;
};

// This page (0 = none) isn't flipped while it's named here, and left / right on
// it stay the player's: a page that holds a screen of the port's on top of one
// of the game's (the Players screen).
void KeepPageInPlace(uint32_t page);

// Around a Scrooby text's draw (sub_82371D68, ui/marquee.cpp): the few that
// stay where they are on a flipped page (kTextsInPlace: the tabs).
class TextScope {
 public:
  TextScope(PPCContext& ctx, uint8_t* base, uint32_t text);
  ~TextScope();
  TextScope(const TextScope&) = delete;

 private:
  bool in_place_ = false, typed_ = false;
};
// Is this element one of them? (Its hit test takes the pointer as it is.)
bool TextStaysInPlace(const uint8_t* base, uint32_t element);

// A line with Arabic letters is being written (its glyph quads).
// Game's main thread. native/recorder.cpp draws such a line's outlines first,
// its letters after (HoldLetters there).
bool WritesArabic();

// Around a Scrooby picture's draw (sub_82374098, voodoo_card.cpp).
void BeginSprite(PPCContext& ctx, uint8_t* base, uint32_t element);
void EndSprite();

}  // namespace mirror
