// =============================================================================
// players/outfits.h -- every player picks an outfit at the chest (players 1-4)
// =============================================================================
//
// THE GAME (docs/findings/46): the chest in Crash's house (L0_Skins) opens the
// SKIN SCREEN (CSkinScreenAction, a carousel: one outfit at a time with a 3D
// preview, name and description, "Wear Skin"). An outfit = a SKIN number:
//   0 Crash, 1-3 Crash Greeny / Bluey / Reddy (coloured pants and hair tips),
//   4 Snipe, 5 Ratcicle, 6 Magmadon, 7 Skeleton, 8 Spike, 9 Coco, 10 Coco's
//   "Old School"
// each its own character template ("Characters:" + name, table 0x824F3A30)
// with its own package. Per player the game keeps ONE number (2-entry table
// 0x8259B1C0, get sub_8229F8B8 / set sub_8229F8A0). Player 1's page lists 0-8;
// player 2's lists 0 (as CARBON CRASH), 9, 10: Carbon Crash is NOT a model, it
// is Crash's model with the second texture set (Crash_Player2.bmp, the white
// fur), which the game gives every Crash whose player isn't player 1. With two
// players on foot, Back = "Goto Player 2/1" turns the page.
//
// THE PORT:
//   * every player (1-4) has their own outfit, and every page offers ALL of
//     them: Crash, Carbon Crash, Greeny, Bluey, Reddy, Snipe, Ratcicle,
//     Magmadon, Skeleton, Spike, Coco, Old School (locked ones stay locked);
//   * CARBON is an outfit of its own (our number 11, kCarbon): Crash's model
//     with the second texture set, for any player; plain orange Crash is
//     there for players 2-4 too. Crash also comes in six colours (12-17:
//     red, blue, green, purple, yellow, pink, after the many-coloured
//     Crashes of the Crash of the Titans short "Have Another"), for anyone.
//     The texture set is picked per character at draw time
//     (CCharacterRenderBehaviour's draw, +0xE4); the HAIR (its own material,
//     shared by every Crash) follows the outfit too;
//   * Back pages through every player on foot (1 -> 2 -> 3 -> 4 -> 1);
//   * a picked outfit is kept per player AND PER SAVE
//     (in the save file's trailer; a save without picks wears what the game
//     decides: player 1 orange Crash, players 2-4 Carbon Crash or the
//     story's Coco; outfit_player1..4 in settings.toml are retired). Saves keep the game's
//     own two numbers unchanged.
// =============================================================================
#pragma once

#include <array>
#include <cstdint>
#include <string>

#include <rex/cvar.h>
#include <rex/ppc/context.h>

REXCVAR_DECLARE(int32_t, outfit_player1);
REXCVAR_DECLARE(int32_t, outfit_player2);
REXCVAR_DECLARE(int32_t, outfit_player3);
REXCVAR_DECLARE(int32_t, outfit_player4);

