// =============================================================================
// cheats/cheats.cpp -- see cheats.h (what each cheat does and how we found it:
// docs/findings/27-cheat-menu.md)
// =============================================================================
#include "cheats.h"
#include "debug/damage_trace.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <map>
#include <set>
#include <sstream>

#include <rex/logging.h>
#include <rex/memory.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>

#include "../guest_memory.h"
#include <rex/system/xmemory.h>

#include "../achievements/achievements.h"
#include "../data/fight_tree.h"
#include "../gameplay/reduce_motion.h"
#include "../players/more_players.h"
#include "../net/state_sync.h"
#include "../net/world_sync.h"
#include "../net/session_sync.h"
#include "../net/enemy_input.h"
#include "../players/split_screen.h"
#include "../ui/hud_scale.h"
#include "cheat_menu.h"
#include "free_camera.h"
#include "spawn.h"
#include "../fixed_step.h"
#include "../world/test_course.h"
#include "../language/texts.h"

namespace cheats {
namespace {

// --- Game addresses (findings/27) --------------------------------------------

// The game manager ("CUberManager"; the scripts' GetGameState, HideHud, ...):
// *kUberGlobal. Its byte +168 holds the pause bits: 0x04 = paused for
// screenshots (frozen, see cheats.h), 0x02 = run one step, 0x10 / 0x20 = the
// game's own pause states (pause menu, sound paused).
constexpr uint32_t kUberGlobal = 0x8259B190;
constexpr uint32_t kUberFlags = 168;
constexpr uint8_t kFlagStep = 0x02, kFlagFrozen = 0x04;
// The stats manager = *(uber + 96); EStatInt id N at +420 + 4 N.
constexpr uint32_t kUberStats = 96;
constexpr uint32_t kStatInts = 420;
constexpr int kStatTotalMojo = 3;        // EStatInt_MojoCount
constexpr int kStatCrashMojo = 4;        // EStatInt_MojoCountCrashUpgrade
constexpr int kStatCrashLevel = 102;     // EStatInt_CrashUpgradeLevel
constexpr int kStatIntCount = 183;
// What Crash's level script waits for: the threshold of the last checked
// "WAIT_CrashMojoUpgradeValue" requirement (sub_822A1458 stores it here; the
// previous one at +4). Stat 4 >= this = the script's next upgrade happens.
constexpr uint32_t kCrashNextPrice = 0x8259B1CC;
// The LAST of those thresholds. Crash's mojo upgrades are ONE objective,
// "CrashUpgrades" in script/objectives/objectives.lua (default.rcf; read
// 2026-10-30 with notes/scratch-tools/dis50.py): 18 x (WAIT_CrashMojoUpgrade-
// Value N, DO_UnlockMove), N = 1,000 3,000 5,500 9,000 12,500 16,500 20,500
// 26,000 31,500 37,500 43,500 49,000 65,000 75,000 90,000 105,000 120,000
// 220,000, then Done. The rest of the "Upgrades: N/32" come from the story
// (levels/L*/objectives DO_UnlockMove): mojo can't buy them. Once stat 4 has
// met this one, his mojo upgrades are all bought.
constexpr int kCrashLastPrice = 220000;
// Front end state "a level is being played, no screen over it" (GameRunning).
constexpr int32_t kFrontEndPlaying = 489;

// Each player's co-op state (ECoOpPlayerState; more_players grew the table
// to 4 in place): 0 not joined, 1 mask, 2 in the game on foot / in a titan,
// 3 entering the mask (findings/26).
constexpr uint32_t kCoOpState = 0x8259B11C;
constexpr uint32_t kStateNotJoined = 0, kStateMask = 1, kStateEnteringMask = 3;

// Where a titan's CUpgradeableBehaviour* is (findings/27 s.13). Every titan's
// behaviour controller is an NPCBaseJackable (Strong, Bear, Captain, ...):
// its set-up (vtable slot 2, sub_821BACC8) looks the behaviour up by its name
// "m_UpgradeableBehaviour" (sub_821043D8) and keeps it at controller +0x140.
// The controller is the actor's +0x1C (kActorController). The actor's own
// +0x180, used first, holds it only for some titans (the Yuktopus); for the
// others it holds other data, so that read is kept only as a second try.
// (Each actor's damageable is found through its update instead: Crash keeps
// the pointer at +0x12C, titans elsewhere.)
constexpr uint32_t kActorController = 0x1C;  // an actor's behaviour controller
constexpr uint32_t kJackableUpgradeable = 0x140;
constexpr uint32_t kActorUpgradeable = 0x180;

// CUpgradeableBehaviour (vtable 0x82032344, constructor sub_82177888).
constexpr uint32_t kUpgradeableVtable = 0x82032344;
constexpr uint32_t kUpgSteps = 56;      // 5 x 16 bytes: mojo price, type, value, done byte (+12)
constexpr uint32_t kUpgMojoStat = 44;   // EStatInt id of its mojo count
constexpr uint32_t kUpgLevelStat = 48;  // EStatInt id of its level (105 = never upgrades)
constexpr uint32_t kUpgStep = 140;      // the step it is on (0-4)
constexpr uint32_t kUpgNextPrice = 144; // that step's price
constexpr int kUpgStepCount = 5;

// CDamageableBehaviour (vtable 0x8202D2E4): floats behind two pointers.
constexpr uint32_t kDamageableVtable = 0x8202D2E4;
constexpr uint32_t kDmgHitpoints = 64, kDmgMaxHitpoints = 68;

// The frame function's call of CTimeManager::GetScale returns here
// (sub_8227C5D8, `bl 0x822FFA40` at 0x8227C698): our once-per-frame moment.
constexpr uint32_t kFrameFunctionScaleReturn = 0x8227C69C;

// The game's "unlocked" lists (cheats.h, UNLOCKS): start, slot count = id
// count (ids 0..count-1), -1 = end.
struct UnlockList {
  const char* name;
  uint32_t address;
  int count;
};
constexpr UnlockList kUnlockLists[] = {
    {"Outfits", 0x825A72A8, 11},
    {"Concept art", 0x825982C8, 12},
    {"Enemy info", 0x825982F8, 20},
    {"Tutorials", 0x825983D0, 34},
};
static_assert(std::size(kUnlockLists) == size_t(UnlockKind::kCount));
constexpr int kSkinCoco = 9;
constexpr uint32_t kCocoUnlockedByte = 0x825AB1C8;  // set by sub_8229F8E8

// --- Guest memory -------------------------------------------------------------

uint8_t* Guest(uint32_t address) {
  return rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(address);
}
uint32_t Read32(uint32_t address) {
  const uint8_t* p = Guest(address);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Write32(uint32_t address, uint32_t value) {
  uint8_t* p = Guest(address);
  p[0] = uint8_t(value >> 24); p[1] = uint8_t(value >> 16);
  p[2] = uint8_t(value >> 8); p[3] = uint8_t(value);
}
float ReadFloat(uint32_t address) {
  const uint32_t bits = Read32(address);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

// Is [address, address + size) committed, readable guest memory? Pointers we
// follow out of objects are checked first: a stray read of an unmapped page
// kills the game (the SDK's fault handler can't recover it).
// Committed pages only: a reserved-only page passed the old protection check
// and crashed Windows (GitHub issue #25; guest_memory.cpp, findings/27 s.12).
bool Readable(uint32_t address, uint32_t size) { return guest_memory::Readable(address, size); }

// The object at `address` if it is readable and has vtable `vtable`, else 0.
uint32_t ObjectWithVtable(uint32_t address, uint32_t vtable, uint32_t size) {
  return address && Readable(address, size) && Read32(address) == vtable ? address : 0;
}

uint32_t StatsManager() {
  const uint32_t uber = Read32(kUberGlobal);
  return uber ? Read32(uber + kUberStats) : 0;
}
int ReadStat(uint32_t stats, int id) {
  return id >= 0 && id < kStatIntCount ? int32_t(Read32(stats + kStatInts + 4 * id)) : 0;
}
void WriteStat(uint32_t stats, int id, int value) {
  if (id >= 0 && id < kStatIntCount) Write32(stats + kStatInts + 4 * id, uint32_t(value));
}

// A titan's name from its level stat id (the EStatInt_*UpgradeLevel names:
// the game's internal names, which aren't always the names players know).
std::string TitanName(int level_stat) {
  switch (level_stat) {
    case 103: return "Battler";
    case 104: return "Crunch (boss)";
    case 105: return "Cortex (boss)";
    case 106: return "Grizzly";
    case 107: return "Parafox";
    case 108: return "Phantom";
    case 109: return "Ratcicle";
    case 110: return "Roller";
    case 111: return "Scorporilla";
    case 112: return "Shellephant";
    case 113: return "Shurtle";
    case 114: return "Sludge";
    case 115: return "Spike";
    case 116: return "Stinky";
    case 117: return "TK";
    case 118: return "Yuktopus";
    case 134: return "Parafox (hero)";
    case 135: return "Phantom (hero)";
    case 136: return "Ratcicle (hero)";
    case 137: return "Shurtle (hero)";
    case 138: return "Sludge (hero)";
    case 139: return "Spike (hero)";
    default: return "Titan";
  }
}

// --- State --------------------------------------------------------------------

struct Requests {
  int level_up[kPlayers] = {};   // how many single level ups are waiting
  bool max_level[kPlayers] = {};
  int add_mojo[kPlayers] = {};
  bool refill[kPlayers] = {};
  bool kill[kPlayers] = {};
  float hurt[kPlayers] = {};  // debug FIFO only: damage through the game's own path
  int combo[kPlayers] = {};   // debug FIFO only: hits on the combo meter (findings/26 s.25)
  bool counter[kPlayers] = {};  // debug FIFO only: show the "counter now" prompt (findings/26 s.27)
  int unlock_move = 0;  // console `cheat unlockmove <id>`: run the level script's DO_UnlockMove (0 = none asked)
  int hud_test = 0;  // debug FIFO only: HUD parts shown on demand (hud_scale::ShowTestParts)
  bool respawn = false;
  // Kill every enemy within this many units of player 1 (0 = none asked).
  float hurt_boss = 0.0f;     // console `cheat hurtboss <amount>` (test of BossShare)
  bool list_enemies = false;  // console `cheat enemies`: log every enemy (ListEnemies)
  float kill_enemies = 0.0f;  // debug FIFO only: respawn every player, as a Crash <-> Coco outfit pick does
  bool free_jack[kPlayers] = {};
  bool unlock[size_t(UnlockKind::kCount)] = {};
  bool step = false;
  // Debug console `goto` (2026-12-15): bodies moved by hand, to be handed to the
  // game's own "actor moved" sub_822E6C90 so they join the zone of their new
  // spot (a long jump left Crash in his old zone: frozen, unloaded around him).
  uint32_t rezone[kPlayers] = {};
};

std::mutex g_mutex;          // guards g_requests and g_snapshot
Requests g_requests;
Snapshot g_snapshot;
std::atomic<bool> g_god{false};
// ONE-HIT KILLS (console "cheat onehit on", 2026-11-08): any damage to a
// character that isn't a player's is lethal. For tests that must get
// through a fight quickly (e.g. to reach what a fight unlocks).
std::atomic<bool> g_one_hit{false};
std::atomic<bool> g_no_ai{false};
std::atomic<bool> g_frozen{false};
std::atomic<float> g_speed{1.0f};
std::atomic<bool> g_hud_hidden{false};
// CHEATS AND ACHIEVEMENTS (2026-10-29; see AchievementsBlocked in cheats.h).
// g_cheated: the Cheats menu was opened (or a cheat used: console / FIFO,
// a spawn) since the last save was loaded or New Game began. g_save_marked:
// the game in progress carries the "made with cheats" mark (the save it was
// loaded from had it, or it was saved while cheats were on).
std::atomic<bool> g_cheated{false};
std::atomic<bool> g_save_marked{false};
void MarkCheated() {
  // ONLINE (S1, notes/online-coop.md s.16.7): the host hears it and tells
  // everyone: no achievements on ANY PC of the session after that.
  net::NoteCheatsUsed();
  if (!g_cheated.exchange(true)) {
    REXLOG_INFO("Cheats: ENABLED: achievements are off until a save is loaded; a save made now "
                "is marked as made with cheats");
    // The message on the game's own bar (achievements.h ShowNotice): shown
    // once a level is played (the bar only exists there).
    achievements::ShowNotice(tr(u"Cheats Enabled"), tr(u"No achievements until a save is loaded"));
  }
}

// Damageables that belonged to a player's character at their last update
// (game thread only). God mode refuses them any loss.
std::set<uint32_t> g_player_damageables;
// Damageables just killed by the cheat -> frames left during which god mode
// leaves them alone (else its refill, the next frame, would undo the kill).
std::map<uint32_t, int> g_killed;
// Actor -> its damageable, from the damageables' per-frame updates (game
// thread only): filled during a frame, handed over at the next frame's start
// (so it never holds actors that are gone).
std::map<uint32_t, uint32_t> g_damageable_filling, g_damageable_of;

// Calls a game function from inside one of our hooks (game's main thread),
// with r3-r6 / f1 set; our hook's registers are put back afterwards. Returns r3.
using GuestFunction = void (*)(PPCContext&, uint8_t*);
uint32_t CallGame(GuestFunction function, PPCContext& ctx, uint8_t* base, uint32_t r3,
                  uint32_t r4 = 0, uint32_t r5 = 0, uint32_t r6 = 0, double f1 = 0.0) {
  const PPCContext saved = ctx;
  ctx.r3.u64 = r3;
  ctx.r4.u64 = r4;
  ctx.r5.u64 = r5;
  ctx.r6.u64 = r6;
  ctx.f1.f64 = f1;
  function(ctx, base);
  const uint32_t result = ctx.r3.u32;
  ctx = saved;
  return result;
}

// Is `actor` one of the players' characters or jacked titans?
bool IsPlayerBody(uint32_t actor) {
  if (!actor) return false;
  for (int p = 0; p < kPlayers; ++p) {
    if (actor == more_players::CharacterOfPlayer(p) || actor == more_players::TitanOfPlayer(p)) {
      return true;
    }
  }
  return false;
}

}  // namespace
}  // namespace cheats

// The game functions we call (generated; __imp__ = the original even when we
// override the name).
extern "C" REX_FUNC(__imp__sub_8227C5A0);  // the game's "respawn the players" (r3 game, r4 player)
extern "C" REX_FUNC(__imp__sub_82177D38);  // CUpgradeableBehaviour: buy the steps its mojo covers
extern "C" REX_FUNC(__imp__sub_821349E0);  // CDamageableBehaviour: change hitpoints by f1
extern "C" REX_FUNC(__imp__sub_822FFA40);  // CTimeManager::GetScale
extern "C" REX_FUNC(__imp__sub_82132F88);  // CDamageableBehaviour::Update (slot 4)
extern "C" REX_FUNC(__imp__sub_822E6C90);  // zone manager: an actor moved (r3 manager, r4 actor)
extern "C" REX_FUNC(sub_821349E0);         // the same, through our god-mode wrapper (FIFO "hurt")
extern "C" REX_FUNC(__imp__sub_821AE998);  // Crash (controller): start the "free jack" power-up (r4 = actor)
extern "C" REX_FUNC(sub_8229F160);         // CActionUnlockMove: "Crash gets this move" (id at event +8)

namespace cheats {
namespace {

// --- The work, on the game's main thread --------------------------------------

// Player p's titan's upgrade object (0 when on foot / none).
uint32_t UpgradeableOf(uint32_t titan) {
  if (!titan) return 0;
  // The controller's pointer, as the game keeps it (every titan).
  if (Readable(titan + kActorController, 4)) {
    const uint32_t controller = Read32(titan + kActorController);
    if (controller && Readable(controller + kJackableUpgradeable, 4)) {
      if (const uint32_t upg = ObjectWithVtable(Read32(controller + kJackableUpgradeable), kUpgradeableVtable, 160)) {
        return upg;
      }
    }
  }
  // Second try: the actor's +0x180 (each read checked by the vtable).
  if (!Readable(titan + kActorUpgradeable, 4)) return 0;
  return ObjectWithVtable(Read32(titan + kActorUpgradeable), kUpgradeableVtable, 160);
}
uint32_t DamageableOf(uint32_t actor) {
  const auto it = g_damageable_of.find(actor);
  return it == g_damageable_of.end() ? 0 : ObjectWithVtable(it->second, kDamageableVtable, 80);
}
// The same for an actor whose damageable never ran an Update (a titan that
// came out of the save straight into the pocket): behaviours lie in their
// actor's own memory and point back at it (+0x1C), so it is looked for there.
// The boss fight there is (0x8259AEF4, a CBossFightBehaviour) and its actor, as the
// game hands it over when it sets the behaviour up (slot 2, sub_82129518 below).
// (Guessed from their places in memory first: a crate next to him passed for him.)
uint32_t g_boss_fight = 0, g_boss_actor = 0;
bool IsBoss(uint32_t actor) {
  return actor && actor == g_boss_actor && Readable(0x8259AEF4, 4) && Read32(0x8259AEF4) == g_boss_fight;
}
uint32_t FindDamageableOf(uint32_t actor) {
  if (!actor) return 0;
  if (const uint32_t known = DamageableOf(actor)) return known;
  for (uint32_t a = actor; a < actor + 0x4000; a += 4) {
    if ((a == actor || (a & 0xFFF) == 0) && !Readable(a, 4)) return 0;
    if (Read32(a) != kDamageableVtable || !Readable(a, 80) || Read32(a + 0x1C) != actor) continue;
    g_damageable_of[actor] = a;
    return a;
  }
  return 0;
}
bool StepDone(uint32_t upg, int step) {
  return *Guest(upg + kUpgSteps + 16 * uint32_t(step) + 12) != 0;
}

uint32_t CoOpState(int p) { return Read32(kCoOpState + 4 * uint32_t(p)); }
bool IsMask(int p) {
  const uint32_t state = CoOpState(p);
  return state == kStateMask || state == kStateEnteringMask;
}

// Player p's body for the cheats: its titan, else its Crash; 0 when the
// player isn't in or rides as a mask (a mask's Crash is hidden: its health
// isn't the player's).
uint32_t BodyOf(int p, uint32_t* titan_out) {
  const uint32_t titan = more_players::TitanOfPlayer(p);
  if (titan_out) *titan_out = titan;
  if (CoOpState(p) == kStateNotJoined || IsMask(p)) return 0;
  return titan ? titan : more_players::CharacterOfPlayer(p);
}

// Fills one player's entry of the snapshot.
PlayerInfo Describe(uint32_t stats, int p) {
  PlayerInfo info;
  if (CoOpState(p) == kStateNotJoined) return info;
  info.present = true;
  if (IsMask(p)) {
    // Upgrades are shared: a mask player's cheats act on Crash's.
    info.mask = true;
    info.name = "Mask";
    info.level = ReadStat(stats, kStatCrashLevel);
    info.mojo = ReadStat(stats, kStatCrashMojo);
    info.next_price = int32_t(Read32(kCrashNextPrice));
    info.mojo_upgrades_done = info.next_price >= kCrashLastPrice && info.mojo >= info.next_price;
    return info;
  }
  uint32_t titan = 0;
  const uint32_t body = BodyOf(p, &titan);
  if (!body) return info;
  info.titan = titan != 0;
  if (const uint32_t upg = titan ? UpgradeableOf(titan) : 0) {
    const int level_stat = int32_t(Read32(upg + kUpgLevelStat));
    const int step = std::clamp(int32_t(Read32(upg + kUpgStep)), 0, kUpgStepCount - 1);
    info.name = TitanName(level_stat);
    info.level = ReadStat(stats, level_stat);
    info.max_level = kUpgStepCount;
    info.mojo = ReadStat(stats, int32_t(Read32(upg + kUpgMojoStat)));
    info.fully_upgraded = StepDone(upg, step);
    info.next_price = info.fully_upgraded ? 0 : int32_t(Read32(upg + kUpgNextPrice));
  } else if (titan) {
    info.name = "Titan (no upgrades)";
  } else {
    info.name = "on foot";  // (no character name: players look different, findings/27)
    info.level = ReadStat(stats, kStatCrashLevel);
    info.mojo = ReadStat(stats, kStatCrashMojo);
    info.next_price = int32_t(Read32(kCrashNextPrice));
    info.mojo_upgrades_done = info.next_price >= kCrashLastPrice && info.mojo >= info.next_price;
  }
  if (const uint32_t dmg = DamageableOf(body)) {
    const uint32_t hp = Read32(dmg + kDmgHitpoints), max = Read32(dmg + kDmgMaxHitpoints);
    if (Readable(hp, 4) && Readable(max, 4)) {
      info.hitpoints = ReadFloat(hp);
      info.max_hitpoints = ReadFloat(max);
    }
  }
  return info;
}

// One titan level up: its mojo stat topped up to the next price, then the
// game's own routine buys the step (show = the upgrade screen, as after a
// pickup). Returns false when there's nothing left to buy.
bool LevelUpTitan(PPCContext& ctx, uint8_t* base, uint32_t stats, uint32_t titan, bool show) {
  const uint32_t upg = UpgradeableOf(titan);
  if (!upg) return false;
  const int step = std::clamp(int32_t(Read32(upg + kUpgStep)), 0, kUpgStepCount - 1);
  if (StepDone(upg, step)) return false;
  const int mojo_stat = int32_t(Read32(upg + kUpgMojoStat));
  const int price = int32_t(Read32(upg + kUpgNextPrice));
  const int have = ReadStat(stats, mojo_stat);
  if (have < price) {
    WriteStat(stats, mojo_stat, price);
    WriteStat(stats, kStatTotalMojo, ReadStat(stats, kStatTotalMojo) + (price - have));
  }
  CallGame(__imp__sub_82177D38, ctx, base, upg, titan, 0, show ? 1 : 0);
  return true;
}

// Crash: stat 4 up to what his level script waits for (it does the rest).
// Returns false when the script waits for nothing new (already there).
bool LevelUpCrash(uint32_t stats) {
  const int price = int32_t(Read32(kCrashNextPrice));
  const int have = ReadStat(stats, kStatCrashMojo);
  if (price <= 0 || have >= price) return false;
  WriteStat(stats, kStatCrashMojo, price);
  WriteStat(stats, kStatTotalMojo, ReadStat(stats, kStatTotalMojo) + (price - have));
  return true;
}

// Mojo as if picked up: the body's own count (Crash's or the titan's) and
// the total; for a titan its upgrade check runs like after a pickup.
void AddMojo(PPCContext& ctx, uint8_t* base, uint32_t stats, uint32_t titan, int amount) {
  WriteStat(stats, kStatTotalMojo, ReadStat(stats, kStatTotalMojo) + amount);
  if (const uint32_t upg = UpgradeableOf(titan)) {
    const int mojo_stat = int32_t(Read32(upg + kUpgMojoStat));
    WriteStat(stats, mojo_stat, ReadStat(stats, mojo_stat) + amount);
    CallGame(__imp__sub_82177D38, ctx, base, upg, titan, 0, 1);
  } else if (!titan) {
    WriteStat(stats, kStatCrashMojo, ReadStat(stats, kStatCrashMojo) + amount);
  }
}

void RefillDamageable(PPCContext& ctx, uint8_t* base, uint32_t dmg) {
  const uint32_t hp = Read32(dmg + kDmgHitpoints), max = Read32(dmg + kDmgMaxHitpoints);
  if (!Readable(hp, 4) || !Readable(max, 4)) return;
  const float missing = ReadFloat(max) - ReadFloat(hp);
  if (missing > 0.0f) {
    CallGame(__imp__sub_821349E0, ctx, base, dmg, 0, 0, 0, double(missing));
  }
}
void Refill(PPCContext& ctx, uint8_t* base, uint32_t body) {
  if (const uint32_t dmg = DamageableOf(body)) RefillDamageable(ctx, base, dmg);
}

// KILL: hitpoints to 0 through the damage function's original (god mode's
// wrapper doesn't see it); the game does the rest as for any death. Tested
// 2026-10-05: on foot Crash plays his death, the screen fades, he comes back
// at the checkpoint with full health; in a titan the titan dies the game's way
// (it collapses, Crash is thrown out, mojo drops) and Crash goes on on foot (a
// second kill then kills him). God mode keeps its hands off for 3 s.
// KILL ENEMIES (2026-11-08, for tests that must get past a fight): every
// damageable character the game updated last frame (g_damageable_of) that
// isn't a player's body, within `range` units of player 1, loses all its
// hitpoints the same way as Kill below; the game then runs its own deaths
// (and whatever a cleared fight starts: cutscenes, doors). Position = the
// actor's world matrix (actor +44), row 3 (+48), like the console's `pos`.
void KillEnemies(PPCContext& ctx, uint8_t* base, float range) {
  uint32_t me = more_players::TitanOfPlayer(0);
  if (!me) me = more_players::CharacterOfPlayer(0);
  const uint32_t my_matrix = me ? Read32(me + 44) : 0;
  if (!my_matrix || !Readable(my_matrix + 48, 12)) {
    REXLOG_INFO("Cheats: kill enemies: player 1 has no position");
    return;
  }
  float at[3];
  for (int i = 0; i < 3; ++i) at[i] = ReadFloat(my_matrix + 48 + 4 * i);
  int killed = 0;
  for (const auto& [actor, dmg] : g_damageable_of) {
    if (IsPlayerBody(actor)) continue;
    const uint32_t matrix = Read32(actor + 44);
    if (!matrix || !Readable(matrix + 48, 12)) continue;
    float d2 = 0.0f;
    for (int i = 0; i < 3; ++i) {
      const float d = ReadFloat(matrix + 48 + 4 * i) - at[i];
      d2 += d * d;
    }
    if (d2 > range * range) continue;
    const uint32_t hp = Read32(dmg + kDmgHitpoints), max = Read32(dmg + kDmgMaxHitpoints);
    if (!Readable(hp, 4) || !Readable(max, 4) || ReadFloat(hp) <= 0.0f) continue;
    CallGame(__imp__sub_821349E0, ctx, base, dmg, 0, 0, 0,
             -double(ReadFloat(hp) + ReadFloat(max) + 1.0f));
    ++killed;
  }
  REXLOG_INFO("Cheats: killed {} enemies within {:.0f} units of player 1", killed, range);
}

// LIST ENEMIES (console `cheat enemies`, 2026-12-19, for tests that need to
// walk up to a titan): every damageable character of the last frame that
// isn't a player's body, its actor, position and hitpoints, into the log.
void ListEnemies() {
  int n = 0;
  for (const auto& [actor, dmg] : g_damageable_of) {
    if (IsPlayerBody(actor)) continue;
    const uint32_t matrix = Read32(actor + 44);
    if (!matrix || !Readable(matrix + 48, 12)) continue;
    const uint32_t hp = Read32(dmg + kDmgHitpoints), max = Read32(dmg + kDmgMaxHitpoints);
    const bool health = Readable(hp, 4) && Readable(max, 4);
    REXLOG_INFO("Cheats: enemy actor {:08X} at ({:.1f} {:.1f} {:.1f}) health {:.1f}/{:.1f}", actor,
                ReadFloat(matrix + 48), ReadFloat(matrix + 52), ReadFloat(matrix + 56),
                health ? ReadFloat(hp) : 0.0f, health ? ReadFloat(max) : 0.0f);
    ++n;
  }
  REXLOG_INFO("Cheats: {} enemies listed", n);
}

void Kill(PPCContext& ctx, uint8_t* base, int p, uint32_t body, bool titan) {
  const uint32_t dmg = DamageableOf(body);
  if (!dmg) {
    REXLOG_INFO("Cheats: player {} kill: no health found", p + 1);
    return;
  }
  const uint32_t hp = Read32(dmg + kDmgHitpoints), max = Read32(dmg + kDmgMaxHitpoints);
  if (!Readable(hp, 4) || !Readable(max, 4)) return;
  g_killed[dmg] = 180;
  CallGame(__imp__sub_821349E0, ctx, base, dmg, 0, 0, 0,
           -double(ReadFloat(hp) + ReadFloat(max) + 1.0f));
  REXLOG_INFO("Cheats: player {} killed ({})", p + 1, titan ? "their titan" : "on foot");
}

// FREE JACK: the game's power-up (the "Free jack" pickup, c_freeJack): the
// player may jack a titan without beating it first. The pickup (Crash's
// message handler sub_821ACAD8, at 0x821ACF30) calls sub_821AE998(Crash's
// controller, actor): it starts the HLFreeJack effect and sets the timer at
// controller +304 to ~2e31 s, i.e. until a jack uses it up (sub_821AEA70 ends
// it). The controller is the actor's +0x1C (kActorController, above), class
// "Crash" (vtable 0x82035294).
constexpr uint32_t kCrashControllerVtable = 0x82035294;
void GiveFreeJack(PPCContext& ctx, uint8_t* base, int p, uint32_t titan) {
  const uint32_t crash = more_players::CharacterOfPlayer(p);
  if (titan || !crash || CoOpState(p) != 2 || !Readable(crash + kActorController, 4)) {
    REXLOG_INFO("Cheats: player {} free jack: only on foot", p + 1);
    return;
  }
  const uint32_t controller = ObjectWithVtable(Read32(crash + kActorController), kCrashControllerVtable, 320);
  if (!controller) {
    REXLOG_INFO("Cheats: player {} free jack: no Crash controller found", p + 1);
    return;
  }
  CallGame(__imp__sub_821AE998, ctx, base, controller, crash);
  REXLOG_INFO("Cheats: player {} free jack on", p + 1);
}

// Crash's "max level": one level up per frame until his script stops asking
// for more (its next requirement appears a frame or more after the last).
// The chain gives up after kCrashMaxPatience seconds without an upgrade,
// counted in REAL time and only while the level is plainly played (front end
// 489): a "Level Up!" screen (state 839) or the pause menu holds the count.
// WHY (2026-10-30 playtest, "max level softlocks"): it counted 600 GAME
// FRAMES = 10 s at 60 fps but 3.3 s at 180, so a Level Up screen left open
// a few seconds ended the chain early. The next threshold could then be far
// away (120,000 -> 220,000), and the HUD's mojo counter stops at 100,000:
// mojo seemed not to count any more, with "Upgrades: 18/32" on screen.
constexpr double kCrashMaxPatience = 10.0;
double g_crash_max_left[kPlayers] = {};  // seconds; 0 = no chain running
std::chrono::steady_clock::time_point g_last_tick;

// Is id in the list (the game's own tests, e.g. sub_8229F858)?
bool InUnlockList(const UnlockList& list, int id) {
  for (int i = 0; i < list.count; ++i) {
    const uint32_t v = Read32(list.address + 4 * i);
    if (v == 0xFFFFFFFFu) return false;
    if (v == uint32_t(id)) return true;
  }
  return false;
}
int UnlockedCount(const UnlockList& list) {
  int n = 0;
  for (int id = 0; id < list.count; ++id) n += InUnlockList(list, id) ? 1 : 0;
  return n;
}
// Every missing id into the first free slot, like the game's DO_Unlock*
// actions do one at a time. Returns how many were added.
int UnlockEverything(const UnlockList& list) {
  int added = 0;
  for (int id = 0; id < list.count; ++id) {
    if (InUnlockList(list, id)) continue;
    for (int i = 0; i < list.count; ++i) {
      if (Read32(list.address + 4 * i) == 0xFFFFFFFFu) {
        Write32(list.address + 4 * i, uint32_t(id));
        ++added;
        break;
      }
    }
  }
  return added;
}

// Once per game frame (see the GetScale hook below).
void Tick(PPCContext& ctx, uint8_t* base) {
  const uint32_t uber = Read32(kUberGlobal);
  if (!uber) return;
  // Last frame's damageable updates -> who has which. A frame without any
  // (the game paused, e.g. behind a "Level Up!" screen) keeps the last list.
  if (!g_damageable_filling.empty()) {
    g_damageable_of.swap(g_damageable_filling);
    g_damageable_filling.clear();
  }

  // Freeze: keep the game's bit in step with our switch.
  uint8_t& flags = *Guest(uber + kUberFlags);
  const bool frozen = g_frozen.load();
  if (bool(flags & kFlagFrozen) != frozen) {
    flags = frozen ? (flags | kFlagFrozen) : (flags & ~(kFlagFrozen | kFlagStep));
  }

  Requests requests;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    requests = g_requests;
    g_requests = Requests{};
  }
  const bool in_level = more_players::InPlay();
  const uint32_t stats = StatsManager();
  // Real time since the last tick (the max level chain's patience).
  const auto now = std::chrono::steady_clock::now();
  const double tick_seconds =
      g_last_tick.time_since_epoch().count() == 0
          ? 0.0
          : std::min(0.25, std::chrono::duration<double>(now - g_last_tick).count());
  g_last_tick = now;
  const bool plain_play = fight_tree::CurrentFrontEnd().state == kFrontEndPlaying;

