// =============================================================================
// players/outfits.cpp -- see outfits.h (docs/findings/46)
// =============================================================================
//
// HOW (all game addresses verified with xexdis / Ghidra, 2026-10-16):
//
// 1. WHO WEARS WHAT. sub_8229F8B8(p) / sub_8229F8A0(p, skin) read / write the
//    game's 2-entry table 0x8259B1C0; every reader goes through them (the
//    player spawn event sub_8229C550 asks for its player's template, the
//    save loader sub_8229F9A8 sets players 1-2 from the save, the skin
//    screen asks for the current one). Overridden here for 4 players:
//    players 1-2 keep the game's table (so saves stay as they were),
//    players 3-4 get ours; an outfit picked at the chest (kept per save,
//    see Picked) wins over both. Players 3-4's spawn events are
//    built AS player 2 (more_players.cpp): BuildingSpawnFor() says for whom.
//
// 2. CARBON = number 11 (kCarbon). Toward the game it is skin 0 (Crash's
//    model); only the screen and our texture choice see 11. The lookups that
//    take a skin number answer 11 like 0: name -> "Crash" (sub_8229F7F8,
//    the preview's template), base character (sub_8229F8D0), unlocked
//    (sub_8229F858: always).
//
// 3. THE TEXTURE SET. CCharacterRenderBehaviour blends between its two
//    texture sets by +0xE4 (the script's SetCharacterSkin, sub_82186200):
//    1 = set 1 (Crash_Player1.bmp, orange), 0 = set 2 (Crash_Player2.bmp,
//    Carbon); its Update (slot 4, sub_821858C0, r3 = it, r4 = the actor)
//    turns that into the blend every frame (sub_822AFC30; a 2 s fade only
//    when the script asks). The game sets +0xE4 once from the player number;
//    we set it before every Update (and the one-time set-up, slot 7
//    sub_82185E60) of a player's character and of the chest's preview.
//    (First tried in slot 7 alone: it runs ONCE, so a pick showed only after
//    the character was made again.)
//
// 4. THE SCREEN (CSkinScreenAction, vtable 0x82024D9C). this +0x84 = the
//    page's player, 0 or 1, which also picks the page's LAYOUT (player 2's is
//    mirrored) and list; +0x6c = the list's length; +0x70 = the shown entry.
//    We keep +0x84 = the layout (player & 1) and the real player here
//    (g_page_player); the list = ours for every page (sub_820E15A8 entry,
//    sub_820E1428 position of the current outfit, +0x6c after sub_820E14B8).
//    Opening: midasm OutfitsChestOpen (0x820E0088, r3 = the opener, the
//    front end's +0x2230). Back: midasm OutfitsChestNextPage (0x820E18FC, r4
//    = the game's 1 - page) -> the next player on foot; the front end's
//    "player choosing" (sub_82263630, +0x2230) gets the real one.
//
// 5. "WEAR SKIN" (the front end's SelectSkin, sub_82123880) did nothing above
//    player 2 and only let player 2 change character (Crash <-> Coco). Ours
//    (same steps, any player): Crash-type <-> Coco = respawn the players
//    (sub_8227C5A0, the game's way: every player is rebuilt from their
//    outfit); another Crash model = swap it on the spot (the game's own
//    chain on the actor); then the game's store (sub_822665B0: loads the new
//    outfit's package, lets go of the old one), which lands in our setter.
// =============================================================================

#include "../gameplay/reduce_motion.h"  // Reduce Motion: the level-up screen's character
#include "../decomp/simple_setup.h"
#include "outfits.h"
#include "../input/prompt_icons.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <chrono>
#include <fstream>
#include <map>
#include <sstream>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include <rex/logging.h>
#include <rex/memory.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../data/data_patcher.h"
#include "../data/pure3d.h"
#include "../saves/save_files.h"
#include "../pddi/intercept.h"
#include "../native/recorder.h"
#include "../ui/scrooby.h"
#include "../net/session_sync.h"
#include "../net/state_sync.h"
#include "more_players.h"
#include "outfit_picker.h"
#include "outfit_previews.h"
#include "../language/texts.h"

REXCVAR_DEFINE_BOOL(carbon_colours, true, "CrashMoM",
                    "Crash in colours at the chest (red, yellow, green, blue, purple, pink: players 3-4 start "
                    "green and purple; player 2 stays the original white Carbon Crash); false = only the "
                    "white Carbon Crash");
REXCVAR_DEFINE_BOOL(outfit_store_fix, true, "CrashMoM",
                    "The outfit store gives back the package it holds and keeps picks out of the game's "
                    "own table (2026-10-24); false = the earlier behaviour (for comparing)");
// RETIRED (2026-10-24): the picks were global settings until they moved into
// each save file (2026-10-22, see "THE PICKS ARE PER SAVE" below). For a while
// older saves still started from these; now nothing reads them: a save
// without picks of its own wears what the game decides. They stay defined
// only so settings files that still hold them load without a warning; the
// launcher's Settings tab leaves them out (settings_list.cpp).
REXCVAR_DEFINE_INT32(outfit_player1, -1, "CrashMoM",
                     "No longer used (outfits are kept per save since 2026-10-22)")
    .range(-1, 17);
REXCVAR_DEFINE_INT32(outfit_player2, -1, "CrashMoM", "No longer used (see outfit_player1)")
    .range(-1, 17);
REXCVAR_DEFINE_INT32(outfit_player3, -1, "CrashMoM", "No longer used (see outfit_player1)")
    .range(-1, 17);
REXCVAR_DEFINE_INT32(outfit_player4, -1, "CrashMoM", "No longer used (see outfit_player1)")
    .range(-1, 17);

extern "C" REX_FUNC(__imp__sub_8229F8B8);  // player r3's skin
extern "C" REX_FUNC(__imp__sub_8229F8A0);  // player r3's skin = r4
extern "C" REX_FUNC(__imp__sub_8229F7F8);  // skin r3 -> its name ("Crash_Var01")
extern "C" REX_FUNC(__imp__sub_8229F8D0);  // skin r3 -> its base character template
extern "C" REX_FUNC(__imp__sub_8229F858);  // is skin r3 unlocked
extern "C" REX_FUNC(__imp__sub_82185E60);  // CCharacterRenderBehaviour slot 7: set up (r3 it, r4 actor)
extern "C" REX_FUNC(__imp__sub_821858C0);  // CCharacterRenderBehaviour slot 4: Update (r3 it, r4 actor)
extern "C" REX_FUNC(__imp__sub_820E0858);  // skin screen Update (vtable slot 5, per frame)
extern "C" REX_FUNC(__imp__sub_820E0C98);  // skin screen: the preview's random idle animation
extern "C" REX_FUNC(__imp__sub_820E1228);  // skin screen: show entry r4 (name, text, preview)
extern "C" REX_FUNC(__imp__sub_820E15A8);  // skin screen: entry r5 of page r4's list
extern "C" REX_FUNC(__imp__sub_820E1428);  // skin screen: where the current outfit is
extern "C" REX_FUNC(__imp__sub_820E14B8);  // skin screen: the page's groups + list length
extern "C" REX_FUNC(__imp__sub_82263630);  // front end: the player choosing = r4
extern "C" REX_FUNC(__imp__sub_8227C5A0);  // game: respawn the players (r3 = game)
extern "C" REX_FUNC(__imp__sub_820B0E98);  // the outfit swap chain (SelectSkin's own)
extern "C" REX_FUNC(__imp__sub_822E3FA8);
extern "C" REX_FUNC(__imp__sub_822E4680);
extern "C" REX_FUNC(__imp__sub_820B09C8);
extern "C" REX_FUNC(__imp__sub_820B0DF8);
extern "C" REX_FUNC(__imp__sub_822665B0);  // front end: player r4 wears r5 (+ packages)
extern "C" REX_FUNC(sub_822665B0);  // ours: section 6 (gives back what it holds)
extern "C" REX_FUNC(__imp__sub_822E7880);  // the inventory's per-change update
extern "C" REX_FUNC(__imp__sub_8236ACB8);
extern "C" REX_FUNC(__imp__sub_820D8908);  // a section's texture by name key (r3 section, r4 64-bit key)
extern "C" REX_FUNC(__imp__sub_822B6FB8);  // CCharacterObject: draws its model (r3 the object)
extern "C" REX_FUNC(__imp__sub_822B6DB0);  // CCharacterObject slot 11: draws its +28 drawable  // name key from a string (r3 key, r4 string)
extern "C" REX_FUNC(__imp__sub_8229F810);  // skin r3 -> its package's name
extern "C" REX_FUNC(__imp__sub_8236AC90);  // a name handle (r3 the handle, r4 the name)
extern "C" REX_FUNC(__imp__sub_823C9A70);  // lets a name handle go (r3)

