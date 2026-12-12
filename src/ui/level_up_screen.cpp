// =============================================================================
// ui/level_up_screen.cpp -- see level_up_screen.h
// =============================================================================
#include "level_up_screen.h"
#include "../cheats/spawn.h"
#include "../guest_memory.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/runtime.h>
#include <rex/system/xmemory.h>
#include <cstring>

#include "../achievements/achievements.h"
#include "../cheats/cheats.h"
#include "../language/game_text_banks.h"
#include "../options/options_page.h"
#include "../players/more_players.h"
#include "../players/outfits.h"
#include "voodoo_card.h"
#include "../gameplay/reduce_motion.h"
#include "scrooby.h"

REXCVAR_DEFINE_BOOL(level_up_card, true, "CrashMoM",
                    "Level-ups show as a card at the bottom (with the game's upgrade sound) and play goes on "
                    "(false = the game's own paused \"Level Up!\" screen)");

extern "C" REX_FUNC(__imp__sub_82248EA8);  // record -> the titan's upgrade info (0 = not a titan)
extern "C" REX_FUNC(__imp__sub_820C04B0);  // record -> Crash's level (1-32: picks the upgrade's name)
extern "C" REX_FUNC(__imp__sub_820F9938);  // record -> the count shown ("N" of "N/32")
extern "C" REX_FUNC(__imp__sub_820B01C8);  // record -> its character
extern "C" REX_FUNC(__imp__sub_822FFEF8);  // record: reset (the screen's Exit)
extern "C" REX_FUNC(sub_822635F8);         // the "level-up waiting" byte: set (more_players' own)
extern "C" REX_FUNC(__imp__sub_822E0FE0);  // stats: set stat r4 to r5 (the Enter, at Crash's 32nd)
extern "C" REX_FUNC(sub_820E57A0);         // the screen's model builder (outfits.cpp's wrapper: outfit, lights)
extern "C" REX_FUNC(sub_82350F88);         // animation player (choreo puppet): advance (r3, f1 seconds); Reduce Motion's wrapper
extern "C" REX_FUNC(__imp__sub_82351710);  // animation player: apply to the pose
extern "C" REX_FUNC(__imp__sub_823516D0);  // animation player: let go of the pose (r3 player, r4 pose, r5 0)
extern "C" REX_FUNC(__imp__sub_820B0C58);  // actor: DESTROY (taken off the world, released; r4 0)
extern "C" REX_FUNC(__imp__sub_82102F28);
extern "C" REX_FUNC(__imp__sub_822AFC30);  // CCharacterObject: set the jacked look (+5648, f1; refreshes on a change)  // the screen's controller call (build and close)