  if (requests.step && frozen) flags |= kFlagStep;

  // Bodies the console's goto moved: re-zoned the game's way (zone manager =
  // game object +100, as more_players' KeepRiderInHostZone does).
  for (uint32_t actor : requests.rezone) {
    const uint32_t manager = actor ? Read32(uber + 100) : 0;
    if (!manager) continue;
    const uint32_t before = Read32(actor + 40);
    CallGame(__imp__sub_822E6C90, ctx, base, manager, actor);
    REXLOG_INFO("Cheats: actor {:08X} re-zoned after a goto: zone {:08X} -> {:08X}", actor, before,
                Read32(actor + 40));
  }

  if (in_level && stats) {
    for (int p = 0; p < kPlayers; ++p) {
      if (CoOpState(p) == kStateNotJoined) {
        g_crash_max_left[p] = 0;
        continue;
      }
      // A mask has no body: its level cheats go to Crash's (shared) upgrades.
      uint32_t titan = 0;
      const uint32_t body = BodyOf(p, &titan);
      if (!body) titan = 0;
      if (requests.add_mojo[p] > 0) {
        AddMojo(ctx, base, stats, titan, requests.add_mojo[p]);
        REXLOG_INFO("Cheats: player {} +{} mojo", p + 1, requests.add_mojo[p]);
      }
      for (int i = 0; i < requests.level_up[p]; ++i) {
        const bool done = titan ? LevelUpTitan(ctx, base, stats, titan, true) : LevelUpCrash(stats);
        REXLOG_INFO("Cheats: player {} level up ({}): {}", p + 1, titan ? "titan" : "Crash",
                    done ? "done" : "nothing left to buy");
      }
      if (requests.max_level[p]) {
        if (titan) {
          int bought = 0;
          // Every step but the last bought silently, the last one shown.
          while (bought < kUpgStepCount && LevelUpTitan(ctx, base, stats, titan, false)) ++bought;
          REXLOG_INFO("Cheats: player {} titan max level: {} steps bought", p + 1, bought);
        } else {
          g_crash_max_left[p] = kCrashMaxPatience;  // renewed by each upgrade
          REXLOG_INFO("Cheats: player {} Crash max level: started", p + 1);
        }
      }
      // Crash's chain: top up each new threshold as his script posts it (the
      // next one comes once the player closed the last "Level Up!" screen).
      // Ends when his mojo upgrades are all bought, kCrashMaxPatience seconds
      // of play after the last upgrade, or when he jacks a titan.
      if (g_crash_max_left[p] > 0) {
        if (plain_play) g_crash_max_left[p] -= tick_seconds;
        if (titan) {
          g_crash_max_left[p] = 0;
        } else if (LevelUpCrash(stats)) {
          g_crash_max_left[p] = kCrashMaxPatience;
          REXLOG_INFO("Cheats: player {} Crash max level: one more upgrade (next at {})", p + 1,
                      int32_t(Read32(kCrashNextPrice)));
        } else if (int32_t(Read32(kCrashNextPrice)) >= kCrashLastPrice &&
                   ReadStat(stats, kStatCrashMojo) >= kCrashLastPrice) {
          g_crash_max_left[p] = 0;
          REXLOG_INFO("Cheats: player {} Crash max level: every mojo upgrade bought; "
                      "the rest come with the story", p + 1);
        } else if (g_crash_max_left[p] <= 0) {
          g_crash_max_left[p] = 0;
          REXLOG_INFO("Cheats: player {} Crash max level: stopped ({:.0f} s of play without a new "
                      "upgrade; next at {}, mojo {})", p + 1, kCrashMaxPatience,
                      int32_t(Read32(kCrashNextPrice)), ReadStat(stats, kStatCrashMojo));
        }
      }
      if (requests.refill[p] && body) Refill(ctx, base, body);
      if (requests.kill[p] && body) Kill(ctx, base, p, body, titan != 0);
      if (requests.free_jack[p]) GiveFreeJack(ctx, base, p, titan);
      for (int i = 0; i < requests.combo[p]; ++i) more_players_frontend::AddComboHit(ctx, base, p);
      if (requests.counter[p]) more_players_frontend::ShowCounterPrompt(ctx, base, p);
      if (requests.hurt[p] > 0.0f && body) {
        if (const uint32_t dmg = DamageableOf(body)) {
          CallGame(sub_821349E0, ctx, base, dmg, 0, 0, 0, -double(requests.hurt[p]));
          REXLOG_INFO("Cheats: player {} hurt by {:.0f} (test)", p + 1, requests.hurt[p]);
        }
      }
    }
  }
  // THE GAME'S OWN "NEW MOVE" EVENT, for tests (CActionUnlockMove, slot 2 =
  // sub_8229F160): what a level's DO_UnlockMove runs when Crash gets a combo
  // (8-17), a strength upgrade (18) or one of the upgrades that every player's
  // Crash is told about (19-32). It reads one field of its event: the id at +8.
  if (requests.unlock_move && in_level) {
    static const uint32_t event = rex::system::kernel_memory()->SystemHeapAlloc(32);
    Write32(event + 8, uint32_t(requests.unlock_move));
    REXLOG_INFO("Cheats: unlock move {} (test)", requests.unlock_move);
    CallGame(sub_8229F160, ctx, base, event);
  }
  for (size_t k = 0; k < size_t(UnlockKind::kCount); ++k) {
    if (!requests.unlock[k] || !in_level) continue;
    const UnlockList& list = kUnlockLists[k];
    const int added = UnlockEverything(list);
    if (k == size_t(UnlockKind::kOutfits) && InUnlockList(list, kSkinCoco)) {
      *Guest(kCocoUnlockedByte) = 1;
    }
    REXLOG_INFO("Cheats: unlocked all {} ({} added, {}/{} now)", list.name, added,
                UnlockedCount(list), list.count);
  }
  if (requests.hud_test && in_level) hud_scale::ShowTestParts(ctx, base, requests.hud_test);
  if (requests.respawn && in_level) {
    // The outfit chest's Crash <-> Coco path (players/outfits.cpp): every player rebuilt.
    CallGame(__imp__sub_8227C5A0, ctx, base, Read32(0x8259B190), 0);
    REXLOG_INFO("Cheats: players respawned (test)");
  }