namespace outfits {
namespace {

constexpr int kMaxPlayers = 4;
constexpr uint32_t kGameGlobal = 0x8259B190;      // the game object
constexpr uint32_t kFrontEndOf = 52;              // game +52: the front end
constexpr uint32_t kInventoryOf = 100;            // game +100: the inventory manager
constexpr uint32_t kChooser = 0x2230;             // front end: the player at the skin screen
constexpr uint32_t kCoOpState = 0x8259B11C;       // per player: 2 = in game, on foot
constexpr uint32_t kSelection = 0x825A0BA4;       // the shown entry: +0 skin, +12 template hash
constexpr uint32_t kPlayer1List = 0x825A0AC8;     // the game's lists (20-byte entries:
constexpr uint32_t kPlayer2List = 0x825A0C20;     //  skin, name text, description text, 0, 0)
constexpr uint32_t kCrashName = 0x82025A8C;       // "Crash" (the name table's skin 0)
constexpr uint32_t kRenderSkinSet = 0xE4;         // CCharacterRenderBehaviour: 1 orange, 0 Carbon
constexpr uint32_t kScreenPage = 0x84, kScreenCount = 0x6C;
// The preview's animation set, per page (0x825A0A78 + 8 x page): Crash's,
// Coco's (page 2's, except for Carbon Crash, who gets Crash's).
constexpr uint32_t kPreviewCrashMoves = 0x825A0A78, kPreviewCocoMoves = 0x825A0A80;
constexpr uint32_t kEntryBytes = 20;
// The page's "Goto Player N" prompts (one per layout), text objects; a text
// keeps its UTF-16 string's address at +156.
constexpr uint32_t kScreenGotoPrompts[2] = {0x38, 0x3C};
constexpr uint32_t kTextString = 156;
// The skin screen's own call sites that ask sub_8229F8B8 for "the page's
// player" (return addresses): opening (0x820E06B8) and Back (0x820E192C).
constexpr uint32_t kAskOpening = 0x820E06BC, kAskPageTurn = 0x820E1930;
constexpr uint32_t kChooserPageTurn = 0x820E1908;  // its sub_82263630 call after Back

// --- CRASH IN COLOURS + EVERY OUTFIT'S HAIR (findings/46 s.3) ---
// Crash's own package (the path builder's category 10, "b06ecd92") holds
// his two texture sets: Crash_Player1.bmp (orange) and Crash_Player2.bmp
// (Carbon), 512 x 512 DXT1, no mip levels, on his BODY material
// (crash_body_shader); his HAIR (the spikes on his head and down his back) is
// a material of its own, crash_hair_color_shader, with ONE texture,
// crash_fur_color.tga (256 x 256, 8-bit with a 256-entry 32-bit palette:
// dark red-brown spikes with orange roots), which the game never changes:
// its Carbon Crash has orange roots on white fur.
//
// A data patch adds, made from the player's own disc data:
//   - per colour a BODY texture "Crash_Player2_<colour>.bmp", recoloured
//     from the ORANGE texture (blue jeans, red shoes, as in the short): the
//     orange fur, the cream chest / muzzle / hands and the dark brown
//     (eyebrows, tattoos) each get the colour's own shade. (The first
//     version tinted the white Carbon texture, where fur and chest are
//     nearly the same cream: the fur's colour ran into the chest.)
//   - per colour, and for the white Carbon, a HAIR texture
//     "crash_fur_<colour>.tga" (only the palette changes).
// Each such player's Crash then names its body texture (the render
// behaviour's +0x9C key, read when it sets up, slot 7); the hair is put on
// the shared hair material for the length of that Crash's draw (s.3 below).
constexpr const char* kCrashPackage = "b06ecd92";
constexpr const char* kOrangeTexture = "Crash_Player1.bmp";
constexpr const char* kCarbonTexture = "Crash_Player2.bmp";
constexpr const char* kFurTexture = "crash_fur_color.tga";
constexpr uint32_t kRenderCarbonName = 0x9C;  // CCharacterRenderBehaviour: set 2's texture name key
constexpr uint32_t kRenderObject = 0x98;      // CCharacterRenderBehaviour: its CCharacterObject
constexpr uint32_t kSimpleTexture = 92;       // xnSimpleShader: its texture (native/guest.h)
// A colour = hue (degrees), saturation, value of each part, picked from
// stills of the short (its video's colours are washed out: the original
// Crash there measures s 0.68 v 0.81 where his texture is s 0.88 v 0.95,
// so the stills' readings were scaled up by that much) and checked on the
// character in the game.
struct Hsv {
  float h, s, v;
};
struct CrashColour {
  int outfit;
  const char* id;           // texture names
  const char16_t* word;     // its name (2026-10-30: gems, beside the game's own "Carbon"):
                            // "Ruby" -> "Ruby Crash" on the chest, "Ruby Ratcicle" for a look
  const char16_t* text;     // the chest's description
  Hsv body, chest, brow, tattoo, hair;
};
// In the chest's order. Tattoos: the yellow Crash's arm stripes are blue-violet
// in the short; the others' are a deeper shade of their fur.
constexpr CrashColour kColours[] = {
    {kCrashRed, "red", trn(u"Ruby"), trn(u"Exactly the same in every way but red"),
     {9, .66f, .84f}, {12, .34f, 1.0f}, {5, .70f, .40f}, {352, .66f, .42f}, {7, .70f, .56f}},
    {kCrashYellow, "yellow", trn(u"Topaz"), trn(u"Exactly the same in every way but yellow"),
     {48, .56f, .90f}, {52, .28f, 1.0f}, {28, .66f, .40f}, {248, .42f, .66f}, {30, .62f, .54f}},
    {kCrashGreen, "green", trn(u"Jade"), trn(u"Exactly the same in every way but green"),
     {104, .45f, .76f}, {92, .24f, .94f}, {105, .55f, .34f}, {125, .60f, .33f}, {110, .58f, .50f}},
    {kCrashBlue, "blue", trn(u"Sapphire"), trn(u"Exactly the same in every way but blue"),
     {228, .40f, .92f}, {224, .17f, 1.0f}, {225, .40f, .33f}, {236, .55f, .42f}, {224, .40f, .50f}},
    {kCrashPurple, "purple", trn(u"Amethyst"), trn(u"Exactly the same in every way but purple"),
     {284, .40f, .80f}, {290, .18f, .98f}, {285, .45f, .33f}, {270, .55f, .36f}, {282, .45f, .50f}},
    {kCrashPink, "pink", trn(u"Rose Quartz"), trn(u"Exactly the same in every way but pink"),
     {350, .36f, 1.0f}, {350, .15f, 1.0f}, {350, .50f, .46f}, {335, .60f, .50f}, {352, .52f, .70f}},
};
constexpr int kColourCount = int(sizeof(kColours) / sizeof(kColours[0]));
// The white Carbon: its hair (roots in its fur's cream, spikes a dusty
// brown) on Crash's own look, where the game has the body texture; and, for
// the coloured looks (s.3h), the whole fur, measured on the game's Carbon
// texture (Crash_Player2.bmp) where the orange one has each part: fur h 45
// s 0.36 v 0.91, chest h 60 s 0.13 v 1.0, eyebrows h 38 s 0.29 v 0.36,
// tattoos h 48 s 0.31 v 0.43 (medians).
constexpr CrashColour kCarbonHair = {kCarbon, "carbon", trn(u"Carbon"), u"",
                                     {48, .36f, .91f}, {60, .13f, 1.0f}, {38, .29f, .36f}, {48, .31f, .43f},
                                     {36, .33f, .54f}};
const CrashColour* ColourOf(int outfit) {
  for (const CrashColour& c : kColours) {
    if (c.outfit == outfit) return &c;
  }
  return outfit == kCarbon ? &kCarbonHair : nullptr;
}
std::atomic<bool> g_colours_added{false};  // the patch ran this session
uint32_t g_render_of[4] = {};  // each player's CCharacterRenderBehaviour (seen in its Update)
// The hair (s.3b): per CCharacterObject, its inventory section (the set-up's
// r5) and its outfit (the render behaviour's last Update).
std::unordered_map<uint32_t, uint32_t> g_section_of;
std::unordered_map<uint32_t, int> g_outfit_of;

std::string BodyName(const CrashColour& c) { return std::string("Crash_Player2_") + c.id + ".bmp"; }
std::string FurName(const CrashColour& c) { return std::string("crash_fur_") + c.id + ".tga"; }

uint32_t g_game_skins[2] = {0, 0};  // players 3-4's game numbers (0 = Crash -> Carbon)
uint32_t g_list = 0;                // our list in guest memory (kEntryBytes each)
uint32_t g_list_count = 0;
int g_page_player = 0;              // the skin screen's real player (its +0x84 = layout)
int g_applying = -1;                // SelectSkin: the player whose pick is being stored
int g_applying_outfit = 0;
// During Wear Skin: the player and outfit being put on, already counted as
// theirs (the model swap sets the character up again BEFORE the game's
// store records the pick; a first version swapped with the old outfit).
int g_wearing_player = -1, g_wearing_outfit = 0;
// When the skin screen last ran its Update (steady clock, ms): while recent,
// a Crash that isn't a player's is the screen's preview.
std::atomic<int64_t> g_screen_ms{-100000};
// (Section 5b: the chest's previews across a respawn.)
uint32_t g_skin_screen = 0;           // the skin screen seen in its last Update
bool g_preview_held = false;          // a respawn is under way: no preview build
uint32_t g_held_sets = 0;             // PlayerSetsMade() when it began
uint32_t g_held_old_character = 0;    // the respawning player's character then
int g_held_player = -1;
int64_t g_held_since = 0;
// (Section 5: the picker's held Crash <-> Coco picks, outfits.h HoldRespawns.)
bool g_hold_respawns = false;         // Wear Skin: store, don't respawn
int g_respawn_wanted_by = -1;         // the last player whose held pick wants one (-1 none)
int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

uint8_t* Guest(uint32_t a) { return rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a); }
uint32_t Read32(uint32_t a) {
  const uint8_t* p = Guest(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Write32(uint32_t a, uint32_t v) {
  uint8_t* p = Guest(a);
  p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}

using GuestFunction = void (*)(PPCContext&, uint8_t*);
uint32_t CallGame(GuestFunction f, PPCContext& ctx, uint8_t* base, uint32_t r3, uint32_t r4 = 0,
                  uint32_t r5 = 0) {
  const PPCContext saved = ctx;
  ctx.r3.u64 = r3; ctx.r4.u64 = r4; ctx.r5.u64 = r5;
  f(ctx, base);
  const uint32_t result = ctx.r3.u32;
  ctx = saved;
  return result;
}

// The game's number for an outfit (Carbon = Crash's model).
uint32_t GameSkin(int outfit) { return uint32_t(LookOfOutfit(outfit)); }
bool IsCoco(uint32_t skin) { return skin == 9 || skin == 10; }
// What the ORIGINAL can put in its table (0x8259B1C0) for players 1-2: player
// 1 is always a Crash (0 orange .. 8), player 2 the Carbon Crash (0) or the
// story's Coco (9, 10 Old School). (2026-10-24) Until today a pick at the
// chest also went into that table, so a player 1 Coco pick ended up in the
// game's own part of every save made after it (saves seen with player 1 = 9).
// Picks live only in each save's trailer now; a table value the original
// can't have counts as the game's default (0). The save files keep their bytes.
bool OriginalSkinFor(int p, uint32_t skin) { return p == 0 ? skin <= 8 : (skin == 0 || IsCoco(skin)); }
// Is a game skin unlocked in the loaded save? The game's own test
// (sub_8229F858, read here without a call): the unlock list 0x825A72A8, 11
// skin numbers ending at -1, filled from the save when it loads (save offset
// 13080) and emptied by New Game. Crash's model (0, Carbon's too) is always
// his.
constexpr uint32_t kUnlockList = 0x825A72A8, kUnlockListEnd = 0x825A72D4;
bool SkinUnlocked(uint32_t skin) {
  if (skin == 0) return true;
  for (uint32_t a = kUnlockList; a < kUnlockListEnd; a += 4) {
    const uint32_t v = Read32(a);
    if (v == 0xFFFFFFFFu) return false;
    if (v == skin) return true;
  }
  return false;
}
// THE PICKS ARE PER SAVE (2026-10-22), IN THE SAVE FILE ITSELF. The save
// file is the game's 0x4EED bytes followed by a small trailer of ours (the
// layout is in saves/save_files.h): "MORE", a version, and one signed byte
// per player (-1 = no pick, as the game decides). The game never sees it:
// the PC save drive keeps it apart and writes it back after the game's bytes
// (saves/pc_save_drive.cpp calls SaveTrailer when a file is written).
//   * a save is LOADED  -> its trailer becomes the current picks. A save
//     without one (every save from before this existed) has no picks: the
//     game decides (until 2026-10-24 it took the old global settings
//     outfit_player1..4, which made one old pick follow every older save);
//   * New Game          -> no picks (the story's own outfits);
//   * a pick at the chest -> the current picks; they reach the file with the
//     next save, like the rest of the progress;
//   * a save is WRITTEN (Create New Save, overwrite) -> the trailer holds the
//     current picks.
// Backups, deleted saves and copies of a save carry it along (it's the file).
// (Before any save is loaded -- title, menus, a New Game -- nobody has a pick.)
std::array<int, kMaxPlayers> g_picks = {-1, -1, -1, -1};
std::mutex g_picks_mutex;

std::array<int, kMaxPlayers>& CurrentPicks() { return g_picks; }

// The outfit a player wears by choice, -1 = none. It only counts while the
// loaded save has it unlocked: a pick of Coco made in a late save, then a
// New Game or an early save, played Coco before the story gives her
// (2026-10-17). There the player wears what the save says.
int Picked(int p) {
  if (p < 0 || p >= kMaxPlayers) return -1;
  std::lock_guard guard(g_picks_mutex);
  const int picked = CurrentPicks()[p];
  if (!ValidOutfit(picked)) return -1;
  return SkinUnlocked(GameSkin(picked)) ? picked : -1;
}

// The game's own number for player p (no pick): its table / ours.
uint32_t StoredSkin(int p, PPCContext& ctx, uint8_t* base) {
  if (p >= 2) return g_game_skins[p - 2];
  return CallGame(__imp__sub_8229F8B8, ctx, base, uint32_t(p));
}

int PlayerOfActor(uint32_t actor) {
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (actor && more_players::CharacterOfPlayer(p) == actor) return p;
  }
  return -1;
}

// Our list: Crash, Carbon Crash, player 1's other 8, then Coco and Old
// School (player 2's), copied from the game's lists (filled at boot).
void BuildList(bool again = false) {
  if (g_list && !again) return;
  // (room: the game's 11 + Carbon + 6 colours + 7 looks x 7 fur colours)
  if (!g_list) g_list = rex::system::kernel_memory()->SystemHeapAlloc(80 * kEntryBytes);
  if (!g_list) return;
  g_list_count = 0;
  auto copy = [](uint32_t from, uint32_t skin_override) {
    const uint32_t to = g_list + g_list_count * kEntryBytes;
    std::memcpy(Guest(to), Guest(from), kEntryBytes);
    if (skin_override != ~0u) Write32(to, skin_override);
    ++g_list_count;
  };
  copy(kPlayer1List, ~0u);                   // Crash
  copy(kPlayer2List, uint32_t(kCarbon));     // Carbon Crash (player 2's name + text)
  if (REXCVAR_GET(carbon_colours) && g_colours_added) {  // (names set when shown)
    for (const CrashColour& c : kColours) copy(kPlayer2List, uint32_t(c.outfit));
  }
  for (uint32_t i = 1; i < 9; ++i) copy(kPlayer1List + i * kEntryBytes, ~0u);
  copy(kPlayer2List + kEntryBytes, ~0u);     // Coco
  copy(kPlayer2List + 2 * kEntryBytes, ~0u); // Old School
  // THE COLOURED LOOKS (s.3h), for the co-op picker only (its colour row
  // picks them; the game's own one-at-a-time screen would list all 49): each
  // a copy of its look's entry. The screen needs them in its list to build
  // the preview and load the package (the template = the look's: our name
  // lookup sub_8229F7F8 answers the look for them).
  if (outfit_picker::Enabled() && REXCVAR_GET(carbon_colours) && g_colours_added) {
    for (int look = 1; look <= 8; ++look) {
      if (!CanTint(look)) continue;
      for (int fur = kCarbon; fur <= kLastOutfit; ++fur) {
        copy(kPlayer1List + uint32_t(look) * kEntryBytes, uint32_t(OutfitWithFur(look, fur)));
      }
    }
  }
  static uint32_t logged = 0;
  if (logged != g_list_count) REXLOG_INFO("Outfits: {} outfits on every page of the chest", g_list_count);
  logged = g_list_count;
}

// --- the recolouring ---
// One colour of Crash's ORANGE textures -> the same part of a coloured Crash.
// Works on colour alone (the same function for every pixel / DXT1 end
// colour, so blends between parts stay smooth):
//   - only Crash's own fur range takes part: hue 6-56 degrees (the shoes'
//     and mouth's reds, the jeans, the green eyes stay), saturation above
//     ~0.2 (the teeth, eyes' whites, the shoes' white and grey stay), and not
//     the paw pads (hue above 40 AND darker than 0.65);
//   - DARK (value 0.62 -> 0.40: eyebrows, tattoos, the hair's spikes) ->
//     the colour's brow / tattoo / hair shade;
//   - CREAM (saturation 0.80 -> 0.58: the chest, muzzle, fingers; the orange
//     fur is 0.88-0.92) -> the colour's chest;
//   - the rest = the fur -> the colour's body;
// each part keeps the texture's own shading (value / the part's usual value).
// Measured on the disc's texture: fur h 22-27 s 0.88-0.92 v 0.94; chest h 36-37
// s 0.54-0.58 v 1.0; eyebrows h 14-15 s 0.9 v 0.33-0.46; paw pads h 44-45 s
// 0.29-0.38 v 0.21-0.59; shoes h 355-359.
float Ramp(float x, float a, float b) { return std::clamp((x - a) / (b - a), 0.0f, 1.0f); }
void HsvToRgb(const Hsv& c, float out[3]) {
  const float h = std::fmod(c.h, 360.0f) / 60.0f, f = h - std::floor(h);
  const float p = c.v * (1 - c.s), q = c.v * (1 - c.s * f), t = c.v * (1 - c.s * (1 - f));
  const float table[6][3] = {{c.v, t, p}, {q, c.v, p}, {p, c.v, t}, {p, q, c.v}, {t, p, c.v}, {c.v, p, q}};
  const int i = int(h) % 6;
  for (int k = 0; k < 3; ++k) out[k] = table[i][k];
}
// which dark shade: eyebrows / tattoos / hair spikes; kFace = the HUD portrait
// (brow shade, and its own colour range: see RecolourPortraitTga)
enum class Part { kBody, kTattoo, kHair, kFace };
void Recolour(float rgb[3], const CrashColour& c, Part part) {
  const float r = rgb[0], g = rgb[1], b = rgb[2];
  const float mx = std::max({r, g, b}), mn = std::min({r, g, b});
  const float v = mx, s = mx > 0.0f ? (mx - mn) / mx : 0.0f;
  float h = 0.0f;
  if (mx > mn) {
    if (mx == r) h = 60.0f * std::fmod((g - b) / (mx - mn) + 6.0f, 6.0f);
    else if (mx == g) h = 60.0f * ((b - r) / (mx - mn) + 2.0f);
    else h = 60.0f * ((r - g) / (mx - mn) + 4.0f);
  }
  const float band = part == Part::kFace
                         ? Ramp(h, 3, 6) * (1 - Ramp(h, 60, 66)) * Ramp(s, .08f, .14f)
                         : Ramp(h, 6, 12) * (1 - Ramp(h, 56, 62)) *
                               (1 - Ramp(h, 40, 44) * (1 - Ramp(v, .62f, .72f))) * Ramp(s, .12f, .22f);
  if (band <= 0.0f) return;
  const float dark = std::clamp((0.62f - v) / 0.22f, 0.0f, 1.0f);
  const float cream = part == Part::kHair ? 0.0f : std::clamp((0.80f - s) / 0.22f, 0.0f, 1.0f) * (1 - dark);
  const float fur = 1 - dark - cream;
  float body[3], chest[3], deep[3];
  HsvToRgb(c.body, body);
  HsvToRgb(c.chest, chest);
  HsvToRgb(part == Part::kHair ? c.hair : part == Part::kTattoo ? c.tattoo : c.brow, deep);
  for (int k = 0; k < 3; ++k) {
    const float want = fur * body[k] * (v / 0.95f) + cream * chest[k] * v + dark * deep[k] * (v / 0.40f);
    rgb[k] = band * std::clamp(want, 0.0f, 1.0f) + (1 - band) * rgb[k];
  }
}

// The orange texture's tattoo patch (the swirls of his back and shoulder),
// in pixels: its dark colours take the tattoo shade, other dark colours
// (eyebrows, the head's dark fur) the brow shade.
bool InTattoo(int x, int y) { return x >= 275 && x < 410 && y >= 15 && y < 135; }

uint16_t Recolour565(uint16_t c, const CrashColour& colour, Part part) {
  float rgb[3] = {float((c >> 11) & 31) / 31.0f, float((c >> 5) & 63) / 63.0f, float(c & 31) / 31.0f};
  Recolour(rgb, colour, part);
  const auto q = [](float x, int top) { return uint16_t(std::lround(std::clamp(x, 0.0f, 1.0f) * top)); };
  return uint16_t(q(rgb[0], 31) << 11 | q(rgb[1], 63) << 5 | q(rgb[2], 31));
}

// A DDS file of DXT1 blocks (128-byte header) recoloured. DXT1: every 4 x 4
// block keeps 2 colours (RGB 565) and 2-bit choices between them and their
// mixes; only the 2 colours change, and if their order flips (it picks the
// block's mode) they swap and the choices are renumbered.
bool RecolourDxt1(std::vector<uint8_t>& dds, const CrashColour& colour) {
  if (dds.size() < 128 || std::memcmp(&dds[0], "DDS ", 4) != 0 || std::memcmp(&dds[84], "DXT1", 4) != 0) {
    return false;
  }
  const uint32_t width = pure3d::Le32(&dds[16]);  // dwWidth (the header's 5th word)
  const uint32_t blocks_per_row = std::max(1u, (width + 3) / 4);
  for (size_t o = 128, i = 0; o + 8 <= dds.size(); o += 8, ++i) {
    const int x = int(4 * (i % blocks_per_row)), y = int(4 * (i / blocks_per_row));
    const Part part = InTattoo(x, y) ? Part::kTattoo : Part::kBody;
    const uint16_t c0 = uint16_t(dds[o] | dds[o + 1] << 8), c1 = uint16_t(dds[o + 2] | dds[o + 3] << 8);
    uint32_t pick = uint32_t(dds[o + 4]) | uint32_t(dds[o + 5]) << 8 | uint32_t(dds[o + 6]) << 16 |
                    uint32_t(dds[o + 7]) << 24;
    uint16_t n0 = Recolour565(c0, colour, part), n1 = Recolour565(c1, colour, part);
    if (c0 > c1) {  // 4-colour block: must stay n0 > n1
      if (n0 == n1) {
        pick = 0;
      } else if (n0 < n1) {
        std::swap(n0, n1);
        pick ^= 0x55555555u;  // 0<->1, 2<->3
      }
    } else if (n0 > n1) {  // 3-colour block (+ transparent): must stay n0 <= n1
      std::swap(n0, n1);
      uint32_t renumbered = 0;
      for (int k = 0; k < 16; ++k) {
        uint32_t v = (pick >> (2 * k)) & 3;
        if (v < 2) v ^= 1;  // 0<->1; the mix (2) and transparent (3) stay
        renumbered |= v << (2 * k);
      }
      pick = renumbered;
    }
    dds[o] = uint8_t(n0); dds[o + 1] = uint8_t(n0 >> 8);
    dds[o + 2] = uint8_t(n1); dds[o + 3] = uint8_t(n1 >> 8);
    for (int k = 0; k < 4; ++k) dds[o + 4 + k] = uint8_t(pick >> (8 * k));
  }
  return true;
}

// The hair's TGA (colour-mapped, type 1, 32-bit palette entries B G R A):
// only the palette changes.
bool RecolourTga(std::vector<uint8_t>& tga, const CrashColour& colour) {
  if (tga.size() < 18 || tga[1] != 1 || tga[2] != 1 || tga[7] != 32) return false;
  const size_t palette = 18 + tga[0];
  const size_t entries = size_t(tga[5]) | size_t(tga[6]) << 8;
  if (palette + 4 * entries > tga.size()) return false;
  for (size_t i = 0; i < entries; ++i) {
    uint8_t* e = &tga[palette + 4 * i];
    float rgb[3] = {e[2] / 255.0f, e[1] / 255.0f, e[0] / 255.0f};
    Recolour(rgb, colour, Part::kHair);
    for (int k = 0; k < 3; ++k) e[2 - k] = uint8_t(std::lround(rgb[k] * 255.0f));
  }
  return true;
}

// A Pure3D name field: length (with the NUL, rounded up to 4) + bytes.
data_patcher::Bytes NameField(const std::string& name) {
  const size_t length = (name.size() + 1 + 3) & ~size_t(3);
  data_patcher::Bytes out = {uint8_t(length)};
  out.insert(out.end(), name.begin(), name.end());
  out.resize(1 + length, 0);
  return out;
}

// A texture node (0x19000 > image 0x19001 > image data 0x19002: u32 size +
// the file's bytes) copied under `name`, its file changed by `change`.
// False if not laid out as expected.
bool TextureCopy(const pure3d::Node& source, const std::string& name,
                 const std::function<bool(std::vector<uint8_t>&)>& change, pure3d::Node* out) {
  *out = source;
  auto rename = [&](pure3d::Node& n) {
    data_patcher::Bytes data = NameField(name);
    data.insert(data.end(), n.data.begin() + pure3d::NameEnd(n), n.data.end());
    n.data = std::move(data);
  };
  rename(*out);
  if (out->children.size() != 1 || out->children[0].id != 0x19001) return false;
  pure3d::Node& image = out->children[0];
  rename(image);
  if (image.children.size() != 1 || image.children[0].id != 0x19002) return false;
  pure3d::Node& bytes = image.children[0];
  if (bytes.data.size() < 4) return false;
  const uint32_t size = pure3d::Le32(bytes.data.data());
  if (4 + size_t(size) > bytes.data.size()) return false;
  std::vector<uint8_t> file(bytes.data.begin() + 4, bytes.data.begin() + 4 + size);
  if (!change(file)) return false;
  std::copy(file.begin(), file.end(), bytes.data.begin() + 4);
  return true;
}

// The node list that holds the named texture (Crash's textures sit side by
// side at the package's top), or null.
pure3d::Node* ListWith(pure3d::Node& n, const char* texture, size_t* at) {
  for (size_t i = 0; i < n.children.size(); ++i) {
    if (n.children[i].id == 0x19000 && pure3d::NodeName(n.children[i]) == texture) {
      *at = i;
      return &n;
    }
    if (pure3d::Node* found = ListWith(n.children[i], texture, at)) return found;
  }
  return nullptr;
}

bool PatchCrashPackage(const data_patcher::Bytes& d, data_patcher::Bytes* out) {
  pure3d::Chunk root;
  std::vector<pure3d::Chunk> top;
  if (!pure3d::Parse(d, &root, &top)) return false;
  pure3d::Node tree = pure3d::ToNode(d, root);
  size_t orange_at = 0, fur_at = 0, carbon_at = 0;
  pure3d::Node* orange_list = ListWith(tree, kOrangeTexture, &orange_at);
  pure3d::Node* fur_list = ListWith(tree, kFurTexture, &fur_at);
  pure3d::Node* carbon_list = ListWith(tree, kCarbonTexture, &carbon_at);
  if (!orange_list || !fur_list || !carbon_list) {
    REXLOG_WARN("Outfits: Crash's package doesn't hold his textures as expected: no coloured Crashes");
    return false;
  }
  const pure3d::Node orange = orange_list->children[orange_at];
  const pure3d::Node fur = fur_list->children[fur_at];
  std::vector<pure3d::Node> bodies, hairs;
  for (const CrashColour& c : kColours) {
    pure3d::Node body, hair;
    if (!TextureCopy(orange, BodyName(c), [&](std::vector<uint8_t>& f) { return RecolourDxt1(f, c); },
                     &body) ||
        !TextureCopy(fur, FurName(c), [&](std::vector<uint8_t>& f) { return RecolourTga(f, c); }, &hair)) {
      REXLOG_WARN("Outfits: Crash's {} textures aren't laid out as expected: no coloured Crashes", c.id);
      return false;
    }
    bodies.push_back(std::move(body));
    hairs.push_back(std::move(hair));
  }
  pure3d::Node carbon_hair;
  if (!TextureCopy(fur, FurName(kCarbonHair),
                   [&](std::vector<uint8_t>& f) { return RecolourTga(f, kCarbonHair); }, &carbon_hair)) {
    return false;
  }
  hairs.push_back(std::move(carbon_hair));
  // Bodies after the Carbon texture, hair after the hair (the later insert
  // first when both sit in the same list, so the earlier index holds).
  auto insert = [](pure3d::Node* list, size_t at, std::vector<pure3d::Node>& nodes) {
    list->children.insert(list->children.begin() + at + 1, nodes.begin(), nodes.end());
  };
  if (carbon_list == fur_list && fur_at > carbon_at) {
    insert(fur_list, fur_at, hairs);
    insert(carbon_list, carbon_at, bodies);
  } else {
    insert(carbon_list, carbon_at, bodies);
    size_t at = 0;
    fur_list = ListWith(tree, kFurTexture, &at);
    insert(fur_list, at, hairs);
  }
  *out = pure3d::ToBytes(tree);
  g_colours_added = true;
  REXLOG_INFO("Outfits: {} coloured Crashes and {} hair textures added to Crash's package", bodies.size(),
              hairs.size());
  return true;
}

// --- THE COLOURED LOOKS (s.3h, 2026-10-30) ---
// Each look has its own package (the path builder's category 10, named by
// hash, from levels/GlobalPackages.p3d). Read from the disc's packages:
//   * Greeny / Bluey / Reddy (Crash_Var01-03): the whole Crash in ONE texture,
//     Crash_Player1.bmp (512 x 512, 8-bit with a 256-colour palette; the
//     same layout as the suits' fur texture, shorts in the look's colour),
//     and the hair, crash_fur_<blue|purple|green>.tga (the tips in a colour);
//   * the mutant suits Snipe, Ratcicle, Magmadon, Spike: the SUIT is the
//     package's Crash_Player1.bmp (its own shader, "<Suit>_Suit_shader"), and
//     Crash's own fur where the suit leaves it (head, arms, legs) is
//     Crash_Player1_face.bmp (256 x 256, 8-bit), drawn by the
//     "..._crash_body_shader1" material; no hair material.
//   * the Skeleton: only crash_skeleton.bmp is drawn: no fur.
// So the recolour touches only Crash's fur texture of a look (and its hair):
// the suits keep their own colours. Per look, the patch adds a copy per fur
// colour (the white Carbon + the six), named "<texture>_<colour id>.<ext>"
// ("Crash_Player1_face_red.bmp"); the draw puts it on that look's fur
// material for a player who wears the colour (section 3b).
struct LookTextures {
  int look;             // the game's skin number
  const char* package;  // its package (hash name)
  const char* body;     // Crash's fur texture there
  const char* hair;     // its hair texture (null: none)
};
constexpr LookTextures kLookTextures[] = {
    {1, "55b4ea5b", "Crash_Player1.bmp", "crash_fur_blue.tga"},  // Greeny (Crash_Var01)
    {2, "55b4ea5c", "Crash_Player1.bmp", "crash_fur_purple.tga"},  // Bluey (Crash_Var02)
    {3, "55b4ea5d", "Crash_Player1.bmp", "crash_fur_green.tga"},  // Reddy (Crash_Var03)
    {4, "7ed57722", "Crash_Player1_face.bmp", nullptr},  // Snipe (Crash_Parafox)
    {5, "2f22d61e", "Crash_Player1_face.bmp", nullptr},  // Ratcicle (Crash_Ratcicle)
    {6, "29ac4a2e", "Crash_Player1_face.bmp", nullptr},  // Magmadon (Crash_Shurtle)
    {8, "55915af9", "Crash_Player1_face.bmp", nullptr},  // Spike (Crash_Spike)
};
const LookTextures* LookTexturesOf(int look) {
  for (const LookTextures& t : kLookTextures) {
    if (t.look == look) return &t;
  }
  return nullptr;
}
// "Crash_Player1_face.bmp" + "red" -> "Crash_Player1_face_red.bmp".
std::string TintName(const std::string& texture, const char* id) {
  const size_t dot = texture.rfind('.');
  if (dot == std::string::npos) return texture + "_" + id;
  return texture.substr(0, dot) + "_" + id + texture.substr(dot);
}
// All of a look's fur colours: the white Carbon, then the six.
const CrashColour* FurColour(int fur) { return ColourOf(fur); }

// A look's fur texture (8-bit TGA, 256 palette entries) recoloured: the
// palette goes through Recolour. One catch: the TATTOOS (the swirl on his
// back, the stripe beside it: pixels x 140-205, y 188-246 of the 256 x 256
// layout, twice that at 512) take the tattoo shade, the eyebrows the brow
// shade, but in these palettes the tattoos' dark colours are the same
// entries as the eyebrows' (16 entries at 256, 24 at 512: every one shared),
// and all 256 entries are in use. So first the closest pairs of entries
// (same alpha; the closest are 1-6 levels apart per channel: invisible) are
// merged until there is room, then each dark entry used inside the tattoo
// patch gets a copy that only the patch's pixels use.
bool DarkFur(const uint8_t* bgra) {
  float rgb[3] = {bgra[2] / 255.0f, bgra[1] / 255.0f, bgra[0] / 255.0f};
  const float mx = std::max({rgb[0], rgb[1], rgb[2]}), mn = std::min({rgb[0], rgb[1], rgb[2]});
  if (mx <= mn || mx >= 0.62f) return false;
  float h = 0.0f;
  if (mx == rgb[0]) h = 60.0f * std::fmod((rgb[1] - rgb[2]) / (mx - mn) + 6.0f, 6.0f);
  else if (mx == rgb[1]) h = 60.0f * ((rgb[2] - rgb[0]) / (mx - mn) + 2.0f);
  else h = 60.0f * ((rgb[0] - rgb[1]) / (mx - mn) + 4.0f);
  return h > 6.0f && h < 56.0f && (mx - mn) / mx > 0.15f;
}
bool RecolourLookTga(std::vector<uint8_t>& tga, const CrashColour& colour) {
  if (tga.size() < 18 || tga[1] != 1 || tga[2] != 1 || tga[7] != 32 || tga[16] != 8) return false;
  const size_t palette = 18 + tga[0];
  const size_t entries = size_t(tga[5]) | size_t(tga[6]) << 8;
  const int w = tga[12] | tga[13] << 8, h = tga[14] | tga[15] << 8;
  const size_t pixels = palette + 4 * entries;
  if (entries != 256 || w < 256 || pixels + size_t(w) * h > tga.size()) return false;
  uint8_t* pal = &tga[palette];
  uint8_t* px = &tga[pixels];
  const bool top_down = (tga[17] & 0x20) != 0;
  const int scale = w / 256;
  auto in_patch = [&](int i) {
    const int x = i % w, row = i / w, y = top_down ? row : h - 1 - row;
    return x >= 140 * scale && x < 205 * scale && y >= 188 * scale && y < 246 * scale;
  };
  // Which entries the pixels use, and which dark ones the patch uses.
  std::array<bool, 256> used{}, free_slot{};
  auto tattoo_entries = [&]() {
    std::vector<int> out;
    std::array<bool, 256> seen{};
    for (int i = 0; i < w * h; ++i) {
      const int k = px[i];
      if (!seen[k] && in_patch(i) && DarkFur(pal + 4 * k)) {
        seen[k] = true;
        out.push_back(k);
      }
    }
    return out;
  };
  for (int i = 0; i < w * h; ++i) used[px[i]] = true;
  int free_count = 0;
  for (int k = 0; k < 256; ++k) free_count += free_slot[k] = !used[k];
  std::vector<int> tattoo = tattoo_entries();
  int merged = 0;
  while (free_count < int(tattoo.size()) && merged < 64) {
    // The closest pair still in use, same alpha: b's pixels become a's.
    int best = 1 << 30, a = -1, b = -1;
    for (int i = 0; i < 256; ++i) {
      if (free_slot[i]) continue;
      for (int j = i + 1; j < 256; ++j) {
        if (free_slot[j] || pal[4 * i + 3] != pal[4 * j + 3]) continue;
        int d = 0;
        for (int c = 0; c < 3; ++c) d += (pal[4 * i + c] - pal[4 * j + c]) * (pal[4 * i + c] - pal[4 * j + c]);
        if (d < best) best = d, a = i, b = j;
      }
    }
    if (a < 0) break;
    for (int i = 0; i < w * h; ++i) {
      if (px[i] == b) px[i] = uint8_t(a);
    }
    free_slot[b] = true;
    ++free_count;
    ++merged;
    tattoo = tattoo_entries();
  }
  // The patch's own copies of its dark entries (when there's room).
  std::array<bool, 256> is_tattoo{};
  if (free_count >= int(tattoo.size())) {
    int next = 0;
    for (int k : tattoo) {
      while (!free_slot[next]) ++next;
      std::memcpy(pal + 4 * next, pal + 4 * k, 4);
      free_slot[next] = false;
      is_tattoo[next] = true;
      for (int i = 0; i < w * h; ++i) {
        if (px[i] == k && in_patch(i)) px[i] = uint8_t(next);
      }
    }
  }
  for (int k = 0; k < 256; ++k) {
    uint8_t* e = pal + 4 * k;
    float rgb[3] = {e[2] / 255.0f, e[1] / 255.0f, e[0] / 255.0f};
    Recolour(rgb, colour, is_tattoo[k] ? Part::kTattoo : Part::kBody);
    for (int c = 0; c < 3; ++c) e[2 - c] = uint8_t(std::lround(rgb[c] * 255.0f));
  }
  return true;
}

// The patch of one look's package: per fur colour, a copy of its fur
// texture (and hair), right after the original.
bool PatchLookPackage(const LookTextures& look, const data_patcher::Bytes& d, data_patcher::Bytes* out) {
  pure3d::Chunk root;
  std::vector<pure3d::Chunk> top;
  if (!pure3d::Parse(d, &root, &top)) return false;
  pure3d::Node tree = pure3d::ToNode(d, root);
  auto add = [&](const char* texture, bool hair) {
    size_t at = 0;
    pure3d::Node* list = ListWith(tree, texture, &at);
    if (!list) return false;
    const pure3d::Node source = list->children[at];
    std::vector<pure3d::Node> copies;
    for (int fur = kCarbon; fur <= kLastOutfit; ++fur) {
      const CrashColour* c = FurColour(fur);
      pure3d::Node copy;
      auto change = [&](std::vector<uint8_t>& f) { return hair ? RecolourTga(f, *c) : RecolourLookTga(f, *c); };
      if (!c || !TextureCopy(source, TintName(texture, c->id), change, &copy)) return false;
      copies.push_back(std::move(copy));
    }
    list->children.insert(list->children.begin() + at + 1, copies.begin(), copies.end());
    return true;
  };
  if (!add(look.body, false) || (look.hair && !add(look.hair, true))) {
    REXLOG_WARN("Outfits: look {}'s package doesn't hold its textures as expected: no colours for it", look.look);
    return false;
  }
  *out = pure3d::ToBytes(tree);
  REXLOG_INFO("Outfits: look {}'s package got its fur in {} colours", look.look, kLastOutfit - kCarbon + 1);
  return true;
}

}  // namespace

// (section 3b, the hair)
void RegisterHair();
void HairUpdate(uint32_t render, uint32_t actor);

// --- THE HUD PORTRAIT IN EACH FUR COLOUR (2026-12-18, playtest: "each
// coloured Crash can have their own portrait colour to differentiate them") ---
// The round face in a player's HUD corner is the texture "MugshotCrash.tga"
// (64 x 64, 8-bit with a 256-entry 32-bit palette, B G R A) in every in-game
// menus package (the path builder's category 6, beside the players' marker
// banners). Each package that holds it gets one copy per fur colour (the
// white Carbon + the six), "MugshotCrash_<colour id>.tga", its PALETTE put
// through the same Recolour as the coloured Crashes' bodies (Part::kBody:
// fur -> the colour's body, the muzzle's cream -> its chest, the dark brows
// and hair spikes -> its brow shade; the green eyes, the teeth, the nose, the
// mouth stay), so the face matches the Crash in the world. Which one a
// player's HUD shows: more_players_hud.cpp (PortraitFrame).
constexpr const char* kPortraitTexture = "MugshotCrash.tga";
// THE FACE'S OWN RANGE (same day, playtests of the first versions), measured
// on the face's palette:
//   * the fur's dark yellow-brown outlines around the eyes (h 44, v 0.44-0.57)
//     fell under the body texture's PAW PAD rule (no paws in a face), and the
//     reddish-brown and pale edges by the nose (h 3-12, s 0.16-0.21) were only
//     partly taken: the face's range is h 3-66, s from 0.08 (Part::kFace);
//   * the SKIN'S peach-pink shading (h 290-8, s above 0.05: the eyes' and
//     nose's rims, under the nose, the muzzle, the CHIN below the grin; "under
//     their chin and nose the shading looks almost orange") becomes the
//     colour's cream like the muzzle of the Crash in the world: its entries
//     are recoloured as if they were Crash's own cream (hue 30, their own
//     saturation and value), pale ones (s < 0.15) only that much. Kept as
//     they are: the mouth's red line (s above 0.33 on rows 44-63 of the 64-row
//     face) and the teeth (s below 0.12 on rows 45-50).
//   * the skin and the mouth share TWO palette entries, so those get a copy
//     that only the skin's pixels use, in slots freed by merging the closest
//     pairs of other entries (same alpha; RecolourLookTga's way). A version
//     that pointed the skin's pixels at the nearest FUR entry instead left
//     dots (third playtest: "there are dots on their faces"): the nearest
//     was often darker, or much more coloured than a near-white pixel.
bool RecolourPortraitTga(std::vector<uint8_t>& tga, const CrashColour& colour) {
  if (tga.size() < 18 || tga[1] != 1 || tga[2] != 1 || tga[7] != 32 || tga[16] != 8) return false;
  const size_t palette = 18 + tga[0];
  const size_t entries = size_t(tga[5]) | size_t(tga[6]) << 8;
  const int width = tga[12] | tga[13] << 8, height = tga[14] | tga[15] << 8;
  const bool top_down = (tga[17] & 0x20) != 0;
  const size_t pixels = palette + 4 * entries;
  if (entries == 0 || entries > 256 || pixels + size_t(width) * height > tga.size()) return false;
  uint8_t* pal = &tga[palette];
  uint8_t* px = &tga[pixels];
  const int count = width * height;
  struct Hsv3 {
    float h, s, v;
  };
  auto hsv_of = [&](int k) {
    const uint8_t* e = pal + 4 * k;
    const float r = e[2] / 255.0f, g = e[1] / 255.0f, b = e[0] / 255.0f;
    const float mx = std::max({r, g, b}), mn = std::min({r, g, b});
    Hsv3 o{0.0f, mx > 0 ? (mx - mn) / mx : 0.0f, mx};
    if (mx > mn) {
      if (mx == r) o.h = 60.0f * std::fmod((g - b) / (mx - mn) + 6.0f, 6.0f);
      else if (mx == g) o.h = 60.0f * ((b - r) / (mx - mn) + 2.0f);
      else o.h = 60.0f * ((r - g) / (mx - mn) + 4.0f);
    }
    return o;
  };
  auto skin_hue = [&](int k) {
    const Hsv3 c = hsv_of(k);
    return (c.h >= 290.0f || c.h < 8.0f) && c.s > 0.05f;
  };
  auto row_of = [&](int i) { return (top_down ? i / width : height - 1 - i / width) * 64 / height; };
  // LONE PALE DOTS AROUND THE MOUTH (fourth playtest: "there are dots near
  // the lips, most noticeable with red Crash ... probably a painting mistake
  // in the original"): single pale or lilac pixels (s < 0.12, or h 200-290:
  // the teeth's shading colours) alone in the skin, above the upper lip,
  // under the lower lip, by the cheek (6 of them, rows 42-50). On the
  // original's pale peach they barely show; on a coloured skin they stand
  // out. On rows 36-62 (not the eyes' highlights) a pale pixel with at most
  // one pale / red-line pixel beside it (4 sides), at least three skin pixels
  // beside it and nothing see-through around it (the outline) takes the
  // index most of its skin neighbours have. Only the coloured copies: the
  // game's own face isn't touched.
  {
    enum Kind { kSeeThrough, kRedLine, kPale, kSkinOrFur };
    auto kind_at = [&](int x, int y) {
      if (x < 0 || y < 0 || x >= width || y >= height) return kSeeThrough;
      const int k = px[y * width + x];
      if (k >= int(entries) || pal[4 * k + 3] < 20) return kSeeThrough;
      const Hsv3 c = hsv_of(k);
      if (c.s > 0.33f && c.v < 0.75f && (c.h >= 330.0f || c.h < 15.0f)) return kRedLine;
      if (c.s < 0.12f || (c.h >= 200.0f && c.h < 290.0f)) return kPale;
      return kSkinOrFur;
    };
    int cleaned = 0;
    for (int y = 0; y < height; ++y) {
      const int row = (top_down ? y : height - 1 - y) * 64 / height;
      if (row < 36 || row > 62) continue;
      for (int x = 0; x < width; ++x) {
        if (kind_at(x, y) != kPale) continue;
        bool edge = false;
        for (int dy = -1; dy <= 1; ++dy) {
          for (int dx = -1; dx <= 1; ++dx) edge |= kind_at(x + dx, y + dy) == kSeeThrough;
        }
        if (edge) continue;
        const int side[4][2] = {{x + 1, y}, {x - 1, y}, {x, y + 1}, {x, y - 1}};
        int pale = 0, skin = 0;
        int skin_index[4];
        for (const auto& n : side) {
          const Kind k = kind_at(n[0], n[1]);
          if (k == kPale || k == kRedLine) ++pale;
          if (k == kSkinOrFur) skin_index[skin++] = px[n[1] * width + n[0]];
        }
        if (pale > 1 || skin < 3) continue;
        int best = skin_index[0], best_count = 0;
        for (int a = 0; a < skin; ++a) {
          int c = 0;
          for (int b = 0; b < skin; ++b) c += skin_index[b] == skin_index[a];
          if (c > best_count) best_count = c, best = skin_index[a];
        }
        px[y * width + x] = uint8_t(best);
        ++cleaned;
      }
    }
    static bool told = false;
    if (!told) {
      told = true;
      REXLOG_INFO("Outfits: HUD portrait: {} lone pale dot(s) by the mouth taken out of the coloured copies", cleaned);
    }
  }
  // A pixel of the skin (recoloured) or of the mouth / teeth (kept)?
  auto is_skin = [&](int i) {
    const int k = px[i];
    if (k >= int(entries) || !skin_hue(k)) return false;
    const Hsv3 c = hsv_of(k);
    const int row = row_of(i);
    if (c.s > 0.33f && row >= 44) return false;  // the mouth's red line
    // the teeth (their faint pink is red's: h 330-8; a lilac h 297 pixel at
    // the mouth's corner is skin)
    if (c.s < 0.12f && row >= 45 && row <= 50 && (c.h >= 330.0f || c.h < 8.0f)) return false;
    return true;
  };
  std::array<bool, 256> used{}, skin_used{}, kept_used{};
  for (int i = 0; i < count; ++i) {
    const int k = px[i];
    if (k >= int(entries)) continue;
    used[k] = true;
    if (is_skin(i)) skin_used[k] = true;
    else if (skin_hue(k)) kept_used[k] = true;
  }
  std::vector<int> shared, free_slots;
  for (int k = 0; k < int(entries); ++k) {
    if (skin_used[k] && kept_used[k]) shared.push_back(k);
    if (!used[k]) free_slots.push_back(k);
  }
  // Room for the shared entries' copies: merge the closest pairs of entries
  // neither the skin nor the mouth uses.
  while (free_slots.size() < shared.size()) {
    int best = 1 << 30, a = -1, b = -1;
    for (int i = 0; i < int(entries); ++i) {
      if (!used[i] || skin_used[i] || kept_used[i]) continue;
      for (int j = i + 1; j < int(entries); ++j) {
        if (!used[j] || skin_used[j] || kept_used[j] || pal[4 * i + 3] != pal[4 * j + 3]) continue;
        int d = 0;
        for (int c = 0; c < 3; ++c) d += (pal[4 * i + c] - pal[4 * j + c]) * (pal[4 * i + c] - pal[4 * j + c]);
        if (d < best) best = d, a = i, b = j;
      }
    }
    if (a < 0) break;
    for (int i = 0; i < count; ++i) {
      if (px[i] == b) px[i] = uint8_t(a);
    }
    used[b] = false;
    free_slots.push_back(b);
  }
  std::array<bool, 256> skin_entry{};
  for (int k = 0; k < int(entries); ++k) skin_entry[k] = skin_used[k] && !kept_used[k];
  for (size_t n = 0; n < shared.size() && n < free_slots.size(); ++n) {
    const int k = shared[n], copy = free_slots[n];
    std::memcpy(pal + 4 * copy, pal + 4 * k, 4);
    skin_entry[copy] = true;
    for (int i = 0; i < count; ++i) {
      if (px[i] == k && is_skin(i)) px[i] = uint8_t(copy);
    }
  }
  for (size_t i = 0; i < entries; ++i) {
    uint8_t* e = &tga[palette + 4 * i];
    float rgb[3] = {e[2] / 255.0f, e[1] / 255.0f, e[0] / 255.0f};
    if (skin_entry[i]) {
      // As Crash's own cream: hue 30, its saturation and value; pale skin
      // takes the colour only as much as it had of the peach.
      const Hsv3 c = hsv_of(int(i));
      float as_cream[3];
      HsvToRgb({30.0f, std::max(c.s, 0.14f), c.v}, as_cream);
      Recolour(as_cream, colour, Part::kFace);
      const float a = std::min(c.s / 0.15f, 1.0f);
      for (int k = 0; k < 3; ++k) rgb[k] = a * as_cream[k] + (1 - a) * c.v;
    } else {
      Recolour(rgb, colour, Part::kFace);
    }
    for (int k = 0; k < 3; ++k) e[2 - k] = uint8_t(std::lround(std::clamp(rgb[k], 0.0f, 1.0f) * 255.0f));
  }
  return true;
}
bool PatchPortraits(const data_patcher::Bytes& d, data_patcher::Bytes* out) {
  pure3d::Chunk root;
  std::vector<pure3d::Chunk> top;
  if (!pure3d::Parse(d, &root, &top)) return false;
  pure3d::Node tree = pure3d::ToNode(d, root);
  size_t at = 0;
  pure3d::Node* list = ListWith(tree, kPortraitTexture, &at);
  if (!list) return false;  // (a package without the HUD)
  const pure3d::Node face = list->children[at];
  std::vector<pure3d::Node> copies;
  auto add = [&](const CrashColour& c) {
    pure3d::Node copy;
    if (!TextureCopy(face, PortraitName(c.outfit), [&](std::vector<uint8_t>& f) { return RecolourPortraitTga(f, c); },
                     &copy)) {
      return false;
    }
    copies.push_back(std::move(copy));
    return true;
  };
  if (!add(kCarbonHair)) return false;
  for (const CrashColour& c : kColours) {
    if (!add(c)) return false;
  }
  list->children.insert(list->children.begin() + at + 1, copies.begin(), copies.end());
  *out = pure3d::ToBytes(tree);
  static bool told = false;
  if (!told) {
    told = true;
    REXLOG_INFO("Outfits: {} coloured HUD portraits added beside {}", copies.size(), kPortraitTexture);
  }
  return true;
}

void Register() {
  data_patcher::Register("the HUD portrait in every fur colour", data_patcher::kCategoryFrontend, "", PatchPortraits);
  data_patcher::Register("Crash in colours + every outfit's hair", 10, kCrashPackage, PatchCrashPackage);
  for (const LookTextures& look : kLookTextures) {
    data_patcher::Register("Crash's look " + std::to_string(look.look) + " in colours", 10, look.package,
                           [&look](const data_patcher::Bytes& d, data_patcher::Bytes* out) {
                             return PatchLookPackage(look, d, out);
                           });
  }
  RegisterHair();
}

int ColourIndex(int outfit) {
  const int fur = FurColourOf(outfit);  // (a coloured look: its fur's colour)
  for (int i = 0; i < kColourCount; ++i) {
    if (kColours[i].outfit == fur) return i;
  }
  return -1;
}
const char16_t* FurWord(int fur) {
  const CrashColour* c = ColourOf(fur);
  return c ? tr(c->word).c_str() : u"";  // (texts.h: the reference lives all session)
}
std::u16string OutfitName(int outfit, const char16_t* look_name) {
  const int fur = FurColourOf(outfit);
  if (!fur) return std::u16string(look_name);
  // Crash's own look: "Ruby Crash", "Carbon Crash"; another look: "Ruby Ratcicle".
  // TR: an outfit's name: {0} = its fur colour ("Ruby"), {1} = the look ("Crash", "Ratcicle"). Swap them if your language puts the colour after.
  return trf(trc("outfit name", u"{0} {1}"), {FurWord(fur), LookOfOutfit(outfit) == 0 ? tr(u"Crash").c_str() : look_name});
}
int ColourCount() { return kColourCount; }
std::string PortraitName(int fur) {
  const CrashColour* c = ColourOf(fur);
  return c ? std::string("MugshotCrash_") + c->id + ".tga" : std::string(kPortraitTexture);
}
float ColourHue(int index) { return index >= 0 && index < kColourCount ? kColours[index].body.h : 0.0f; }

int ListIndexOf(int outfit) {
  BuildList();
  for (uint32_t i = 0; i < g_list_count; ++i) {
    if (int(Read32(g_list + i * kEntryBytes)) == outfit) return int(i);
  }
  return -1;
}
bool OutfitAvailable(int outfit) {
  if (!ValidOutfit(outfit) || ListIndexOf(outfit) < 0) return false;
  if ((outfit >= kFirstColour || IsTinted(outfit)) && !g_colours_added) return false;
  return SkinUnlocked(GameSkin(outfit));
}
uint32_t ListEntryOf(int outfit) {
  const int i = ListIndexOf(outfit);
  return i < 0 ? 0 : g_list + uint32_t(i) * kEntryBytes;
}
const char16_t* ColourDescription(int outfit) {
  if (outfit == kCarbon || !IsCarbon(outfit)) return u"";  // (Carbon: the game's own text)
  const CrashColour* c = ColourOf(outfit);
  return c && *c->text ? tr(c->text).c_str() : u"";
}
int ShownOutfit() { return int(Read32(kSelection)); }
uint32_t ShownTemplateKey() { return kSelection + 12; }

int OutfitOf(int p) {
  if (p < 0 || p >= kMaxPlayers) return 0;
  if (p == g_wearing_player) return g_wearing_outfit;
  const int picked = Picked(p);
  if (picked >= 0) return picked;
  // As the game decides: player 1 = its skin; others: Crash's model =
  // Carbon (player 2 the original white); 3-4, the port's, a coloured Crash
  // in their marker's colour (green, purple).
  uint32_t skin = p >= 2 ? g_game_skins[p - 2] : Read32(0x8259B1C0 + 4 * p);
  if (p < 2 && !OriginalSkinFor(p, skin)) skin = 0;  // (a pick that leaked into the table)
  if (skin > 10) skin = 0;
  if (p == 0 || skin != 0) return int(skin);
  if (p >= 2 && REXCVAR_GET(carbon_colours) && g_colours_added) return p == 2 ? kCrashGreen : kCrashPurple;
  return kCarbon;
}

// --- Per-save picks (see Picked) ---------------------------------------------

void OnSaveLoaded(int number) {
  // (Read the file before taking our lock: the save drive's thread holds the
  // files' lock and then asks for ours when it writes.)
  std::array<int8_t, kMaxPlayers> stored{};
  const bool has_trailer = save_files::ReadOutfitTrailer(number, &stored);
  std::lock_guard guard(g_picks_mutex);
  if (has_trailer) {
    for (int p = 0; p < kMaxPlayers; ++p) g_picks[p] = stored[p];
    REXLOG_INFO("Outfits: save {} has its own picks ({} {} {} {})", number, g_picks[0], g_picks[1],
                g_picks[2], g_picks[3]);
  } else {
    // A save from before the picks were per save: the game decides.
    g_picks = {-1, -1, -1, -1};
    REXLOG_INFO("Outfits: save {} has no picks of its own: the game decides", number);
  }
}
void OnNewGame() {
  std::lock_guard guard(g_picks_mutex);
  g_picks = {-1, -1, -1, -1};
}
std::array<int8_t, kMaxPlayers> CurrentPickBytes() {
  std::lock_guard guard(g_picks_mutex);
  std::array<int, kMaxPlayers>& now = CurrentPicks();
  std::array<int8_t, kMaxPlayers> out{};
  for (int p = 0; p < kMaxPlayers; ++p) out[p] = int8_t(ValidOutfit(now[p]) ? now[p] : -1);
  return out;
}

}  // namespace outfits

