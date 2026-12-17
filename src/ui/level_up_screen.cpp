// =============================================================================
// ui/level_up_screen.cpp -- see level_up_screen.h
// =============================================================================
#include "level_up_screen.h"
#include "../cheats/spawn.h"
#include "../guest_memory.h"

#include <algorithm>
#include <cctype>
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

namespace level_up_screen {
namespace {

constexpr uint32_t kGameGlobal = 0x8259B190;
constexpr uint32_t kUberFrontEnd = 0x34, kUberStats = 0x60, kUberUpgrade = 0x74;
// The "ingame" bank's keys (level_up_screen.h).
constexpr uint32_t kLevelUp = 37349;
constexpr uint32_t kSpinAttack = 26401, kStrength = 52760, kHealth = 24418, kSpecialAttack = 27646;
constexpr int kCrashMax = 32, kTitanMax = 5;
constexpr uint32_t kStatFullyUpgraded = 0x14;  // set at Crash's 32nd, as the Enter does

uint32_t Read32(uint32_t a) {
  const uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<const uint8_t*>(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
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

// NO 3D MODEL ON THE CARD (2026-12-13, a playtest: a spinning Crash model still
// showed up once): the card used to carry a copy of the level-up screen's
// own model playing its animation (built by sub_820E57A0 on a stand-in
// screen, parked under the level, drawn in the card; findings/51 s.8) when no
// HUD face was found. That way was dropped for the faces / portraits: every
// card now shows a picture (the HUD face, else Crash's portrait or the
// titan's enemy-info portrait). The model code is gone (git history: 4a72d0b).

}  // namespace

void Tick(PPCContext&, uint8_t*) {}  // (nothing per frame since the 3D model went: see above)

bool CardForced() {
  int playing = 0;
  for (int p = 0; p < 4; ++p) playing += menu_input::PlayerPlays(p) ? 1 : 0;
  return playing >= 2;
}

bool TakeInstead(PPCContext& ctx, uint8_t* base) {
  if (!REXCVAR_GET(level_up_card)) {
    if (!CardForced()) return false;
    static int told = 0;
    if (told++ < 5) REXLOG_INFO("Level up: a card (two or more players: the screen would pause everyone)");
  }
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
  // The HUD face when the disc has one; else (ShowLevelUp's arguments)
  // Crash's portrait or the titan's enemy-info portrait. Never a 3D model.
  const uint32_t on_card = CardCharacter(character, titan != 0);
  const int hud_portrait = titan ? TitanHudPortraitFrame(character) : CrashHudPortraitFrame(on_card);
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
                            0, 0, 0.0f);  // (no 3D model: actor, object, height)
  REXLOG_INFO("Level-up: shown as a card ({}, key {}, {}/{}): no screen, play goes on",
              titan ? "titan" : "Crash", name_key, int32_t(count), max);
  return true;
}

}  // namespace level_up_screen