  if (requests.kill_enemies > 0.0f && in_level) KillEnemies(ctx, base, requests.kill_enemies);
  if (requests.list_enemies && in_level) ListEnemies();
  if (requests.hurt_boss > 0.0f && in_level) {
    for (const auto& [actor, dmg] : g_damageable_of) {
      if (!IsBoss(actor) || !DamageableOf(actor)) continue;
      const uint32_t hp = Read32(dmg + kDmgHitpoints);
      const float before = ReadFloat(hp);
      CallGame(sub_821349E0, ctx, base, dmg, 0, 0, 0, -double(requests.hurt_boss));
      REXLOG_INFO("Cheats: the boss hit for {:.1f}: {:.1f} -> {:.1f} (test)", requests.hurt_boss, before, ReadFloat(hp));
      break;
    }
  }

  for (auto it = g_killed.begin(); it != g_killed.end();) {
    it = --it->second <= 0 ? g_killed.erase(it) : std::next(it);
  }

  // The test course's own objects (world/test_course.h): on GAME time when
  // the fixed step is on (online sessions, exact runs: every PC places them
  // on the same frame), else real time.
  {
    float p1[3];
    bool have_p1 = false;
    if (const uint32_t actor = in_level ? more_players::CharacterOfPlayer(0) : 0) {
      if (const uint32_t matrix = Read32(actor + 44)) {
        for (int k = 0; k < 3; ++k) {
          const uint32_t w = Read32(matrix + 48 + 4 * uint32_t(k));
          std::memcpy(&p1[k], &w, 4);
        }
        have_p1 = true;
      }
    }
    const double frame_seconds = fixed_step::Active() && fixed_step::Fps() > 0 ? 1.0 / fixed_step::Fps()
                                                                               : tick_seconds;
    test_course::Tick(in_level && have_p1, frame_seconds, have_p1 ? p1 : nullptr);
  }