using namespace outfits;

// --- 1. Who wears what --------------------------------------------------------

// --- 1b. The cutscenes' Crash (bug report 2026-10-21, save "test11") ---
// A cutscene actor flagged "the player" (its +0x44 bit 0x10) gets its MODEL
// from player 1's skin package: sub_8223E8A0 asks sub_8229F8B8(0) at
// 0x8223E93C, turns the skin into a package name (sub_8229F810) and finds
// that section; the actor itself is built from the cutscene's CRASH
// template (sub_8223F0B8). In the game player 1 is always a Crash, so the
// package always fit. With player 1 in Coco's outfit the Crash template got
// Coco's package: its character object stayed null and the model set-up
// read it (sub_820B0DF8 -> sub_8210AE80 -> sub_822B7BE0, a read of
// 0x00000194; crash-2026-10-21_180345.txt). Crash models (Purple, Carbon...)
// were fine. HOW WE FOUND IT: the crash log's game stack + xexdis of
// sub_8223E8A0 (the li r3,0 / bl sub_8229F8B8 pair).
// Our answer there: the first player (1, then 2-4) whose outfit is a Crash
// model AND whose package is loaded; else plain Crash (0) if his is loaded.
constexpr uint32_t kAskCutscenePlayer = 0x8223E940;  // return address of that call
// Is skin `skin`'s package loaded (the same lookup sub_8223E8A0 makes)?
bool SkinPackageLoaded(PPCContext& ctx, uint8_t* base, uint32_t skin) {
  static uint32_t handle = 0;  // guest room for the 4-byte name handle
  if (!handle) handle = rex::system::kernel_memory()->SystemHeapAlloc(16);
  if (!handle) return false;
  const uint32_t name = CallGame(__imp__sub_8229F810, ctx, base, skin);
  CallGame(__imp__sub_8236AC90, ctx, base, handle, name);
  const uint32_t inventory = CallGame(__imp__sub_822E3FA8, ctx, base, 0, handle);
  const uint32_t section = CallGame(__imp__sub_822E4680, ctx, base, inventory, handle);
  CallGame(__imp__sub_823C9A70, ctx, base, handle);
  return section != 0;
}
uint32_t CutsceneCrashSkin(PPCContext& ctx, uint8_t* base) {
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (p > 0 && !menu_input::PlayerPlays(p)) continue;
    const uint32_t skin = GameSkin(OutfitOf(p));
    if (!IsCoco(skin) && SkinPackageLoaded(ctx, base, skin)) return skin;
  }
  if (!SkinPackageLoaded(ctx, base, 0)) {
    // Every player is Coco and Crash's own package isn't in memory: the
    // game's crash would follow. Logged so a report shows it.
    REXLOG_WARN("Outfits: a cutscene wants Crash but no Crash package is loaded (every player is Coco?)");
  }
  return 0;
}