namespace outfits {

// Our numbers after the game's 0-10 (Crash's model, toward the game skin 0):
// Carbon Crash (the original white), then Crash in six colours. 12 was an
// orange Carbon until 2026-10-17 (a settings file with 12 now gets red).
constexpr int kCarbon = 11;
constexpr int kCrashRed = 12, kCrashBlue = 13, kCrashGreen = 14, kCrashPurple = 15, kCrashYellow = 16,
              kCrashPink = 17;
constexpr int kFirstColour = kCrashRed, kLastOutfit = kCrashPink;
// Carbon Crash and the coloured Crashes: Crash's model wearing the SECOND
// texture set (the game's Carbon slot), which names the outfit's texture.
inline bool IsCarbon(int outfit) { return outfit >= kCarbon && outfit <= kLastOutfit; }

// COLOURED LOOKS (2026-10-30, findings/46 s.3h): Crash's other looks in a fur
// colour too. Greeny / Bluey / Reddy (1-3) and the mutant suits Snipe,
// Ratcicle, Magmadon, Spike (4, 5, 6, 8) show Crash's own fur in a texture
// of its own, separate from the suit, so only that texture is recoloured:
// the suits keep their colours (the Ratcicle suit stays icy blue). The
// Skeleton (7) shows no fur at all: no colours. A coloured look is ONE
// number, so it fits wherever an outfit goes (the save's one byte per player):
//   kTintBase + 8 x look + (fur colour - kCarbon)
// fur colour = kCarbon (the white Carbon's fur) or one of the six 12-17.
// Crash's own look in a colour stays 11-17 as before.
constexpr int kTintBase = 32;
inline bool CanTint(int look) { return (look >= 1 && look <= 6) || look == 8; }
inline bool IsTinted(int outfit) {
  if (outfit < kTintBase || outfit >= kTintBase + 8 * 9) return false;
  return CanTint((outfit - kTintBase) / 8) && (outfit - kTintBase) % 8 <= kLastOutfit - kCarbon;
}
// The look (the game's skin number 0-10) of any outfit: Carbon and the
// colours are Crash's model (0), a coloured look is its look.
inline int LookOfOutfit(int outfit) {
  if (IsCarbon(outfit)) return 0;
  if (IsTinted(outfit)) return (outfit - kTintBase) / 8;
  return outfit;
}
// The fur colour an outfit wears: kCarbon or 12-17; 0 = the look's own.
inline int FurColourOf(int outfit) {
  if (IsCarbon(outfit)) return outfit;
  if (IsTinted(outfit)) return kCarbon + (outfit - kTintBase) % 8;
  return 0;
}
// Look + fur colour (0 = its own) -> the outfit's number. A look without
// colours (Skeleton, Coco's) stays itself.
inline int OutfitWithFur(int look, int fur) {
  if (fur == 0) return look;
  if (look == 0) return fur;
  return CanTint(look) ? kTintBase + 8 * look + (fur - kCarbon) : look;
}
// Any number an outfit can be (0-17, the coloured looks).
inline bool ValidOutfit(int outfit) { return (outfit >= 0 && outfit <= kLastOutfit) || IsTinted(outfit); }

// The six colours' and the Carbon's names: the word ("Ruby", "Carbon") and
// the full name ("Ruby Crash"); an outfit's full name for the chest
// ("Ruby Ratcicle"; a look's own colour = empty: the caller has the look's).
const char16_t* FurWord(int fur);
std::u16string OutfitName(int outfit, const char16_t* look_name);

// Registers the data patch that adds the coloured Crashes (and every outfit's
// hair) to Crash's package, and the hair's draw hook (call before the game
// runs: CrashMomApp).
void Register();

// The coloured Crashes in the chest's order (0-5), for the spin effects
// (players/spin_colours.h): an outfit's index (-1 = not a coloured Crash;
// a coloured look counts by its fur colour),
// how many there are, and one's fur hue (degrees).
int ColourIndex(int outfit);
int ColourCount();
// The HUD portrait texture of a fur colour (kCarbon or 12-17):
// "MugshotCrash_<colour id>.tga", added to the in-game menus packages by the
// data patch in outfits.cpp; any other number = the game's "MugshotCrash.tga".
std::string PortraitName(int fur);
float ColourHue(int index);

// Player p's outfit as the port sees it (0-10 the game's skins, 11 Carbon, 12-17 colours).
int OutfitOf(int p);
// The CCharacterObject of the level-up model built last (sub_820E57A0, the
// render behaviour seen in its set-up), 0 = none. Game thread.
uint32_t LevelUpModelObject();
// The CCharacterObject of the character that model copies (its render
// behaviour seen lately), 0 = none. Game thread.
uint32_t LevelUpSourceObject();

// FOR THE CO-OP PICKER (players/outfit_picker.h), which drives the chest's
// screen: where an outfit is in the screen's list (-1 = not there: colours
// off), whether the loaded save has it, the outfit the screen shows now (its
// preview) and the address of that entry's template name key (8 bytes: the
// inventory section to wait for), and Wear = the screen's "Wear Skin" for
// player p with the shown outfit (ours, see outfits.cpp section 5).
int ListIndexOf(int outfit);
bool OutfitAvailable(int outfit);
int ShownOutfit();
uint32_t ShownTemplateKey();
// THE DESCRIPTION of an outfit for the picker's pages (2026-10-30): the
// screen's list entry (20 bytes: skin, name text key +4, description text
// key +8; 0 = not listed), and a coloured Crash's own description ("Exactly
// the same in every way but red"; empty for other outfits: their entry's
// key has the game's own text).
uint32_t ListEntryOf(int outfit);
const char16_t* ColourDescription(int outfit);

// PICKS PER SAVE (2026-10-22), kept in the save file itself (a trailer after
// the game's bytes, see outfits.cpp and saves/save_files.h). Called by the
// save list: a save was loaded / a New Game starts. CurrentPickBytes = what
// the PC save drive writes into the trailer of every save file it writes
// (one signed byte per player, -1 = no pick).
void OnSaveLoaded(int number);
void OnNewGame();
std::array<int8_t, 4> CurrentPickBytes();

// A Crash <-> Coco pick is respawning the players: the chest's previews
// (the screen's own and outfit_previews') may not be built yet (section 5b of
// outfits.cpp). Turns false once the players are made again.
bool PreviewHeld();

// ONE RESPAWN, AT THE CHEST'S CLOSE (2026-11-05). In the original a Crash <->
// Coco pick respawns the players and closes the chest in the same frame. The
// co-op picker used to respawn at each such pick with the chest still open
// for the others, and the respawn kept resetting things the open screen
// needed (the preview freed, the shown screen and the "menu on screen" bit
// cleared, the spawn spot: sections 5b-5c, players/outfit_picker.h IsOpen).
// Now the picker holds those picks until everyone is ready:
//   * ChangesCharacter(p, outfit): would wearing it make player p another
//     character (Crash <-> Coco) = a respawn?
//   * HoldRespawns(true) while it wears the held picks: Wear Skin stores the
//     outfit (packages too) but doesn't respawn, and remembers who asked;
//   * RespawnHeldPicks(): then the ONE respawn (every player is rebuilt from
//     their stored outfit), right before the chest closes. False = no held
//     pick asked for one.
bool ChangesCharacter(int p, int outfit);
void HoldRespawns(bool hold);
bool RespawnHeldPicks(PPCContext& ctx, uint8_t* base);

// THE LEVEL-UP SCREEN'S MODEL IN ITS PLAYER'S LIGHT (outfits.cpp section
// 3c): called by the light writer (decomp/light_constants.cpp, sub_8242FF88)
// around every write, `context` = the xnContext (its r3). While the model is
// drawn, its light records hold the colours the character it copies got
// this frame; After puts the records' own back.
void BeforeLightWrite(uint32_t context);
void AfterLightWrite();

// A mojo collected by `player` reached the HUD (more_players_hud.cpp's
// wrapper of the count pulse sub_8226AB78): the level-up screen that opens
// next shows that player's character (outfits.cpp, before section 3a's
// build).
void NoteMojoCollector(int player);

// Online co-op outfit replication: streams `outfit`'s package if needed and
// applies `outfit` to remote player `p` (returns true once applied, false while
// waiting for the inventory manager to finish streaming the package).
bool ApplyRemoteOutfit(PPCContext& ctx, uint8_t* base, int p, int outfit);
// THE LEVEL-UP SCREEN CLOSED (its Exit, sub_820E5F20 in menu_input.cpp): the
// screen, its model's render behaviour and the character it copied are
// forgotten at once. Before (2026-12-22) they stayed remembered until the
// next level-up, and the per-draw checks (lights, skin sets) kept reading
// through them: the screen's memory and a titan's (one that died, was
// pocketed or replaced) can be freed and used again by then.
void LevelUpScreenClosed();

}  // namespace outfits