  // Spawns waiting (spawn.h).
  spawn::Tick(ctx, base, in_level);

  // The menu's copy.
  Snapshot snapshot;
  snapshot.in_level = in_level;
  if (stats) {
    snapshot.total_mojo = ReadStat(stats, kStatTotalMojo);
    if (in_level) {
      for (int p = 0; p < kPlayers; ++p) snapshot.players[p] = Describe(stats, p);
    }
  }
  snapshot.hud_hidden = g_hud_hidden.load();
  if (in_level) {
    for (size_t k = 0; k < size_t(UnlockKind::kCount); ++k) {
      snapshot.unlocked[k] = UnlockedCount(kUnlockLists[k]);
      snapshot.unlock_total[k] = kUnlockLists[k].count;
    }
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  g_snapshot = std::move(snapshot);
}

}  // namespace

// --- API ----------------------------------------------------------------------

Snapshot GetSnapshot() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_snapshot;
}
void RequestLevelUp(int player) {
  MarkCheated();
  std::lock_guard<std::mutex> lock(g_mutex);
  if (player >= 0 && player < kPlayers) ++g_requests.level_up[player];
}
void RequestMaxLevel(int player) {
  MarkCheated();
  std::lock_guard<std::mutex> lock(g_mutex);
  if (player >= 0 && player < kPlayers) g_requests.max_level[player] = true;
}
void RequestAddMojo(int player, int amount) {
  MarkCheated();
  std::lock_guard<std::mutex> lock(g_mutex);
  if (player >= 0 && player < kPlayers) g_requests.add_mojo[player] += amount;
}
void RequestKill(int player) {
  MarkCheated();
  std::lock_guard<std::mutex> lock(g_mutex);
  if (player >= 0 && player < kPlayers) g_requests.kill[player] = true;
}
void RequestRezone(uint32_t actor) {  // no MarkCheated: a test tool, like goto itself
  std::lock_guard<std::mutex> lock(g_mutex);
  for (uint32_t& slot : g_requests.rezone) {
    if (slot == actor) return;
    if (!slot) { slot = actor; return; }
  }
}
void RequestKillEnemies(float range) {
  MarkCheated();
  std::lock_guard<std::mutex> lock(g_mutex);
  g_requests.kill_enemies = range > 0.0f ? range : 60.0f;
}
bool PlayerHealth(int player, float& hitpoints, float& max_hitpoints) {
  if (player < 0 || player >= kPlayers) return false;
  const uint32_t body = BodyOf(player, nullptr);
  const uint32_t dmg = body ? DamageableOf(body) : 0;
  if (!dmg) return false;
  const uint32_t hp = Read32(dmg + kDmgHitpoints), max = Read32(dmg + kDmgMaxHitpoints);
  if (!Readable(hp, 4) || !Readable(max, 4)) return false;
  hitpoints = ReadFloat(hp);
  max_hitpoints = ReadFloat(max);
  return std::isfinite(hitpoints) && std::isfinite(max_hitpoints);
}

bool ActorHealth(uint32_t actor, float& hitpoints, float& max_hitpoints) {
  const uint32_t dmg = FindDamageableOf(actor);
  if (!dmg) return false;
  const uint32_t hp = Read32(dmg + kDmgHitpoints), max = Read32(dmg + kDmgMaxHitpoints);
  if (!Readable(hp, 4) || !Readable(max, 4)) return false;
  hitpoints = ReadFloat(hp);
  max_hitpoints = ReadFloat(max);
  return std::isfinite(hitpoints) && std::isfinite(max_hitpoints);
}

void SetPocketedHealth(uint32_t actor, float hitpoints) {
  float now = 0.0f, max = 0.0f;
  if (!ActorHealth(actor, now, max)) return;
  const float target = std::clamp(hitpoints, 1.0f, std::max(1.0f, max));
  uint32_t word;
  std::memcpy(&word, &target, 4);
  Write32(Read32(FindDamageableOf(actor) + kDmgHitpoints), word);
}

void SetPlayerHealthFromNetwork(PPCContext& ctx, uint8_t* base, int player, float hitpoints) {
  float now = 0.0f, max = 0.0f;
  if (!PlayerHealth(player, now, max)) return;
  const float target = std::clamp(hitpoints, 0.0f, max);
  const float delta = target - now;
  if (std::fabs(delta) < 0.05f) return;
  const uint32_t dmg = DamageableOf(BodyOf(player, nullptr));
  // The original routine, NOT our sub_821349E0 wrapper: the wrapper drops
  // every loss of a remote player online (their own PC decides their health;
  // this IS that decision arriving).
  const PPCContext saved = ctx;
  ctx.r3.u64 = dmg;
  ctx.f1.f64 = double(delta);
  __imp__sub_821349E0(ctx, base);
  ctx = saved;
}

void RequestRefillHealth(int player) {
  MarkCheated();
  std::lock_guard<std::mutex> lock(g_mutex);
  if (player >= 0 && player < kPlayers) g_requests.refill[player] = true;
}
void SetHudHidden(bool hidden) {
  g_hud_hidden = hidden;
  REXLOG_INFO("Cheats: HUD {}", hidden ? "hidden" : "shown");
}
bool HudHidden() { return g_hud_hidden.load(); }
bool AchievementsBlocked() { return g_cheated.load() || g_save_marked.load() || net::SessionCheatsUsed(); }
const char* BlockReason() {
  if (net::SessionCheatsUsed()) return "a player in this online session used a cheat";
  if (g_save_marked.load()) return "this game was saved with cheats on";
  if (g_cheated.load()) return "cheats were used (until a save is loaded)";
  return "";
}
bool SaveMarked() { return g_save_marked.load(); }
void NoteProgressCheat() { MarkCheated(); }
void NoteCheatsUsed() { MarkCheated(); }

// A switch that's still on keeps cheating after a load (god mode carried
// into the loaded game...): then the load doesn't clear the session.
bool AnySwitchOn() {
  // (A hidden HUD isn't one: it changes nothing in the game, and F2 hides it
  // without any cheat, ui/hud_hide.h.)
  return g_god.load() || g_no_ai.load() || g_frozen.load() ||
         std::fabs(g_speed.load() - 1.0f) > 1e-4f || free_camera::Enabled() || cheat_menu::IsOpen();
}
void OnGameStarted(bool from_marked_save, int save_number) {
  g_save_marked = from_marked_save;
  const bool keep = g_cheated.load() && AnySwitchOn();
  if (g_cheated.load() && !keep) {
    g_cheated = false;
    achievements::DropWaitingNotices();  // a "Cheats Enabled" not shown yet is no longer true
    REXLOG_INFO("Cheats: session cleared by {}: achievements count again{}",
                save_number > 0 ? fmt::format("loading save {}", save_number) : std::string("New Game"),
                from_marked_save ? " (BUT this save was made with cheats)" : "");
  } else if (keep) {
    REXLOG_INFO("Cheats: still ENABLED after {}: a cheat switch is on or the Cheats menu is open",
                save_number > 0 ? fmt::format("loading save {}", save_number) : std::string("New Game"));
  }
  if (from_marked_save) {
    REXLOG_INFO("Cheats: save {} was MADE WITH CHEATS: no achievements while playing it", save_number);
    achievements::ShowNotice(tr(u"Save Made With Cheats"), tr(u"No achievements while playing this save"));
  }
}
void OnSaveWritten(bool marked) {
  if (marked && !g_save_marked.exchange(true)) {
    REXLOG_INFO("Cheats: this save is marked as made with cheats");
  }
}
void RequestFreeJack(int player) {
  MarkCheated();
  std::lock_guard<std::mutex> lock(g_mutex);
  if (player >= 0 && player < kPlayers) g_requests.free_jack[player] = true;
}
const char* UnlockName(UnlockKind kind) {
  return size_t(kind) < size_t(UnlockKind::kCount) ? kUnlockLists[size_t(kind)].name : "?";
}
void RequestUnlockAll(UnlockKind kind) {
  if (size_t(kind) >= size_t(UnlockKind::kCount)) return;
  MarkCheated();
  std::lock_guard<std::mutex> lock(g_mutex);
  g_requests.unlock[size_t(kind)] = true;
}
void RequestStepFrame() {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_requests.step = true;
}
void SetGodMode(bool on) {
  if (on) MarkCheated();
  g_god = on;
  REXLOG_INFO("Cheats: god mode {}", on ? "on" : "off");
}
bool GodMode() { return g_god.load(); }
void SetNoAi(bool on) {
  g_no_ai = on;
  REXLOG_INFO("Cheats: enemy AI {}", on ? "off" : "on");
}
bool NoAi() { return g_no_ai.load(); }
void SetGameSpeed(float speed) { g_speed = std::clamp(speed, 0.1f, 4.0f); }
float GameSpeed() { return g_speed.load(); }
void SetFrozen(bool on) {
  g_frozen = on;
  REXLOG_INFO("Cheats: game {}", on ? "frozen" : "running");
}
bool Frozen() { return g_frozen.load(); }

bool DebugCommand(std::string_view command) {
  const std::string_view original = command;
  // ONLINE: cheats only where the HOST allows them (setting online_allow_cheats).
  if (!net::CheatsAllowed() && command.substr(0, 4) != "info") {
    REXLOG_WARN("Cheats: refused \"{}\": the host of this online session doesn't allow cheats", original);
    return true;  // (known command, refused: no "unknown" line)
  }
  // Words: verb, then up to two arguments.
  std::string_view words[3];
  int count = 0;
  while (!command.empty() && count < 3) {
    const size_t start = command.find_first_not_of(' ');
    if (start == std::string_view::npos) break;
    command.remove_prefix(start);
    const size_t end = std::min(command.find(' '), command.size());
    words[count++] = command.substr(0, end);
    command.remove_prefix(end);
  }
  if (!count) return false;
  const std::string_view verb = words[0];
  // A cheat from the console / FIFO is a cheat like the menu's (a test of a
  // look-only switch included): achievements off, the next save marked.
  if (verb != "info") MarkCheated();
  const bool on = words[1] == "on";
  const int player = count > 1 ? std::atoi(std::string(words[1]).c_str()) - 1 : 0;
  const bool player_ok = player >= 0 && player < kPlayers;
  if (verb == "god") SetGodMode(on);
  else if (verb == "onehit") g_one_hit.store(on);
  else if (verb == "noai") SetNoAi(on);
  else if (verb == "freeze") SetFrozen(on);
  else if (verb == "step") RequestStepFrame();
  else if (verb == "speed" && count > 1) SetGameSpeed(std::strtof(std::string(words[1]).c_str(), nullptr));
  else if (verb == "hud") SetHudHidden(!on);
  else if (verb == "levelup" && player_ok) RequestLevelUp(player);
  else if (verb == "maxlevel" && player_ok) RequestMaxLevel(player);
  else if (verb == "mojo" && player_ok && count > 2) {
    RequestAddMojo(player, std::atoi(std::string(words[2]).c_str()));
  } else if (verb == "refill" && player_ok) RequestRefillHealth(player);
  else if (verb == "freejack" && player_ok) RequestFreeJack(player);
  else if (verb == "kill" && player_ok) RequestKill(player);
  else if (verb == "hurtboss" && count > 1) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_requests.hurt_boss = std::strtof(std::string(words[1]).c_str(), nullptr);
  }
  else if (verb == "enemies") {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_requests.list_enemies = true;
  }
  else if (verb == "killenemies") {
    RequestKillEnemies(count > 1 ? std::strtof(std::string(words[1]).c_str(), nullptr) : 60.0f);
  }
  else if (verb == "unlock" && count > 1) {
    const std::string_view what = words[1];
    const bool all = what == "all";
    bool known = all;
    if (all || what == "outfits") { RequestUnlockAll(UnlockKind::kOutfits); known = true; }
    if (all || what == "art") { RequestUnlockAll(UnlockKind::kConceptArt); known = true; }
    if (all || what == "enemies") { RequestUnlockAll(UnlockKind::kEnemyInfo); known = true; }
    if (all || what == "tutorials") { RequestUnlockAll(UnlockKind::kTutorials); known = true; }
    if (!known) return false;
  }
  else if (verb == "unlockmove" && count > 1) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_requests.unlock_move = std::atoi(std::string(words[1]).c_str());
  }
  else if (verb == "hurt" && player_ok && count > 2) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_requests.hurt[player] += std::strtof(std::string(words[2]).c_str(), nullptr);
  }
  else if (verb == "combo" && player_ok) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_requests.combo[player] += count > 2 ? std::atoi(std::string(words[2]).c_str()) : 1;
  }
  else if (verb == "counter" && player_ok) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_requests.counter[player] = true;
  }
  else if (verb == "hudtest" && count > 1) {
    const std::string_view what = words[1];
    int bits = what == "counter" ? hud_scale::kTestCounter
             : what == "timer" ? hud_scale::kTestTimer
             : what == "announce" ? hud_scale::kTestAnnouncement
             : what == "all" ? hud_scale::kTestCounter | hud_scale::kTestTimer | hud_scale::kTestAnnouncement : 0;
    if (!bits) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_requests.hud_test |= bits;
  }
  else if (verb == "respawn") {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_requests.respawn = true;
  }
  else if (verb == "freecam") free_camera::SetEnabled(on);
  else if (verb == "freecam_keys") free_camera::SetKeysMoveCamera(on);
  else if (verb == "freecam_reset") free_camera::ResetToGameCamera();
  else if (verb == "freecam_face") {
    // freecam_face <actor hex | last> [distance 3] [height 2] [look height = height]:
    // a close-up of an actor (negative distance = from behind).
    std::istringstream words(std::string(original.substr(original.find("freecam_face") + 12)));
    std::string who;
    float distance = 3.0f, height = 2.0f, look_height = -1e9f;
    words >> who >> distance >> height >> look_height;
    if (look_height < -1e8f) look_height = height;
    const uint32_t actor = who == "last" ? spawn::LastSpawned() : uint32_t(std::strtoul(who.c_str(), nullptr, 16));
    if (!free_camera::PlaceFacing(actor, distance, height, look_height)) return false;
  }
  else if (verb == "platform") {
    // platform <actor hex | last> <NEXT_WAIT_POINT | PAUSE | CONTINUE | ...> (spawn.h)
    std::istringstream words(std::string(original.substr(original.find("platform") + 8)));
    std::string who, name;
    words >> who >> name;
    const uint32_t actor = who == "last" ? spawn::LastSpawned() : uint32_t(std::strtoul(who.c_str(), nullptr, 16));
    if (!actor || name.empty()) return false;
    spawn::SendPlatformMessage(actor, name);
    return true;
  }
  else if (verb == "path") {
    // path <actor hex | last> <type> <speed> <wait> <duration> <x y z> <x y z> ... (spawn.h MakePath, speed kind 0)
    std::istringstream words(std::string(original.substr(original.find("path") + 4)));
    std::string name;
    int type = 1, wait = 0;
    float speed = 2.0f, duration = 0.0f;
    words >> name >> type >> speed >> wait >> duration;
    std::vector<std::array<float, 3>> points;
    std::array<float, 3> p;
    while (words >> p[0] >> p[1] >> p[2]) points.push_back(p);
    const uint32_t actor = name == "last" ? spawn::LastSpawned() : uint32_t(std::strtoul(name.c_str(), nullptr, 16));
    if (!actor || points.empty()) return false;
    spawn::MakePath(actor, points, type, 0, speed, wait, duration);
    return true;
  }
  else if (verb == "spawn") {
    const size_t at = original.find("spawn");
    return spawn::DebugCommand(original.substr(at + 5));
  }
  else if (verb == "info") {
    // The menu's numbers, in the log.
    const Snapshot snap = GetSnapshot();
    REXLOG_INFO("Cheats: in level {}, all mojo {}, HUD {}, speed {:.2f}, frozen {}, god {}",
                snap.in_level, snap.total_mojo, snap.hud_hidden ? "hidden" : "shown", GameSpeed(),
                Frozen(), GodMode());
    for (int p = 0; p < kPlayers; ++p) {
      const PlayerInfo& i = snap.players[p];
      if (!i.present) continue;
      REXLOG_INFO("Cheats: player {} = {}{}: level {} (max {}), mojo {} / next {}{}, health {:.1f} / {:.1f}",
                  p + 1, i.name, i.titan ? " (titan)" : "", i.level, i.max_level, i.mojo,
                  i.next_price, i.fully_upgraded ? ", fully upgraded" : "", i.hitpoints,
                  i.max_hitpoints);
    }
  } else return false;
  return true;
}

}  // namespace cheats