extern "C" REX_FUNC(sub_8229F8B8) {
  const uint32_t lr = uint32_t(ctx.lr);
  int p = int(ctx.r3.u32);
  if (lr == kAskOpening || lr == kAskPageTurn) {
    ctx.r3.u64 = uint32_t(OutfitOf(g_page_player));  // the screen sees Carbon as 11
    return;
  }
  if (lr == kAskCutscenePlayer) {
    const uint32_t skin = CutsceneCrashSkin(ctx, base);
    static uint32_t logged = ~0u;
    if (skin != logged) REXLOG_INFO("Outfits: the cutscenes' Crash wears skin {}", skin);
    logged = skin;
    ctx.r3.u64 = skin;
    return;
  }
  const int building = more_players::BuildingSpawnFor();
  if (p == 1 && building >= 2) p = building;  // players 3-4's spawn events ask as player 2
  if (p < 0 || p >= kMaxPlayers) {
    __imp__sub_8229F8B8(ctx, base);
    return;
  }
  const int picked = Picked(p);
  if (picked >= 0) {
    ctx.r3.u64 = GameSkin(picked);
  } else if (p >= 2) {
    ctx.r3.u64 = g_game_skins[p - 2];
  } else {
    ctx.r3.u64 = uint32_t(p);
    __imp__sub_8229F8B8(ctx, base);
    if (!OriginalSkinFor(p, ctx.r3.u32)) ctx.r3.u64 = 0;  // (a pick that leaked into the table)
  }
}