namespace level_up_screen {
namespace {

constexpr uint32_t kGameGlobal = 0x8259B190;
constexpr uint32_t kUberFrontEnd = 0x34, kUberStats = 0x60, kUberUpgrade = 0x74;
// The "ingame" bank's keys (level_up_screen.h).
constexpr uint32_t kLevelUp = 37349;
constexpr uint32_t kSpinAttack = 26401, kStrength = 52760, kHealth = 24418, kSpecialAttack = 27646;
constexpr int kCrashMax = 32, kTitanMax = 5;
constexpr uint32_t kStatFullyUpgraded = 0x14;  // set at Crash's 32nd, as the Enter does

float ReadFloat(uint32_t a);
void WriteFloat(uint32_t a, float f);
uint32_t Read32(uint32_t a) {
  const uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<const uint8_t*>(a);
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
  uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  p[0] = uint8_t(b >> 24), p[1] = uint8_t(b >> 16), p[2] = uint8_t(b >> 8), p[3] = uint8_t(b);
}

std::u16string Ascii16(const std::string& s) { return std::u16string(s.begin(), s.end()); }

// The card's picture: an upgrade achievement's (the game's own art), found
// by its description in the title data (English, either word order: "Fully
// upgraded Ratcicle", "Sludge fully upgraded"): Crash's Health track =
// "Crash's health upgraded", the rest of Crash's = "Crash fully upgraded", a
// titan = its own (its name = the cheat snapshot's for the player riding it:
// the game's internal names; three differ from the achievements' words; a
// titan with no such achievement gets Crash's).
uint32_t Described(const std::string& who) {
  if (const uint32_t id = achievements::AchievementWithDescription("fully upgraded " + who)) return id;
  return achievements::AchievementWithDescription(who + " fully upgraded");
}
uint32_t PictureFor(uint32_t character, bool titan, bool health) {
  if (titan) {
    const cheats::Snapshot snap = cheats::GetSnapshot();
    for (int p = 0; p < cheats::kPlayers; ++p) {
      if (more_players::TitanOfPlayer(p) != character || snap.players[p].name.empty()) continue;
      std::string name = snap.players[p].name;
      if (name == "Roller") name = "RhinoRoller";
      if (name == "Shellephant") name = "Magmadon";
      if (name == "Stinky") name = "Stench";
      if (const uint32_t id = Described(name)) return id;
    }
  }
  if (health) {
    if (const uint32_t id = achievements::AchievementWithDescription("crash's health upgraded")) return id;
  }
  return Described("crash");
}

// THE CHARACTER'S PORTRAIT (options_page.h): a titan's enemy-info portrait
// (EI_<name>.tga by the game's internal name: "Ratcicle", "Crunch (boss)" ->
// EI_ratcicle, EI_crunch; -1 = it has none: its achievement's picture then,
// not Crash's face); Crash's HUD portrait for Crash (`crash_frame`).
int MutantPortraitFor(uint32_t character) {
  const cheats::Snapshot snap = cheats::GetSnapshot();
  for (int p = 0; p < cheats::kPlayers; ++p) {
    if (more_players::TitanOfPlayer(p) != character || snap.players[p].name.empty()) continue;
    std::string name = snap.players[p].name;
    if (const size_t paren = name.find(" ("); paren != std::string::npos) name.resize(paren);
    for (char& c : name) c = char(std::tolower(uint8_t(c)));
    if (const int f = options_page::PortraitFrame("EI_" + name + ".tga"); f >= 0) return f;
  }
  return -1;
}

// A TITAN'S HUD PORTRAIT (2026-12-12, a playtest: the titan models looked
// small on the card; the round face of the HUD reads better): the texture its
// jacking behaviour names (CJackingBehaviour +0x460 = the name key of the
// template's jackable_icon_texture, e.g. "MugshotRatcicle.bmp"), as a frame of
// the card picture (options_page MugshotFrame); -1 = none (the model then).
constexpr uint32_t kJackingIconKey = 0x460;
int TitanHudPortraitFrame(uint32_t titan_actor) {
  const uint32_t jacking = spawn::JackingBehaviourOf(titan_actor);
  if (!jacking || !guest_memory::Readable(jacking + kJackingIconKey, 8)) return -1;
  const uint64_t key = uint64_t(Read32(jacking + kJackingIconKey)) << 32 | Read32(jacking + kJackingIconKey + 4);
  const int frame = options_page::MugshotFrame(key);
  REXLOG_INFO("Level-up card: titan {:08X}'s HUD portrait key {:016X} -> frame {}", titan_actor, key, frame);
  return frame;
}

// WHO STANDS ON THE CARD: the record's character (the game's pick: player
// 1's Crash, or the titan that levelled up). When that is a player who isn't
// in the game (player 1 dropped out: their Crash is parked out of play), the
// first player in the game on foot (as outfits.cpp does for the screen).
constexpr float kCrashHeight = 1.35f;  // world units (Crash: measured on the card; titans are measured as drawn)
constexpr uint32_t kCoOpState = 0x8259B11C;  // co-op state per player (2 = in the game on foot; menu_input reads it too)
uint32_t CardCharacter(uint32_t character, bool titan) {
  if (titan) return character;
  auto in_game = [](int p) { return Read32(kCoOpState + 4 * uint32_t(p)) != 0; };
  int owner = -1;
  for (int p = 0; p < 4; ++p) {
    if (more_players::CharacterOfPlayer(p) == character) owner = p;
  }
  if (owner < 0 || in_game(owner)) return character;
  for (int p = 0; p < 4; ++p) {
    if (Read32(kCoOpState + 4 * uint32_t(p)) == 2 && !more_players::TitanOfPlayer(p) && more_players::CharacterOfPlayer(p)) {
      return more_players::CharacterOfPlayer(p);
    }
  }
  return character;
}

// CRASH OR COCO: their HUD face too (2026-12-12, the playtest's pick: the
// faces read better than the models), chosen as the HUD chooses
// (sub_822687xx: sub_8229F908(skin) = Coco for skins 9 / 10, else Crash):
// the player whose character is on the card, their outfit's look. -1 = no
// face on the disc (the model then).
int CrashHudPortraitFrame(uint32_t on_card) {
  int owner = 0;
  for (int p = 0; p < 4; ++p) {
    if (more_players::CharacterOfPlayer(p) == on_card) owner = p;
  }
  const int look = outfits::LookOfOutfit(outfits::OutfitOf(owner));
  const bool coco = look == 9 || look == 10;
  const int frame = coco ? options_page::CocoPortraitFrame() : options_page::CrashPortraitFrame();
  REXLOG_INFO("Level-up card: player {}'s {} HUD face -> frame {}", owner + 1, coco ? "Coco" : "Crash", frame);
  return frame;
}

// THE CHARACTER ON THE CARD = THE SCREEN'S OWN MODEL (2026-12-11): the
// level-up screen showed a COPY of the character playing a level-up
// animation (arms out, a leg up...), built by sub_820E57A0(screen r3,
// character r4): a fresh actor from the character's template, kept at
// screen +0x34, its animation player at +0x3C (+0x38 = what it drives, +0x40
// a controller), the animation picked from the UPGRADE RECORD (sub_820E5DB0
// -> sub_820E7818(record)), placed in front of the camera (sub_820E5B18) and
// added to the world (sub_822E6B60); it also sets front end +0x2190 bit 0x10.
// The screen's Update advanced the animation every frame (sub_82350F88(player,
// f1 = seconds), then sub_82351710(player)); its close called
// sub_82102F28(+0x40, copy, 0), its Exit let go (sub_823516D0(+0x3C, +0x38,
// 0), +0x38's slot 1), took the copy out of the world (sub_820B0C58(copy, 0))
// and released it (slot 1).
// Here: the builder runs on a STAND-IN SCREEN (0x80 zeroed bytes of ours) at
// the level-up, while the record still says which animation; it stays in
// the world (see TRIED) but is parked 500 units under the level every frame
// (its world matrix, actor +44, y at +52), out of every camera's sight; the
// bit 0x10 is cleared; every front-end frame its
// animation is advanced as the screen did; the card draws it (voodoo_card
// ShowCharacter); when no card wants it any more it is let go as the Exit
// did. TRIED: (1) sub_820B0C58 right after the build: it isn't
// "out of the world", it DESTROYS the actor (its last step a release): the
// next advance read a freed driver (0x24); (2) skipping the world add: the
// actor sets up its skeleton only when it joins the world (behaviour
// variable 0x26 empty: the builder's own puppet set-up read 0); (3) taking it
// off the world's list after the build (sub_822E6D68): its draw on the card
// then called through an empty pointer (the character's draw goes through
// its zone); (4) the game's HIDE message (kind 0, what hides the Crashes of
// players not in the game): it hides the character's own draw too, so the
// card showed nothing.
using Clock = std::chrono::steady_clock;
struct Copy {
  uint32_t screen = 0, actor = 0, object = 0;
  float below = 0;  // its parking height (world y)
  float facing = 0;     // its turn relative to the camera at the build (radians)
  float jacked = 0;     // the jacked look of the character it copies (CCharacterObject +5648)
};
constexpr float kPi = 3.14159265f;
constexpr float kParkBelow = 500.0f;
std::vector<Copy> g_copies;
Clock::time_point g_last_tick;
constexpr uint32_t kScreenSize = 0x80;
constexpr uint32_t kScreenModel = 0x34, kScreenDriven = 0x38, kScreenPlayer = 0x3C, kScreenController = 0x40;

void Write8And(uint32_t a, uint8_t mask) {
  uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  *p &= mask;
}
uint32_t CallSlot1(PPCContext& ctx, uint8_t* base, uint32_t self) {
  PPCFunc* f = rex::runtime::ResolveIndirectFunction(Read32(Read32(self) + 4));
  return f ? scrooby::Call(f, ctx, base, self) : 0;
}

void ReleaseCopy(PPCContext& ctx, uint8_t* base, const Copy& c);  // below

Copy BuildCopy(PPCContext& ctx, uint8_t* base, uint32_t fe, uint32_t character) {
  Copy c;
  c.screen = rex::system::kernel_memory()->SystemHeapAlloc(kScreenSize);
  if (!c.screen) return {};
  std::memset(rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(c.screen), 0, kScreenSize);
  scrooby::Call(sub_820E57A0, ctx, base, c.screen, character);
  Write8And(fe + 0x2190, uint8_t(~0x10));  // (the builder's "screen model up" bit; the Exit clears it)
  c.actor = Read32(c.screen + kScreenModel);
  c.object = outfits::LevelUpModelObject();
  if (!c.actor || !c.object || !Read32(c.screen + kScreenPlayer)) {
    REXLOG_WARN("Level-up card: the level-up model couldn't be built (actor {:08X}, object {:08X})", c.actor,
                c.object);
    if (c.actor) {
      ReleaseCopy(ctx, base, c);  // (frees the stand-in screen too)
    } else {
      rex::system::kernel_memory()->SystemHeapFree(c.screen);
    }
    return {};
  }
  // THE JACKED LOOK (2026-12-11, a playtest: titans on the card looked like
  // ENEMIES, darker, the dark-mojo look). A character object's float +5648
  // blends its look: 1 = a titan a player rides, 0 = enemies and cutscene
  // actors (findings/61 s.5); the render behaviour's per-frame Update
  // (sub_821858C0 -> setter sub_822AFC30) writes it, and the copy's Update
  // never runs, so it kept 0. (The game's own screen showed its titan copy
  // dark too.) The copied character's value is read now and set on the copy
  // every frame (Tick) by the same setter.
  if (const uint32_t source = outfits::LevelUpSourceObject()) c.jacked = ReadFloat(source + 5648);
  // FACING: the builder turned the copy to face the game camera (sub_820E5B18,
  // the camera = *(*(game +0x4C) +0x1BC), a VectorCamera: direction at +228).
  // Its turn relative to that camera is kept, so on the card it faces the
  // viewer as the screen showed it, whichever way its model faces in its own
  // space (Crash's and the Ratcicle's face opposite ways there). Turns about y
  // as (cos, 0, -sin) x rows: a forward vector f has turn atan2(f.x, f.z).
  {
    const uint32_t world = Read32(c.actor + 44);
    const uint32_t render = Read32(Read32(kGameGlobal) + 0x4C);
    const uint32_t camera = render ? Read32(render + 0x1BC) : 0;
    if (world && camera) {
      const float copy_turn = std::atan2(-ReadFloat(world + 8), ReadFloat(world));
      const float camera_turn = std::atan2(ReadFloat(camera + 228), ReadFloat(camera + 236));
      // (+ half a turn: the card's view looks the other way along z from the
      // camera's, voodoo_card.cpp kCharFacing; measured: 0 degrees from the
      // camera for Crash, 35-56 for the titans = the screen's three-quarter
      // view)
      // FACING THE VIEWER (2026-12-11, a playtest: the mutants on the card
      // "look somewhere weird"): the builder adds a per-character turn of
      // its own (f1 = *(r5 +4) in sub_820E5B18): 0 for Crash, ~35-55 degrees
      // for the titans, a three-quarter view that suited the full screen but
      // on the small card looks off to the side. Every character now faces
      // the viewer straight on, as Crash did (his measured turn = this).
      const float screen_turn = copy_turn - camera_turn + kPi;
      c.facing = kPi;
      REXLOG_INFO("Level-up card: the screen turned it {:.0f} degrees from the camera (the card: face on), jacked "
                  "look {}",
                  std::remainder(screen_turn - kPi, 2 * kPi) * 57.2958f, c.jacked);
    }
  }
  // Out of sight in the level: parked far under it, every frame (Tick).
  c.below = ReadFloat(Read32(c.actor + 44) + 52) - kParkBelow;
  return c;
}

void ReleaseCopy(PPCContext& ctx, uint8_t* base, const Copy& c) {
  reduce_motion::UpgradeScreenClosing(base, c.screen);  // (it froze this model's animation, if on)
  const uint32_t player = Read32(c.screen + kScreenPlayer), driven = Read32(c.screen + kScreenDriven);
  if (const uint32_t controller = Read32(c.screen + kScreenController)) {
    scrooby::Call(__imp__sub_82102F28, ctx, base, controller, c.actor, 0);
  }
  // (the Exit's order: the animation lets go, its driven object released,
  // then the actor destroyed: sub_820B0C58 ends with its release)
  if (player) scrooby::Call(__imp__sub_823516D0, ctx, base, player, driven, 0);
  if (driven) CallSlot1(ctx, base, driven);
  scrooby::Call(__imp__sub_820B0C58, ctx, base, c.actor, 0);
  rex::system::kernel_memory()->SystemHeapFree(c.screen);
  REXLOG_INFO("Level-up card: model {:08X} let go", c.actor);
}

}  // namespace

void Tick(PPCContext& ctx, uint8_t* base) {
  const auto now = Clock::now();
  const float dt = std::clamp(std::chrono::duration<float>(now - g_last_tick).count(), 0.0f, 0.1f);
  g_last_tick = now;
  for (size_t i = 0; i < g_copies.size();) {
    Copy& c = g_copies[i];
    if (!achievements::LevelUpModelWanted(c.actor)) {
      ReleaseCopy(ctx, base, c);
      g_copies.erase(g_copies.begin() + long(i));
      continue;
    }
    // Parked far under the level (out of every camera's sight; the card
    // undoes the world position when it draws it).
    if (const uint32_t world = Read32(c.actor + 44)) WriteFloat(world + 52, c.below);
    const uint32_t player = Read32(c.screen + kScreenPlayer);
    scrooby::CallF(sub_82350F88, ctx, base, player, dt);
    scrooby::Call(__imp__sub_82351710, ctx, base, player);
    scrooby::CallF(__imp__sub_822AFC30, ctx, base, c.object, c.jacked);  // its character's look (BuildCopy)
    // Facing the card's viewer as the screen showed it (its turn from the
    // camera at the build, BuildCopy). The animation's own turns are kept:
    // the Spin Attack's animation IS a spin (the screen's model spun too);
    // the others face front.
    voodoo_card::SetCharacterTurn(c.actor, -c.facing);
    ++i;
  }
}

bool TakeInstead(PPCContext& ctx, uint8_t* base) {
  if (!REXCVAR_GET(level_up_card)) return false;
  const uint32_t uber = Read32(kGameGlobal);
  const uint32_t fe = uber ? Read32(uber + kUberFrontEnd) : 0;
  const uint32_t record = uber ? Read32(uber + kUberUpgrade) : 0;
  if (!fe || !record) return false;  // (the screen then)
  // What the Enter would have shown.
  const uint32_t count = scrooby::Call(__imp__sub_820F9938, ctx, base, record);
  const uint32_t character = scrooby::Call(__imp__sub_820B01C8, ctx, base, record);
  uint32_t name_key = 0;
  int max = kCrashMax;
  const uint32_t titan = scrooby::Call(__imp__sub_82248EA8, ctx, base, record);
  if (titan) {
    max = kTitanMax;
    name_key = Read32(titan + 4) == 1 ? kSpecialAttack : kStrength;
  } else {
    const int level = int(scrooby::Call(__imp__sub_820C04B0, ctx, base, record));
    name_key = level < 1 ? 0 : level <= 7 ? kSpinAttack : level <= 18 ? kStrength : level <= 32 ? kHealth : 0;
    // (as the Enter: Crash's last upgrade sets the "fully upgraded" stat)
    if (int(count) == kCrashMax) {
      scrooby::Call(__imp__sub_822E0FE0, ctx, base, Read32(uber + kUberStats), kStatFullyUpgraded, 1);
    }
  }
  // A titan: its HUD portrait when the disc has one. Else (and for Crash)
  // the screen's model, with its level-up animation (while the record still
  // says which).
  const uint32_t on_card = CardCharacter(character, titan != 0);
  const int hud_portrait = titan ? TitanHudPortraitFrame(character) : CrashHudPortraitFrame(on_card);
  const Copy copy = hud_portrait >= 0 ? Copy{} : BuildCopy(ctx, base, fe, on_card);
  if (copy.actor) g_copies.push_back(copy);
  // What closing it would have done: the record reset, the waiting byte off.
  scrooby::Call(__imp__sub_822FFEF8, ctx, base, record);
  scrooby::Call(sub_822635F8, ctx, base, fe, 0);
  const std::u16string heading = game_text_banks::InGame(kLevelUp);
  const std::u16string name = name_key ? game_text_banks::InGame(name_key) : std::u16string();
  const std::u16string counter = Ascii16(fmt::format("{}/{}", int32_t(count), max));
  achievements::ShowLevelUp(heading.empty() ? u"Level Up!" : heading, name, counter,
                            PictureFor(character, titan != 0, name_key == kHealth),
                            hud_portrait >= 0 ? hud_portrait : titan ? -1 : options_page::CrashPortraitFrame(),
                            titan && hud_portrait < 0 ? MutantPortraitFor(character) : -1,
                            copy.actor, copy.object, titan ? 0.0f : kCrashHeight);  // (titans: measured, voodoo_card)
  REXLOG_INFO("Level-up: shown as a card ({}, key {}, {}/{}): no screen, play goes on",
              titan ? "titan" : "Crash", name_key, int32_t(count), max);
  return true;
}

}  // namespace level_up_screen