// -----------------------------------------------------------------------------
// The wrapped game functions (strong definitions of the generated weak ones)
// -----------------------------------------------------------------------------

// CAIManager's per-frame update (vtable 0x82021948 slot 10, r3 = manager, f1
// = frame time): skipped while NO AI is on. The original returns at once when
// the game is frozen (uber +168 bits 0x20 / 0x10), then runs the AI's timers
// (sub_820B8700), its actors' decisions (sub_820B8790, sub_820B8830) and
// tasks (sub_820B9860: approach, attack, block, dodge, ...). Skipping it
// leaves every AI character where its last decision put it.
extern "C" REX_FUNC(__imp__sub_820B8688);
extern "C" REX_FUNC(sub_820B8688) {
  if (cheats::g_no_ai.load()) return;
  // Online Phase 2: host runs all enemy/titan AI authoritatively; clients
  // suppress local AI decisions and receive synced enemy transforms & HP.
  // (online_guest_enemy_ai, default on: guests run it too; world_sync.)
  // Enemy states (default): ONE AI, the host's. Guests' enemies only copy its
  // states and positions (net/action_sync.h, world_sync.cpp).
  if (net::Active() && !net::IsHost() && net::world_sync::EnemyStates()) return;
  if (net::Active() && !net::IsHost() && net::world_sync::EnemyPuppets()) {
    // Enemy puppets (net/enemy_input.h): our AI still runs (it keeps each
    // copy in the right state: in combat, near its target, so its move
    // system asks "attack?"), but every move it presses on a copy is dropped
    // (enemy_input's sub_82273E48 wrapper); right after it, the HOST's
    // presses go in, at the same point of the frame as on the host.
    __imp__sub_820B8688(ctx, base);
    net::enemy_input::ApplyGuest(ctx, base);
    return;
  }
  if (net::Active() && !net::IsHost() && !net::world_sync::GuestEnemyAi()) return;
  __imp__sub_820B8688(ctx, base);
}