extern "C" REX_FUNC(sub_8229F8A0) {
  const int p = int(ctx.r3.u32);
  if (p == g_applying) {
    // A pick at the chest: kept as the player's outfit (this save's picks).
    {
      std::lock_guard guard(g_picks_mutex);
      CurrentPicks()[p] = g_applying_outfit;  // reaches the file with the next save
    }
    REXLOG_INFO("Outfits: player {} wears outfit {}", p + 1, g_applying_outfit);
  }
  if (p >= 2 && p < kMaxPlayers) {
    g_game_skins[p - 2] = ctx.r4.u32;
    return;
  }
  // A pick the original couldn't make for this player stays in the picks
  // only: the game's table (and so the save's own bytes) keeps its value.
  if (REXCVAR_GET(outfit_store_fix) && p == g_applying && !OriginalSkinFor(p, ctx.r4.u32)) return;
  __imp__sub_8229F8A0(ctx, base);
}

// --- 2. Carbon in the skin-number lookups ---------------------------------------

extern "C" REX_FUNC(sub_8229F7F8) {
  if (IsCarbon(int(ctx.r3.u32))) {
    ctx.r3.u64 = kCrashName;
    return;
  }
  if (IsTinted(int(ctx.r3.u32))) ctx.r3.u64 = uint32_t(LookOfOutfit(int(ctx.r3.u32)));  // (s.3h: its look's)
  __imp__sub_8229F7F8(ctx, base);
}
extern "C" REX_FUNC(sub_8229F8D0) {
  if (IsCarbon(int(ctx.r3.u32))) ctx.r3.u64 = 0;
  if (IsTinted(int(ctx.r3.u32))) ctx.r3.u64 = uint32_t(LookOfOutfit(int(ctx.r3.u32)));
  __imp__sub_8229F8D0(ctx, base);
}
extern "C" REX_FUNC(sub_8229F858) {
  if (IsCarbon(int(ctx.r3.u32))) {
    ctx.r3.u64 = 1;
    return;
  }
  if (IsTinted(int(ctx.r3.u32))) ctx.r3.u64 = uint32_t(LookOfOutfit(int(ctx.r3.u32)));
  __imp__sub_8229F858(ctx, base);
}

// --- 3. The texture set, per frame ---------------------------------------------

// --- 3a. The level-up screen's model (2026-11-14) ---------------------------------
// THE GAME: the level-up screen (CUpgradeScreenAction, vtable 0x82025AA4)
// shows the character that levelled up turning on its own: its Enter
// (sub_820E5350) calls sub_820E57A0(screen r3, character r4 = the actor in
// *(*(0x8259B190) +0x74) +4), which builds a FRESH actor from that
// character's template (+0x10) and keeps it at screen +0x34 (the Exit,
// sub_820E5F20, destroys it and clears +0x34). A fresh actor isn't any
// player's, so it wore the template's own look: orange Crash for a Carbon or
// coloured Crash (the texture set, the hair, a coloured look's fur all
// follow the player, sections 3 and 3b). Read with Ghidra (tools/
// ghidra_decompile.sh 0x820E5350 0x820E57A0 0x820E5F20).
// OURS: the build is wrapped; the model at the screen's +0x34 wears the
// outfit of the player whose character it copies (a titan's copy: no outfit,
// its own textures; it already has its texture names and no flash, seen in a
// log on a Ratcicle). Found with logs (2026-11-14):
//   * the copy's render behaviour has NO texture-set names: +0xBC (set 1,
//     "Crash_Player1.bmp") and +0x9C (set 2, Carbon's) are empty, so its
//     set-up (slot 7, sub_82185E60) binds no sets (the object's +0x161C /
//     +0x1618 stay 0) and it is drawn with the mesh's own orange texture
//     whatever +0xE4 says. A player's Crash has them (Coco's and
//     a titan's copies already have their own). So before the copy's set-up, its names (+0x9C..+0xDB, the same
//     8-byte keys) are copied from the render behaviour of the character it
//     copies (g_render_by_actor, seen in every character's Update), when the
//     copy has none and that character has;
//     the set-up then binds and blends them as for the player (+0xE4 from
//     ChooseSkinSet, the colour's own set-2 name as for any Carbon).
//   * its per-frame UPDATE (sub_821858C0) never runs (the screen draws the
//     model as it is), and that's where our hair / fur colour learns the
//     object's outfit (HairUpdate): done once, right after the build.
namespace {
uint32_t g_levelup_screen = 0;  // the level-up screen whose model we dress
int g_levelup_outfit = -1;      // that model's outfit (-1: not a player's character, e.g. a titan)
int g_levelup_player = -1;      // whose character it copies (-1: no player's)
uint32_t g_levelup_render = 0;  // its CCharacterRenderBehaviour (seen in the set-up)
uint32_t g_levelup_source = 0;  // the render behaviour of the character it copies (any character)
// Every character's render behaviour, by actor, with when its Update last ran
// (sub_821858C0): the level-up model's source is found here, players,
// Coco, mutant suits and titans alike. An entry older than a moment is
// ignored (the actor may be gone and its address used again).
struct SeenRender {
  uint32_t render = 0;
  int64_t ms = 0;
};
std::unordered_map<uint32_t, SeenRender> g_render_by_actor;
constexpr int64_t kRenderFreshMs = 2000;
constexpr uint32_t kRenderSetNames = 0x9C, kRenderSetNamesBytes = 0x40;  // 8 name keys (set 2 first, set 1 at +0xBC)

bool IsLevelUpModel(uint32_t actor) {
  return actor && g_levelup_screen && Read32(g_levelup_screen + 0x34) == actor;
}
int LevelUpOutfit(uint32_t actor) { return IsLevelUpModel(actor) ? g_levelup_outfit : -1; }
}  // namespace

// THE PLAYER WHO COLLECTED THE LAST MOJO (2026-11-14). Crash's level-ups
// come from his level script watching the SHARED mojo count (stat 4 against
// the price 0x8259B1CC), so the game doesn't know who took the mojo that
// crossed the line and shows its own pick (*(*(0x8259B190) +0x74) +4). The
// collector IS known when a mojo reaches the HUD: the collectable's flight
// (findings/26 s.40) pulses that player's count (sub_8226AB78, r4 = the
// player; more_players_hud.cpp's wrapper calls NoteMojoCollector). The screen
// now shows the last collector's character instead, when that is another
// player who plays on foot (co-op state 2: not a mask, no titan ridden) and
// the pickup was a moment ago. A titan's own level-up (its mojo goes to the
// ridden titan) and anything else stay the game's.
namespace {
std::atomic<int> g_mojo_collector{-1};
std::atomic<int64_t> g_mojo_collected_ms{0};
constexpr int64_t kCollectorFreshMs = 5000;  // the screen opens within ~1 s of the count's change
}  // namespace

void outfits::LevelUpScreenClosed() {
  g_levelup_screen = 0;
  g_levelup_render = 0;
  g_levelup_source = 0;
  g_levelup_player = -1;
  g_levelup_outfit = -1;
}

void outfits::NoteMojoCollector(int player) {
  if (player < 0 || player >= kMaxPlayers) return;
  g_mojo_collector = player;
  g_mojo_collected_ms = NowMs();
}

extern "C" REX_FUNC(__imp__sub_820E57A0);
extern "C" REX_FUNC(sub_820E57A0) {
  const uint32_t screen = ctx.r3.u32;
  uint32_t character = ctx.r4.u32;
  int p = PlayerOfActor(character);
  if (const int c = g_mojo_collector.load(); p >= 0 && c >= 0 && c != p &&
                                              NowMs() - g_mojo_collected_ms.load() < kCollectorFreshMs) {
    const uint32_t theirs = more_players::CharacterOfPlayer(c);
    if (theirs && Read32(kCoOpState + 4 * uint32_t(c)) == 2 && !more_players::TitanOfPlayer(c)) {
      REXLOG_INFO("Outfits: level-up screen: player {} collected the last mojo: their character shown "
                  "(the game picked player {}'s)", c + 1, p + 1);
      character = theirs;
      ctx.r4.u64 = theirs;
      p = c;
    }
  }
  // THE GAME'S PICK LEFT THE GAME (2026-12-11, GitHub issue #40's logs): the
  // game always picks player 1's Crash, also after player 1 dropped out (co-op
  // state 0). That Crash is parked out of play: no render Update ran for it
  // lately, so the copy was unlit (the fallback greys) and wore no outfit,
  // while player 2 alone had levelled up. The first player in the game on
  // foot is shown instead (a mask or a titan rider keeps the game's pick:
  // nobody better to show).
  if (p >= 0 && Read32(kCoOpState + 4 * uint32_t(p)) == 0) {
    for (int q = 0; q < kMaxPlayers; ++q) {
      const uint32_t theirs = more_players::CharacterOfPlayer(q);
      if (q == p || !theirs || Read32(kCoOpState + 4 * uint32_t(q)) != 2 || more_players::TitanOfPlayer(q)) continue;
      REXLOG_INFO("Outfits: level-up screen: player {} isn't in the game: player {}'s character shown instead",
                  p + 1, q + 1);
      character = theirs;
      ctx.r4.u64 = theirs;
      p = q;
      break;
    }
  }
  g_levelup_screen = screen;
  g_levelup_player = p;
  g_levelup_outfit = p >= 0 ? OutfitOf(p) : -1;
  g_levelup_render = 0;
  g_levelup_source = 0;
  if (auto it = g_render_by_actor.find(character);
      it != g_render_by_actor.end() && NowMs() - it->second.ms < kRenderFreshMs) {
    g_levelup_source = it->second.render;
  }
  __imp__sub_820E57A0(ctx, base);
  reduce_motion::UpgradeScreenBuilt(base, screen);  // Reduce Motion: the character held still
  const uint32_t model = Read32(screen + 0x34);
  const uint32_t render = g_levelup_render;
  const uint32_t object = render ? Read32(render + kRenderObject) : 0;
  REXLOG_INFO("Outfits: level-up screen shows {} (character {:08X}, outfit {}, its render {:08X}; model {:08X}, "
              "object {:08X})", p >= 0 ? fmt::format("player {}'s character", p + 1) : std::string("a character"),
              character, g_levelup_outfit, g_levelup_source, model, object);
  if (!model || !object) return;
  // NO FLASH: +0x1608 is the white hit flash's mix (1 = none, 0 = all
  // white); the set-up leaves it 0 (sub_822AF070(0, object)) and the
  // per-frame step the model never gets puts it back to 1 at once (the
  // player's own: 1.0, seen side by side 2026-11-14). The model was drawn
  // white (half-mixed with orange shoes) until this.
  const float none = 1.0f;
  uint32_t bits;
  std::memcpy(&bits, &none, 4);
  Write32(object + 0x1608, bits);
  HairUpdate(render, model);
}

namespace {
// Player / preview characters: the texture set of their outfit.
void ChooseSkinSet(uint32_t render, uint32_t actor) {
  const int p = PlayerOfActor(actor);
  int outfit = -1;
  if (p >= 0) {
    outfit = OutfitOf(p);
  } else if (const int o = LevelUpOutfit(actor); o >= 0) {
    outfit = o;  // the level-up screen's model (section 3a)
  } else if (const int o = outfit_previews::OutfitForActor(actor); o >= 0) {
    outfit = o;  // PER-PLAYER PREVIEWS (outfit_previews.h): that preview's outfit
  } else if (NowMs() - g_screen_ms.load() < 250 && ValidOutfit(int(Read32(kSelection)))) {
    // Not a player, while the skin screen is up: its preview, wearing the
    // shown entry (-1 = a locked one: left alone).
    outfit = int(Read32(kSelection));
  }
  if (outfit >= 0 && !IsCoco(GameSkin(outfit))) {
    Write32(render + kRenderSkinSet, IsCarbon(outfit) ? 0u : 1u);
  }
}
}  // namespace

// Set up (once, when the character appears) and Update (every frame: turns
// +0xE4 into the blend between the two texture sets, sub_822AFC30).
namespace {
// A texture name's key (8 bytes in guest memory, made once by the game's own
// sub_8236ACB8), 0 if out of memory.
uint32_t NameKey(PPCContext& ctx, uint8_t* base, const std::string& name) {
  static std::unordered_map<std::string, uint32_t> keys;
  if (auto it = keys.find(name); it != keys.end()) return it->second;
  const uint32_t key = rex::system::kernel_memory()->SystemHeapAlloc(uint32_t(8 + name.size() + 1));
  if (!key) return 0;
  std::memcpy(Guest(key + 8), name.c_str(), name.size() + 1);
  CallGame(__imp__sub_8236ACB8, ctx, base, key, key + 8);
  keys[name] = key;
  return key;
}
// The body texture an outfit of the Carbon slot names: the white Carbon's
// own, or the colour's copy.
uint32_t CarbonKey(PPCContext& ctx, uint8_t* base, int outfit) {
  const CrashColour* c = outfit == kCarbon ? nullptr : ColourOf(outfit);
  return NameKey(ctx, base, c ? BodyName(*c) : std::string(kCarbonTexture));
}
// The outfit a character is set up / drawn for: its player's, or (not a
// player, the skin screen up) the preview's shown one; -1 = none of ours.
int OutfitForActor(uint32_t actor) {
  const int p = PlayerOfActor(actor);
  if (p >= 0) return OutfitOf(p);
  if (const int o = LevelUpOutfit(actor); o >= 0) return o;  // the level-up screen's model (3a)
  // PER-PLAYER PREVIEWS (outfit_previews.h): each preview wears its own outfit.
  if (const int o = outfit_previews::OutfitForActor(actor); o >= 0) return o;
  if (NowMs() - g_screen_ms.load() < 250 && ValidOutfit(int(Read32(kSelection)))) {
    return int(Read32(kSelection));
  }
  return -1;
}
}  // namespace

extern "C" REX_FUNC(sub_82185E60) {
  const uint32_t render = ctx.r3.u32, actor = ctx.r4.u32;
  // The level-up screen's model (section 3a): the texture-set names of the
  // character it copies (only where the copy has none and the character has).
  if (IsLevelUpModel(actor)) {
    g_levelup_render = render;
    const uint32_t own = g_levelup_source;
    if (own && Read32(render + kRenderSetNames + 0x20) == 0 && Read32(own + kRenderSetNames + 0x20) != 0) {
      std::memcpy(Guest(render + kRenderSetNames), Guest(own + kRenderSetNames), kRenderSetNamesBytes);
    }
  }
  ChooseSkinSet(render, actor);
  // Carbon's texture (set 2) is bound HERE, once: the outfit's (white or a
  // coloured copy; the copies only when the patch made them this session).
  // (The level-up screen's model, section 3a: its names were copied from its
  // player just above; should that player's render behaviour be unknown,
  // +0x9C is empty, and the Carbon name still goes in.)
  const int outfit = OutfitForActor(actor);
  const bool levelup_model = LevelUpOutfit(actor) >= 0;
  if (IsCarbon(outfit) && g_colours_added && (Read32(render + kRenderCarbonName) != 0 || levelup_model)) {
    if (const uint32_t key = CarbonKey(ctx, base, outfit)) {
      std::memcpy(Guest(render + kRenderCarbonName), Guest(key), 8);
    }
  }
  const uint32_t section = ctx.r5.u32;
  __imp__sub_82185E60(ctx, base);
  if (const uint32_t object = Read32(render + kRenderObject)) g_section_of[object] = section;
}
extern "C" REX_FUNC(sub_821858C0) {
  const int p = PlayerOfActor(ctx.r4.u32);
  if (p >= 0) g_render_of[p] = ctx.r3.u32;  // (Wear Skin: which Carbon it has bound)
  {  // (the level-up model's source, section 3a)
    const int64_t now = NowMs();
    if (g_render_by_actor.size() > 1024) {  // old entries out now and then (characters come and go)
      std::erase_if(g_render_by_actor, [now](const auto& e) { return now - e.second.ms >= kRenderFreshMs; });
    }
    g_render_by_actor[ctx.r4.u32] = {ctx.r3.u32, now};
  }
  ChooseSkinSet(ctx.r3.u32, ctx.r4.u32);
  HairUpdate(ctx.r3.u32, ctx.r4.u32);
  __imp__sub_821858C0(ctx, base);
}

// --- 3b. The hair -------------------------------------------------------------------
// Crash's hair is its own material (crash_hair_color_shader, an
// xnSimpleShader), ONE object shared by every Crash of the package, so its
// texture can't simply be set per character. Per character, though, the
// game draws a character's whole model at once: sub_822B6FB8 / sub_822B6DB0,
// r3 = its CCharacterObject (= the render behaviour's +0x98). For that span, the hair material's texture (+92,
// read by its draw setup, xnSimpleShader::SetupDraw 0x82441EA8, for every
// draw that uses it) is the outfit's hair copy, and it's given back right
// after (+92 holds a reference: what's there when the material goes must be
// its own texture). Both pictures see it (the set-up is the game's).
// Textures are found the way the render behaviour's set-up finds its body
// textures: sub_820D8908(the set-up's section r5, the name's 64-bit key) ->
// a tTexture, its pddiTexture at +0x18 (as sub_822AF180 reads it).
namespace {
// During one Crash's Display: the hair material's texture `from` -> `to`
// (pddiTextures, tTexture +0x18), and the material it was changed on.
uint32_t g_hair_from = 0, g_hair_to = 0, g_hair_shader = 0;
// THE COLOURED LOOKS' FUR (s.3h): the same, for the material that draws a
// look's fur texture (the suits' "..._crash_body_shader1", Greeny's
// "crash_body_V1_shader"). Its set-up is the character material's
// (xnCharacterRimShader, setup 0x8242CD10: +92 = its diffuse texture, as the
// simple material's +92); both set-ups are watched. Matched by the texture
// itself, so the suit's own material (which uses ANOTHER texture of the
// same name in the suits' packages) is never touched.
uint32_t g_body_from = 0, g_body_to = 0, g_body_shader = 0;
constexpr uint32_t kLastMaterialKey = 0x824EE830;  // the material last applied (its key)
int g_hair_depth = 0;  // (the draws nest: slot 8 calls the model draw)
// A draw set-up: the hair's / the fur's texture swapped for this Crash.
void SwapForThisCrash(uint32_t shader) {
  if (g_hair_to && Read32(shader + kSimpleTexture) == g_hair_from) {
    Write32(shader + kSimpleTexture, g_hair_to);
    g_hair_shader = shader;
  }
  if (g_body_to && Read32(shader + kSimpleTexture) == g_body_from) {
    Write32(shader + kSimpleTexture, g_body_to);
    g_body_shader = shader;
  }
}

uint32_t FindTexture(PPCContext& ctx, uint8_t* base, uint32_t section, uint32_t key) {
  if (!section || !key) return 0;
  const PPCContext saved = ctx;
  ctx.r3.u64 = section;
  ctx.r4.u64 = uint64_t(Read32(key)) << 32 | Read32(key + 4);
  __imp__sub_820D8908(ctx, base);
  const uint32_t texture = ctx.r3.u32;
  ctx = saved;
  return texture ? Read32(texture + 0x18) : 0;
}

void HairSetupDraw(PPCContext& ctx, uint8_t* base, PPCFunc* original) {
  const uint32_t shader = ctx.r3.u32;
  SwapForThisCrash(shader);
  // A floating button's coin: its owner's copy of the B, for this set-up only.
  uint32_t coin_from = 0, coin_to = 0;
  if (prompt_icons::WorldButtonSwap(base, shader, native::recorder::CurrentMeshContext(), coin_from,
                                    coin_to)) {
    // Stays until the frame ends (prompt_icons WorldButtonRestore): the native
    // renderer reads the material's texture at the draw, after this set-up.
    if (coin_to != coin_from) Write32(shader + kSimpleTexture, coin_to);
    decomp_simple::SetupDraw(ctx, base, original);  // the set-up itself: our C++ (decomp/simple_setup.h)
    return;
  }
  decomp_simple::SetupDraw(ctx, base, original);
}
}  // namespace

void outfits::HairUpdate(uint32_t render, uint32_t actor) {
  if (const uint32_t object = Read32(render + kRenderObject)) g_outfit_of[object] = OutfitForActor(actor);
}

// --- 3c. The level-up screen's model in its player's light (2026-11-14) ----------
// The model (section 3a) isn't in the level's lit places: the game lights it
// with its fallback, four plain grey lights at half strength (0x80 colour =
// 0.50, no ambient; seen in a photo's draw list), so it looked dimmer than
// the same character in the world (there: the area's lights, e.g. 0.49 /
// 0.69 / 0.89 / 0.42 bluish on Wumpa Island, same four directions). Now it
// is drawn in the lights of the character it copies (any: a player's Crash,
// Coco, a mutant suit, a titan): while that character is drawn (the same
// frame, before the screen), the light colours the writer will use are
// noted; while the model is drawn, those colours are put in the context's
// light records for each write and given back right after. (Where the
// character itself has the fallback, e.g. inside Crash's house, so does the
// model: the same light as in play.)
// THE WRITER (xnContext's tint + light writer sub_8242FF88, ours in
// decomp/light_constants.cpp) reads the records at *(context +144): slot i
// = +4 + 124 i (+112 type, 0 = directional; +116 colour ARGB; +120 on),
// ambient = +996; it only writes them when the context's "lights changed"
// byte +952 is set, and only the slots whose own byte (+944 + i) is set:
// both are set for the model's writes, and again for the first write after
// it (the next draw gets its real lights back on the device).
namespace {
constexpr int kLightSlots = 8;
uint32_t g_drawing_object = 0;  // the CCharacterObject being drawn (DrawWithHair)
struct NotedLights {
  bool valid = false;
  uint32_t type[kLightSlots] = {}, colour[kLightSlots] = {};
  uint32_t ambient = 0;
};
NotedLights g_player_lights;       // the copied character's, noted at its draw
NotedLights g_saved_lights;        // the records' own while the model is drawn
uint32_t g_saved_context = 0;      // (whose records they are; 0 = nothing swapped)
bool g_rewrite_lights = false;     // the next write after the model's: all of them again

uint32_t LightRecords(uint32_t context) { return Read32(context + 144); }
uint32_t LightRecord(uint32_t records, int i) { return records + 124 * uint32_t(i) + 4; }
NotedLights NoteLights(uint32_t records) {
  NotedLights l;
  l.valid = true;
  for (int i = 0; i < kLightSlots; ++i) {
    l.type[i] = Read32(LightRecord(records, i) + 112);
    l.colour[i] = Read32(LightRecord(records, i) + 116);
  }
  l.ambient = Read32(records + 996);
  return l;
}
void MarkLightsChanged(uint32_t context) {
  Guest(context + 952)[0] = 1;
  for (int i = 0; i < kLightSlots; ++i) Guest(context + 944 + uint32_t(i))[0] = 1;
}
// The level-up model's and its player's character objects (0 = none now).
uint32_t LevelUpObject() {
  if (!g_levelup_screen || !g_levelup_render) return 0;
  if (!Read32(g_levelup_screen + 0x34)) return 0;  // screen closed (its Exit clears +0x34)
  return Read32(g_levelup_render + kRenderObject);
}
uint32_t LevelUpSourceObject() {
  return g_levelup_source ? Read32(g_levelup_source + kRenderObject) : 0;
}
}  // namespace

void outfits::BeforeLightWrite(uint32_t context) {
  if (!context) return;
  if (g_rewrite_lights) {  // the first write after the model: every light again
    MarkLightsChanged(context);
    g_rewrite_lights = false;
  }
  const uint32_t object = g_drawing_object;
  const uint32_t model = object ? LevelUpObject() : 0;
  if (!model) return;
  const uint32_t records = LightRecords(context);
  if (!records) return;
  if (object == LevelUpSourceObject()) {
    g_player_lights = NoteLights(records);
    return;
  }
  if (object != model || !g_player_lights.valid) return;
  g_saved_lights = NoteLights(records);
  g_saved_context = context;
  for (int i = 0; i < kLightSlots; ++i) {
    // Directional lights only (the model's four), each in its player's colour.
    if (g_saved_lights.type[i] != 0 || g_player_lights.type[i] != 0) continue;
    Write32(LightRecord(records, i) + 116, g_player_lights.colour[i]);
  }
  Write32(records + 996, g_player_lights.ambient);
  MarkLightsChanged(context);
  g_rewrite_lights = true;
}

void outfits::AfterLightWrite() {
  if (!g_saved_context) return;
  const uint32_t records = LightRecords(g_saved_context);
  if (records) {
    for (int i = 0; i < kLightSlots; ++i) Write32(LightRecord(records, i) + 116, g_saved_lights.colour[i]);
    Write32(records + 996, g_saved_lights.ambient);
  }
  g_saved_context = 0;
}

namespace {
void CharacterSetupDraw(PPCContext& ctx, uint8_t* base, PPCFunc* original) {
  SwapForThisCrash(ctx.r3.u32);
  original(ctx, base);
}
}  // namespace

void outfits::RegisterHair() {
  pddi::SetHandler(pddi::kFn_82441EA8, HairSetupDraw);
  pddi::SetHandler(pddi::kFn_8242CD10, CharacterSetupDraw);
}

namespace {
// The materials' own textures back, nothing swapped.
void RestoreSwaps() {
  if (g_hair_shader) Write32(g_hair_shader + kSimpleTexture, g_hair_from);
  if (g_body_shader) Write32(g_body_shader + kSimpleTexture, g_body_from);
  g_hair_from = g_hair_to = g_hair_shader = 0;
  g_body_from = g_body_to = g_body_shader = 0;
}
// One Crash drawn by `draw` (the original display) with its outfit's hair.
void DrawWithHair(PPCContext& ctx, uint8_t* base, void (*draw)(PPCContext&, uint8_t*)) {
  if (g_hair_depth > 0) {
    draw(ctx, base);
    return;
  }
  ++g_hair_depth;
  const uint32_t object = ctx.r3.u32;
  g_hair_from = g_hair_to = g_hair_shader = 0;
  g_body_from = g_body_to = g_body_shader = 0;
  if (g_colours_added) {
    const auto outfit = g_outfit_of.find(object);
    const auto section = g_section_of.find(object);
    const int worn = outfit != g_outfit_of.end() ? outfit->second : -1;
    const CrashColour* c = ColourOf(FurColourOf(worn));
    if (c && section != g_section_of.end()) {
      const uint32_t in = section->second;
      auto pair = [&](const std::string& from, const std::string& to, uint32_t& a, uint32_t& b) {
        a = FindTexture(ctx, base, in, NameKey(ctx, base, from));
        b = FindTexture(ctx, base, in, NameKey(ctx, base, to));
        if (!a || !b) a = b = 0;
      };
      if (const LookTextures* look = LookTexturesOf(LookOfOutfit(worn))) {
        // A coloured look: its fur texture (and hair) -> the colour's copy.
        pair(look->body, TintName(look->body, c->id), g_body_from, g_body_to);
        if (look->hair) pair(look->hair, TintName(look->hair, c->id), g_hair_from, g_hair_to);
        static bool reported = false;
        if (!g_body_to && !reported) {
          reported = true;
          REXLOG_WARN("Outfits: look {}'s package has no {} fur (its patch didn't run?): drawn in its own",
                      LookOfOutfit(worn), c->id);
        }
      } else if (LookOfOutfit(worn) == 0) {
        // Crash's own look in a colour / Carbon: the body comes from texture
        // set 2 (section 3), the hair from here.
        pair(kFurTexture, FurName(*c), g_hair_from, g_hair_to);
      }
    }
  }
  // FORGET THE LAST MATERIAL (as prompt_icons.cpp does for the floating
  // buttons): the game skips a material's set-up when it was the last one
  // applied (its key +12 vs global 0x824EE830), and the set-up is where the
  // swap happens. Greeny's body was drawn back to back with the frame
  // before's: no set-up, its own texture (found 2026-10-30: the textures were
  // found, no set-up call was seen during the draw). Forgotten before the
  // draw (our texture goes on) and after it (the next character's set-up
  // puts its own texture back on the device).
  const bool swapping = g_hair_to || g_body_to;
  if (swapping) Write32(kLastMaterialKey, 0xFFFFFFFFu);
  g_drawing_object = object;  // (the level-up model's lights: section 3c)
  draw(ctx, base);
  g_drawing_object = 0;
  if (swapping) Write32(kLastMaterialKey, 0xFFFFFFFFu);
  RestoreSwaps();
  --g_hair_depth;
}

// SOME PIECES ARE DRAWN LATER (2026-10-30). Greeny / Bluey / Reddy stayed
// orange: the character's draw only QUEUES most of its pieces in a display
// list, which draws them after every model: OpaqueTraversal (vtable
// 0x8200D684; groups draws by material) and TranslucentTraversal (0x8200D658;
// far ones first). Their "add" is slot 6 of each (sub_823AE290 /
// sub_823AD538: r4 = the drawable, r5 = which of its prim groups), the
// entry keeps the prim group's RECORD (*(drawable +128) +80, 20 bytes each:
// opaque entry +8, see-through entry +0x30), and the list's draw
// (sub_823ADC58 ...) hands that record to sub_82391400 (r3), where the
// material's set-up runs: outside DrawWithHair, with nothing swapped. Found
// from the game's call stack at the set-up (guest_stack::Callers):
// 82391400 <- 823ADC58 (OpaqueTraversal slot 4) <- 82378C40 ... <- the frame
// function. (The suits' fur pieces were drawn inside: they worked at once.)
// So a prim group queued during a swapping Crash's draw is remembered with
// that Crash's swap (until the frame ends) and drawn with it.
struct Swap {
  uint32_t hair_from, hair_to, body_from, body_to;
};
std::unordered_map<uint32_t, Swap> g_queued;  // prim group record -> its Crash's swap (this frame)
bool g_queued_listening = false;
void ForgetQueued(void*) { g_queued.clear(); }
void RememberQueued(uint32_t drawable, uint32_t group) {
  if (g_hair_depth == 0 || !(g_hair_to || g_body_to) || drawable < 0x40000000) return;
  const uint32_t groups = Read32(drawable + 128);
  if (groups < 0x40000000) return;
  if (!g_queued_listening) {
    pddi::AddFrameEndListener(&ForgetQueued, nullptr);
    g_queued_listening = true;
  }
  g_queued[Read32(groups + 80) + 20 * group] = {g_hair_from, g_hair_to, g_body_from, g_body_to};
}
}  // namespace