// NO AI = NO BRAIN AT ALL (2026-11-29, a player's report). Skipping the AI
// manager above was not enough: the Ratcicle Kingdom's own titans (the dark
// ones on the ledge by the frozen pool, save 10) still walked after Crash and
// stopped ~5 units from him, only never attacked. Checked with the console:
// stood still while Crash stood still, followed 12 units when he walked away;
// `who` on the body = moved by its walk animation (sub_8217E850 "move by"
// from the controller's message handler sub_821B8430), its physics velocity
// only by gravity / the sweep; a probe on both ways an input object is fed
// (stick samples sub_82273328, presses sub_82273E48) heard only the player's
// pad. So the approach is decided by the enemy's own fight tree, which runs in
// its controller's update. (A titan spawned by the cheat menu has no target
// yet and just stands: that is why spawned ones looked fine.)
// Now, while No AI is on, the controller update itself is skipped for enemy
// characters = they FREEZE (pose, place, animation; damage still counts):
// CScriptBehaviourController's update sub_82103680 (this = the controller,
// r4 = the actor; Crash's is embedded at +0x40, a titan's is its own object at actor +0x1C; f1 dt, r6 phase; runs vtable slots 20/21
// then 22 between heap switches), skipped when the vtable is one of the
// NPCBase family below. Not frozen: a titan a player rides (its controller
// takes the rider's input) and a knocked-out titan with a jack opportunity
// open (so "spawn knocked out" + jacking still works with No AI on).
namespace cheats {
namespace {
constexpr uint32_t kNpcControllerVtables[] = {
    0x8203584C,  // NPCBase
    0x820358C4,  // NPCBaseJackable
    0x82035A2C,  // Fodder (Ratnicians, Znus, ...)
    0x82035B1C,  // Strong (Ratcicle, ...)
    0x8203593C,  // Bear
    0x820359B4,  // Captain
    0x82035AA4,  // Projectile
    0x82035B94,  // Phantom
    0x82035C0C,  // Tutorial
    0x82034D44,  // CocoBoss
    0x82034EDC,  // CortexBoss
    0x820353AC,  // CrunchBoss
};
// The open jack opportunities (prompt_icons.cpp "JACK REACH" has the layout):
// a tree at 0x825A5418 keyed by name hash (h*31+c), node +0x10 key, +0x14
// list; entry +0 next, +8 opportunity, opportunity +0xC = the offering actor.
constexpr uint32_t kOpportunityTable = 0x825A5418;
constexpr uint32_t Hash(std::string_view name) {
  uint32_t h = 0;
  for (const char c : name) h = h * 31 + uint8_t(c);
  return h;
}
constexpr uint32_t kJackableNames[] = {Hash("BossJackable"), Hash("CaptainJackable"), Hash("BearJackable"),
                                       Hash("StrongJackable"), Hash("ProjectileJackable")};

bool Mapped(uint32_t a, uint32_t n = 4) { return a >= 0x40000000u && guest_memory::Readable(a, n); }

bool OffersJack(uint32_t actor) {
  const uint32_t sentinel = kOpportunityTable + 4;
  for (const uint32_t key : kJackableNames) {
    uint32_t node = Read32(kOpportunityTable);
    uint32_t list = 0;
    for (int depth = 0; depth < 64 && node != sentinel && Mapped(node, 0x18); ++depth) {
      const uint32_t at = Read32(node + 0x10);
      if (key == at) {
        list = Read32(node + 0x14);
        break;
      }
      node = Read32(node + (key < at ? 0 : 4));
    }
    for (int n = 0; n < 64 && Mapped(list, 12); ++n, list = Read32(list)) {
      const uint32_t opportunity = Read32(list + 8);
      if (Mapped(opportunity + 0xC) && Read32(opportunity + 0xC) == actor) return true;
    }
  }
  return false;
}

// `actor` = the update's r4. NOT controller - 0x40: Crash's controller sits
// inside his actor at +0x40, but a TITAN's is a separate object (actor +0x1C
// points at it; its +0x40 holds 4, no vtable). Working the actor out from the
// controller missed every titan, so No AI froze the titan a player rode and
// the jack check never saw a knocked-out one (found 2026-12-23: the ridden
// Ratcicle stood still under W with No AI on, walked with it off).
bool FrozenByNoAi(uint32_t controller, uint32_t actor) {
  if (!Mapped(controller) || !Mapped(actor)) return false;
  const uint32_t vtable = Read32(controller);
  if (std::find(std::begin(kNpcControllerVtables), std::end(kNpcControllerVtables), vtable) ==
      std::end(kNpcControllerVtables)) {
    return false;
  }
  for (int p = 0; p < kPlayers; ++p) {
    if (more_players::TitanOfPlayer(p) == actor) return false;  // ridden
  }
  // A titan being taken out of a player's pocket isn't ridden yet: frozen, it
  // never finished arriving and the player stayed on foot (found when main's
  // No AI met the online tests, 2026-12-17). Titan kinds stay unfrozen while
  // anyone takes one out (more_players::TakingTitanOut, 4 s).
  constexpr uint32_t kTitanControllerVtables[] = {0x820358C4, 0x82035B1C, 0x8203593C, 0x820359B4, 0x82035AA4};
  if (more_players::TakingTitanOut() &&
      std::find(std::begin(kTitanControllerVtables), std::end(kTitanControllerVtables), vtable) !=
          std::end(kTitanControllerVtables)) {
    return false;
  }
  return !OffersJack(actor);
}
}  // namespace
}  // namespace cheats