extern "C" REX_FUNC(__imp__sub_823AE290);  // OpaqueTraversal slot 6: queue (r4 drawable, r5 prim group)
extern "C" REX_FUNC(__imp__sub_823AD538);  // TranslucentTraversal slot 6: the same
extern "C" REX_FUNC(__imp__sub_82391400);  // draw a queued prim group (r3 = its record)
extern "C" REX_FUNC(sub_823AE290) {
  RememberQueued(ctx.r4.u32, ctx.r5.u32);
  __imp__sub_823AE290(ctx, base);
}
extern "C" REX_FUNC(sub_823AD538) {
  RememberQueued(ctx.r4.u32, ctx.r5.u32);
  __imp__sub_823AD538(ctx, base);
}
extern "C" REX_FUNC(sub_82391400) {
  const auto it = g_queued.empty() ? g_queued.end() : g_queued.find(ctx.r3.u32);
  if (it == g_queued.end() || g_hair_depth > 0) {
    __imp__sub_82391400(ctx, base);
    return;
  }
  g_hair_from = it->second.hair_from;
  g_hair_to = it->second.hair_to;
  g_body_from = it->second.body_from;
  g_body_to = it->second.body_to;
  g_hair_shader = g_body_shader = 0;
  Write32(kLastMaterialKey, 0xFFFFFFFFu);
  __imp__sub_82391400(ctx, base);
  Write32(kLastMaterialKey, 0xFFFFFFFFu);
  RestoreSwaps();
}
// The two functions that draw a CCharacterObject's model (r3 = the object),
// whichever pass asks (call stacks at the hair's set-up, logged 2026-10-17):
// sub_822B6FB8 (from its vtable 0x82041734 slots 6 and 8) and sub_822B6DB0
// (slot 11, draws its +28 drawable).
namespace mojo_glow {
void NoteObjectDraw(uint8_t* base, uint32_t object);  // game_bugs/mojo_glow.cpp (debug trace)
}
extern "C" REX_FUNC(sub_822B6FB8) {
  mojo_glow::NoteObjectDraw(base, ctx.r3.u32);
  DrawWithHair(ctx, base, __imp__sub_822B6FB8);
}
extern "C" REX_FUNC(sub_822B6DB0) { DrawWithHair(ctx, base, __imp__sub_822B6DB0); }

// --- 4. The screen ----------------------------------------------------------------

// The player Back turns the page to (the next one on foot), -1 = none.
int NextPagePlayer() {
  for (int step = 1; step < kMaxPlayers; ++step) {
    const int p = (g_page_player + step) % kMaxPlayers;
    if (Read32(kCoOpState + 4 * p) == 2) return p;
  }
  return -1;
}

// "Goto Player 2" / "Goto Player 1": the game's two texts name the other of
// TWO players; with four, the digit becomes the real next player.
void NameNextPage(PPCContext& ctx, uint8_t* base, uint32_t screen) {
  const int next = NextPagePlayer();
  if (next < 0) return;
  for (uint32_t field : kScreenGotoPrompts) {
    const uint32_t text = Read32(screen + field);
    const uint32_t string = text ? Read32(text + kTextString) : 0;
    if (!string) continue;
    std::u16string value;
    for (uint32_t i = 0; i < 64; ++i) {
      const char16_t c = char16_t(Read32(string + 2 * i) >> 16);
      if (!c) break;
      value.push_back(c);
    }
    const size_t digit = value.find_last_of(u"1234");
    if (digit == std::u16string::npos) continue;
    const char16_t want = char16_t(u'1' + next);
    if (value[digit] == want) continue;
    value[digit] = want;
    scrooby::SetText(ctx, base, text, value);
  }
}

extern "C" REX_FUNC(sub_820E0858) {
  g_screen_ms = NowMs();
  const uint32_t screen = ctx.r3.u32;
  g_skin_screen = screen;  // (section 5b: the preview across a respawn)
  const double dt = ctx.f1.f64;  // (the Update's frame time)
  __imp__sub_820E0858(ctx, base);
  outfit_picker::AfterUpdate(ctx, base, screen);  // the co-op picker (outfit_picker.h)
  outfit_previews::Tick(ctx, base, screen, dt);   // one model per player (outfit_previews.h)
  NameNextPage(ctx, base, screen);
}

// Opening: r3 = the player at the chest; the page's +0x84 = its layout.
void OutfitsChestOpen(PPCRegister& r3) {
  BuildList(true);  // (carbon_colours may have changed)
  g_page_player = int(r3.u32) & 3;
  r3.u64 = uint32_t(g_page_player & 1);
}

// Back: r4 = the game's other page (1 - page); ours = the next player on foot.
void OutfitsChestNextPage(PPCRegister& r4, PPCRegister& r31) {
  (void)r31;
  const int next = NextPagePlayer();
  if (next >= 0) g_page_player = next;
  r4.u64 = uint32_t(g_page_player & 1);
}

extern "C" REX_FUNC(sub_82263630) {
  if (uint32_t(ctx.lr) == kChooserPageTurn) ctx.r4.u64 = uint32_t(g_page_player);
  __imp__sub_82263630(ctx, base);
}

// THE PREVIEW (findings/46 s.4): the screen builds it for the PAGE: its
// animation set (sub_820E0A30: page 1 = Crash's, page 2 = Coco's except for
// Carbon) and its random idle (sub_820E0C98: a list per page). With every
// outfit on every page that has to follow the shown OUTFIT: Coco on page 1
// got Crash's moves = no animation for her (null read in sub_82351340).
// At the controller's creation (bl sub_8211AA50): r5 = the animation set,
// r6 = the preview's "player" (its texture set: we pick that per frame).
void OutfitsPreviewCharacter(PPCRegister& r5, PPCRegister& r6) {
  // (PER-PLAYER PREVIEWS: one of ours being built = its own outfit.)
  const int building = outfit_previews::BuildingOutfit();
  const uint32_t shown = building >= 0 ? uint32_t(building) : Read32(kSelection);
  r5.u64 = IsCoco(GameSkin(ValidOutfit(int(shown)) ? int(shown) : 0)) ? kPreviewCocoMoves : kPreviewCrashMoves;
  r6.u64 = IsCarbon(int(shown)) ? 1u : 0u;
}
extern "C" REX_FUNC(sub_820E0C98) {
  const uint32_t screen = ctx.r3.u32;
  const uint32_t page = Read32(screen + kScreenPage);
  // (PER-PLAYER PREVIEWS: one of our shadow screens = its own outfit.)
  const int own = outfit_previews::OutfitOfScreen(screen);
  const uint32_t shown = own >= 0 ? uint32_t(own) : Read32(kSelection);
  Write32(screen + kScreenPage,
          IsCoco(GameSkin(ValidOutfit(int(shown)) ? int(shown) : 0)) ? 1u : 0u);
  __imp__sub_820E0C98(ctx, base);
  Write32(screen + kScreenPage, page);
}


// The coloured Crashes share Carbon Crash's name and text in the game's
// bank: after the screen shows one, its own. (Title = this +0x24; the
// description = +0x28 / +0x2C, one per layout: both set.)
extern "C" REX_FUNC(sub_820E1228) {
  const uint32_t screen = ctx.r3.u32, index = ctx.r4.u32;
  __imp__sub_820E1228(ctx, base);
  if (!g_list || index >= g_list_count) return;
  const int outfit = int(Read32(g_list + index * kEntryBytes));
  const CrashColour* c = outfit == kCarbon ? nullptr : ColourOf(FurColourOf(outfit));
  if (!c) return;
  if (IsTinted(outfit)) return;  // (a coloured look: the picker writes its own name)
  scrooby::SetText(ctx, base, Read32(screen + 0x24), OutfitName(outfit, u""));
  if (Read32(kSelection) != uint32_t(outfit)) return;  // (a locked entry shows "Locked")
  scrooby::SetText(ctx, base, Read32(screen + 0x28), tr(c->text));
  scrooby::SetText(ctx, base, Read32(screen + 0x2C), tr(c->text));
}

extern "C" REX_FUNC(sub_820E15A8) {
  BuildList();
  if (!g_list) {
    __imp__sub_820E15A8(ctx, base);
    return;
  }
  const uint32_t i = std::min(ctx.r5.u32, g_list_count - 1);
  ctx.r3.u64 = g_list + i * kEntryBytes;
}

extern "C" REX_FUNC(sub_820E1428) {
  BuildList();
  const uint32_t shown = Read32(kSelection);
  for (uint32_t i = 0; i < g_list_count; ++i) {
    if (Read32(g_list + i * kEntryBytes) == shown) {
      ctx.r3.u64 = i;
      return;
    }
  }
  ctx.r3.u64 = 0;
}

extern "C" REX_FUNC(sub_820E14B8) {
  const uint32_t screen = ctx.r3.u32;
  __imp__sub_820E14B8(ctx, base);
  BuildList();
  if (g_list_count) Write32(screen + kScreenCount, g_list_count);
}

// --- 5b. The chest's preview across a respawn -----------------------------------
//
// THE COCO PICK CRASH (2026-10-24). A Crash <-> Coco pick respawns the players
// (sub_8227C5A0: sub_8229CB78 + game +0xA8 bit 0x80 = the players' section is
// made again, like a small level reload: every actor in the zones is let go,
// sub_822EFEA0 -> sub_820B0C58 + Release). The chest's 3D preview is such an
// actor: its build (sub_820E0A30) puts it in the zone manager's own zone
// (sub_822E6B60, r3 = game +100). In the game that never mattered: Wear Skin
// is the screen's exit (front end exit 850 in the same frame as the respawn),
// so the screen and its preview were gone. The outfit picker keeps the
// screen open while others choose, so the screen's per-frame code
// (sub_820E1C70) went on animating a preview the respawn had freed: reads of
// 0, 0x20, 0x24 in sub_82350F88 / sub_8237AB58 from 0x820E1E40, 1.5-10 s after
// the pick (whenever the next idle animation started). Crash models were fine
// (no respawn: their swap happens on the spot). Found from the crash reports'
// stacks, a trace of the preview's builds and animation changes, and the
// 2026-10-21 log of the same pick before the picker (exit 850 = screen gone).
//
// The fix: right before the respawn the preview is destroyed the screen's own
// way (sub_820E1180: actor +92, controller +96 let go, +92 = 0; the outfit
// picker does the same to change the shown outfit), and the screen may not
// build a new one (sub_820E0A30 skipped; its per-frame code just asks again
// next frame) until the level has made its players again
// (more_players::PlayerSetsMade() moved on) and the player's new character
// exists. Then the screen builds a fresh preview of the shown outfit.
extern "C" REX_FUNC(__imp__sub_820E1180);  // skin screen: destroy its preview character
extern "C" REX_FUNC(__imp__sub_820E0A30);  // skin screen: build its preview (r4 = the section)

namespace outfits {
void PreviewAwayForRespawn(PPCContext& ctx, uint8_t* base, int p) {
  const uint32_t screen = g_skin_screen;
  if (!screen || NowMs() - g_screen_ms.load() > 250) return;  // (no screen up)
  if (Read32(screen + 0x5C)) CallGame(__imp__sub_820E1180, ctx, base, screen);
  g_preview_held = true;
  g_held_sets = more_players::PlayerSetsMade();
  g_held_old_character = more_players::CharacterOfPlayer(p);
  g_held_player = p;
  g_held_since = NowMs();
  outfit_previews::LetGoForRespawn(ctx, base);  // (the picker's per-player previews too)
  REXLOG_INFO("Outfits: the chest's preview is let go for the respawn (screen {:08X})", screen);
}
bool PreviewHeld() {
  if (!g_preview_held) return false;
  const uint32_t now_character = more_players::CharacterOfPlayer(g_held_player);
  const bool remade = more_players::PlayerSetsMade() != g_held_sets && now_character &&
                      now_character != g_held_old_character;
  if (!remade && NowMs() - g_held_since < 10000) return true;
  g_preview_held = false;
  REXLOG_INFO("Outfits: the players are back{}: the chest's preview may be built again",
              remade ? "" : " (gave up waiting after 10 s)");
  return false;
}
}  // namespace outfits

extern "C" REX_FUNC(sub_820E0A30) {
  if (PreviewHeld()) return;  // (the screen asks again next frame)
  __imp__sub_820E0A30(ctx, base);
}

// --- 5c. The respawn happens where the players are -----------------------------
//
// TELEPORTED TO THE TIKI / TV / BOOKS (2026-10-24). After using the save tiki,
// the TV or the books in Crash's house, a Crash <-> Coco pick at the chest
// put the players back at that object, not at the chest. The respawn makes the
// players' spawn events again (sub_8229C550), and each event's position comes
// from, in order: a fixed position in the global options block
// 0x825A7374 (sub_822C8358(); +0xC4 byte = on, +0xC8/+0xCC/+0xD0 = x, y, z;
// the zone manager's start, sub_822E69E0, reads the same), a named spawn point
// (+0xD4), else the level's CURRENT spawn point (sub_8227BC40) per player
// (sub_82279260). Those objects make themselves the current spawn point (their
// screens come back through a reload); the chest doesn't, since in the game a
// pick at the chest never reloaded for player 1. Found by reading
// sub_8229C550 after the reports.
//
// The fix: for the respawn of a chest pick, the fixed position is set to where
// the picking player stands (their character's world matrix), and switched off
// again (the byte and the old position put back) once the level has made its
// players again (more_players::PlayerSetsMade() moved on) and one more second
// has passed (the zone manager's start reads it too). Nothing else in the game
// sets that block in play, so other respawns (deaths, level changes) keep the
// spawn points.
namespace outfits {
namespace {
constexpr uint32_t kStartOptions = 0x825A7374;  // sub_822C8358()
constexpr uint32_t kFixedOn = kStartOptions + 0xC4, kFixedPosition = kStartOptions + 0xC8;
struct FixedSpawn {
  std::atomic<bool> active{false};
  uint8_t old_on = 0;
  uint32_t old_position[3] = {};
  uint32_t sets = 0;              // PlayerSetsMade() at the respawn
  int64_t since = 0;              // when it was set
  int64_t made_at = 0;            // when the players were made again (0 = not yet)
} g_fixed;

// A character's position: Crash +44 -> its world matrix, translation at +48
// (findings/26 s.12).
bool PositionOfCharacter(uint32_t character, float out[3]) {
  if (character < 0x40000000) return false;
  const uint32_t matrix = Read32(character + 44);
  if (matrix < 0x40000000) return false;
  for (int i = 0; i < 3; ++i) {
    const uint32_t bits = Read32(matrix + 48 + 4 * i);
    std::memcpy(&out[i], &bits, 4);
    if (!std::isfinite(out[i])) return false;
  }
  return true;
}

// (Frame-end listener, the game's main thread.) Off again once it was used.
void FixedSpawnFrameEnd(void*) {
  if (!g_fixed.active.load()) return;
  const int64_t now = NowMs();
  if (!g_fixed.made_at && more_players::PlayerSetsMade() != g_fixed.sets) g_fixed.made_at = now;
  const bool used = g_fixed.made_at && now - g_fixed.made_at > 1000;
  if (!used && now - g_fixed.since < 20000) return;
  *Guest(kFixedOn) = g_fixed.old_on;
  for (int i = 0; i < 3; ++i) Write32(kFixedPosition + 4 * i, g_fixed.old_position[i]);
  g_fixed.active = false;
  REXLOG_INFO("Outfits: the respawn's spawn spot is back to the level's{}", used ? "" : " (gave up after 20 s)");
}
}  // namespace

void RespawnWhereTheyStand(int p) {
  static bool listening = false;
  if (!listening) {
    pddi::AddFrameEndListener(&FixedSpawnFrameEnd, nullptr);
    listening = true;
  }
  float at[3];
  if (!PositionOfCharacter(more_players::CharacterOfPlayer(p), at)) return;
  if (!g_fixed.active.load()) {  // (the level's own values, kept once)
    g_fixed.old_on = *Guest(kFixedOn);
    for (int i = 0; i < 3; ++i) g_fixed.old_position[i] = Read32(kFixedPosition + 4 * i);
  }
  *Guest(kFixedOn) = 1;
  for (int i = 0; i < 3; ++i) {
    uint32_t bits;
    std::memcpy(&bits, &at[i], 4);
    Write32(kFixedPosition + 4 * i, bits);
  }
  g_fixed.sets = more_players::PlayerSetsMade();
  g_fixed.since = NowMs();
  g_fixed.made_at = 0;
  g_fixed.active = true;
  REXLOG_INFO("Outfits: the respawn puts the players where player {} stands ({:.1f} {:.1f} {:.1f})", p + 1, at[0],
              at[1], at[2]);
}
}  // namespace outfits

// --- 5. Wear Skin ---------------------------------------------------------------

extern "C" REX_FUNC(sub_82123880) {
  const uint32_t game = Read32(kGameGlobal);
  const uint32_t front_end = Read32(game + kFrontEndOf);
  const int p = int(Read32(front_end + kChooser));
  const int outfit = int(Read32(kSelection));
  const uint32_t actor = p >= 0 && p < kMaxPlayers ? more_players::CharacterOfPlayer(p) : 0;
  if (actor && ValidOutfit(outfit)) {
    const uint32_t old_skin = GameSkin(OutfitOf(p));
    const uint32_t new_skin = GameSkin(outfit);
    g_wearing_player = p;
    g_wearing_outfit = outfit;
    // A Carbon whose texture isn't the one this Crash bound when it was set
    // up (white <-> a colour, or one colour to another): it binds at set-up
    // only, so the model is swapped in place (onto Crash's own) to set it up
    // again. (A respawn did it too, but with partners on foot it brought
    // player 1 back as a mask.)
    bool rebind = false;
    if (IsCarbon(outfit) && g_colours_added && g_render_of[p]) {
      const uint32_t key = CarbonKey(ctx, base, outfit);
      rebind = key && std::memcmp(Guest(g_render_of[p] + kRenderCarbonName), Guest(key), 8) != 0;
    }
    if (IsCoco(old_skin) != IsCoco(new_skin) && g_hold_respawns) {
      // Held by the co-op picker (outfits.h HoldRespawns): only the store
      // below; ONE respawn for everyone's picks comes right before the
      // chest closes (RespawnHeldPicks). Nothing is swapped on the actor:
      // the respawn makes this player the other character.
      g_respawn_wanted_by = p;
    } else if (IsCoco(old_skin) != IsCoco(new_skin)) {
      // Crash <-> Coco: a different character; the game respawns the players,
      // each from their outfit (as it does for player 2).
      PreviewAwayForRespawn(ctx, base, p);  // (section 5b)
      RespawnWhereTheyStand(p);              // (section 5c)
      CallGame(__imp__sub_8227C5A0, ctx, base, game, uint32_t(p));
    } else if (old_skin != new_skin || rebind) {
      // Another model of the same character: SelectSkin's own swap on the actor.
      // (sub_822E3FA8 = the inventory manager; sub_822E4680 -> sub_822E4000 =
      // its section named *r4: the new outfit's package.)
      const uint32_t name = kSelection + 12;
      CallGame(__imp__sub_820B0E98, ctx, base, actor);
      uint32_t inventory = CallGame(__imp__sub_822E3FA8, ctx, base, 0, name);
      uint32_t section = CallGame(__imp__sub_822E4680, ctx, base, inventory, name);
      CallGame(__imp__sub_820B09C8, ctx, base, actor, section);
      inventory = CallGame(__imp__sub_822E3FA8, ctx, base, 0, name);
      const uint32_t a = CallGame(__imp__sub_822E4680, ctx, base, inventory, name);
      const PPCContext saved = ctx;
      ctx.r3.u64 = actor; ctx.r4.u64 = a; ctx.r5.u64 = 8;
      __imp__sub_820B0DF8(ctx, base);
      ctx = saved;
    }
    // (Carbon <-> orange Crash: same model, the draw picks the texture set.)
    g_applying = p;
    g_applying_outfit = outfit;
    CallGame(sub_822665B0, ctx, base, front_end, uint32_t(p), new_skin);  // ours (section 6)
    g_applying = -1;
    g_wearing_player = -1;
    REXLOG_INFO("Outfits: player {} picked outfit {} (game skin {} -> {})", p + 1, outfit, old_skin,
                new_skin);
  }
  CallGame(__imp__sub_822E7880, ctx, base, Read32(game + kInventoryOf));
}

namespace outfits {
bool ChangesCharacter(int p, int outfit) {
  return ValidOutfit(outfit) && IsCoco(GameSkin(OutfitOf(p))) != IsCoco(GameSkin(outfit));
}
void HoldRespawns(bool hold) {
  if (hold && !g_hold_respawns) g_respawn_wanted_by = -1;  // (a fresh round)
  g_hold_respawns = hold;
}
bool RespawnHeldPicks(PPCContext& ctx, uint8_t* base) {
  const int p = g_respawn_wanted_by;
  g_respawn_wanted_by = -1;
  const uint32_t game = Read32(kGameGlobal);
  if (p < 0 || !game) return false;
  // As an unheld pick does (section 5 above), once for all of them: the
  // preview away (5b), the players back where the last picker stands (5c),
  // the game's respawn (every player rebuilt from their stored outfit).
  PreviewAwayForRespawn(ctx, base, p);
  RespawnWhereTheyStand(p);
  CallGame(__imp__sub_8227C5A0, ctx, base, game, uint32_t(p));
  REXLOG_INFO("Outfits: one respawn for the chest's Crash <-> Coco picks (last: player {})", p + 1);
  return true;
}
}  // namespace outfits

// --- 6. The front end's outfit packages: give back what was taken --------------
//
// THE QUIT -> LOAD GAME CRASH (2026-10-24). Every outfit's model lives in its
// own package (Crash's, Coco's, ...), counted by the inventory: a package is
// unloaded when its last reference goes. The front end holds one reference
// per player, for what that player wears:
//   * taken once at boot: sub_8225FED8 (front-end package step 3, part 0)
//     asks sub_8229F8B8(p) for players 1-2 and takes each package;
//   * moved by the store sub_822665B0(front end, p, skin): it asks
//     sub_8229F8B8(p) for the OLD outfit, sets the new one (sub_8229F8A0),
//     asks again for the NEW one, takes the new package and gives back the
//     OLD one (sub_822E44B8 / sub_822E4650 by name handle).
// In the game the getter's answer only changes through the setter, so "ask
// again for the old one" always named the package held. Ours also answers a
// player's PICK (per save, and only while the save has that outfit
// unlocked), which changes when a save is loaded: the picks and the unlock
// list arrive before the loader's stores (sub_8229F9A8). Traced: at boot the
// front end took Crash for player 1; loading a save whose pick is Coco, the
// store gave back COCO (the getter already said Coco) and took Coco; a Quit
// Game + Load Game reset (stores of skin 0 from sub_8229F960) gave Coco back
// AGAIN = one release too many: Coco's package was unloaded while player 1
// still wore it, and the next "take Coco" read the half-freed section's
// dependency list (null + 4 in sub_822E28E0, crash-2026-10-23_225531.txt).
// Found with the crash report's game stack + a trace of every store (player,
// skin, the getter's answer before / after, the game's table).
//
// The fix: we remember, per player, which outfit's package the front end
// HOLDS (g_front_end_holds, by the getter's answer when it was taken), and
// the store gives back exactly that one. Players 3-4 (the port's; the store
// is called for them by our chest code) start holding nothing: the first
// store only takes. The store's steps are otherwise the game's.
extern "C" REX_FUNC(__imp__sub_822E44B8);  // inventory: take a reference (r3 inventory, r4 name handle)
extern "C" REX_FUNC(__imp__sub_822E4650);  // inventory: give one back (same)
extern "C" REX_FUNC(__imp__sub_8225FED8);  // front-end packages: step r4, part r5

namespace outfits {
namespace {
constexpr uint32_t kNone = 0xFFFFFFFFu;
uint32_t g_front_end_holds[kMaxPlayers] = {kNone, kNone, kNone, kNone};  // skin numbers

// Takes (take = true) or gives back a reference on skin's package.
void SkinPackageReference(PPCContext& ctx, uint8_t* base, uint32_t skin, bool take) {
  static uint32_t handle = 0;  // guest room for the 4-byte name handle
  if (!handle) handle = rex::system::kernel_memory()->SystemHeapAlloc(16);
  if (!handle) return;
  const uint32_t name = CallGame(__imp__sub_8229F810, ctx, base, skin);
  CallGame(__imp__sub_8236AC90, ctx, base, handle, name);
  const uint32_t inventory = CallGame(__imp__sub_822E3FA8, ctx, base, 0, handle);
  CallGame(take ? __imp__sub_822E44B8 : __imp__sub_822E4650, ctx, base, inventory, handle);
  CallGame(__imp__sub_823C9A70, ctx, base, handle);
}
}  // namespace
}  // namespace outfits

// Boot: the front end's first references (players 1-2). Recorded right after,
// with the same answer the original just used.
extern "C" REX_FUNC(sub_8225FED8) {
  const PPCContext call = ctx;
  __imp__sub_8225FED8(ctx, base);
  if (call.r4.u32 != 3 || call.r5.u32 != 0) return;
  const PPCContext after = ctx;
  for (int p = 0; p < 2; ++p) g_front_end_holds[p] = CallGame(sub_8229F8B8, ctx, base, uint32_t(p));
  ctx = after;
  REXLOG_INFO("Outfits: the front end holds the packages of skins {} and {} (players 1-2)", g_front_end_holds[0],
              g_front_end_holds[1]);
}

// The store, rewritten (same steps; gives back what it holds).
extern "C" REX_FUNC(sub_822665B0) {
  const PPCContext call = ctx;
  const uint32_t p = call.r4.u32, skin = call.r5.u32;
  if (p >= uint32_t(kMaxPlayers) || !REXCVAR_GET(outfit_store_fix)) {
    __imp__sub_822665B0(ctx, base);
    return;
  }
  // (A player 1-2 store before the boot step was seen: the game's own rule.)
  uint32_t held = g_front_end_holds[p];
  if (held == kNone && p < 2) held = CallGame(sub_8229F8B8, ctx, base, p);
  CallGame(sub_8229F8A0, ctx, base, p, skin);  // ours: picks + players 3-4
  const uint32_t now = CallGame(sub_8229F8B8, ctx, base, p);
  SkinPackageReference(ctx, base, now, true);  // new first: a same-package store never drops to 0
  if (held != kNone) SkinPackageReference(ctx, base, held, false);
  g_front_end_holds[p] = now;
  if (held != now) {
    REXLOG_INFO("Outfits: player {} stored skin {}: the front end now holds skin {}'s package (gave back {})", p + 1,
                skin, now, held == kNone ? std::string("nothing") : std::to_string(held));
  }
  ctx = call;
}

extern "C" REX_FUNC(__imp__sub_822E3FC8);  // inventory: does section exist?
extern "C" REX_FUNC(__imp__sub_822E4D88);  // inventory: is section loaded?

namespace outfits {
namespace {
uint32_t g_remote_loading_skin[kMaxPlayers] = {kNone, kNone, kNone, kNone};
}  // namespace

bool ApplyRemoteOutfit(PPCContext& ctx, uint8_t* base, int p, int outfit) {
  if (p < 0 || p >= kMaxPlayers || !ValidOutfit(outfit)) return true;
  if (OutfitOf(p) == outfit && g_remote_loading_skin[p] == kNone) return true;
  // Wait if our local player currently has the Outfit Chest open or a respawn
  // is already in flight so we never collide with local preview state.
  if (outfit_picker::IsOpen() || PreviewHeld() || more_players::Loading() || !more_players::InPlay()) {
    return false;
  }
  const uint32_t game = Read32(kGameGlobal);
  const uint32_t front_end = game ? Read32(game + kFrontEndOf) : 0;
  const uint32_t actor = more_players::CharacterOfPlayer(p);
  if (!game || !front_end || !actor) return false;

  const uint32_t new_skin = GameSkin(outfit);
  if (g_remote_loading_skin[p] != new_skin) {
    if (g_remote_loading_skin[p] != kNone) {
      SkinPackageReference(ctx, base, g_remote_loading_skin[p], false);
    }
    SkinPackageReference(ctx, base, new_skin, true);
    g_remote_loading_skin[p] = new_skin;
    CallGame(__imp__sub_822E7880, ctx, base, Read32(game + kInventoryOf));
  }

  // Check whether `new_skin`'s inventory section has finished streaming in.
  static uint32_t handle = 0;
  if (!handle) handle = rex::system::kernel_memory()->SystemHeapAlloc(16);
  if (!handle) return false;
  const uint32_t pkg_name = CallGame(__imp__sub_8229F810, ctx, base, new_skin);
  CallGame(__imp__sub_8236AC90, ctx, base, handle, pkg_name);
  const uint32_t inventory = CallGame(__imp__sub_822E3FA8, ctx, base, 0, handle);
  const bool has_sec = (CallGame(__imp__sub_822E3FC8, ctx, base, inventory, handle) & 0xFFu) != 0;
  const bool ready = !has_sec ||
                     ((CallGame(__imp__sub_822E4D88, ctx, base, inventory, handle) & 0xFFu) != 0 &&
                      CallGame(__imp__sub_822E4680, ctx, base, inventory, handle) != 0);
  if (!ready) {
    CallGame(__imp__sub_823C9A70, ctx, base, handle);
    CallGame(__imp__sub_822E7880, ctx, base, Read32(game + kInventoryOf));
    return false;
  }

  const uint32_t old_skin = GameSkin(OutfitOf(p));
  if (IsCoco(old_skin) != IsCoco(new_skin) && net::session_sync::IsLocalMenuOpen(base)) {
    // Hold Crash <-> Coco respawn until our local player closes their menu!
    CallGame(__imp__sub_823C9A70, ctx, base, handle);
    return false;
  }

  g_wearing_player = p;
  g_wearing_outfit = outfit;
  bool rebind = false;
  if (IsCarbon(outfit) && g_colours_added && g_render_of[p]) {
    const uint32_t key = CarbonKey(ctx, base, outfit);
    rebind = key && std::memcmp(Guest(g_render_of[p] + kRenderCarbonName), Guest(key), 8) != 0;
  }
  if (IsCoco(old_skin) != IsCoco(new_skin)) {
    PreviewAwayForRespawn(ctx, base, p);
    RespawnWhereTheyStand(std::max(0, net::LocalSlot()));
    CallGame(__imp__sub_8227C5A0, ctx, base, game, uint32_t(p));
  } else if (old_skin != new_skin || rebind) {
    CallGame(__imp__sub_820B0E98, ctx, base, actor);
    uint32_t inv = CallGame(__imp__sub_822E3FA8, ctx, base, 0, handle);
    uint32_t section = CallGame(__imp__sub_822E4680, ctx, base, inv, handle);
    CallGame(__imp__sub_820B09C8, ctx, base, actor, section);
    inv = CallGame(__imp__sub_822E3FA8, ctx, base, 0, handle);
    const uint32_t a = CallGame(__imp__sub_822E4680, ctx, base, inv, handle);
    const PPCContext saved = ctx;
    ctx.r3.u64 = actor;
    ctx.r4.u64 = a;
    ctx.r5.u64 = 8;
    __imp__sub_820B0DF8(ctx, base);
    ctx = saved;
  }
  CallGame(__imp__sub_823C9A70, ctx, base, handle);

  g_applying = p;
  g_applying_outfit = outfit;
  CallGame(sub_822665B0, ctx, base, front_end, uint32_t(p), new_skin);
  g_applying = -1;
  g_wearing_player = -1;

  if (g_remote_loading_skin[p] != kNone) {
    SkinPackageReference(ctx, base, g_remote_loading_skin[p], false);
    g_remote_loading_skin[p] = kNone;
  }
  CallGame(__imp__sub_822E7880, ctx, base, Read32(game + kInventoryOf));
  REXLOG_INFO("Online: applied remote player {} outfit {} (skin {} -> {})", p + 1, outfit,
              old_skin, new_skin);
  return true;
}
}  // namespace outfits
uint32_t outfits::LevelUpModelObject() { return g_levelup_render ? Read32(g_levelup_render + kRenderObject) : 0; }
uint32_t outfits::LevelUpSourceObject() { return g_levelup_source ? Read32(g_levelup_source + kRenderObject) : 0; }