extern "C" REX_FUNC(__imp__sub_82103680);
extern "C" REX_FUNC(sub_82103680) {
  if (cheats::g_no_ai.load(std::memory_order_relaxed) && cheats::FrozenByNoAi(ctx.r3.u32, ctx.r4.u32)) return;
  // Split screen: a player's own actor updates with their own view in the
  // game camera (players/split_screen.cpp "EACH PLAYER'S OWN CAMERA FOR
  // THEIR OWN UPDATE").
  const bool own_camera = split_screen::BeginActorUpdate(ctx.r4.u32);
  __imp__sub_82103680(ctx, base);
  if (own_camera) split_screen::EndActorUpdate();
}

// CTimeManager::GetScale (r3 = time manager, returns f1): times our speed.
// Called by the frame function once per frame (and by five others, which then
// see the same scale, as with the game's own slow motion); that call also
// runs our per-frame work.
extern "C" REX_FUNC(sub_822FFA40) {
  const bool frame_function = uint32_t(ctx.lr) == cheats::kFrameFunctionScaleReturn;
  const uint32_t manager = ctx.r3.u32;
  __imp__sub_822FFA40(ctx, base);
  // Reduce Motion (gameplay/reduce_motion.h): the game's slow motion undone.
  const double scale = reduce_motion::GameTimeScale(base, manager, ctx.f1.f64);
  if (frame_function) {
    cheats::Tick(ctx, base);
    if (net::Active()) net::session_sync::TickFrame(ctx, base);
  }
  ctx.f1.f64 = scale * double(cheats::g_speed.load());
}

// CDamageableBehaviour::Update (slot 4: r3 = this, r4 = actor, f1 = dt):
// remembers which damageables are players', refills them in god mode.
extern "C" REX_FUNC(sub_82132F88) {
  const uint32_t self = ctx.r3.u32, actor = ctx.r4.u32;
  __imp__sub_82132F88(ctx, base);
  using namespace cheats;
  g_damageable_filling[actor] = self;
  if (IsPlayerBody(actor)) {
    g_player_damageables.insert(self);
    if (g_god.load() && !g_killed.count(self)) RefillDamageable(ctx, base, self);
  } else {
    g_player_damageables.erase(self);
    if (net::Active()) net::world_sync::OnDamageableUpdate(ctx, base, self, actor);
  }
}

// MORE PLAYERS, TOUGHER BOSSES (2027-01-01, a player's idea; Options -> Gameplay
// "Boss Health", off by default: the original doesn't). Four players take a boss
// down in no time. Not a bigger number in the boss's health but less taken by each
// hit, which is the same fight and leaves the bar, the stages (they go by the share
// left) and the game's own healing alone: 2 players 1.5 x the health, 3 = 2 x, 4 =
// 2.5 x. Counted when a boss with full health is hit for the first time and kept:
// somebody leaving changes nothing; everybody dead = a new fight, counted again.
// Who counts: everyone in the game, masks too (they shoot). Online the host's PC
// keeps the enemies' health, so its setting is the one that counts.
// The boss: the one CBossFightBehaviour there is (0x8259AEF4; it draws the bar;
// its actor: IsBoss).
REXCVAR_DEFINE_BOOL(boss_health_by_players, false, "CrashMoM",
                    "Bosses last longer the more players are in when the fight starts (2: 1.5 x, 3: 2 x, 4: 2.5 x)");
namespace cheats {
double BossShare(uint32_t damageable) {
  if (!REXCVAR_GET(boss_health_by_players) || !Readable(damageable + 0x1C, 4) || !IsBoss(Read32(damageable + 0x1C))) return 1.0;
  static uint32_t counted_for = 0;
  static int players = 1;
  const uint32_t hp = Read32(damageable + kDmgHitpoints), max = Read32(damageable + kDmgMaxHitpoints);
  const bool full = Readable(hp, 4) && Readable(max, 4) && ReadFloat(hp) >= ReadFloat(max) - 0.01f;
  if (full || counted_for != damageable) {
    players = 0;
    for (int p = 0; p < kPlayers; ++p) players += CoOpState(p) != kStateNotJoined;
    players = std::max(players, 1);
    counted_for = damageable;
    REXLOG_INFO("Boss health: {} player(s) in, {:.1f} x the health", players, 1.0 + 0.5 * (players - 1));
  }
  return 1.0 / (1.0 + 0.5 * (players - 1));
}
}  // namespace cheats

extern "C" REX_FUNC(__imp__sub_82129518);
extern "C" REX_FUNC(sub_82129518) {
  cheats::g_boss_fight = ctx.r3.u32;
  cheats::g_boss_actor = ctx.r4.u32;
  __imp__sub_82129518(ctx, base);
}

// CDamageableBehaviour: change hitpoints (r3 = this, f1 = change, negative =
// damage). God mode: a player's character loses nothing.
extern "C" REX_FUNC(sub_821349E0) {
  using namespace cheats;
  if (g_god.load() && ctx.f1.f64 < 0.0 && g_player_damageables.count(ctx.r3.u32)) {
    return;
  }
  // A partner's hit on another PC's player, shown here only (game_mods.cpp):
  // their own PC decides what it costs them.
  if (net::Active() && net::HitOnlyShown() && g_player_damageables.count(ctx.r3.u32)) return;
  // Online co-op: remote players are owner-authoritative for their own health
  // and deaths. (A player in a menu used to be invulnerable here to EVERYTHING;
  // since 2026-11-27 only other players' hits are kept off them, in
  // game_mods.cpp's sub_82132FF8: enemies still hurt a paused player.)
  if (net::Active() && ctx.f1.f64 < 0.0 && g_player_damageables.count(ctx.r3.u32)) {
    for (const auto& [actor, dmg] : g_damageable_of) {
      if (dmg != ctx.r3.u32) continue;
      if (net::session_sync::IsRemotePlayerActor(actor)) {
        // Partner hits on copies are already filtered by the message hook.
        // Remaining damage here (such as an enemy's hit) can never kill
        // the copy. Its owner reports the actual health and death.
        net::NoteRemotePlayerDamage(float(ctx.f1.f64));
        const uint32_t hp = Read32(ctx.r3.u32 + kDmgHitpoints);
        const float now_hp = Readable(hp, 4) ? ReadFloat(hp) : 0.0f;
        const double room = double(now_hp) - 1.0;
        if (!(room > 0.0)) return;
        ctx.f1.f64 = std::max(ctx.f1.f64, -room);
      }
      break;
    }
  }
  // Online, host: an enemy hit by another PC's player's copy here. That PC
  // sent the same hit (kMsgDamageReq), applied below by world_sync: this
  // copy's damage would be the second one (double damage; playtest).
  if (net::Active() && ctx.f1.f64 < 0.0 && !g_player_damageables.count(ctx.r3.u32) &&
      net::HitByRemotePlayerOnEnemy()) {
    return;
  }
  // Online Phase 2: on a client, hits on non-player enemies/titans are
  // forwarded as reliable kMsgDamageReq RPCs to the host instead of mutating
  // local HP directly.
  if (net::Active() && net::world_sync::InterceptHitpointsChange(base, ctx.r3.u32, float(ctx.f1.f64))) {
    return;
  }
  if (ctx.f1.f64 < 0.0 && !g_player_damageables.count(ctx.r3.u32)) ctx.f1.f64 *= BossShare(ctx.r3.u32);
  // One-hit kills: an enemy's damage becomes more than any health.
  if (g_one_hit.load() && ctx.f1.f64 < 0.0 && !g_player_damageables.count(ctx.r3.u32)) {
    ctx.f1.f64 = -1.0e6;
  }
  const uint32_t changed = ctx.r3.u32;
  if (damage_trace::On()) {  // --debug_damage_trace: who changed whose hitpoints
    const uint32_t caller = uint32_t(ctx.lr);
    const double change = ctx.f1.f64;
    const float before = damage_trace::Health(changed);
    __imp__sub_821349E0(ctx, base);
    damage_trace::NoteHealthChange(changed, change, caller, before);
  } else {
    __imp__sub_821349E0(ctx, base);
  }
  // Online host: a synced entity that just reached 0 tells the clients at once.
  if (net::Active()) net::world_sync::AfterHitpointsChange(base, changed);
}

// The achievement writer (sub_82292938) lives in achievements/achievements.cpp
// since 2026-10-25 (the port keeps achievements itself); it asks
// AchievementsBlocked() and drops the unlock after a progress cheat. How the
// rule was found: "Max level" on a titan unlocked "fully upgraded" (2026-10-05).
