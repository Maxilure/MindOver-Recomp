// =============================================================================
// players/more_players.cpp -- see more_players.h (and findings/26)
// =============================================================================
#include "debug/guest_stack.h"
#include "more_players.h"
#include "../input/prompt_icons.h"
#include "fight_walls.h"
#include "../data/fight_tree.h"
#include "../net/objective_sync.h"
#include "../guest_memory.h"
#include "../net/state_sync.h"
#include "../net/action_sync.h"
#include "../net/mask_sync.h"
#include "split_screen.h"
#include "outfits.h"
#include "../input/players.h"

#include <algorithm>
#include <bit>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include <map>
#include <unordered_map>
#include <vector>
#include <set>
#include <string>
#include <tuple>
#include <utility>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

// Default 4 since 2026-10-29 (the Players screen, players/players_setup.h:
// four cards that always take a player; levels make room for all four).
REXCVAR_DEFINE_INT32(local_players, 4, "CrashMoM",
                     "How many local players a level makes room for: 2 (the original) to 4 (the default). "
                     "Players 3-4 join like player 2 (the Players screen, or START)");

// PLAYERS 3-4 EXIST ONLY WITH A CONTROLLER (2026-11-29, notes/plans.md "HIDDEN
// PLAYERS: RESEARCH"): see the block above sub_8229C6F8's wrapper below.
REXCVAR_DECLARE(bool, split_screen);  // players/split_screen.cpp (the dig rule, DigWhenSplitEnds)

REXCVAR_DECLARE(bool, debug_mojo_glow_trace);  // game_bugs/mojo_glow.cpp
REXCVAR_DEFINE_BOOL(debug_split_underground_per_view, true, "CrashMoM",
                    "Debug: split screen shows each view only its own player's dig (the underground renderer "
                    "made a one-digger renderer per view); false = the game's renderer as it is in every view");

REXCVAR_DEFINE_BOOL(coop_spawn_players_without_controller, false, "CrashMoM",
                    "Co-op (debug): players 3-4 get a hidden Crash at every level load even without a "
                    "controller, as before 2026-11-29 (false = only players with a controller or in the game)");

// The originals of the functions rewritten or wrapped below.
extern "C" REX_FUNC(__imp__sub_82266130);  // front end: controller of player r4
extern "C" REX_FUNC(__imp__sub_82266150);  // front end: player r4's controller = r5
extern "C" REX_FUNC(__imp__sub_82266178);  // front end: every player's controller = -1
extern "C" REX_FUNC(__imp__sub_82275210);  // (what the setter calls when a controller is removed)
extern "C" REX_FUNC(__imp__sub_82283670);  // level: create the spawn event of player r4
extern "C" REX_FUNC(__imp__sub_8227E890);  // the game's operator new (r3 = size)
extern "C" REX_FUNC(__imp__sub_8229C550);  // CActionSpawnPlayer constructor (this, player, r5, name)
extern "C" REX_FUNC(__imp__sub_82287860);  // level: add an event (r3 = level, r4 = event)
extern "C" REX_FUNC(__imp__sub_820B1D10);  // reference-counted pointer store (r3 = slot, r4 = new)
extern "C" REX_FUNC(__imp__sub_82265FB8);  // HaveBothPlayersJoinedGame (r3 = front end)
extern "C" REX_FUNC(__imp__sub_82248EA8);  // the game's state (r3 = game; 5 = playing)
extern "C" REX_FUNC(__imp__sub_822747F8);  // wire player r4's character r6 to its controller
extern "C" REX_FUNC(__imp__sub_821B6E40);  // give controller r4 the input map r3
extern "C" REX_FUNC(__imp__sub_822392A0);  // mask holder (CMaskAttacherBehaviour): attach mask r4
extern "C" REX_FUNC(__imp__sub_82239418);  // mask holder: let go of its mask

// A mask from anywhere (2026-10-09, findings/26 s.35): B turns a player into a
// mask on their partner however far apart they are. The original also needed
// the partner ON SCREEN, because its camera followed one player: the other one
// walked off screen and came back with the catch-up (B while off screen,
// findings/28 s.4). The co-op camera keeps everyone in the picture, so a far
// player stayed on screen while their partner could be off it, and B did
// nothing at all (neither rule applied).
REXCVAR_DEFINE_BOOL(coop_mask_from_anywhere, true, "CrashMoM",
                    "Co-op: B turns a player into a mask on their partner from any distance (false = the "
                    "original rule: only while the partner is on screen)");

// ANY PLAYER COUNTS (2026-11-14, findings/26 s.69): the level scripts' story
// checks say "the camera's player" (EPlayer_CAMERA_FOCUSING_ON) almost
// everywhere: walking into a trigger zone (cutscenes, level exits, arena
// starts, the Cortex fight's spinner steps) and using things. The focus is
// player 1 while they're in game, so a partner who did the right thing got
// nothing (the final fight's spinner steps check the camera's player's
// position in two zones, one of them deciding when the spinner unwinds:
// a partner doing the spinning didn't count). With this on, any player in game counts, through the original's
// own "any player" path. false = the original: only the camera's player.
REXCVAR_DEFINE_BOOL(coop_any_player_triggers, true, "CrashMoM",
                    "Co-op: story triggers (walking into a story zone, using things) count ANY player in "
                    "game (false = the original: only the player the camera follows)");

// ON BY DEFAULT: one of the session log's event logs (session_log.h;
// --event_logs=false turns them all off).
REXCVAR_DEFINE_BOOL(debug_coop_trace, true, "CrashMoM",
                    "Debug: log every change of the players' co-op states, each join "
                    "decision and controller assignment (findings/26)");
// Off by default: a test tool (2026-12-12, timing Crash's spin at each spin
// upgrade): every node a player's fight tree enters, with the time, so how
// long a move lasts is read straight from the log.
REXCVAR_DEFINE_BOOL(debug_player_tree_trace, false, "CrashMoM",
                    "Debug: log every fight-tree node each player's character enters (move timings)");

namespace more_players {
namespace {

constexpr int kMaxPlayers = 4;

// --- Guest addresses of the original tables ------------------------------------
constexpr uint32_t kState = 0x8259B11C;           // u32 [2] -> [4] in place
constexpr uint32_t kOldFlags = 0x8259B124;        // u8 [2]    (moved)
constexpr uint32_t kOldByte126 = 0x8259B126;      // u8        (moved)
constexpr uint32_t kOldByte127 = 0x8259B127;      // u8        (moved)
constexpr uint32_t kOldPointer128 = 0x8259B128;   // u32       (moved)
constexpr uint32_t kOldStartState = 0x824F3C30;   // u32 [2]   (moved)
constexpr uint32_t kSubState = 0x824F3C38;        // u32 [2] -> [4] in place
constexpr uint32_t kOldFloat3C44 = 0x824F3C44;    // float     (moved)
constexpr uint32_t kResetByte = 0x824F3966;       // u8 the reset function sets to 1
constexpr uint32_t kGameGlobal = 0x8259B190;      // the game object
constexpr uint32_t kGameFrontEndControllerList = 56;  // game +56: the controllers (sub_82275210 gets it)
constexpr uint32_t kGameFrontEnd = 52;             // game +52: the front end manager
constexpr uint32_t kFrontEndControllers = 8524;   // front end: players 1-2's controllers (s32 x2)
constexpr uint32_t kControllersArray = 8;         // controllers +8: one object per controller (x4)
constexpr uint32_t kControllerCharacter = 504;    // controller object: the character it drives
constexpr uint32_t kActorIndexBase = 4 * 4;       // (p + 4) * 4: the object's list starts at +16
constexpr uint32_t kSpawnEventSize = 92;          // sub_82283670 allocates 92 bytes
constexpr uint32_t kEventPlayer = 88;             // spawn event: player index
constexpr uint32_t kEventNameHashLow = 48;        // spawn event: low word of the actor's name hash
constexpr uint32_t kEventX = 20;                  // spawn event: position x (float)
constexpr uint32_t kListBytes = 1028;             // one per-player list (count + 256 items)

// --- Our block in guest memory (allocated once by Install) -------------------
// +0 flags[4] (u8), +4 byte 126, +5 byte 127, +8 pointer 128, +12 start state[4],
// +28 the float that was at 0x824F3C44, +32 players 3-4's characters (u32 x2,
// reference-counted like the game object's +16 list), +40 players 3-4's jacked
// titans (u32 x2, reference-counted like the object's +24 list), +48 players
// 3-4's carried-actor names (64 bytes x2, like the object's +108), +176 players
// 3-4's mojo multipliers (u32 x2, like front end +8572), +256 the
// per-player lists of players 3-4: list A (was 0x825A6280) x2, then list B (was
// 0x825A6A88) x2.
constexpr uint32_t kBlockFlags = 0, kBlockByte126 = 4, kBlockByte127 = 5;
constexpr uint32_t kBlockPointer128 = 8, kBlockStartState = 12, kBlockFloat = 28;
constexpr uint32_t kBlockActors = 32, kBlockTitans = 40, kBlockNames = 48, kBlockListA = 256;
constexpr uint32_t kNameBytes = 64;               // game object +108 + 64 * p
constexpr uint32_t kBlockMultipliers = 176;       // players 3-4's mojo multipliers (u32 x2)
constexpr uint32_t kBlockListB = kBlockListA + 2 * kListBytes;
constexpr uint32_t kBlockSize = kBlockListB + 2 * kListBytes;

uint32_t g_block = 0;           // guest address of our block (0 = not installed)
int32_t g_controllers[kMaxPlayers - 2] = {-1, -1};  // players 3-4's controllers
int g_building_spawn_for = -1;  // while players 3-4's spawn event is built as player 2: which player
int g_spawning_player = -1;     // while players 3-4's spawn event RUNS (sub_8229C6F8): which player
                                // (Crash's constructor numbers the new Crash by it: MorePlayersCrashNumberRead)

// THE HOST OF EACH PLAYER'S MASK, by PLAYER NUMBER (not by object: a level
// change creates new Crashes): g_host_player[rider] = the player it rides, -1 =
// none. Set by every attach of a joined player, cleared when that player leaves
// the mask (B); a level change keeps it, so the next level puts the mask back on
// the same player (wanted: player 3 riding player 2 rode player 1 after a level
// change, because every level start attaches each player-2-style Crash to
// player 1).
int g_host_player[kMaxPlayers] = {-1, -1, -1, -1};

// RIDERS LEFT WITHOUT A HOST: a Crash carrying masks turns into a mask itself;
// its holder is disabled (slot 16) and lets go of every rider. Before, they froze
// in place. Now they wait here (keyed by their old host's Crash) and follow it:
// when it attaches to its own new host, they attach there too.
std::map<uint32_t, std::vector<uint32_t>> g_orphans;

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

int LocalPlayers() { return std::clamp(REXCVAR_GET(local_players), 2, kMaxPlayers); }

void TracePositions();  // (below: needs the characters)

// --debug_coop_trace: logs the four co-op states whenever one changed. Called
// from hooks the game runs often (the character-list guards).
void TraceStates() {
  if (!REXCVAR_GET(debug_coop_trace)) return;
  static uint32_t last[kMaxPlayers] = {~0u, ~0u, ~0u, ~0u};
  uint32_t now[kMaxPlayers];
  bool changed = false;
  for (int p = 0; p < kMaxPlayers; ++p) {
    now[p] = Read32(kState + 4 * p);
    changed |= now[p] != last[p];
  }
  if (!changed) return;
  std::memcpy(last, now, sizeof(last));
  REXLOG_INFO("Co-op: states {} {} {} {} (0 not joined, 1 mask, 2 in game, 3 entering mask)",
              now[0], now[1], now[2], now[3]);
  TracePositions();
}

uint32_t FrontEnd() { return Read32(Read32(kGameGlobal) + kGameFrontEnd); }

// Player p's controller (0-3), -1 = none.
int32_t ControllerOf(int p) {
  if (p < 2) return int32_t(Read32(FrontEnd() + kFrontEndControllers + 4 * p));
  return p < kMaxPlayers ? g_controllers[p - 2] : -1;
}

// Calls a game function with r3-r6; the caller's registers are put back.
uint32_t CallGame(void (*function)(PPCContext&, uint8_t*), PPCContext& ctx, uint8_t* base,
                  uint32_t r3, uint32_t r4 = 0, uint32_t r5 = 0, uint32_t r6 = 0) {
  const PPCContext saved = ctx;
  ctx.r3.u64 = r3; ctx.r4.u64 = r4; ctx.r5.u64 = r5; ctx.r6.u64 = r6;
  function(ctx, base);
  const uint32_t result = ctx.r3.u32;
  ctx = saved;
  return result;
}

}  // namespace

void Install() {
  if (g_block) return;
  g_block = rex::system::kernel_memory()->SystemHeapAlloc(kBlockSize);
  if (!g_block) {
    REXLOG_ERROR("More players: no guest memory for the moved tables");
    return;
  }
  std::memset(Guest(g_block), 0, kBlockSize);
  // What moves: copy the current values (the image's initial data).
  *Guest(g_block + kBlockFlags + 0) = *Guest(kOldFlags + 0);
  *Guest(g_block + kBlockFlags + 1) = *Guest(kOldFlags + 1);
  *Guest(g_block + kBlockByte126) = *Guest(kOldByte126);
  *Guest(g_block + kBlockByte127) = *Guest(kOldByte127);
  Write32(g_block + kBlockPointer128, Read32(kOldPointer128));
  Write32(g_block + kBlockStartState + 0, Read32(kOldStartState + 0));
  Write32(g_block + kBlockStartState + 4, Read32(kOldStartState + 4));
  Write32(g_block + kBlockFloat, Read32(kOldFloat3C44));
  // The per-player lists of players 3-4: empty (count -1, like the game's init).
  for (uint32_t list : {kBlockListA, kBlockListA + kListBytes, kBlockListB,
                        kBlockListB + kListBytes}) {
    Write32(g_block + list, 0xFFFFFFFF);
  }
  // Players 3-4's mojo multipliers start at 1 (the game's reset value).
  Write32(g_block + kBlockMultipliers + 0, 1);
  Write32(g_block + kBlockMultipliers + 4, 1);
  // What grows in place: players 3-4's entries start like player 2's.
  Write32(kState + 8, 0);
  Write32(kState + 12, 0);
  Write32(kSubState + 8, Read32(kSubState + 4));
  Write32(kSubState + 12, Read32(kSubState + 4));
  REXLOG_INFO("More players: co-op tables have room for 4 players (moved to {:08X}); "
              "local players: {}", g_block, LocalPlayers());
}

int LocalPlayerCount() { return LocalPlayers(); }

bool FourPlayerLayout() {
  if (LocalPlayers() <= 2) return false;
  static bool active = false;
  static std::chrono::steady_clock::time_point last_present;
  const auto now = std::chrono::steady_clock::now();
  if (Read32(kState + 8) != 0 || Read32(kState + 12) != 0) {
    active = true;
    last_present = now;
  } else if (active && now - last_present > std::chrono::seconds(10)) {
    active = false;
  }
  return active;
}

bool InPlay() {
  // Game state (the game global's +8, sub_82248EA8): 5 = a level is played
  // (its pause and in-game menus included). Read from input threads too: a
  // plain read of guest memory, 0 before the game made its global.
  const uint32_t game = Read32(kGameGlobal);
  return game != 0 && Read32(game + 8) == 5;
}

}  // namespace more_players

using namespace more_players;

// =============================================================================
// Midasm hooks (crash_mom_manifest.toml): point a register at the moved data.
// Each runs right BEFORE the named instruction.
// =============================================================================

// The per-player flag bytes (were 0x8259B124): the register holding the
// array's address, right after the game computed it (6 sites).
void MorePlayersFlagsBase(PPCRegister& r) { r.u64 = g_block + kBlockFlags; }

// sub_82235DC8: "addi r31 = &ptr128 ; stw r30,-20184(r11)" -> both at ours.
void MorePlayersPointer128Store(PPCRegister& r11, PPCRegister& r31) {
  r31.u64 = g_block + kBlockPointer128;
  r11.u64 = g_block + kBlockPointer128 + 20184;  // -20184(r11) = ours
}

// "lwz rD,-20184(r11)" loads of ptr128 (7 script-helper sites): r11 moves.
void MorePlayersPointer128Load(PPCRegister& r11) {
  r11.u64 = g_block + kBlockPointer128 + 20184;
}

// sub_82270608: "stb r11,-20185(r10)" = byte 127 -> ours.
void MorePlayersByte127Store(PPCRegister& r10) { r10.u64 = g_block + kBlockByte127 + 20185; }

// The starting-state array's address, right after the game computed it.
void MorePlayersStartStateBase(PPCRegister& r) { r.u64 = g_block + kBlockStartState; }

// The float that sat at 0x824F3C44 (now sub-state[3]): its users reach it as
// 15428(base), so the base register moves to ours - 15428.
void MorePlayersFloatBase(PPCRegister& r) { r.u64 = g_block + kBlockFloat - 15428; }

// The spawn reads player p's list at list + p * 1028 (r_offset = p * 1028):
// players 3-4 read ours instead.
void MorePlayersListA(PPCRegister& offset, PPCRegister& list) {
  if (offset.u32 >= 2 * kListBytes) list.u64 = g_block + kBlockListA - 2 * kListBytes;
}
void MorePlayersListB(PPCRegister& offset, PPCRegister& list) {
  if (offset.u32 >= 2 * kListBytes) list.u64 = g_block + kBlockListB - 2 * kListBytes;
}

// The game object's player characters (+16 list; manifest: 30 readers + the
// writer). "player < 2" guards let players up to --local_players through:
// Most readers: players 3-4 only once they joined (the original game never
// lets anything see a player 3; a hidden, not-joined player 3 found by "the
// other player" lookups pulled player 2's mask to its spawn point).
bool MorePlayersActorGuard(PPCRegister& player) {
  TraceStates();
  const int32_t p = int32_t(player.u32);
  if (p < 2) return p >= 0;
  const bool pass = p < LocalPlayers() && Read32(kState + 4 * p) != 0;
  {  // --debug_coop_trace: the first 40 decisions for players 3-4
    static int logged = 0;
    if (REXCVAR_GET(debug_coop_trace) && logged < 40) {
      ++logged;
      REXLOG_INFO("Co-op: guard asked for player {}: {}", p + 1, pass ? "pass" : "no");
    }
  }
  return pass;
}
// The join's own lookups and the writer: every local player.
bool MorePlayersActorGuardAlways(PPCRegister& player) {
  return int32_t(player.u32) >= 0 && int32_t(player.u32) < LocalPlayers();
}
// ... a read of (p + 4) * 4 just happened: players 3-4 get ours.
void MorePlayersActorRead(PPCRegister& index, PPCRegister& value) {
  if (index.u32 >= kActorIndexBase + 8 && index.u32 < kActorIndexBase + 16) {
    value.u64 = Read32(g_block + kBlockActors + index.u32 - kActorIndexBase - 8);
  }
}
// ... the same read inside Crash's constructor (sub_821AC378, 0x821AC4A0), whose
// loop numbers a new Crash as the FIRST player whose slot is empty. That was
// right while every player got a Crash in order at the level load. Since
// players 3-4 spawn only with a controller (block "PLAYERS 3-4 EXIST ONLY WITH
// A CONTROLLER"), player 4 may spawn while player 3's slot is EMPTY: the new
// Crash took player 3's number, player 4's slot stayed empty and player 4's
// START sent the join message to a null character = crash at guest 0x34 in
// sub_820B0B70 (found 2026-12-03 in a playtest: the controller moved straight
// to player 4 on the Players screen, crash report + "player 3's character ...
// wired" in the log). Now, while a player 3-4 spawn runs, the empty slots of
// players 3 .. (that player - 1) answer "taken" to THIS loop only (r9 is only
// compared here), so the Crash gets the spawn's own number.
void MorePlayersCrashNumberRead(PPCRegister& index, PPCRegister& value) {
  MorePlayersActorRead(index, value);
  const uint32_t slot_player = (index.u32 - kActorIndexBase) / 4;  // (index = (p + 4) * 4)
  if (g_spawning_player >= 2 && value.u32 == 0 && index.u32 >= kActorIndexBase + 8 &&
      int(slot_player) >= 2 && int(slot_player) < g_spawning_player) {
    value.u64 = 1;  // "taken": the loop moves on to the next player number
  }
}
// ... the writer's slot address (object + (p + 4) * 4): players 3-4 store in ours.
void MorePlayersActorSlot(PPCRegister& index, PPCRegister& slot) {
  if (index.u32 >= kActorIndexBase + 8 && index.u32 < kActorIndexBase + 16) {
    slot.u64 = g_block + kBlockActors + index.u32 - kActorIndexBase - 8;
    if (REXCVAR_GET(debug_coop_trace)) {
      REXLOG_INFO("Co-op: player {}'s character slot written (now {:08X})",
                  (index.u32 - kActorIndexBase) / 4 + 1, Read32(slot.u32));
    }
  }
}

// ... a store "stwx rS,index,base" (Crash leaving the level, sub_821AC768,
// clears its slot): players 3-4's base becomes ours minus their index.
void MorePlayersActorClearBase(PPCRegister& index, PPCRegister& base_register) {
  if (index.u32 >= kActorIndexBase + 8 && index.u32 < kActorIndexBase + 16) {
    base_register.u64 = g_block + kBlockActors - (kActorIndexBase + 8);
    if (REXCVAR_GET(debug_coop_trace)) {
      REXLOG_INFO("Co-op: player {}'s character leaves the level (slot cleared)",
                  (index.u32 - kActorIndexBase) / 4 + 1);
    }
  }
}

// The game object's JACKED TITANS (+24 / +28: the titan each player is riding,
// 0 = on foot; written by CJackingBehaviour, sub_8214D660 / sub_8214D778, and by
// Crash leaving the level, sub_821AC768). Found 2026-10-04 after a level change
// with player 3 or 4 on foot faulted: code reads them as (p + 6) * 4 behind a
// "player < 2" check, and where our character-list guard had already let a
// player 3-4 through (sub_822420D8) the read landed on the object's +32 / +36
// (another pointer / the per-player bytes 01010101). Players 3-4's titans live in
// our block (+40); every guard lets every local player through (an empty slot
// = "not in a titan", the same path as a failed guard at all 14 sites).
constexpr uint32_t kTitanIndexBase = 6 * 4;       // (p + 6) * 4: the object's +24 list
bool MorePlayersTitanGuard(PPCRegister& player) {
  return int32_t(player.u32) >= 0 && int32_t(player.u32) < LocalPlayers();
}
// ... a read of (p + 6) * 4 just happened: players 3-4 get ours.
void MorePlayersTitanRead(PPCRegister& index, PPCRegister& value) {
  if (index.u32 >= kTitanIndexBase + 8 && index.u32 < kTitanIndexBase + 16) {
    value.u64 = Read32(g_block + kBlockTitans + index.u32 - kTitanIndexBase - 8);
  }
}
// ... "stwx rS,index,base" (a titan slot cleared): players 3-4's base = ours
// minus their index (the base register is dead after the store at both sites).
void MorePlayersTitanStoreBase(PPCRegister& index, PPCRegister& base_register) {
  if (index.u32 >= kTitanIndexBase + 8 && index.u32 < kTitanIndexBase + 16) {
    base_register.u64 = g_block + kBlockTitans - (kTitanIndexBase + 8);
  }
}
// ... CJackingBehaviour's "slot = object + (p + 6) * 4" right before the
// reference-counted store sub_820B1D10(r3 = slot, r4 = titan).
void MorePlayersTitanSlot(PPCRegister& index, PPCRegister& slot) {
  if (index.u32 >= kTitanIndexBase + 8 && index.u32 < kTitanIndexBase + 16) {
    slot.u64 = g_block + kBlockTitans + index.u32 - kTitanIndexBase - 8;
  }
  if (REXCVAR_GET(debug_coop_trace)) {
    REXLOG_INFO("Co-op: player {} jacks a titan", (index.u32 - kTitanIndexBase) / 4 + 1);
  }
}

// "FOR EACH PLAYER" LOOPS over the game object's lists (findings/26 s.16): a
// counter rO = base + 4p walks the characters (+16) and titans (+24) up to 2
// players: "lwzx rD,rO,r3" or "add rX,rO,r3 ; lwz rD,+8/-8(rX)". 17 loops
// (cutscene messages to every player, trigger volumes, enemy targeting checks,
// rumble, unlocks, the nearest player, ...) now run for every local player:
// their guards open (MorePlayersTitanGuard), each read gives players 3-4 ours,
// and the loop's end jumps back to its top while players remain. Base 16: rO
// = 16 + 4p (lwzx = character, +8 = titan); base 24: rO = 24 + 4p (lwzx =
// titan, -8 = character).
uint32_t OurCharacterOrTitan(bool titan, uint32_t offset, uint32_t base, uint32_t original) {
  if (offset < base + 8 || offset >= base + 4 * kMaxPlayers) return original;
  return Read32(g_block + (titan ? kBlockTitans : kBlockActors) + offset - base - 8);
}
void MorePlayersLoopChar16(PPCRegister& o, PPCRegister& v) { v.u64 = OurCharacterOrTitan(false, o.u32, 16, v.u32); }
void MorePlayersLoopTitan16(PPCRegister& o, PPCRegister& v) { v.u64 = OurCharacterOrTitan(true, o.u32, 16, v.u32); }
void MorePlayersLoopChar24(PPCRegister& o, PPCRegister& v) { v.u64 = OurCharacterOrTitan(false, o.u32, 24, v.u32); }
void MorePlayersLoopTitan24(PPCRegister& o, PPCRegister& v) { v.u64 = OurCharacterOrTitan(true, o.u32, 24, v.u32); }
// The loop's end ("cmpwi rO,24|32 ; blt top"), rO already advanced: true = go
// round again (for players 1-2 exactly what the original does).
bool MorePlayersLoopEnd16(PPCRegister& o) { return o.u32 < 16 + 4u * uint32_t(LocalPlayers()); }
bool MorePlayersLoopEnd24(PPCRegister& o) { return o.u32 < 24 + 4u * uint32_t(LocalPlayers()); }
// A loop whose counter IS the player number ("cmpwi rP,2 ; blt top"): true =
// back to the top while players remain (the level loader's carried-titan
// packages, sub_822E5E00: findings/26 s.22).
bool MorePlayersLoopEndPlayer(PPCRegister& p) { return int32_t(p.u32) < LocalPlayers(); }

// "TELL EVERY PLAYER'S CRASH" WITH NO CRASH THERE (2026-12-23, issue #42:
// "the game crashes when I earn a health upgrade"). Since players 3-4 have a
// Crash only with a controller, a widened loop can meet an empty place. Of
// the 45 widened reads all but one check for that (audit: each read followed
// to its first use); that one is CActionUnlockMove's third loop (moves 19-32,
// crash_mom_manifest.toml at 0x8229F338).
bool MorePlayersNoCrashThere(PPCRegister& crash) { return crash.u32 == 0; }
// The net under it: a message to actor 0 is dropped instead of read from
// (sub_820B0B70 reads actor +52 first). The message's number (+4) says what
// it was; told once per number, so a mistake elsewhere still shows in the log.
bool MorePlayersMessageToNobody(PPCRegister& actor, PPCRegister& message) {
  if (actor.u32 != 0) return false;
  static std::set<uint32_t> told;  // game thread only
  const uint32_t number = message.u32 ? Read32(message.u32 + 4) : 0;
  if (told.insert(number).second) {
    REXLOG_WARN("Message {} was sent to an actor that isn't there: dropped (the original would crash)", number);
  }
  return true;
}

// The join (front end): r18 = the controller that pressed START, r31 = the
// player it joins as (the game picked 1 = player 2 if free). Returns true to
// skip this controller.
// SOCKET N = PLAYER N (2026-10-04, findings/26 s.21): the controller in socket
// N joins as player N, never as "the first free player". The original took
// any free socket for player 2 (and ours for players 3-4 the first free one),
// so the game's player 2 could be socket 4: the Controls menu's "Player 2"
// (input/players.h) then drove someone else, and moving devices there
// "didn't work reliably". A socket beyond --local_players, or whose player
// already plays, is skipped.
// PLAYER 1 REJOINS TOO (2026-10-06, findings/26 s.31): the original picks
// player 1 whenever player 2 is in game (r31 = 0 at 0x822650E4: player 1 is
// then the only free player), so a player 1 who dropped out comes back with
// START. Socket 0 was refused here ("c >= 1"), and player 1 stayed out for
// good. Socket 0 now joins as player 1 while ANOTHER player is in game (with
// nobody in game, e.g. the moment a level starts, the original never picks
// player 1 either).
bool MorePlayersJoinPick(PPCRegister& controller, PPCRegister& player) {
  const int c = int(int32_t(controller.u32));
  // Online co-op: strictly 1 player per client PC! Only slots corresponding to
  // connected online peers in ConnectedMask() may join -- local split-screen
  // joins on P2-P4 of the same PC are never allowed while online.
  if (net::Active() && (c < 0 || c >= 4 || (net::ConnectedMask() & (1u << c)) == 0)) {
    return false;
  }
  bool someone_else = false;
  for (int p = 0; p < LocalPlayers(); ++p) {
    someone_else = someone_else || (p != c && Read32(kState + 4 * p) != 0);
  }
  const bool can_join = c >= 0 && c < LocalPlayers() && Read32(kState + 4 * c) == 0 &&
                        (c != 0 || someone_else);
  if (REXCVAR_GET(debug_coop_trace)) {
    if (can_join) {
      REXLOG_INFO("Co-op: controller {} pressed START: joins as player {}", c, c + 1);
    } else {
      REXLOG_INFO("Co-op: controller {} pressed START: no join (player {} {})", c, c + 1,
                  c >= LocalPlayers()           ? "is beyond --local_players"
                  : Read32(kState + 4 * c) != 0 ? "already plays"
                                                : "would be alone");
    }
  }
  if (!can_join) return true;
  player.u64 = uint32_t(c);
  return false;
}

// --debug_coop_trace: what each mask update sees (CMaskAttachableBehaviour
// update sub_82237778, after it read its owner player's co-op state; it gets
// there only while the mask is ATTACHED, flag +144 bit 0x80). Found 2026-10-04:
// with a player 3, only player 3's mask ever got here: player 1 seems to carry
// ONE mask, and the last player-2-style Crash spawned takes it (findings/26 s.10).
void MorePlayersDebugMaskState(PPCRegister& r3, PPCRegister& r8, PPCRegister& r30, PPCRegister& r31) {
  static std::set<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>> seen;
  if (REXCVAR_GET(debug_coop_trace) && seen.insert({r3.u32, r8.u32, r30.u32, r31.u32}).second) {
    REXLOG_INFO("Co-op: mask {:08X} of actor {:08X}: player {} state {}", r31.u32, r30.u32,
                int32_t(r3.u32) + 1, r8.u32);
  }
}

// =============================================================================
// Rewritten functions (small getters / setters / the reset)
// =============================================================================

// Returns the pointer that was at 0x8259B128.
extern "C" REX_FUNC(sub_82234AA0) { ctx.r3.u64 = Read32(g_block + kBlockPointer128); }

// Byte 126: get / set.
extern "C" REX_FUNC(sub_822635E8) { ctx.r3.u64 = *Guest(g_block + kBlockByte126); }
extern "C" REX_FUNC(sub_822635F8) { *Guest(g_block + kBlockByte126) = uint8_t(ctx.r4.u32); }

// Byte 127: get.
extern "C" REX_FUNC(sub_82270678) { ctx.r3.u64 = *Guest(g_block + kBlockByte127); }

// Player r3's starting state.
extern "C" REX_FUNC(sub_82235C18) {
  const uint32_t player = std::min<uint32_t>(ctx.r3.u32, kMaxPlayers - 1);
  ctx.r3.u64 = Read32(g_block + kBlockStartState + 4 * player);
}

// "Reset co-op": every player not joined, player 1 starting in game. The
// original (sub_82234B58) wrote exactly these values for two players.
extern "C" REX_FUNC(sub_82234B58) {
  for (int p = 0; p < kMaxPlayers; ++p) {
    Write32(kSubState + 4 * p, 9);
    Write32(kState + 4 * p, 0);
    *Guest(g_block + kBlockFlags + p) = 0;
    Write32(g_block + kBlockStartState + 4 * p, p == 0 ? 2 : 0);
  }
  *Guest(kResetByte) = 1;
  std::fill(std::begin(g_host_player), std::end(g_host_player), -1);  // nobody rides anyone
  Write32(g_block + kBlockMultipliers + 0, 1);  // mojo multipliers back to 1
  Write32(g_block + kBlockMultipliers + 4, 1);
  g_orphans.clear();
}

// GetCurrentNumPlayers (sub_82270590): how many players are IN GAME (state 2).
extern "C" REX_FUNC(sub_82270590) {
  uint32_t n = 0;
  for (int p = 0; p < kMaxPlayers; ++p) n += Read32(kState + 4 * p) == 2;
  ctx.r3.u64 = n;
}

// Controllers: the front end keeps players 1-2's (+8524); 3-4's are here.
// g_lookup_shift: while the loading screen's paws run their second pass for
// players 3-4 (more_players_loading.cpp), "player 0 / 1" means player 3 / 4.
namespace more_players {
thread_local int g_lookup_shift = 0;
void ShiftControllerLookup(int shift) { g_lookup_shift = shift; }
}  // namespace more_players
// r4 GOES BACK AS IT CAME (2026-10-25, findings/26 s.52): the original leaves
// r4 untouched, and the loading screen's update (0x8226B354..78) uses r4 as its
// loop counter across this call ("controller of trail r4" for r4 = 0, 1). The
// first version left the SHIFTED number in r4: in the players 3-4 pass (shift
// 2) the loop ended after trail 0, and trail 1's controller slot kept what the
// game's own pass had left there = player 2's controller. Player 4's paws
// appeared only while player 2 played.
extern "C" REX_FUNC(sub_82266130) {
  const uint64_t asked = ctx.r4.u64;
  const int32_t player = int32_t(ctx.r4.u32) + more_players::g_lookup_shift;
  if (int32_t paws; more_players_loading::AnswersLookup(player, &paws)) {
    ctx.r3.s64 = paws;
    return;
  }
  if (player >= 2 && player < kMaxPlayers) {
    ctx.r3.u64 = uint32_t(g_controllers[player - 2]);
    return;
  }
  ctx.r4.u64 = uint32_t(player);
  __imp__sub_82266130(ctx, base);
  ctx.r4.u64 = asked;
}
extern "C" REX_FUNC(sub_82266150) {
  const int32_t player = int32_t(ctx.r4.u32);
  // Socket N = player N (see MorePlayersJoinPick): the title's START makes the
  // socket that pressed it player 1's; outside play every device answers on
  // socket 1 (input/players.h), so that's socket 1 already, and this keeps it
  // so if anything else asks for another one.
  if (player >= 0 && player < kMaxPlayers && int32_t(ctx.r5.u32) >= 0 &&
      int32_t(ctx.r5.u32) != player) {
    REXLOG_INFO("Co-op: player {} was given controller {}: socket {} instead (socket N = player N)",
                player + 1, int32_t(ctx.r5.u32), player);
    ctx.r5.u64 = uint32_t(player);
  }
  if (REXCVAR_GET(debug_coop_trace)) {
    uint32_t from[4] = {};
    const int n = guest_stack::Callers(ctx.r1.u32, from, 4);
    std::string who = fmt::format("{:08X}", uint32_t(ctx.lr));
    for (int i = 0; i < n; ++i) who += fmt::format(" {:08X}", from[i]);
    REXLOG_INFO("Co-op: player {} controller = {} (asked from {})", player + 1, int32_t(ctx.r5.u32), who);
  }
  if (player >= 2 && player < kMaxPlayers) {
    g_controllers[player - 2] = int32_t(ctx.r5.u32);
    if (int32_t(ctx.r5.u32) == -1) {  // as the original: tell the game's controller list
      ctx.r3.u64 = Read32(Read32(kGameGlobal) + kGameFrontEndControllerList);
      __imp__sub_82275210(ctx, base);
    }
    return;
  }
  __imp__sub_82266150(ctx, base);
}
extern "C" REX_FUNC(sub_82266178) {
  __imp__sub_82266178(ctx, base);
  g_controllers[0] = g_controllers[1] = -1;
}

// HaveBothPlayersJoinedGame (r3 = front end). The original: in play (game
// state 5) players 1 and 2 both have a co-op state other than "not joined",
// else both have a controller. Its 13 callers ask two different questions,
// identical with two players but not with more:
//   * the join (sub_82264988, call at 0x82265064): "is there room for one
//     more?" -> with more than two local players: have ALL of them joined;
//   * the other 12, all in the front end's compiled fight tree: the pause
//     screens (PauseScreen 868 decision sub_82121B48, NoSavePauseScreen 901
//     sub_82121EA8, DemoPauseScreen 936 sub_821222D8) and their TwoPlayer /
//     OnePlayer branch checks (sub_82122E38/E80 = nodes 870/871, F38/F80 =
//     903/904, 23010/23058 = 937/938): "is this a co-op game?" -> the
//     TwoPlayer branch = the pause page WITH "Drop Out" (InGame_Pause2Player).
//     With more than two: at least TWO players in game.
// Found 2026-10-06: with --local_players=4 and fewer than four joined, nobody's
// pause menu offered Drop Out (players 1-2 included), because those 12 heard
// the join's "all of them".
constexpr uint32_t kJoinCallReturn = 0x82265068;  // return address of the join's call
extern "C" REX_FUNC(sub_82265FB8) {
  const int n = LocalPlayers();
  if (n <= 2) {
    __imp__sub_82265FB8(ctx, base);
    return;
  }
  const bool join = uint32_t(ctx.lr) == kJoinCallReturn;
  const bool playing = CallGame(__imp__sub_82248EA8, ctx, base, Read32(kGameGlobal)) == 5;
  int count = 0;
  for (int p = 0; p < n; ++p) {
    count += (playing ? Read32(kState + 4 * p) != 0 : ControllerOf(p) != -1) ? 1 : 0;
  }
  ctx.r3.u64 = (join ? count == n : count >= 2) ? 1 : 0;
}

// The markers' "how many players joined" (sub_8226DBB0: players with a co-op
// state other than "not joined"). Its only callers are the markers over the
// heads (CPlayerIdentifierArrow): the fade machine sub_8226D130 and the "show
// them" call on every state change sub_8226D318 fade the markers in when it
// says 2 or more, out otherwise. The original counted players 1-2 only:
// found 2026-10-06 (a gdb count of the marker functions + the fade mode globals
// 0x8259B168 / 0x8259B16C), with players 1 and 3 the count was 1 and NO marker
// showed until player 2 joined. Every local player counts now.
extern "C" REX_FUNC(sub_8226DBB0) {
  uint32_t joined = 0;
  for (int p = 0; p < LocalPlayers(); ++p) joined += Read32(kState + 4 * p) != 0 ? 1 : 0;
  ctx.r3.u64 = joined;
}

// Wires player r4's character r6 (and input map r5) to its controller (r3 =
// the controllers). For a player without a controller the original takes
// "the one the OTHER player doesn't use", a two-player rule: players 3-4 take
// their own number's controller if nobody has it, else the first free one.
extern "C" REX_FUNC(sub_822747F8) {
  const int p = int(int32_t(ctx.r4.u32));
  if (p < 2 || p >= kMaxPlayers) {
    __imp__sub_822747F8(ctx, base);
    return;
  }
  int32_t c = ControllerOf(p);
  if (c < 0) {
    auto used = [](int32_t pad) {
      for (int q = 0; q < kMaxPlayers; ++q) {
        if (ControllerOf(q) == pad) return true;
      }
      return false;
    };
    for (int32_t pad : {int32_t(p), 0, 1, 2, 3}) {
      if (!used(pad)) { c = pad; break; }
    }
    if (c < 0) return;  // four controllers taken: leave it unwired
  }
  if (REXCVAR_GET(debug_coop_trace)) {
    REXLOG_INFO("Co-op: player {}'s character {:08X} wired to controller {}", p + 1, ctx.r6.u32, c);
  }
  const uint32_t controller = Read32(Read32(ctx.r3.u32 + kControllersArray) + 4 * c);
  Write32(controller + kControllerCharacter, ctx.r6.u32);
  CallGame(__imp__sub_821B6E40, ctx, base, ctx.r5.u32, controller);
}

// Which player is this character? (sub_8226FD20: r3 = game object, r4 =
// character -> 0/1 by the object's +16 list, else -1.) Part 1 of the game's
// "player number of an actor" (sub_8226FCD8, 26 callers; then the +24 list,
// then +32). Players 3-4's characters are in our block.
extern "C" REX_FUNC(sub_8226FD20) {
  const uint32_t object = ctx.r3.u32, character = ctx.r4.u32;
  int32_t player = -1;
  if (character) {
    for (int p = 0; p < LocalPlayers() && player < 0; ++p) {
      const uint32_t slot = p < 2 ? object + 16 + 4 * p : g_block + kBlockActors + 4 * (p - 2);
      if (Read32(slot) == character) player = p;
    }
  }
  ctx.r3.u64 = uint32_t(player);
  {  // --debug_coop_trace: each distinct answer once
    static std::set<std::pair<uint32_t, int32_t>> seen;
    if (REXCVAR_GET(debug_coop_trace) && seen.insert({character, player}).second) {
      REXLOG_INFO("Co-op: which player is {:08X}? {} (asked from {:08X})", character, player + 1,
                  uint32_t(ctx.lr));
    }
  }
}

// Player r4's body (sub_8226FC88, r3 = game object): its jacked titan if it
// rides one, else its character; 0 for anyone else. The original: players 1-2.
extern "C" REX_FUNC(sub_8226FC88) {
  const uint32_t object = ctx.r3.u32;
  const int32_t p = int32_t(ctx.r4.u32);
  uint32_t body = 0;
  if (p >= 0 && p < kMaxPlayers) {
    const uint32_t titan = p < 2 ? Read32(object + 24 + 4 * p) : Read32(g_block + kBlockTitans + 4 * (p - 2));
    body = titan ? titan : p < 2 ? Read32(object + 16 + 4 * p) : Read32(g_block + kBlockActors + 4 * (p - 2));
  }
  ctx.r3.u64 = body;
}

// Whose jacked titan is r4? (sub_8226FD60, r3 = game object; part 2 of
// sub_8226FCD8 "player number of an actor") -> player, else -1.
extern "C" REX_FUNC(sub_8226FD60) {
  const uint32_t object = ctx.r3.u32, titan = ctx.r4.u32;
  int32_t player = -1;
  for (int p = 0; titan && p < kMaxPlayers && player < 0; ++p) {
    const uint32_t slot = p < 2 ? object + 24 + 4 * p : g_block + kBlockTitans + 4 * (p - 2);
    if (Read32(slot) == titan) player = p;
  }
  ctx.r3.u64 = uint32_t(player);
}

// Player r4's CARRIED-ACTOR NAME (game object +108 + 64 * p): written before a
// level change (sub_8229CB78), read when the player spawns ON FOOT in the next
// level (sub_8229C6F8 at 0x8229C954): a non-empty name spawns that actor by
// script (a titan brought along). For a player 3 the original's address is
// object +236.., which holds other fields (+240 a word, +244 / +248 the level and
// entry of the last level change): a garbage "name", and the spawn script
// faulted (read of guest 0x11, Lua code; found 2026-10-04 with a gdb backtrace
// at the access-violation callback after a level change with player 3 on foot).
// Players 3-4's names are in our block.
uint32_t NameAddress(uint32_t object, uint32_t player) {
  return player < 2 ? object + 108 + kNameBytes * player
                    : g_block + kBlockNames + kNameBytes * std::min<uint32_t>(player - 2, 1);
}
extern "C" REX_FUNC(sub_822705F0) { ctx.r3.u64 = NameAddress(ctx.r3.u32, ctx.r4.u32); }
extern "C" REX_FUNC(__imp__sub_82357E00);  // bounded string copy (r3 = to, r4 = from, r5 = size)
extern "C" REX_FUNC(sub_822705D0) {
  const uint32_t to = NameAddress(ctx.r3.u32, ctx.r4.u32), from = ctx.r5.u32;
  ctx.r3.u64 = to; ctx.r4.u64 = from; ctx.r5.u64 = kNameBytes;
  __imp__sub_82357E00(ctx, base);
}

// Characters (0x8259B1C0, per player): which character / outfit each player
// wears. Owned by players/outfits.cpp since the outfits work (2026-10-16:
// every player picks at the chest in Crash's house); it overrides
// sub_8229F8B8 / sub_8229F8A0 and asks BuildingSpawnFor() below (players
// 3-4's spawn events are built AS player 2 and ask for player 2's character).

namespace more_players {
namespace {
std::atomic<uint32_t> g_player_sets_made{0};
}  // namespace
uint32_t PlayerSetsMade() { return g_player_sets_made.load(); }
}  // namespace more_players

// A level creates its players' spawn events (r3 = level, r4 = player, r5, r6 =
// name). After player 2's: players 3..N, built as player 2 and renumbered.
extern "C" REX_FUNC(sub_82283670) {
  const PPCContext call = ctx;
  if (call.r4.u32 == 0 && g_block) {
    g_orphans.clear();  // (riders of the old level's Crashes)
    // A level's players are being created: let go of the previous level's
    // players 3-4 (the game object's list does the same for 1-2).
    for (uint32_t slot = 0; slot < 8; slot += 4) {
      if (REXCVAR_GET(debug_coop_trace)) {
        const uint32_t c = Read32(g_block + kBlockActors + slot);
        REXLOG_INFO("Co-op: new level: player {}'s old character {:08X} (vtable {:08X})", slot / 4 + 3, c,
                    c ? Read32(c) : 0);
      }
      for (uint32_t list : {kBlockActors, kBlockTitans}) {  // (their titans too)
        if (Read32(g_block + list + slot)) {
          CallGame(__imp__sub_820B1D10, ctx, base, g_block + list + slot, 0);
        }
      }
    }
  }
  __imp__sub_82283670(ctx, base);
  if (call.r4.u32 == 1) ++g_player_sets_made;  // (PlayerSetsMade: a level made its players)
  if (call.r4.u32 != 1 || LocalPlayers() <= 2 || !g_block) return;
  const PPCContext after = ctx;
  for (int p = 2; p < LocalPlayers(); ++p) {
    ctx = call;
    ctx.r3.u64 = kSpawnEventSize;
    __imp__sub_8227E890(ctx, base);
    const uint32_t event = ctx.r3.u32;
    if (!event) break;
    ctx = call;
    ctx.r3.u64 = event;
    ctx.r4.u64 = 1;  // as player 2: its spawn point and name; the character is player p's
    g_building_spawn_for = p;  // (the constructor asks sub_8229F8B8 for player 2's character)
    __imp__sub_8229C550(ctx, base);
    g_building_spawn_for = -1;
    Write32(event + kEventPlayer, uint32_t(p));
    Write32(event + kEventNameHashLow, Read32(event + kEventNameHashLow) ^ uint32_t(p));
    // WHERE: player 2's own spot (2026-10-25, findings/26 s.47). The first
    // version moved players 3-4 1.5 / 3 units along x at the SAME height: a
    // spawn point is placed just above the ground at that exact spot, and where
    // the ground beside it rises (a slope, a step), player 4 started inside the
    // floor and fell through the level, every time in some areas. Now: player
    // 2's spot, player 4 a hand's width (0.3) to the side so the two don't start
    // inside each other, both 0.25 higher (they drop onto the ground).
    auto shift = [&](uint32_t field, float by) {
      float v;
      uint32_t bits = Read32(event + field);
      std::memcpy(&v, &bits, 4);
      v += by;
      std::memcpy(&bits, &v, 4);
      Write32(event + field, bits);
    };
    shift(kEventX, 0.3f * float(p - 2));
    shift(kEventX + 4, 0.25f);  // y
    ctx = call;
    ctx.r4.u64 = event;
    __imp__sub_82287860(ctx, base);
    REXLOG_INFO("More players: player {} spawn event added ({:08X})", p + 1, event);
  }
  ctx = after;
}

// =============================================================================
// PLAYERS 3-4 EXIST ONLY WITH A CONTROLLER (2026-11-29; research in the private
// notes/plans.md "HIDDEN PLAYERS: RESEARCH").
//
// The original spawns player 2's Crash at every level load (its
// CActionSpawnPlayer, slot 2 = sub_8229C6F8) and keeps it as an invisible mask
// on player 1 until player 2 joins: the join asks THAT actor "may I join?"
// (message 9, 0x82265120) and pops it off player 1's shoulder; death and drop
// out turn it back into the invisible mask. Players 3-4 copied that, so a solo
// or two-player session with four slots carried two invisible Crashes nobody
// played, and they were behind a long line of bugs (findings/26 s.42 left in a
// sleeping zone = GitHub #2, s.45 left where a player died, s.47/48 falls at a
// level start / door, s.51, s.63 dig spots, s.64 the underground's 2 slots,
// s.68 cutscene teleports, the 2026-11-29 pose crash).
//
// Now players 3-4's spawn runs only for a player who STARTS THE LEVEL IN THE
// GAME (start state, sub_82235C18) or HAS A CONTROLLER (the Players screen /
// automatic pads: PlayerAssignment::HasDeviceFor). Otherwise its event is kept
// (with the level's r4 and f1) and run later, from the HUD's per-frame update,
// once a controller is assigned to that player: the same spawn, so the Crash
// starts "not joined" as an invisible mask like player 2's, and the join stays
// the original's. A player who loses the controller keeps the Crash until the
// level ends (removing an actor mid-level is not attempted). Players 1-2 are
// untouched: the original's join / death / rejoin assume their Crashes exist
// (a scan of its 93 reads: the join's message sender reads the actor at once).
// --coop_spawn_players_without_controller = the old behaviour (A/B tests).
// =============================================================================
namespace more_players {
namespace {
struct HeldSpawn {
  uint32_t event = 0;        // the player's CActionSpawnPlayer (0 = none held)
  uint64_t r4 = 0;           // what the level passed it
  double f1 = 0.0;
  uint32_t level_sets = 0;   // PlayerSetsMade() when held: a newer level = stale
};
HeldSpawn g_held_spawn[kMaxPlayers];

bool WantsCharacter(int p) {
  if (p < 2) return true;
  if (Read32(g_block + kBlockStartState + 4 * p) != 0 || Read32(kState + 4 * p) != 0) return true;
  // ONLINE (merge of main into multiplayer, 2026-12-17): players 3-4 of an
  // online session play on OTHER PCs, so no controller here is theirs; a
  // slot connected in the session counts as one (net::ConnectedMask: bit p,
  // the host is bit 0). Else their Crash would never spawn on this PC.
  // ONLY the session (2026-12-24, findings/72 s.27): this PC's own spare
  // controllers (a second pad, the dummy players of the tools menu) are
  // nobody's here, one player per PC. They still counted, so one PC had two
  // hidden characters more than the others, and in Crash's house one of them
  // came in as a "player 3" that existed on no other PC.
  // Asked BEFORE the switch below: with coop_spawn_players_without_controller
  // on (a settings.toml of a tester) players 3-4 came back on that PC alone.
  if (net::Active()) return ((net::ConnectedMask() >> p) & 1u) != 0;
  if (REXCVAR_GET(coop_spawn_players_without_controller)) return true;
  const kbm::PlayerAssignment* assignment = kbm::PlayerAssignment::Get();
  return !assignment || assignment->HasDeviceFor(p);
}
}  // namespace
}  // namespace more_players

constexpr uint32_t kEventActor = 16;  // spawn event: the actor it spawned (0 = none yet)
extern "C" REX_FUNC(__imp__sub_8229C6F8);
extern "C" REX_FUNC(sub_8229C6F8) {
  using namespace more_players;
  const uint32_t event = ctx.r3.u32;
  const int p = int(int32_t(Read32(event + kEventPlayer)));
  if (p >= 2 && p < kMaxPlayers && LocalPlayers() > p && g_block && Read32(event + kEventActor) == 0 &&
      !WantsCharacter(p)) {
    g_held_spawn[p] = {event, ctx.r4.u64, ctx.f1.f64, PlayerSetsMade()};
    REXLOG_INFO("More players: player {} has no controller: no Crash for now (spawn event {:08X} held)", p + 1,
                event);
    return;
  }
  if (p >= 0 && p < kMaxPlayers) g_held_spawn[p] = {};
  g_spawning_player = p;  // (Crash's constructor numbers it p even if a lower slot is empty)
  __imp__sub_8229C6F8(ctx, base);
  g_spawning_player = -1;
}

void more_players::SpawnHeldPlayers(PPCContext& ctx, uint8_t* base) {
  if (!InPlay() || Loading()) return;
  for (int p = 2; p < kMaxPlayers; ++p) {
    HeldSpawn& h = g_held_spawn[p];
    if (!h.event) continue;
    if (h.level_sets != PlayerSetsMade() || p >= LocalPlayers()) {
      h = {};  // a newer level made its own players
      continue;
    }
    if (!WantsCharacter(p) || CharacterOfPlayer(p) != 0) continue;
    const uint32_t event = h.event;
    const PPCContext saved = ctx;
    ctx.r3.u64 = event;
    ctx.r4.u64 = h.r4;
    ctx.f1.f64 = h.f1;
    h = {};
    g_spawning_player = p;  // (numbered p, not "the first empty slot": MorePlayersCrashNumberRead)
    __imp__sub_8229C6F8(ctx, base);
    g_spawning_player = -1;
    ctx = saved;
    REXLOG_INFO("More players: player {} got a controller: Crash spawned now ({:08X})", p + 1, CharacterOfPlayer(p));
  }
}

// =============================================================================
// Masks (findings/26 section 12; in progress). The holder (CMaskAttacherBehaviour,
// vtable 0x8203801C, one per Crash) keeps ONE rider at +52.
// =============================================================================

extern "C" REX_FUNC(__imp__sub_82238F18);  // mask holder: message handler (r4 = owner, r5 = message)
extern "C" REX_FUNC(__imp__sub_82237960);  // mask (CMaskAttachableBehaviour): message handler
extern "C" REX_FUNC(__imp__sub_82235B10);  // co-op: "the other player's" Crash (r4 = mine)
extern "C" REX_FUNC(__imp__sub_82239250);  // mask holder, slot 16: disabled (let go)

namespace more_players {
namespace {

// Extra riders per holder (guest address of the CMaskAttacherBehaviour): the
// original's one rider stays at holder +52; up to two more live here. Each
// pointer carries the reference the holder's store gave it (sub_820B1D10).
constexpr uint32_t kHolderRider = 52;   // holder: its (main) rider, the rider's Crash
constexpr uint32_t kHolderOwner = 28;   // holder: the Crash carrying it
constexpr int kMaxExtraRiders = 2;      // three masks per Crash (the design for more players)
constexpr float kExtraRiderSpacing = 0.45f;  // extra masks: this far to each side (game units)
std::map<uint32_t, std::vector<uint32_t>> g_extra_riders;
uint32_t g_leaving_rider = 0;           // set by the detach branch's hook, used once
std::map<uint32_t, uint32_t> g_host_of;  // rider's Crash -> the holder carrying it
bool g_releasing_all = false;   // inside a holder's "disabled" (slot 16): every rider goes
bool g_attaching_extra = false;  // inside an extra rider's attach: the original's own
                                 // "let go of the current rider" call must stay a no-op

// Keeps g_host_of in step with a holder after an attach / detach: its main
// rider and extras are carried by it; riders it no longer has are not.
void SyncHosts(uint32_t holder) {
  for (auto it = g_host_of.begin(); it != g_host_of.end();) {
    it = it->second == holder ? g_host_of.erase(it) : std::next(it);
  }
  if (const uint32_t main_rider = Read32(holder + kHolderRider)) g_host_of[main_rider] = holder;
  if (auto it = g_extra_riders.find(holder); it != g_extra_riders.end()) {
    for (uint32_t rider : it->second) g_host_of[rider] = holder;
  }
}

// A character's world position: Crash +44 points to its world matrix (4x4
// floats, translation in the last row, +48). Found 2026-10-04: the mask holder
// builds the attach point from it (sub_822392A0: owner +44 into sub_824241D0);
// checked: right after spawning, the three players' translations were their
// spawn events' positions (364/366/367.5, 3-4, -278).
constexpr uint32_t kCharacterWorldMatrix = 44;
bool PositionOf(uint32_t character, float out[3]) {
  if (!character) return false;
  const uint32_t matrix = Read32(character + kCharacterWorldMatrix);
  if (matrix < 0x40000000) return false;
  for (int i = 0; i < 3; ++i) {
    const uint32_t b = Read32(matrix + 48 + 4 * i);
    std::memcpy(&out[i], &b, 4);
  }
  return true;
}

// Player p's Crash: the game object's list for players 1-2, ours for 3-4.
constexpr uint32_t kGameObjectCharacters = 0x825B0008 + 16;  // sub_82270608's singleton +16
uint32_t CharacterOf(int p) {
  return p < 2 ? Read32(kGameObjectCharacters + 4 * p)
               : Read32(g_block + kBlockActors + 4 * (p - 2));
}

std::vector<uint32_t>* ExtrasOf(uint32_t holder) {
  auto it = g_extra_riders.find(holder);
  return it == g_extra_riders.end() ? nullptr : &it->second;
}

// Which player a Crash is (the game object's list / ours), -1 = none.
int PlayerOf(uint32_t character) {
  for (int p = 0; character && p < kMaxPlayers; ++p) {
    if (CharacterOf(p) == character) return p;
  }
  return -1;
}

// A Crash's mask holder: Crash's message handler (this = Crash + 0x40) keeps it
// at +260 (0x821AD868 "lwz r3,260(r31)"), so Crash + 324; checked against the
// holder's own owner (+28) before use.
uint32_t HolderOf(uint32_t character) {
  if (!character) return 0;
  const uint32_t holder = Read32(character + 0x40 + 260);
  return holder >= 0x40000000 && Read32(holder + kHolderOwner) == character ? holder : 0;
}


}  // namespace

// The player whose Crash carries player p as a mask (main rider or an extra
// one), -1 if p rides nobody. Split screen shows a mask the host's view
// (players/split_screen.cpp).
int HostPlayerOf(int p) {
  const uint32_t mine = CharacterOf(p);
  if (!mine) return -1;
  for (int q = 0; q < kMaxPlayers; ++q) {
    if (q == p) continue;
    const uint32_t holder = HolderOf(CharacterOf(q));
    if (!holder) continue;
    if (Read32(holder + kHolderRider) == mine) return q;
    if (const std::vector<uint32_t>* extras = ExtrasOf(holder)) {
      for (uint32_t r : *extras) {
        if (r == mine) return q;
      }
    }
  }
  return -1;
}
}  // namespace more_players

// "The other player's" Crash (sub_82235B10, r4 = mine), asked when a player
// turns into a mask (HideAndAttachToOtherPlayer: the mask rides it), leaves
// the mask (the detach message goes to it) and by the co-op update. The
// original: player 1's if I'm not player 1, else player 2's. With more players
// (the design for more players): a mask that rides someone -> its HOST (a first version
// answered "nearest" here too: player 3's leave-mask message went to player 2,
// who wasn't carrying it, and player 3 stayed on player 1's holder); anyone
// else -> the NEAREST Crash on foot (co-op state 2) other than mine; the
// original's answer when there is none.
// FIGHT WALLS (players/fight_walls.h): may player `me` ride player p from here?
bool WallsAllowRide(int me, int p) {
  const uint32_t my_titan = TitanOfPlayer(me), their_titan = TitanOfPlayer(p);
  float from[3], to[3];
  if (!PositionOf(my_titan ? my_titan : CharacterOf(me), from) ||
      !PositionOf(their_titan ? their_titan : CharacterOf(p), to)) return true;
  return fight_walls::MayMaskAcross(from, to);
}
extern "C" REX_FUNC(sub_82235B10) {
  const uint32_t mine = ctx.r4.u32;
  float me[3];
  uint32_t best = 0;
  float best_distance = 0;
  // Online: another player's copy turning into a mask rides the Crash its
  // OWNER's mask rides (net/mask_sync.h), when that one is on foot here.
  const int wanted_host = net::mask_sync::WantedHost(PlayerOf(mine));
  if (wanted_host >= 0 && CharacterOf(wanted_host) && CharacterOf(wanted_host) != mine &&
      Read32(kState + 4 * wanted_host) == 2) {
    best = CharacterOf(wanted_host);
  } else if (auto it = g_host_of.find(mine); LocalPlayers() > 2 && it != g_host_of.end()) {
    best = Read32(it->second + kHolderOwner);  // my host
  } else if (LocalPlayers() > 2 && PositionOf(mine, me)) {
    for (int p = 0; p < LocalPlayers(); ++p) {
      const uint32_t other = CharacterOf(p);
      float at[3];
      if (!other || other == mine || Read32(kState + 4 * p) != 2 || !PositionOf(other, at)) continue;
      if (!WallsAllowRide(PlayerOf(mine), p)) continue;  // (a partner in the same fight first)
      const float d = (at[0] - me[0]) * (at[0] - me[0]) + (at[1] - me[1]) * (at[1] - me[1]) +
                      (at[2] - me[2]) * (at[2] - me[2]);
      if (!best || d < best_distance) { best = other; best_distance = d; }
    }
  }
  const uint32_t lr = uint32_t(ctx.lr);
  if (!best) {
    __imp__sub_82235B10(ctx, base);
    // Nobody on foot: the original's answer can be the hidden Crash of a player
    // who isn't playing (findings/26 s.44; the catch-up no longer gets here).
    // No better answer exists (everyone else is a mask or turning into one),
    // so it stays, but loud: a mask on that Crash takes over the camera.
    const int answer_player = PlayerOf(ctx.r3.u32);
    if (LocalPlayers() > 2 && answer_player >= 0 && Read32(kState + 4 * answer_player) == 0) {
      REXLOG_WARN("Co-op: other player of {:08X} (asked from {:08X}) = player {}, who isn't playing "
                  "(nobody on foot)", mine, lr, answer_player + 1);
    }
  } else {
    ctx.r3.u64 = best;
  }
  if (REXCVAR_GET(debug_coop_trace)) {  // each distinct (caller, mine, answer) once
    static std::set<std::tuple<uint32_t, uint32_t, uint32_t>> seen;
    if (seen.insert({lr, mine, ctx.r3.u32}).second) {
      REXLOG_INFO("Co-op: other player of {:08X} (asked from {:08X}): {:08X}{}", mine, lr, ctx.r3.u32,
                  !best ? std::string(" (original rule)")
                  : best_distance == 0 ? std::string(", my host")
                  : fmt::format(", the nearest Crash on foot ({:.1f} away)", std::sqrt(best_distance)));
    }
  }
}

// Crash's mask messages (manifest: attach and detach branches of sub_821ACAD8).
void MorePlayersMaskMessage(PPCRegister& message, PPCRegister& crash) {
  const uint32_t kind = Read32(message.u32 + 16), rider = Read32(message.u32 + 24);
  if (kind == 5) g_leaving_rider = rider;
  if (REXCVAR_GET(debug_coop_trace)) {
    REXLOG_INFO("Co-op: Crash {:08X} gets mask message {} ({}) for rider {:08X}", crash.u32, kind,
                kind == 4 ? "attach" : kind == 5 ? "detach" : "?", rider);
  }
}

// ---// Attach mask r4 (a rider's Crash) to holder r3. With a rider already on, the
// original first lets go of it (one rider per Crash); here the newcomer
// becomes an extra rider instead (up to three in all): the original attaches
// it with the main slot briefly empty, then the main rider goes back.
// The holder's host skeleton (holder +48 -> pose; +0 = its joint data, read
// at +12 / +28 by the attach sub_822392A0 and by the riders' placement in
// sub_82238F18 at 0x822391E4). Missing right after a far teleport / a
// non-focus player's death in an unloaded zone (see both wrappers).
static bool HolderHasPose(uint32_t holder) {
  const uint32_t pose_holder = guest_memory::Readable(holder + 48, 4) ? Read32(holder + 48) : 0;
  const uint32_t pose = guest_memory::Readable(pose_holder, 4) ? Read32(pose_holder) : 0;
  return pose && guest_memory::Readable(pose + 12, 20);
}

extern "C" REX_FUNC(sub_822392A0) {
  uint32_t holder = ctx.r3.u32;
  const uint32_t mask = ctx.r4.u32, lr = uint32_t(ctx.lr);
  // A joined player whose mask rode someone before (a level change, findings/26
  // s.15) goes back to that player, if that player is on foot.
  const int rider_player = PlayerOf(mask);
  if (LocalPlayers() > 2 && rider_player >= 0 && Read32(kState + 4 * rider_player) != 0) {
    const int q = g_host_player[rider_player];
    const uint32_t wanted = q >= 0 && q != rider_player && Read32(kState + 4 * q) == 2
                                ? HolderOf(CharacterOf(q)) : 0;
    if (wanted && wanted != holder) {
      if (REXCVAR_GET(debug_coop_trace)) {
        REXLOG_INFO("Co-op: player {}'s mask goes back to player {} (holder {:08X} instead of {:08X})",
                    rider_player + 1, q + 1, wanted, holder);
      }
      holder = wanted;
      ctx.r3.u64 = holder;
    }
  }
  // A HOST WITHOUT A POSE (2026-11-29, crash on an online guest): the attach
  // reads the host's skeleton, holder +48 -> pose +0 -> its joint data (+12,
  // +28; 0x82239330..). Right after a far teleport (console goto) the hidden
  // player 3's Crash was re-parked (ReparkHiddenCrashes) onto a host whose
  // pose word was still 0 -> read of guest 0x0000000C in sub_822392A0. A mask
  // can't sit on a skeleton that isn't there: refused (r3 = 0, the game's own
  // "no"); the re-park tries again next frame.
  {
    if (!HolderHasPose(holder)) {
      static int told = 0;
      if (told++ < 5) {
        REXLOG_WARN("Co-op: mask {:08X} not attached to holder {:08X}: its host has no pose yet (from {:08X})", mask,
                    holder, lr);
      }
      ctx.r3.u64 = 0;
      return;
    }
  }
  const uint32_t main_rider = Read32(holder + kHolderRider);
  std::vector<uint32_t>& extras = g_extra_riders[holder];
  const bool already = std::find(extras.begin(), extras.end(), mask) != extras.end();
  const char* what = "main";
  if (LocalPlayers() <= 2 || !main_rider || !mask || main_rider == mask) {
    __imp__sub_822392A0(ctx, base);
  } else if (already) {
    ctx.r3.u64 = 1;
    what = "already extra";
  } else if (int(extras.size()) < kMaxExtraRiders) {
    Write32(holder + kHolderRider, 0);          // (raw: the main rider keeps its reference)
    g_attaching_extra = true;  // (the original first lets go of the current rider: none now)
    __imp__sub_822392A0(ctx, base);             // attaches the mask, holder +52 = it (+ref)
    g_attaching_extra = false;
    extras.push_back(Read32(holder + kHolderRider));
    Write32(holder + kHolderRider, main_rider);  // (raw again: the extra keeps its reference)
    what = "extra";
  } else {
    ctx.r3.u64 = 0;  // full: three masks already
    what = "refused (full)";
  }
  SyncHosts(holder);
  const uint32_t attached = ctx.r3.u32;
  if (REXCVAR_GET(debug_coop_trace)) {
    REXLOG_INFO("Co-op: holder {:08X} (owner {:08X}) attach {:08X} as {}: main {:08X}, {} extra (from {:08X})",
                holder, Read32(holder + kHolderOwner), mask, what, Read32(holder + kHolderRider),
                extras.size(), lr);
  }
  // Who rides whom, by player number (kept across levels; joined players only:
  // hidden, not-joined Crashes ride player 1 at every level start).
  const int host_player = PlayerOf(Read32(holder + kHolderOwner));
  if (rider_player >= 0 && host_player >= 0 && Read32(kState + 4 * rider_player) != 0 &&
      g_host_of.count(mask)) {
    g_host_player[rider_player] = host_player;
  }
  // This mask carried riders on foot a moment ago: they follow it here.
  if (auto it = g_orphans.find(mask); it != g_orphans.end()) {
    const std::vector<uint32_t> riders = std::move(it->second);
    g_orphans.erase(it);
    for (uint32_t rider : riders) {
      if (REXCVAR_GET(debug_coop_trace)) {
        REXLOG_INFO("Co-op: rider {:08X} follows its host {:08X} to holder {:08X}", rider, mask, holder);
      }
      CallGame(sub_822392A0, ctx, base, holder, rider);
    }
  }
  ctx.r3.u64 = attached;
}

// Holder r3 lets go of its rider. The original has one; with extras, the one
// that asked (Crash's detach message, remembered by MorePlayersMaskMessage)
// leaves: an extra one by putting it in the main slot for the call, the main
// one as before, and then the first extra takes the main slot.
extern "C" REX_FUNC(sub_82239418) {
  if (g_attaching_extra) {  // the attach's own call, main slot empty for it: as the original
    __imp__sub_82239418(ctx, base);
    return;
  }
  const uint32_t holder = ctx.r3.u32, lr = uint32_t(ctx.lr);
  const uint32_t leaving = g_leaving_rider;
  g_leaving_rider = 0;
  std::vector<uint32_t>* extras = ExtrasOf(holder);
  const uint32_t main_rider = Read32(holder + kHolderRider);
  const bool carried = leaving == main_rider ||
                       (extras && std::find(extras->begin(), extras->end(), leaving) != extras->end());
  if (leaving && !g_releasing_all && !carried) {
    // A detach message for a rider this holder doesn't carry: the original would
    // let go of its (other) rider. Seen 2026-10-04: player 4 rode nobody after its
    // host turned into a mask, its B sent the detach to the nearest Crash (player
    // 1), and player 2's mask fell off player 1. Nothing to do here.
    if (REXCVAR_GET(debug_coop_trace)) {
      REXLOG_INFO("Co-op: holder {:08X} (owner {:08X}) asked to let go of {:08X}, which it doesn't carry: ignored",
                  holder, Read32(holder + kHolderOwner), leaving);
    }
    ctx.r3.u64 = 0;
    return;
  }
  if (leaving && !g_releasing_all) {
    if (const int r = PlayerOf(leaving); r >= 0) g_host_player[r] = -1;  // it leaves the mask
  }
  if (g_releasing_all) {
    // The holder is disabled. If its Crash is turning into a mask (co-op state
    // 3), its riders will follow it (g_orphans, used by the attach above); if it
    // leaves the level, they leave too (the next level forgets g_orphans).
    const uint32_t owner = Read32(holder + kHolderOwner);
    const int owner_player = PlayerOf(owner);
    if (owner_player >= 0 && Read32(kState + 4 * owner_player) == 3) {
      std::vector<uint32_t>& orphans = g_orphans[owner];
      if (main_rider) orphans.push_back(main_rider);
      if (extras) orphans.insert(orphans.end(), extras->begin(), extras->end());
    }
  }
  if (g_releasing_all && extras) {
    // The holder is being disabled (its Crash leaves the level, ...): the main
    // rider leaves as in the original, then each extra one the same way, and
    // nobody moves up (a first version promoted an extra rider into a holder
    // that was going away, during Quit Game).
    const PPCContext call = ctx;
    __imp__sub_82239418(ctx, base);
    for (uint32_t rider : *extras) {
      Write32(holder + kHolderRider, rider);  // raw: its reference moves to the slot
      ctx = call;
      __imp__sub_82239418(ctx, base);         // lets go of it (+ releases it)
    }
    extras->clear();
  } else if (!extras || extras->empty()) {
    __imp__sub_82239418(ctx, base);
  } else if (auto it = std::find(extras->begin(), extras->end(), leaving); leaving && it != extras->end()) {
    Write32(holder + kHolderRider, leaving);    // raw: its reference moves to the slot
    extras->erase(it);
    __imp__sub_82239418(ctx, base);             // lets go of it (+ releases it)
    Write32(holder + kHolderRider, main_rider);  // raw: the main rider back
  } else {
    __imp__sub_82239418(ctx, base);             // the main rider leaves
    if (!Read32(holder + kHolderRider)) {
      Write32(holder + kHolderRider, extras->front());  // raw: its reference moves along
      extras->erase(extras->begin());
    }
  }
  SyncHosts(holder);
  if (REXCVAR_GET(debug_coop_trace) && main_rider) {
    REXLOG_INFO("Co-op: holder {:08X} (owner {:08X}) detach {:08X}: main {:08X} -> {:08X}, {} extra (from {:08X})",
                holder, Read32(holder + kHolderOwner), leaving, main_rider,
                Read32(holder + kHolderRider), extras ? extras->size() : 0, lr);
  }
}

// HIDDEN CRASHES LEFT BEHIND (2026-10-25, findings/26 s.45). Every level start
// parks the Crash of each player who isn't playing as a hidden MASK on a
// player in game (the "mask ... of actor ...: player 2 state 0" lines): it
// travels with them and is never seen. When that player DIES, their holder lets
// go of every mask (sub_82239250 above) and the hidden ones stay where the
// player died; nothing parks them again. The original never needs to: with two
// players, player 1 dying alone ends the game at a checkpoint. With 3-4 local
// players (players 1 and 4 playing), player 1 died in the water, the hidden
// player 2 Crash stayed in that water, and every time player 1 rejoined the
// game threw them at "player 2's Crash" (the original pairing: player 1's
// partner = player 2; an animated jump, velocity 0, found with the console:
// with the hidden Crash moved to dry land by `goto`, player 1 landed beside it)
// = back into the water, dead again, over and over.
// The fix: a not-in-game player's Crash that has ridden nobody for kStraySeconds
// is attached to the nearest player on foot with room, through the same attach
// the riders-follow-their-host step above uses. Called every frame from the
// HUD update (more_players_hud.cpp); 3-4 local players only.
extern "C" REX_FUNC(__imp__sub_820B4450);  // message: show / hide (r3 msg, r4 kind: 0 hide, 3 show)
extern "C" REX_FUNC(__imp__sub_820B44D0);  // message: mask (r3 msg, r4 kind 4 attach / 5 detach, r5 host, r6 rider)
extern "C" REX_FUNC(__imp__sub_820B0B70);  // send a message to an actor (r3 actor, r4 msg)
extern "C" REX_FUNC(__imp__sub_820B45C8);  // message: free
void more_players::ReparkHiddenCrashes(PPCContext& ctx, uint8_t* base) {
  using StrayClock = std::chrono::steady_clock;
  constexpr float kStraySeconds = 1.0f;
  static StrayClock::time_point stray_since[kMaxPlayers];
  const StrayClock::time_point now = StrayClock::now();
  const bool active = LocalPlayers() > 2 && InPlay() && !Loading();
  for (int p = 0; p < kMaxPlayers; ++p) {
    const uint32_t crash = p < LocalPlayers() ? CharacterOf(p) : 0;
    // WATCH FOR STRAYS (2026-11-14, GitHub issue #2: hidden players 3-4 seen
    // standing on the ground, Ice Kingdom gate). A not-in-game player 3-4 is
    // a hidden rider: always within a step of its host. Far from its host for
    // half a second = it was left behind (and may be visible): one WARN line
    // with what it looks like, so the next sighting's log names the moment.
    {
      static StrayClock::time_point far_since[kMaxPlayers];
      static bool reported[kMaxPlayers];
      float me[3], at[3];
      const auto it = crash ? g_host_of.find(crash) : g_host_of.end();
      const uint32_t host = it != g_host_of.end() ? Read32(it->second + kHolderOwner) : 0;
      bool far = false;
      float d = 0.0f;
      if (active && p >= 2 && crash && host && Read32(kState + 4 * p) == 0 && PositionOf(crash, me) &&
          PositionOf(host, at)) {
        d = std::sqrt((at[0] - me[0]) * (at[0] - me[0]) + (at[1] - me[1]) * (at[1] - me[1]) +
                      (at[2] - me[2]) * (at[2] - me[2]));
        far = d > 6.0f;
      }
      if (!far) {
        if (reported[p]) REXLOG_INFO("Co-op: player {}'s hidden Crash is back with its host", p + 1);
        far_since[p] = {};
        reported[p] = false;
      } else if (!reported[p]) {
        if (far_since[p] == StrayClock::time_point{}) far_since[p] = now;
        if (std::chrono::duration<float>(now - far_since[p]).count() >= 0.5f) {
          reported[p] = true;
          REXLOG_WARN("Co-op: player {} (not in game) is {:.1f} units from its host (player {}): left behind, "
                      "maybe visible: at ({:.1f}, {:.1f}, {:.1f}), host at ({:.1f}, {:.1f}, {:.1f}), zone {:08X}, "
                      "host's zone {:08X}, focus player {}",
                      p + 1, d, PlayerOf(host) + 1, me[0], me[1], me[2], at[0], at[1], at[2],
                      Read32(crash + 40), Read32(host + 40), int32_t(Read32(0x825B0008 + 40)) + 1);
        }
      }
    }
    // Only Crashes nobody plays (state 0: not joined, dropped out, dead) that ride nobody.
    if (!active || !crash || Read32(kState + 4 * p) != 0 || g_host_of.count(crash)) {
      stray_since[p] = {};
      continue;
    }
    if (stray_since[p] == StrayClock::time_point{}) stray_since[p] = now;
    if (std::chrono::duration<float>(now - stray_since[p]).count() < kStraySeconds) continue;
    // The nearest player on foot whose holder has room.
    float me[3];
    if (!PositionOf(crash, me)) continue;
    uint32_t best_holder = 0;
    int best_player = -1;
    float best_distance = 0.0f;
    for (int q = 0; q < LocalPlayers(); ++q) {
      if (q == p || Read32(kState + 4 * q) != 2) continue;
      const uint32_t host = CharacterOf(q), holder = HolderOf(host);
      float at[3];
      if (!holder || !PositionOf(host, at)) continue;
      const std::vector<uint32_t>* extras = ExtrasOf(holder);
      const int riders = (Read32(holder + kHolderRider) != 0) + (extras ? int(extras->size()) : 0);
      if (riders >= 1 + kMaxExtraRiders) continue;
      const float d = (at[0] - me[0]) * (at[0] - me[0]) + (at[1] - me[1]) * (at[1] - me[1]) +
                      (at[2] - me[2]) * (at[2] - me[2]);
      if (best_player < 0 || d < best_distance) {
        best_holder = holder;
        best_player = q;
        best_distance = d;
      }
    }
    if (best_player < 0) continue;  // nobody on foot (or no room): try again next frame
    REXLOG_INFO("Co-op: player {}'s Crash (not in game) rode nobody at ({:.1f}, {:.1f}, {:.1f}): parked on "
                "player {} again",
                p + 1, me[0], me[1], me[2], best_player + 1);
    // As the game's own "hide and attach to the other player" (sub_82235160):
    // a HIDE message (kind 0, sub_820B4450) to the Crash, then the mask
    // ATTACH message (kind 4 with host + rider, sub_820B44D0) to the Crash and
    // to its host, each freed after (sub_820B45C8). A first version called the
    // holder's attach directly: a Crash the game had shown stayed VISIBLE on
    // the host's shoulder (player 3 after a teleport left it in a far zone).
    static uint32_t scratch = 0;  // two messages (80 B each), guest memory
    if (!scratch) scratch = rex::system::kernel_memory()->SystemHeapAlloc(256);
    if (!scratch) continue;
    const uint32_t host = CharacterOf(best_player), hide = scratch, attach = scratch + 128;
    std::memset(Guest(scratch), 0, 256);
    CallGame(__imp__sub_820B4450, ctx, base, hide, 0);
    CallGame(__imp__sub_820B0B70, ctx, base, crash, hide);
    CallGame(__imp__sub_820B44D0, ctx, base, attach, 4, host, crash);
    CallGame(__imp__sub_820B0B70, ctx, base, crash, attach);
    CallGame(__imp__sub_820B0B70, ctx, base, host, attach);
    CallGame(__imp__sub_820B45C8, ctx, base, attach);
    CallGame(__imp__sub_820B45C8, ctx, base, hide);
    // (the attach message reaches the host's holder: sub_822392A0 above)
    if (!g_host_of.count(crash)) CallGame(sub_822392A0, ctx, base, best_holder, crash);  // safety
    stray_since[p] = {};
  }
}

// EXTRA RIDERS STAY IN THEIR HOST'S ZONE (2026-10-23, GitHub issue #2: "player
// 3/4 appearing after a desert cutscene above player 1").
//
// The level is cut into ZONES; a zone runs (its actors update) only while the
// camera / focus player is in it (sub_822EFFD8; the co-op camera adds every
// player in game, coop_camera.cpp). Each actor's zone is at actor +40. An actor
// changes zone only when its OWN movement code reports a move: physics "set
// position" sub_8217F528 / position step sub_8217E850 -> sub_822E6C90 (r3 = the
// zone manager *(0x8259B190)+100, r4 = the actor), which looks the zone up by
// the world-matrix position (+44 -> +48) and moves the actor there (at once,
// or queued while the manager walks its zones). A zone that stops running
// sends its actors message 30 kind 3 (sub_822F02E0 from 0x822F00E8); Crash's
// handler then runs the co-op CATCH-UP sub_82234E60 (Crash +0x40 +321 bit
// 0x20): teleport to the focus player, "co-op state 1" message, sub-state 5.
//
// A mask's Crash moves through its mask behaviour's update, which runs in the
// RIDER's zone. When a cutscene teleports player 1 (DO_TeleportPlayer,
// victory_scenes.cpp), player 1 and the main rider (player 2) are re-zoned and
// the old zone stops in the same frame, before the extra riders (players 3-4)
// were moved: they stay in the sleeping zone, their mask update never runs
// again, and they hang where player 1's shoulders were (seen: (-343, 75.6,
// -101) after player 1 went to (18, 32, 136)). The sleeping zone's message 30
// kind 3 then starts the catch-up on them; for a player who hasn't joined it
// leaves the hidden Crash VISIBLE, standing on player 1's shoulders, until the
// next level section (unless a level script hides them again: in one traced
// run it did, 50 ms later). Found with a temporary trace of every message the
// players' Crashes received (sub_820B0B70 wrapper) + the debug console
// (positions, zone pointers before / after a teleport).
//
// The fix: every frame, after the host's holder sent its riders their spot
// (sub_82238F18 below), an extra rider whose zone isn't its host's is put at
// the host's position (world matrix + physics, like the console's goto) and
// handed to the game's own "actor moved" sub_822E6C90, which re-zones it the
// normal way; its mask update then runs again and puts it on the shoulder.
// The original's main rider (player 2) is left to the original.
extern "C" REX_FUNC(__imp__sub_822E6C90);  // zone manager: an actor moved (r3 manager, r4 actor)
constexpr uint32_t kActorZone = 40;            // actor: its zone
constexpr uint32_t kActorPhysics = 308;        // actor: its CPhysicsBehaviour (findings/22)
constexpr uint32_t kPhysicsVtable = 0x82032FC4, kPhysicsActor = 88, kPhysicsVelocity = 104,
                   kPhysicsPosition = 140;
constexpr uint32_t kZoneManager = 100;         // game object +100: the zone manager

static void KeepRiderInHostZone(PPCContext& ctx, uint8_t* base, uint32_t host, uint32_t rider) {
  if (!host || !rider) return;
  const uint32_t zone = Read32(host + kActorZone), rider_zone = Read32(rider + kActorZone);
  if (!zone || zone == rider_zone) return;
  const uint32_t manager = Read32(Read32(kGameGlobal) + kZoneManager);
  const uint32_t host_matrix = Read32(host + kCharacterWorldMatrix);
  const uint32_t rider_matrix = Read32(rider + kCharacterWorldMatrix);
  if (!manager || host_matrix < 0x40000000 || rider_matrix < 0x40000000) return;
  uint32_t physics = Read32(rider + kActorPhysics);
  if (physics < 0x40000000 || Read32(physics) != kPhysicsVtable || Read32(physics + kPhysicsActor) != rider) {
    physics = 0;
  }
  for (uint32_t i = 0; i < 3; ++i) {
    const uint32_t bits = Read32(host_matrix + 48 + 4 * i);
    Write32(rider_matrix + 48 + 4 * i, bits);
    if (physics) {
      Write32(physics + kPhysicsPosition + 4 * i, bits);
      Write32(physics + kPhysicsVelocity + 4 * i, 0);
    }
  }
  const PPCContext saved = ctx;
  CallGame(__imp__sub_822E6C90, ctx, base, manager, rider);
  ctx = saved;
  REXLOG_INFO("Co-op: player {}'s Crash rides in another zone ({:08X}, host's {:08X}): put back on its host "
              "(now zone {:08X})", PlayerOf(rider) + 1, rider_zone, zone, Read32(rider + kActorZone));
}

// RIDERS CHANGE ZONE WITH THEIR HOST, AT THE SAME MOMENT (2026-12-15, findings/26
// s.73; the ROOT of the "players 3-4 on someone's shoulders" ghosts).
// The per-frame repair above runs AFTER the host has moved on: for a frame (or
// more) at every zone border, every teleport and cutscene move, the extra riders
// still belong to the old zone. When that zone stops running in that window it
// sends them "zone stopped" (message 30 kind 3) and the co-op catch-up SHOWS the
// hidden Crash on the focus player's shoulders: GitHub issue #2's picture. The
// original never has the gap for its one rider (player 2 moves with player 1).
// Every zone change goes through SET ZONE sub_820B1B30 (r3 actor, r4 zone:
// actor +40, then the zone's lists): directly from "actor moved" sub_822E6C90
// when the zone manager isn't walking its zones, else queued (manager +0x90) and
// applied at the end of its update (sub_822E6EC0). So, there:
//  * a HOST (a player's Crash or ridden titan carrying riders) set to a new zone:
//    each hidden rider (nobody plays it) gets the same zone in the same call;
//  * a HIDDEN RIDER about to be set to any other zone than its host's (its own
//    mask update can still place it on the host's old bone position for a frame
//    after a teleport): it gets its host's zone instead.
// Only zones, no position writes (the mask update puts the rider on the
// shoulder), and only while the manager isn't walking its zones (as the
// original's own direct call). Player 2 as the main rider is left to the
// original. Players' VISIBLE masks are left alone. The per-frame repair stays
// as a safety net; its log line should now stay quiet.
namespace {
bool HiddenRider(uint32_t actor, uint32_t* host) {
  const auto it = g_host_of.find(actor);
  if (it == g_host_of.end()) return false;
  const uint32_t holder = it->second;
  const int p = PlayerOf(actor);
  if (p < 0 || Read32(kState + 4 * uint32_t(p)) != 0) return false;               // a player's mask
  if (Read32(holder + kHolderRider) == actor && p == 1) return false;              // the original's
  *host = Read32(holder + kHolderOwner);
  return *host != 0;
}
bool g_setting_riders = false;
}  // namespace
REXCVAR_DEFINE_BOOL(coop_riders_zone_with_host, true, "CrashMoM",
                    "Hidden riders (players nobody plays) change zone at the same moment as the player carrying "
                    "them (fixes players 3-4 seen on someone's shoulders); false = one frame later, as before");
REXCVAR_DEFINE_BOOL(debug_coop_hidden_safety_nets, true, "CrashMoM",
                    "Developer: the older repairs for hidden players 3-4 (per-frame re-zone onto the host, no "
                    "co-op catch-up for them); false = off, to test the zone fix alone");
extern "C" REX_FUNC(__imp__sub_820B1B30);  // set zone (r3 actor, r4 zone)
extern "C" REX_FUNC(sub_820B1B30) {
  const uint32_t actor = ctx.r3.u32, zone = ctx.r4.u32;
  const uint32_t uber = Read32(kGameGlobal), manager = uber ? Read32(uber + kZoneManager) : 0;
  const bool may = REXCVAR_GET(coop_riders_zone_with_host) && !g_setting_riders && actor && zone &&
                   !g_host_of.empty() && LocalPlayers() > 2 && manager &&
                   Read32(manager + 0x30) == 0;  // not walking its zones
  if (!may) {
    __imp__sub_820B1B30(ctx, base);
    return;
  }
  uint32_t host = 0;
  if (HiddenRider(actor, &host)) {
    const uint32_t host_zone = Read32(host + kActorZone);
    if (host_zone && zone != host_zone) {
      if (REXCVAR_GET(debug_coop_trace)) {
        REXLOG_INFO("Co-op: player {}'s hidden Crash kept in its host's zone {:08X} (asked {:08X})",
                    PlayerOf(actor) + 1, host_zone, zone);
      }
      ctx.r4.u32 = host_zone;
    }
    __imp__sub_820B1B30(ctx, base);
    return;
  }
  const PPCContext call = ctx;
  __imp__sub_820B1B30(ctx, base);
  if (Read32(actor + kActorZone) != zone) return;
  uint32_t riders[2 * kMaxPlayers];
  int n = 0;
  for (const auto& [rider, holder] : g_host_of) {
    uint32_t h = 0;
    if (Read32(holder + kHolderOwner) == actor && HiddenRider(rider, &h) && Read32(rider + kActorZone) != zone &&
        n < int(std::size(riders))) {
      riders[n++] = rider;
    }
  }
  if (!n) return;
  const PPCContext after = ctx;
  g_setting_riders = true;
  for (int i = 0; i < n; ++i) {
    ctx = call;
    ctx.r3.u32 = riders[i];
    ctx.r4.u32 = zone;
    __imp__sub_820B1B30(ctx, base);
    if (REXCVAR_GET(debug_coop_trace)) {
      REXLOG_INFO("Co-op: player {}'s hidden Crash moves zone with its host (now {:08X})", PlayerOf(riders[i]) + 1,
                  zone);
    }
  }
  g_setting_riders = false;
  ctx = after;
}

// The holder's slot 16 (sub_82239250 = "let go", r4 = 1), called when the
// behaviour is disabled (sub_82102F28), e.g. when its Crash leaves the level:
// every rider leaves.
extern "C" REX_FUNC(sub_82239250) {
  g_releasing_all = true;
  __imp__sub_82239250(ctx, base);
  g_releasing_all = false;
}

// The holder's message handler (r3 = holder, r4 = owner, r5 = message): the
// per-frame position messages (type 39 subtype 0 and type 25 subtype 4) go to
// its main rider; send the same to each extra rider.
extern "C" REX_FUNC(sub_82238F18) {
  const PPCContext call = ctx;
  // RIDERS' PLACEMENT WITHOUT A POSE (2026-11-29, 2nd crash on an online
  // guest): its player 2 teleported into an area the guest hadn't loaded (its
  // focus = player 1, whose copy came a moment later) -> killed as a non-focus
  // body in an unloaded zone -> the respawn (sub_82297928) sent player 2's
  // holder a placement message; the original checks the pose on its type-4
  // road (0x822390C0) but not on this one: read of guest 0x1C at 0x822391E4.
  // No skeleton = no spot to put a rider on: the message is skipped.
  if (const uint32_t t = Read32(ctx.r5.u32 + 4); (t == 39 || t == 25) && Read32(ctx.r3.u32 + kHolderRider) &&
                                                  !HolderHasPose(ctx.r3.u32)) {
    return;
  }
  __imp__sub_82238F18(ctx, base);
  const uint32_t holder = call.r3.u32, type = Read32(call.r5.u32 + 4);
  if (type != 39 && type != 25) return;
  const uint32_t main_rider = Read32(holder + kHolderRider);
  // The MAIN rider stays in its host's zone too, unless it is player 2's Crash
  // (the original moves that one with player 1 at a teleport). Found
  // 2026-10-25 (findings/26 s.51): a dummy player 3 dropped out while riding
  // player 1 as the main rider; a teleport moved player 1 and left player 3's
  // hidden Crash behind in a far zone ((-342.9, 75.6, -101.2), the desert
  // spot of GitHub issue #2).
  const bool nets = REXCVAR_GET(debug_coop_hidden_safety_nets);
  if (nets && main_rider && LocalPlayers() > 2 && PlayerOf(main_rider) != 1) {
    const PPCContext keep = ctx;
    KeepRiderInHostZone(ctx, base, Read32(holder + kHolderOwner), main_rider);
    ctx = keep;
  }
  std::vector<uint32_t>* extras = ExtrasOf(holder);
  if (!extras || extras->empty()) return;
  const PPCContext after = ctx;
  if (!main_rider) return;  // (the handler only sends while it has a rider)
  for (uint32_t rider : *extras) {
    Write32(holder + kHolderRider, rider);
    ctx = call;
    __imp__sub_82238F18(ctx, base);
  }
  Write32(holder + kHolderRider, main_rider);
  if (nets) {
    for (uint32_t rider : *extras) KeepRiderInHostZone(ctx, base, Read32(holder + kHolderOwner), rider);
  }
  ctx = after;
}

// The mask's message handler (r3 = mask behaviour, r4 = its Crash, r5 =
// message). Position messages (type 56, subtype 2/3) carry the attach point's
// matrix (64 bytes at message +20, copied to *(mask +36)): extra riders sit
// to the side of the main one, along the matrix's first row.
extern "C" REX_FUNC(sub_82237960) {
  const PPCContext call = ctx;
  __imp__sub_82237960(ctx, base);
  const uint32_t message = call.r5.u32, rider = call.r4.u32;
  if (Read32(message + 4) != 56) return;
  const uint32_t kind = Read32(message + 16);
  if (kind != 2 && kind != 3) return;
  for (auto& [holder, extras] : g_extra_riders) {
    for (size_t k = 0; k < extras.size(); ++k) {
      if (extras[k] != rider) continue;
      const uint32_t matrix = Read32(call.r3.u32 + 36);
      auto f = [&](uint32_t o) { uint32_t b = Read32(matrix + o); float v; std::memcpy(&v, &b, 4); return v; };
      auto set = [&](uint32_t o, float v) { uint32_t b; std::memcpy(&b, &v, 4); Write32(matrix + o, b); };
      const float side = (k == 0 ? 1.0f : -1.0f) * kExtraRiderSpacing;
      for (int c = 0; c < 3; ++c) set(48 + 4 * c, f(48 + 4 * c) + side * f(4 * c));
      return;
    }
  }
}

// =============================================================================
// "May I turn into a mask?" (sub_82235CB8, r3 = my co-op behaviour, my Crash at
// +32; one caller, Crash's fight-tree helper sub_821A8440). The original, for two
// players: nobody is entering a mask (state 3) and no sub-state 7 (players 1-2),
// the other player is on screen (sub_82235978, itself two-player gated), and
// PLAYER 1 AND PLAYER 2 ARE BOTH ON FOOT. Found 2026-10-04: with player 2 a
// mask, players 3-4 could never turn into one (their B did nothing). For every
// local player: nobody entering a mask, no sub-state 7, the original's on-screen
// check, I am on foot, and my host (sub_82235B10: the nearest Crash on foot) is
// on foot with room for one more mask (three per Crash). A Crash that carries
// masks may turn into one: its riders follow it (g_orphans above).
// With --coop_mask_from_anywhere (default) the on-screen check is dropped, for
// two players too (then this function answers for them as well: same rules
// with one partner).
// =============================================================================
extern "C" REX_FUNC(__imp__sub_82235CB8);
extern "C" REX_FUNC(__imp__sub_82235978);  // false = the other player may be the host (on screen)

// THE B THAT OPENS A MENU ISN'T A MASK REQUEST (2026-10-23). B at an object
// (the chest, a totem) interacts on its PRESS (menu_input.cpp,
// sub_8214A9A8); its RELEASE, a few frames later and before the menu is up,
// was then heard as "turn into a mask" (released B with a partner around):
// player 1 opened the chest in a 4-player game and came back a mask (log:
// "interacted" 34 ms before "may player 1 turn into a mask? yes", the screen
// 0.47 s after). The game's own 2-player chest did it too. Two ways in:
//   * the ordinary "turn into a mask" below (sub_82235CB8);
//   * "is this Crash off screen?" (sub_82235978, r3 = a co-op behaviour, r4
//     = the actor), which also drives the game's CATCH-UP (findings/28 s.4):
//     off screen + B released = sub-state 5, "forced into a mask", decided in
//     the co-op update sub_82234FB0 WITHOUT asking sub_82235CB8; and while the
//     chest's screen is up the camera is the MENU's: everyone is off screen.
// Both answer "no" / "on screen" for a player who interacted in the last 1.5 s
// and while the outfit chest is up or has just closed (outfits.h).
bool BelongsToAMenu(int player) {
  return outfits::ChestJustUsed() || menu_input::InteractedRecently(player);
}
// Could someone carry player `me`'s mask right now? Another player ON FOOT
// (state 2) whose holder has room. Players mid-transformation (state 3) and
// not joined (0) don't count.
bool HasMaskHost(int me) {
  for (int p = 0; p < LocalPlayers(); ++p) {
    if (p == me || Read32(kState + 4 * p) != 2) continue;
    const uint32_t holder = HolderOf(CharacterOf(p));
    if (!holder || !WallsAllowRide(me, p)) continue;
    const std::vector<uint32_t>* extras = ExtrasOf(holder);
    const int riders = (Read32(holder + kHolderRider) != 0) + (extras ? int(extras->size()) : 0);
    if (riders < 1 + kMaxExtraRiders) return true;
  }
  return false;
}
// THE CATCH-UP WITH NOBODY TO CATCH UP TO (2026-10-25, findings/26 s.44). The
// co-op update's own call (0x82234FF0, r4 = my Crash) decides the catch-up:
// off screen + B released = forced into a mask, WITHOUT the "may I turn into a
// mask" gate below. Found in a 2-player game (players 1 and 4, mask / unmask
// over and over): player 4 started turning into a mask, player 1 (off screen)
// let go of B 0.45 s later, the catch-up asked for a partner, nobody else was
// on foot, and the partner lookup fell back to the ORIGINAL rule: player 2,
// who wasn't playing. Player 1's mask rode player 2's hidden Crash (parked at
// the level start), player 4's followed, and that hidden Crash became the
// camera's focus: camera stuck up there, respawns teleported there, reticles
// frozen, level exits closed (they wait for the focus player). The ordinary
// B already refuses in that moment (nobody may enter a mask while another
// does); now the catch-up does too: no possible host = "on screen".
// Only joined players (not joined = the original's own handling of the hidden
// player-2 Crash at a level start).
extern "C" REX_FUNC(sub_82235978) {
  const int player = PlayerOf(ctx.r4.u32);
  // SPLIT SCREEN: every player sees themself in their own view, so nobody is
  // "off screen" (this test asks the ONE game camera = the first view's
  // player's). For EVERY caller: the catch-up (0x82234FF4: it would force a
  // far player into a mask) and the death states of Crash's compiled tree
  // (sub_821ABF28 -> sub_821ABF70 / sub_821ABFB8, branches 996 on screen /
  // 997 off screen: off screen skipped the "Please Wait" countdown and put a
  // far player who died straight back as a mask; findings/70 s.10).
  // (On(), not Active(): at the moment of death the dying player has no view
  // any more, so the view count is 1, yet it must still count as on screen.)
  if (split_screen::On()) {
    ctx.r3.u64 = 0;
    return;
  }
  if (BelongsToAMenu(player) || net::BlockRemoteMaskEntry(player)) {
    ctx.r3.u64 = 0;
    return;
  }
  if (uint32_t(ctx.lr) == 0x82234FF4 && player >= 0 && Read32(kState + 4 * player) != 0 &&
      !HasMaskHost(player)) {
    ctx.r3.u64 = 0;
    return;
  }
  __imp__sub_82235978(ctx, base);
}
extern "C" REX_FUNC(sub_82235CB8) {
  const int n = LocalPlayers();
  const bool anywhere = REXCVAR_GET(coop_mask_from_anywhere);
  // The B that opened a menu / the outfit picker: no (see BelongsToAMenu).
  // (Split screen: masks as in the original, by choice with B; 2026-11-22.)
  // Online co-op: also refuse turning a remote player into a mask unless their
  // own PC confirmed coop_state == 1 (mask) or 3 (entering mask), so pressing B
  // near a totem/NPC on their PC never accidentally masks them on ours.
  const int req_player = PlayerOf(Read32(ctx.r3.u32 + 32));
  if (BelongsToAMenu(req_player) || net::BlockRemoteMaskEntry(req_player)) {
    ctx.r3.u64 = 0;
    return;
  }
  // (Underground players may turn into a mask, as in the original: checked
  // 2026-12-03 with only the original's rules, one screen and two players: a
  // digger's B made him a mask on the other digger. A mask that lets go of a
  // digging host digs too; with DIG SPOTS FOR ANY NUMBER OF DIGGERS that player
  // digs out on their own.)
  if (n <= 2 && !anywhere) {
    __imp__sub_82235CB8(ctx, base);
    return;
  }
  const uint32_t me_behaviour = ctx.r3.u32, me = Read32(me_behaviour + 32);
  bool may = true;
  for (int p = 0; p < n && may; ++p) {
    may = Read32(kState + 4 * p) != 3 && Read32(kSubState + 4 * p) != 7;
  }
  const int my_player = PlayerOf(me);
  may = may && my_player >= 0 && Read32(kState + 4 * my_player) == 2;
  // IN A FIGHT, EVERY PARTNER OUTSIDE ITS WALLS: no, with the game's crossed-out
  // button and its sound (this is only asked once the button was pressed).
  if (may) {
    bool partner = false, reachable = false;
    for (int p = 0; p < n; ++p) {
      if (p == my_player || Read32(kState + 4 * p) != 2) continue;
      partner = true;
      reachable |= WallsAllowRide(my_player, p);
    }
    if (partner && !reachable) {
      prompt_icons::ShowNoMask(ctx, base, my_player);
      ctx.r3.u64 = 0;
      return;
    }
  }
  uint32_t host = 0;
  if (may) {
    host = CallGame(sub_82235B10, ctx, base, me_behaviour, me);
    const int host_player = PlayerOf(host);
    const uint32_t holder = HolderOf(host);
    const std::vector<uint32_t>* extras = holder ? ExtrasOf(holder) : nullptr;
    const int riders = holder ? (Read32(holder + kHolderRider) != 0) + (extras ? int(extras->size()) : 0) : 0;
    may = host_player >= 0 && host_player != my_player && Read32(kState + 4 * host_player) == 2 &&
          holder && riders < 1 + kMaxExtraRiders &&
          (anywhere || (CallGame(__imp__sub_82235978, ctx, base, me_behaviour, host) & 0xFF) == 0);
  }
  ctx.r3.u64 = may ? 1 : 0;
  if (REXCVAR_GET(debug_coop_trace)) {  // each distinct answer once per (me, host)
    static std::set<std::tuple<uint32_t, uint32_t, bool>> seen;
    if (seen.insert({me, host, may}).second) {
      REXLOG_INFO("Co-op: may player {} turn into a mask (host {:08X})? {}", my_player + 1, host,
                  may ? "yes" : "no");
    }
  }
}

// =============================================================================
// "THE OTHER PLAYER" BY NUMBER (findings/26 s.24). CCoOpBehaviour (r3 = it, my
// player at +36, my Crash at +32) asks sub_82235B00 for the other player's
// NUMBER: "1 if I'm player 1, else 0" -- player 2 for player 1, player 1 for
// everyone else. Found 2026-10-05 while giving players 3-4 their own drop-out
// countdown: four script-reachable co-op functions still tied players 3-4 to
// player 1 or 2 through it (method names from the registration at 0x82235E70..):
//   IsOtherPlayerDigging          sub_82234AE0  digging byte of "the other"
//   DeatchFromOtherPlayerAndUnhide sub_82235258 leave a mask: at the host's
//                                               height if the host digs
//   IsOkayToLeaveMaskState        sub_82235A80  no while "the other" is DYING (7)
//   Drop Out (front end 48/7)     sub_822357B0  below
//   ForceOtherPlayerToBecomeMask  sub_82235B70  below (rewritten)
// With more than two players "the other" = my partner by sub_82235B10: the
// Crash carrying me if I'm a mask, else the nearest Crash on foot -- the same
// partner the mask code already uses. Inside Drop Out it is one of my riders.
// =============================================================================
extern "C" REX_FUNC(__imp__sub_82235B00);
extern "C" REX_FUNC(__imp__sub_822357B0);
extern "C" REX_FUNC(__imp__sub_82235B70);

namespace more_players {
namespace {
constexpr uint32_t kBehaviourCrash = 32, kBehaviourPlayer = 36;  // CCoOpBehaviour
// Sub-states (registration at 0x8223619C): 0 JOINING_GAME, 1 DEAD, 2 DISPLAYING_NO_EXIT_ERROR,
// 3 LEAVING_MASK, 5 BEING_FORCED_INTO_MASK, 7 DYING; unnamed: 4 (forced out of the mask: Drop
// Out's rider), 6 (dropped out), 8 (a mask dropping out), 9 (nothing going on).
constexpr uint32_t kSubForcedOutOfMask = 4, kSubForcedIntoMask = 5, kSubDroppedOut = 6;
uint32_t g_dropping_out = 0;  // the CCoOpBehaviour inside its Drop Out (sub_822357B0)

// The players riding Crash `crash` as masks (state 1 mask / 3 entering one).
std::vector<int> RidersOf(uint32_t crash) {
  std::vector<int> riders;
  const uint32_t holder = HolderOf(crash);
  if (!holder) return riders;
  for (int q = 0; q < LocalPlayers(); ++q) {
    const uint32_t c = CharacterOf(q), s = Read32(kState + 4 * q);
    if (!c || c == crash || (s != 1 && s != 3)) continue;
    auto it = g_host_of.find(c);
    if ((it != g_host_of.end() && it->second == holder) || Read32(holder + kHolderRider) == c) riders.push_back(q);
  }
  return riders;
}
}  // namespace
}  // namespace more_players

extern "C" REX_FUNC(sub_82235B00) {
  if (LocalPlayers() <= 2) {
    __imp__sub_82235B00(ctx, base);
    return;
  }
  const uint32_t behaviour = ctx.r3.u32;
  const int me = int(Read32(behaviour + kBehaviourPlayer));
  int other = -1;
  if (g_dropping_out == behaviour) {
    // Drop Out's "the other" (only on its "someone rides me / nobody else plays"
    // path): my first rider, else a player not in the game (= nothing to do).
    const std::vector<int> riders = RidersOf(Read32(behaviour + kBehaviourCrash));
    if (!riders.empty()) other = riders.front();
    for (int q = 0; q < LocalPlayers() && other < 0; ++q) {
      if (q != me && Read32(kState + 4 * q) == 0) other = q;
    }
  } else {
    other = PlayerOf(CallGame(sub_82235B10, ctx, base, behaviour, Read32(behaviour + kBehaviourCrash)));
  }
  if (other < 0 || other == me) {
    __imp__sub_82235B00(ctx, base);
  } else {
    ctx.r3.u64 = uint32_t(other);
  }
}

// DROP OUT (pause menu; the front end sends 48/7 to the player's Crash,
// sub_82266040; CCoOpBehaviour's handler sub_822357B0). The original: a mask (or
// one entering) -> sub-state 8. On foot: if players 1 AND 2 are both in game ->
// path A (my partner gets a "where to stand" message if needed, I leave: state 0,
// sub-state 5); else path B: "the other" (it rides me) is forced out of its mask
// (sub-state 4), then I leave the same way. For more players (midasm hooks on
// the two state reads at 0x822357EC / 0x822357F8 + this wrapper): path A when
// nobody rides me and someone else is in game, path B otherwise; path B's
// "other" = my first rider (sub_82235B00 above), the remaining riders get
// sub-state 4 here. Before: player 3 dropping out with player 2 a mask set
// PLAYER 1's sub-state to 4 and left player 3's own riders on a vanished Crash.
extern "C" REX_FUNC(sub_822357B0) {
  const uint32_t behaviour = ctx.r3.u32;
  const int me = int(Read32(behaviour + kBehaviourPlayer));
  const uint32_t my_state = me >= 0 && me < kMaxPlayers ? Read32(kState + 4 * me) : 0;
  if (LocalPlayers() <= 2 || my_state == 1 || my_state == 3) {
    __imp__sub_822357B0(ctx, base);
    return;
  }
  const std::vector<int> riders = RidersOf(Read32(behaviour + kBehaviourCrash));
  g_dropping_out = behaviour;
  __imp__sub_822357B0(ctx, base);
  g_dropping_out = 0;
  for (int q : riders) {  // path B freed the first; every rider of mine leaves its mask
    if (Read32(kSubState + 4 * q) != kSubForcedOutOfMask) Write32(kSubState + 4 * q, kSubForcedOutOfMask);
  }
  if (REXCVAR_GET(debug_coop_trace)) {
    REXLOG_INFO("Co-op: player {} drops out ({} rider(s) forced out of their masks)", me + 1, riders.size());
  }
}

// Midasm hooks before "cmpwi r11,2" at 0x822357F0 / 0x822357FC (r11 = player 1's
// / player 2's state just read; r31 = the behaviour): with more players both
// answer "in game" (2) for path A, else 0 (path B).
void MorePlayersDropOutPath(PPCRegister& r11, PPCRegister& r31) {
  if (LocalPlayers() <= 2) return;
  const uint32_t behaviour = r31.u32;
  const int me = int(Read32(behaviour + kBehaviourPlayer));
  bool someone_else_plays = false;
  for (int q = 0; q < LocalPlayers(); ++q) someone_else_plays |= q != me && Read32(kState + 4 * q) == 2;
  const bool path_a = someone_else_plays && RidersOf(Read32(behaviour + kBehaviourCrash)).empty();
  r11.u64 = path_a ? 2 : 0;
}

// =============================================================================
// THE FIGHT TREE'S "DROPPED OUT / FORCED INTO A MASK" STEP (findings/26 s.31).
// Every frame, a fight tree whose actor belongs to a player with sub-state 5
// (forced into a mask: Drop Out on foot) or 6 (dropped out) runs sub_820C0EF0
// (r3 = the tree, actor at +16; caller sub_820C10A0) to pick the exit that puts
// that player away. The original:
//   * the actor is player 1's or 2's TITAN (game object +24 / +28): the titan
//     ejects its Crash (sub_82235678(Crash, titan)), no exit;
//   * my state is not "not joined": exit to EnterMaskState (state 3);
//   * my state is "not joined" (Drop Out already set it): only if THE OTHER
//     PLAYER is in game (state 2) -- player 2 for player 1, player 1 for
//     everyone else -- exit to CoOpNotJoinedGame, whose action runs
//     HideAndAttachToOtherPlayer (the dropped Crash hides as a mask on a
//     player in game); else nothing.
// Found 2026-10-06: player 1 dropping out with only player 3 in game stayed a
// "ghost" (a hittable-by-nothing Crash still steered by the pad, no HUD, no way
// back in; player 3 could no longer pause): "the other" was player 2, not in
// game, so the tree never left its state. A trace of the tree's transitions
// (sub_820C1578) and pending exits (tree +144, sub_820C11E8) in a two-player
// drop (exit 1044 -> CoOpNotJoinedGame 1051 -> HideAndAttach) vs a three-player
// one (no exit at all) led here. Same bug for players 3-4 while player 1 is out.
// =============================================================================

// Midasm hook before "cmpwi r11,2" at 0x820C0FA0 (r11 = "the other player"'s
// state just read, r29 = my player number): with more than two local players,
// "in game" when ANY other player is in game on foot (a mask always rides one).
void MorePlayersTreeOtherInGame(PPCRegister& r11, PPCRegister& r29) {
  if (LocalPlayers() <= 2) return;
  const int me = int(int32_t(r29.u32));
  bool someone_else = false;
  for (int q = 0; q < LocalPlayers(); ++q) someone_else |= q != me && Read32(kState + 4 * q) == 2;
  r11.u64 = someone_else ? 2 : 0;
}

// Players 3-4's titans: the original only recognises players 1-2's (+24 / +28)
// and would treat player 3's titan like a Crash (exit to EnterMaskState). Their
// titan ejects its Crash the same way, no exit (-1).
extern "C" REX_FUNC(__imp__sub_820C0EF0);
extern "C" REX_FUNC(__imp__sub_82235678);
extern "C" REX_FUNC(sub_820C0EF0) {
  const uint32_t actor = Read32(ctx.r3.u32 + 16);
  for (int p = 2; p < LocalPlayers() && actor; ++p) {
    if (TitanOfPlayer(p) != actor) continue;
    CallGame(__imp__sub_82235678, ctx, base, CharacterOf(p), actor);
    ctx.r3.u64 = uint32_t(-1);
    return;
  }
  __imp__sub_820C0EF0(ctx, base);
}

// =============================================================================
// COMBAT BARRIERS LIGHT UP FOR EVERY PLAYER (findings/26 s.36).
// CWorldCombatBarrierBehaviour (vtable 0x8203767C) = the purple walls that close
// an arena (e.g. Wumpa Island's fight right after the NV mail). Its update
// (slot 4 sub_8222FE00) walks the barrier list (global 0x8259B100) and calls
// sub_82230D18 for each one: that gathers TWO positions (players 1-2: the titan
// they ride at game object +24 / +28, else their Crash at +16 / +20; loop ends
// at r30 == 24) and, per wall vertex, takes the smaller ground distance (x, z)
// to either of them (f8 = "far" to start, 0x82230EA4-0x82230F24). The wall's
// glow follows that distance: a wall nobody of the two is near stays invisible.
// Players 3-4 still bump into it (the collision is separate), so for them it
// was an invisible wall until player 1 or 2 came close.
// Found 2026-10-09 from a 4-player report (the wall showed only near P1/P2):
// the class name by RTTI, then xexdis 0x82230D18-0x82231058.
// =============================================================================

// Midasm hook at 0x82230F24 (fcmpu cr6,f0,f8; both "smaller?" paths meet
// there): f0 = the squared ground distance from the vertex r11 (x at +0, z at
// +8) to the nearer of players 1-2. Ours lowers it to players 3-4's when they
// are nearer, computed the same way (single-precision, x and z only).
void MorePlayersBarrierNearest(PPCRegister& f0, PPCRegister& r11) {
  if (LocalPlayers() <= 2) return;
  auto read_float = [](uint32_t a) {
    const uint32_t b = Read32(a);
    float f;
    std::memcpy(&f, &b, 4);
    return f;
  };
  const float vx = read_float(r11.u32), vz = read_float(r11.u32 + 8);
  float nearest = float(f0.f64);
  for (int p = 2; p < LocalPlayers(); ++p) {
    if (Read32(kState + 4 * p) == 0) continue;  // not joined: nobody to light it for
    const uint32_t titan = TitanOfPlayer(p);    // like the original: the titan they ride first
    float at[3];
    if (!PositionOf(titan ? titan : CharacterOf(p), at)) continue;
    const float dx = vx - at[0], dz = vz - at[2];
    const float d = dz * dz + dx * dx;
    if (d < nearest) nearest = d;
  }
  f0.f64 = nearest;
}

// ForceOtherPlayerToBecomeMask (script method; Crash.bfig calls it right before
// InteractWithInteractable). The original: when players 1 AND 2 are both in game
// and neither is being forced into a mask / dropped out (sub-states 5 / 6), "the
// other" gets sub-state 5 (its Crash turns into a mask on the caller). For more
// players: when I'm in game and not 5 / 6, EVERY other player in game who isn't
// 5 / 6 gets 5 (three masks fit on one Crash).
extern "C" REX_FUNC(sub_82235B70) {
  // Online co-op: interacting with an NPC, chest, or totem must NEVER force
  // other connected players into masks on your shoulders!
  if (net::Active()) return;
  if (LocalPlayers() <= 2) {
    __imp__sub_82235B70(ctx, base);
    return;
  }
  const int me = int(Read32(ctx.r3.u32 + kBehaviourPlayer));
  if (me < 0 || me >= kMaxPlayers || Read32(kState + 4 * me) != 2) return;
  auto busy = [](int q) {
    const uint32_t s = Read32(kSubState + 4 * q);
    return s == kSubForcedIntoMask || s == kSubDroppedOut;
  };
  if (busy(me)) return;
  for (int q = 0; q < LocalPlayers(); ++q) {
    if (q == me || Read32(kState + 4 * q) != 2 || busy(q)) continue;
    Write32(kSubState + 4 * q, kSubForcedIntoMask);
    if (REXCVAR_GET(debug_coop_trace)) REXLOG_INFO("Co-op: player {} forces player {} into a mask", me + 1, q + 1);
  }
}

// The HUD controller's three "flash" methods with a player number
// (sub_8226AB18 / AB78 / ABD8): more_players_hud.cpp (players 3-4's displays). Found
// 2026-10-04: for player 3 the original used the controller's +20 (0 / 1) as
// the display: a mojo froze the game ("write of guest 0x00000110").

// THE COMBO METERS (CComboCounter, front end +1852 + 3152 * p, two of them):
// players 3-4's are in more_players_frontend.cpp (with the lock-on arrows,
// counter prompts and reticles). Found 2026-10-04: a mojo collected by player 3
// or 4 updated "player 3's meter" = other front end fields.

// THE MOJO MULTIPLIERS (findings/26 s.17): front end +8572 + 4p (index (2143 +
// p) * 4), two of them; +8580.. are other front end fields (bytes at +8580,
// +8584.., +8588.., flags +8592). Crash's collect code (sub_821ACAD8) multiplies
// every mojo by its player's multiplier: for player 3 it read +8580 as one.
// That was the 50 / 100 million mojos and the endless "Level Up!" screens
// (found 2026-10-04 after the tracker skip above did not stop them). Players
// 3-4's multipliers live in our block; the 4 sites: raise (sub_82263690,
// then the game's sub_822E1010 as the original), reset to 1 (sub_822636B8),
// Crash's collect read and the HUD display's read (hooks).
constexpr uint32_t kMultiplierIndexBase = 2143 * 4;  // byte offset of player 1's
extern "C" REX_FUNC(__imp__sub_82263690);
extern "C" REX_FUNC(__imp__sub_822E1010);
extern "C" REX_FUNC(sub_82263690) {  // r3 = front end, r4 = player: multiplier + 1
  const int32_t p = int32_t(ctx.r4.u32);
  if (p < 2 || p >= kMaxPlayers) {
    __imp__sub_82263690(ctx, base);
    return;
  }
  const uint32_t slot = g_block + kBlockMultipliers + 4 * (p - 2);
  Write32(slot, Read32(slot) + 1);
  // as the original's tail call: r3 = *(game + 96), r4 = 0
  ctx.r3.u64 = Read32(Read32(kGameGlobal) + 96);
  ctx.r4.u64 = 0;
  __imp__sub_822E1010(ctx, base);
}
extern "C" REX_FUNC(__imp__sub_822636B8);
extern "C" REX_FUNC(sub_822636B8) {  // r3 = front end, r4 = player: multiplier = 1
  const int32_t p = int32_t(ctx.r4.u32);
  if (p < 2 || p >= kMaxPlayers) {
    __imp__sub_822636B8(ctx, base);
    return;
  }
  Write32(g_block + kBlockMultipliers + 4 * (p - 2), 1);
}
// ... a read "lwzx rD,index,front end" just happened (index = (2143 + p) * 4).
void MorePlayersMultiplierRead(PPCRegister& index, PPCRegister& value) {
  if (index.u32 >= kMultiplierIndexBase + 8 && index.u32 < kMultiplierIndexBase + 16) {
    value.u64 = Read32(g_block + kBlockMultipliers + index.u32 - kMultiplierIndexBase - 8);
  }
}

// Player p's character, for the other modules (more_players.h).
int more_players::BuildingSpawnFor() { return g_building_spawn_for; }

uint32_t more_players::CharacterOfPlayer(int p) {
  return p >= 0 && p < kMaxPlayers ? CharacterOf(p) : 0;
}

// The game object's +24 list (players 1-2) / our block (3-4), as sub_8226FC88 reads it.
uint32_t more_players::TitanOfPlayer(int p) {
  if (p < 0 || p >= kMaxPlayers) return 0;
  return p < 2 ? Read32(0x825B0008 + 24 + 4 * p) : Read32(g_block + kBlockTitans + 4 * (p - 2));
}

// --debug_coop_trace: where every player's Crash is (with each state change).
// Found the NaN position of the safety net above this way.
namespace more_players {
namespace {
void TracePositions() {
  std::string line;
  for (int p = 0; p < LocalPlayers(); ++p) {
    float at[3];
    if (PositionOf(CharacterOf(p), at)) line += fmt::format("  P{} ({:.1f}, {:.1f}, {:.1f})", p + 1, at[0], at[1], at[2]);
    else line += fmt::format("  P{} -", p + 1);
  }
  REXLOG_INFO("Co-op: positions{}", line);
}
}  // namespace
}  // namespace more_players

// DEATHS WITH THREE OR FOUR PLAYERS (findings/26 s.23). What happens when a
// player dies is written in the scripts (script/objectives/objectives.lua),
// four objectives, each "WAIT_NumPlayers(n) AND WAIT_PlayerIsDead(p), then
// DO_ResetPlayer(p, drop)":
//   OnePlayerOutOfPack_P1_Dies / _P2_Dies   n = 1: fade out, back at the
//                                           checkpoint (drop = false)
//   TwoPlayersOutOfPack_P1_Dies / _P2_Dies  n = 2: the dead player drops out
//                                           (drop = true: back to the mask,
//                                           Join Game), the other plays on
// "n" = players IN GAME (state 2, sub_82270590). With three or four in game no
// objective matched, and players 3-4 have none: a dead player lay on the ground
// for good (found 2026-10-05 with the cheat menu's Kill: players 2-4 stayed
// down, states 2 2 2 2; with two players player 2 dropped out as it should).
// Three answers make the scripts' own rules cover four players:
//   1. WAIT_NumPlayers(2) is "two OR MORE in game" (only these objectives and
//      one more n = 1 rule use WAIT_NumPlayers).
//   2. WAIT_PlayerIsDead(player 2) is "one of players 2-4 in game is dead";
//      we remember which.
//   3. DO_ResetPlayer(player 2) resets the one remembered.
// "Dead" = the game object's alive byte +36 + player (CRequirementActorIsDead
// sub_822A01E8 reads it; Crash's code writes it by his own player number, so
// players 3-4's are at +38 / +39, which nothing else uses).
namespace more_players {
namespace {
constexpr uint32_t kGameObject = 0x825B0008;   // sub_82270608's singleton
constexpr uint32_t kGameObjectAlive = 36;      // byte per player: 0 = dead
int g_dead_standing_for_two = -1;  // the player "player 2" means for the reset (game thread)
}  // namespace
}  // namespace more_players

// CRequirementNumPlayers check (r3 = it, its +8 = n): count == n; for n = 2
// "two or more".
extern "C" REX_FUNC(__imp__sub_822A3178);
extern "C" REX_FUNC(sub_822A3178) {
  const uint32_t wanted = Read32(ctx.r3.u32 + 8);
  if (wanted != 2 || LocalPlayers() <= 2) {
    __imp__sub_822A3178(ctx, base);
    return;
  }
  uint32_t n = 0;
  for (int p = 0; p < kMaxPlayers; ++p) n += Read32(kState + 4 * p) == 2;
  ctx.r3.u64 = n >= 2 ? 1 : 0;
}

// CRequirementActorIsDead check (WAIT_PlayerIsDead; r3 = it, its +20 = the
// player, -1 = an actor by name): for player 2, any of players 2-4 in game.
// ONLINE: ANOTHER PC'S PLAYER IS NEVER DEAD HERE (2026-12-23 playtest, 200+
// ms). Their copy's alive byte can drop here on its own (the copy trapped
// under the ground after a dig: "player 2 is dead: the scripts' player-2 death
// rule takes it" on the host while the guest played on), and this rule then
// dropped them out on THIS PC: a mask on the host's back, "shooting", while
// on their own PC they ran around on foot, for up to 2 minutes. Their real
// death is their own PC's call and arrives as its message (net/mask_sync:
// state 0 -> lost_controller::DropOut). So during the check every other PC's
// player in game reads alive WHILE THEIR PC SAYS THEY'RE ON FOOT; the bytes
// come back after. Once their PC says "out" (or a mask), the rule runs as
// before and finishes the copy's death (tested: a guest killed on their own
// PC, the host's copy followed into the mask).
namespace more_players {
namespace {
// Is p the only player ON FOOT (state 2)? A mask (state 1) rides somebody and
// can't play on alone, so it doesn't count: the level's own rule counts the
// same way (WAIT_NumPlayers, sub_822A3178: only state 2). It used to count
// here (any state but "out"): with the host a mask on the guest's back, the
// guest's death never reached the host's rule, only the guest's level started
// over at the checkpoint, and the host kept the old fight's titans and tied
// the guest's new ones to them (findings/72 s.25).
bool NobodyElseOnFoot(int p) {
  for (int q = 0; q < kMaxPlayers; ++q) {
    if (q != p && Read32(kState + 4 * q) == 2) return false;
  }
  return true;
}
}  // namespace
bool LastOnFootDied(int p, bool take) { return NobodyElseOnFoot(p) && net::mask_sync::OwnerDied(p, take); }
namespace {
struct RemoteAliveForCheck {
  uint8_t saved[kMaxPlayers] = {};
  bool touched[kMaxPlayers] = {};
  RemoteAliveForCheck() {
    if (!net::Active()) return;
    for (int p = 0; p < kMaxPlayers; ++p) {
      if (p == net::LocalSlot() || Read32(kState + 4 * p) != 2) continue;
      // Their PC agrees they're gone (said "out" / a mask): the game's own
      // death rule finishes the copy's death here, as before (mask_sync leaves
      // a copy that is dying to it).
      if (!net::mask_sync::OwnerSaysOnFoot(p)) continue;
      // THE LAST ONE IN THE GAME DIED (2026-12-24): their PC never says "out"
      // (the game restarts at the checkpoint instead), so this kept their
      // death from every other PC: with the host out and a guest the last to
      // die, only the guest's fight started over, the host's went on, and the
      // guest was pulled back into it. Their PC says they are dying and nobody
      // else is on foot: the death is real, and the level's own rule restarts
      // at the checkpoint on every PC, as it does with all players on one.
      // (The copy's own alive byte doesn't say it: the copy is put into its
      // owner's states and may never "die" by itself. The owner's word does.)
      const bool died = LastOnFootDied(p, /*take=*/true);
      uint8_t* alive = Guest(kGameObject + kGameObjectAlive + p);
      if ((*alive != 0) != died) continue;  // reads right as it is
      saved[p] = *alive;
      touched[p] = true;
      *alive = died ? 0 : 1;
      if (died) continue;
      static int told = 0;
      if (told++ < 10) REXLOG_INFO("Online: player {} reads dead here: not this PC's call, their PC decides", p + 1);
    }
  }
  ~RemoteAliveForCheck() {
    for (int p = 0; p < kMaxPlayers; ++p) {
      if (touched[p]) *Guest(kGameObject + kGameObjectAlive + p) = saved[p];
    }
  }
};
}  // namespace
}  // namespace more_players

// THE LEVEL'S DEATH ZONES AND ANOTHER PC'S PLAYER (2026-12-25, findings/72
// s.29). Under every level lies a CDeathTriggerVolumeBehaviour (vtable
// 0x8202D864; slot 19 = sub_8213D120: somebody came in, r4 = the actor): it
// sends the actor message 12 / 1, "you are falling to your death". Two answers
// matter here: the Crash's life ends, and his camera interest (sub_82105B50)
// takes the spot he is at as a FIXED camera point (+0x20, flag +0x38 bit
// 0x10), so the camera stays up while he falls.
// A partner's dig carries his COPY through the ground, past that zone, while
// he himself goes straight to the spot below on his PC. His copy "died" (that
// was refused already, RemoteAliveForCheck above) and kept the fixed camera
// point for good: whoever watched him from then on, dead or as his mask, looked
// at a piece of rock (playtest: "the camera doesn't follow him any more").
// A copy's life is its own PC's decision, so the zone has nothing to say to
// it, unless that PC says they are dying: then it falls like its owner.
extern "C" REX_FUNC(__imp__sub_8213D120);
extern "C" REX_FUNC(sub_8213D120) {
  using namespace more_players;
  const uint32_t actor = ctx.r4.u32;
  for (int p = 0; actor && net::Active() && p < kMaxPlayers; ++p) {
    if (p == net::LocalSlot() || (actor != CharacterOfPlayer(p) && actor != TitanOfPlayer(p))) continue;
    if (net::mask_sync::OwnerSaysDying(p)) break;
    REXLOG_INFO("Online: player {}'s copy passes a death zone of the level: not this PC's call", p + 1);
    return;
  }
  __imp__sub_8213D120(ctx, base);
}

extern "C" REX_FUNC(__imp__sub_822A01E8);
extern "C" REX_FUNC(sub_822A01E8) {
  const RemoteAliveForCheck remote_alive;  // ONLINE (above)
  if (int32_t(Read32(ctx.r3.u32 + 20)) != 1 || LocalPlayers() <= 2) {
    __imp__sub_822A01E8(ctx, base);
    return;
  }
  int dead = -1;
  for (int p = 1; p < LocalPlayers() && dead < 0; ++p) {
    if (Read32(kState + 4 * p) == 2 && *Guest(kGameObject + kGameObjectAlive + p) == 0) dead = p;
  }
  if (dead >= 0) {
    g_dead_standing_for_two = dead;
    if (REXCVAR_GET(debug_coop_trace)) {
      REXLOG_INFO("Co-op: player {} is dead: the scripts' player-2 death rule takes it", dead + 1);
    }
  }
  ctx.r3.u64 = dead >= 0 ? 1 : 0;
}

// CActionResetPlayer's work (DO_ResetPlayer; r3 = it, its +8 = the player):
// "player 2" = the one the death rule found.
extern "C" REX_FUNC(__imp__sub_82297928);
extern "C" REX_FUNC(sub_82297928) {
  const uint32_t action = ctx.r3.u32;
  const int dead = g_dead_standing_for_two;
  if (Read32(action + 8) != 1 || dead <= 1) {
    __imp__sub_82297928(ctx, base);
    return;
  }
  g_dead_standing_for_two = -1;
  if (REXCVAR_GET(debug_coop_trace)) REXLOG_INFO("Co-op: reset of player 2 goes to player {}", dead + 1);
  Write32(action + 8, uint32_t(dead));
  __imp__sub_82297928(ctx, base);
  Write32(action + 8, 1);
}

// "ANY PLAYER" OBJECTIVE CHECKS FOR PLAYERS 3-4 (findings/26 s.74).
// Three objective requirements ask about one player (their +0x10, PowerUpState +8; the
// per-player helper takes r3 = the requirement, r4 = the player) or, with
// -2, about ANY player:
//   CRequirementJackingEnemyType  slot 1 sub_822A2AD0, helper sub_822A2B48:
//     "is that player riding a titan of this kind?" (the titan's type name
//     at the requirement +8);
//   CRequirementPowerUpState      slot 1 sub_822A3910, helper sub_822A3988;
//   CRequirementStoredActorType   slot 1 sub_822A4D30, helper sub_822A4DA8:
//     "has that player pocketed one?".
// The "any" loop is written `p = 0; ... addi p,p,1; cmpwi p,1; ble` = players
// 1-2 only (a compare with 1, so the 2026-10-04 audit of "compare with 2"
// loops missed it; a scan of the whole code for that shape finds exactly these
// three). The helpers themselves already answer for players 3-4 (their
// character lookups are hooked: MorePlayersActorGuard / Read at 0x822A2B74,
// 0x822A39B4, 0x822A4DCC; a player 3-4 who hasn't joined = no character = no).
// FOUND (2026-12-19): the level's "forgiving" titan spawns (an area that
// needs a Ratcicle spawns a fresh enemy one when nobody rides one) asked this
// with -2: player 3 riding the Ratcicle didn't count, so the game sent ANOTHER
// one while they rode theirs. Now the loop asks every local player.
REXCVAR_DEFINE_BOOL(coop_any_player_checks, true, "CrashMoM",
                    "Objective checks about 'any player' (riding or pocketing a titan) count players 3-4 "
                    "too (false = the original: players 1-2 only, e.g. a backup titan arrives while player 3 "
                    "rides one)");
namespace more_players {
namespace {
void AnyPlayerCheck(void (*original)(PPCContext&, uint8_t*),
                    void (*helper)(PPCContext&, uint8_t*), uint32_t who_offset, PPCContext& ctx,
                    uint8_t* base) {
  const uint32_t requirement = ctx.r3.u32;
  if (int32_t(Read32(requirement + who_offset)) != -2 || LocalPlayers() <= 2 ||
      !REXCVAR_GET(coop_any_player_checks)) {
    original(ctx, base);
    return;
  }
  int who = -1;  // the first player the check says yes for
  for (int p = 0; p < LocalPlayers() && who < 0; ++p) {
    if (CallGame(helper, ctx, base, requirement, uint32_t(p)) & 0xFF) who = p;
  }
  // Logged when the answer changes because of players 3-4 (the original
  // would have said no), once per requirement and answer.
  static std::unordered_map<uint32_t, int> told;  // game thread only
  const int answer = who >= 2 ? who : -1;
  if (const auto it = told.find(requirement); it == told.end() || it->second != answer) {
    told[requirement] = answer;
    if (answer >= 0) {
      REXLOG_INFO("Co-op: objective check {:08X} (vtable {:08X}) asks about any player: yes, player {}",
                  requirement, Read32(requirement), answer + 1);
    }
  }
  ctx.r3.u64 = who >= 0 ? 1 : 0;
}
}  // namespace
}  // namespace more_players

extern "C" REX_FUNC(__imp__sub_822A2AD0);
extern "C" REX_FUNC(sub_822A2B48);
extern "C" REX_FUNC(sub_822A2AD0) {
  more_players::AnyPlayerCheck(__imp__sub_822A2AD0, sub_822A2B48, 0x10, ctx, base);
}
extern "C" REX_FUNC(__imp__sub_822A3910);
extern "C" REX_FUNC(sub_822A3988);
extern "C" REX_FUNC(sub_822A3910) {
  more_players::AnyPlayerCheck(__imp__sub_822A3910, sub_822A3988, 0x08, ctx, base);
}
extern "C" REX_FUNC(__imp__sub_822A4D30);
extern "C" REX_FUNC(sub_822A4DA8);
extern "C" REX_FUNC(sub_822A4D30) {
  more_players::AnyPlayerCheck(__imp__sub_822A4D30, sub_822A4DA8, 0x10, ctx, base);
}

// SAFETY NET: a character's "set position" (physics behaviour, sub_8217F528:
// r3 = the physics behaviour, r5 = the message, position at message +68,
// snapped by the world sub_822E6AA0) that ends with a NaN position keeps the
// previous one. Found 2026-10-04: at the save totem in the first level after
// Crash's house, player 3's hidden Crash, riding as a mask, got a NaN position
// this way; leaving the mask it stayed NaN (invisible, picking up mission
// items, holding the co-op camera so player 1 couldn't walk).
// CAUSE FOUND 2026-10-06 (findings/26 s.34): the mask faces its player's aim
// point (CReticleAimingBehaviour answers message 38/7); players 3-4's aim was
// built from front-end bytes past player 2's reticle (a hook that never fired,
// MorePlayersReticlePlus4From52 now), so the mask's direction, then its matrix,
// then this teleport were NaN. Kept as a net: it should stay silent now.
extern "C" REX_FUNC(__imp__sub_8217F528);
extern "C" REX_FUNC(sub_8217F528) {
  using namespace more_players;
  const uint32_t physics = ctx.r3.u32;
  const uint32_t actor = Read32(physics + 88);
  const uint32_t matrix = actor ? Read32(actor + 44) : 0;
  uint8_t before[64], fields[12];
  const bool ok = matrix >= 0x40000000;
  if (ok) {
    std::memcpy(before, Guest(matrix), 64);
    std::memcpy(fields, Guest(physics + 128), 12);
  }
  __imp__sub_8217F528(ctx, base);
  if (!ok) return;
  bool bad = false;
  for (uint32_t o = 48; o < 60 && !bad; o += 4) bad = (Read32(matrix + o) & 0x7F800000) == 0x7F800000;
  if (bad) {
    std::memcpy(Guest(matrix), before, 64);
    std::memcpy(Guest(physics + 128), fields, 12);
    static int logged = 0;
    if (logged++ < 10) REXLOG_WARN("Co-op: character {:08X} was set to a NaN position: kept the previous one", actor);
  }
}

// =============================================================================
// PLAYERS 3-4 AS THE CAMERA'S PLAYER, "THE HOST" (findings/26 s.38).
// The game object's +40 = the player the camera FOCUSES on (EPlayer, set by
// sub_821099C0 from the focus actor's owner, sub_8226FCD8). Player 1 normally;
// when player 1 drops out the focus moves to a player still in game, which
// with players 3-4 can be 2 or 3. Story triggers and the camera follow this
// player ("EPlayer_CAMERA_FOCUSING_ON" = -4 in the level's objectives), and
// several of its readers only knew 0 and 1:
//   * sub_82109770 (the volume camera's focus record), sub_8222EA78,
//     sub_822E76D0 and sub_822E7A70 (the focus player's zone) start with
//     "0 <= focus < 2, else give up": with player 3 alone the camera stood
//     still at the spot player 1 dropped out;
//   * CRequirementTriggerVolume (sub_822A6188, "who" at +20) turns -4 into
//     "player 2 if the focus isn't player 1": player 3 walked through the
//     N. Gin's lab trigger and nothing happened (the story can't go on);
//   * CRequirementInteraction (sub_822A2460, "who" = +16 >> 28) reads the
//     focus player's actor behind "p < 2" (players 3-4 = none) and its
//     default ("both") loop covers players 1-2 only;
//   * sub_82234F40 (a partner left in a zone being unloaded is pulled onto
//     the focus player as a mask) only knew ONE partner.
// Found 2026-10-09: player 1 dropped out with only player 3 in game (fake
// controllers, Wumpa Island): +40 = 2, then the camera and the lab cutscene
// ignored player 3. Every function reading +40 was listed (bl sub_82270608;
// lwz rX,40(r3)) and checked with xexdis.
// =============================================================================

// Midasm hook on "cmpwi cr6,r11,2" of a "0 <= focus < 2" check (r11 = the
// focus): a player 3-4 still in game counts as a valid focus (r11 is
// overwritten right after; the reads that follow have their guards opened).
void MorePlayersFocusCheck(PPCRegister& r11) {
  const int32_t p = int32_t(r11.u32);
  if (p >= 2 && p < LocalPlayers() && Read32(kState + 4 * p) != 0) r11.u64 = 1;
}

// sub_822A6188 at 0x822A620C (rlwinm r8,r31,2: r31 = the player whose state
// is read next, r26 = the requirement): for "the camera's player" (-4) the
// original made r31 = (focus != 0); a focus of 2-3 becomes that player.
void MorePlayersTriggerFocus(PPCRegister& r31, PPCRegister& r26) {
  if (int32_t(Read32(r26.u32 + 20)) != -4) return;
  const int32_t focus = int32_t(Read32(0x825B0008 + 40));
  if (focus >= 2 && focus < LocalPlayers()) r31.u64 = uint32_t(focus);
}

// ONLINE: ALWAYS (2026-12-18, user: "it's online, of course they can"; it was
// a lobby rule). Every PC's player plays their own part of the level: one
// who can't start a story scene near them is stuck there.
static bool AnyPlayerTriggers() { return REXCVAR_GET(coop_any_player_triggers) || net::Active(); }

// ANY PLAYER COUNTS (coop_any_player_triggers, see the flag): sub_822A6188 at
// 0x822A61C8 (cmpwi r25,-4; r25 = the trigger's "who") turns -4 ("the camera's
// player") into -2, the original's own "any player in game" loop.
void MorePlayersTriggerAnyone(PPCRegister& r25) {
  if (AnyPlayerTriggers() && int32_t(r25.u32) == -4) r25.u64 = uint32_t(-2);
}

// Same for CRequirementInteraction sub_822A2460 at 0x822A24D0 (cmpwi r11,-4;
// r11 = "who"): any other value falls to the default range, players 0..last
// (r10 = 0 and r29 = last are already set).
void MorePlayersInteractionAnyone(PPCRegister& r11) {
  if (AnyPlayerTriggers() && int32_t(r11.u32) == -4) r11.u64 = 0x7FFFFFFF;
}

// sub_822A2460 at 0x822A24C0: the default loop's last player (r29 = 1, set
// just before) -> every local player. Players 0 / 1 / focus overwrite it.
void MorePlayersInteractionLast(PPCRegister& r29) { r29.u64 = uint32_t(LocalPlayers() - 1); }

// =============================================================================
// THE CAMERA'S FOCUS LIST HAS ROOM FOR TWO (findings/26 s.43, 2026-10-25).
// The volume camera (CCameraVolumeBehaviour) keeps the actors it may focus on
// in a FIXED 2-entry list: +492 / +496 entries, +500 = end pointer (set up in
// its constructor at 0x82106954, nothing else allocates it). The focus player
// (game object +40) is the owner of the list's FIRST entry (sub_821099C0).
//   * add    sub_82109940 (r3 camera, r4 actor): "count < 2" else DROPPED;
//            called by sub_82109850 when a group-0 (primary) interest, i.e. a
//            player's Crash or titan, registers with the camera;
//   * remove sub_82109AC8 (r3 camera, r4 actor): takes it out, the focus
//            becomes the new first entry, or "nobody" (-1) when it's empty;
//   * replace sub_82109BB0 (old -> new actor, a titan jack).
// THE BUG: at a level start EVERY Crash registers (players 1-4; the ones not
// playing as hidden masks). Players 1 and 2 fill both slots, player 3's and
// 4's adds are dropped. Then the hidden players 1-2 turn into masks and leave
// the list: it's EMPTY, focus = -1. With only player 3 / 4 in game the camera
// stood still, the game's screen-edge rule held them in place, and story
// triggers for "the camera's player" (-4: level exits, area doors) answered
// nobody: stuck. Found 2026-10-25: a save, player 3 joins, player 1 drops out
// (focus 2, fine), player 3 walks into the next level -> console "read
// game+40 s32" = -1 after the load, camera still, player 3 pinned at the edge.
// THE FIX: after a removal leaves room, the list is refilled from the camera's
// own group-0 interest records (+196 begin / +200 end, 36 bytes each, +0 the
// actor), skipping the actor being removed (its record goes right after),
// through the game's own add. Players 1-2 first (record order). With two local
// players the list never overflows: untouched.
// =============================================================================
extern "C" REX_FUNC(__imp__sub_82109940);
extern "C" REX_FUNC(__imp__sub_82109AC8);
namespace {
constexpr uint32_t kFocusList = 492, kFocusListEnd = 500;          // camera: 2 entries + end pointer
constexpr uint32_t kPrimaryRecords = 196, kPrimaryRecordsEnd = 200;  // camera: group 0 interest records
constexpr uint32_t kInterestRecordSize = 36;
uint32_t FocusCount(uint32_t camera) { return (Read32(camera + kFocusListEnd) - (camera + kFocusList)) / 4; }
bool InFocusList(uint32_t camera, uint32_t actor) {
  for (uint32_t i = 0, n = FocusCount(camera); i < n && i < 2; ++i) {
    if (Read32(camera + kFocusList + 4 * i) == actor) return true;
  }
  return false;
}
// May this actor go back into the focus list? Only the body of a player ON FOOT
// (co-op state 2): their titan if they ride one, else their Crash. The game
// takes a Crash out of the list when it turns into a mask, but its interest
// RECORD stays: a first refill took any record and put the hidden player-2
// Crash (not in game, riding player 4 as a mask) back in: the camera's focus
// became player 2, a mask bobbing on player 4's shoulder = a janky camera,
// until player 1 rejoined and took the slot (findings/26 s.46, 2026-10-25).
bool MayFocus(uint32_t actor) {
  for (int p = 0; p < LocalPlayers(); ++p) {
    if (Read32(kState + 4 * p) != 2) continue;
    const uint32_t titan = TitanOfPlayer(p);
    if (actor == (titan ? titan : CharacterOf(p))) return true;
  }
  return false;
}
}  // namespace
extern "C" REX_FUNC(sub_82109940) {
  if (LocalPlayers() > 2 && REXCVAR_GET(debug_coop_trace) && FocusCount(ctx.r3.u32) >= 2) {
    REXLOG_INFO("Co-op: camera focus list full: actor {:08X} (player {}) waits for room", ctx.r4.u32,
                PlayerOf(ctx.r4.u32) + 1);
  }
  __imp__sub_82109940(ctx, base);
}
extern "C" REX_FUNC(sub_82109AC8) {
  const uint32_t camera = ctx.r3.u32, leaving = ctx.r4.u32;
  __imp__sub_82109AC8(ctx, base);
  if (LocalPlayers() <= 2) return;
  const uint32_t begin = Read32(camera + kPrimaryRecords), end = Read32(camera + kPrimaryRecordsEnd);
  if (end < begin || (end - begin) / kInterestRecordSize > 64) return;  // not a sane list
  for (uint32_t rec = begin; rec < end && FocusCount(camera) < 2; rec += kInterestRecordSize) {
    const uint32_t actor = Read32(rec);
    if (!actor || actor == leaving || InFocusList(camera, actor) || !MayFocus(actor)) continue;
    CallGame(__imp__sub_82109940, ctx, base, camera, actor);
    if (REXCVAR_GET(debug_coop_trace)) {
      REXLOG_INFO("Co-op: camera focus: {:08X} (player {}) left, {:08X} (player {}) takes its place; focus player {}",
                  leaving, PlayerOf(leaving) + 1, actor, PlayerOf(actor) + 1,
                  int32_t(Read32(0x825B0008 + 40)) + 1);
    }
  }
  if (REXCVAR_GET(debug_coop_trace)) {
    const uint32_t n = std::min<uint32_t>(FocusCount(camera), 2);
    REXLOG_INFO("Co-op: camera focus list after {:08X} (player {}) left: {} entr{} [{:08X} {:08X}] = players {} {}",
                leaving, PlayerOf(leaving) + 1, n, n == 1 ? "y" : "ies", n > 0 ? Read32(camera + kFocusList) : 0,
                n > 1 ? Read32(camera + kFocusList + 4) : 0, n > 0 ? PlayerOf(Read32(camera + kFocusList)) + 1 : 0,
                n > 1 ? PlayerOf(Read32(camera + kFocusList + 4)) + 1 : 0);
  }
}

// =============================================================================
// PER-PLAYER INTERACTIONS FOR PLAYERS 3-4 (2026-10-23): the chest in Crash's
// house (and any object scripted the same way) has one CRequirementInteraction
// PER PLAYER: "player 1 interacted" (who = +16 >> 28 = 0) and "player 2
// interacted" (who = 1), each followed by the action that opens the menu for
// ITS player (sub_82295E20: front end +0x222C = the screen, +0x2230 = the
// player kept at the action's +12, via sub_82263620). There is none for
// players 3-4, so their B did nothing at the chest (traced: the interaction
// reached the object, "Menu input: player 3 interacted", but requirements 4
// (who 0) and 5 (who 1) both answered no; player 2's B: requirement 5 yes,
// exit 496 to the skin screen).
// How a requirement reads it: the interactable (sub_8214A080 = look up the
// object's CInteractableBehaviour by its name handle at requirement +8)
// keeps "who interacted" at +8 until every requirement watching it (slot
// bytes +12..+15, sub_82149580 adds the requirement's byte +20,
// sub_821495E0 takes it off and clears +8 with the last one) has looked once;
// then the player's body is compared (the 4-player reads are opened above).
// THE FIX: a requirement for player 1 also takes player 3, one for player 2
// also player 4 (the same pairing as the chest page's layout, player & 1):
// while it answers, its "who" is set to -1 (the loop over every player) when
// the interactor IS that player 3 / 4; and the menu the next action opens is
// given to the real player (sub_82263620 below).
// =============================================================================
extern "C" REX_FUNC(__imp__sub_822A2460);
extern "C" REX_FUNC(__imp__sub_8214A080);  // the interactable named by *r3 (a name handle), 0 if none
extern "C" REX_FUNC(__imp__sub_8226FCD8);  // player number of an actor (r3 = game object, r4 = actor)
namespace {
int g_interaction_player = -1;  // a player 3-4 a requirement just accepted for player 1-2
std::chrono::steady_clock::time_point g_interaction_at;
}  // namespace
extern "C" REX_FUNC(sub_822A2460) {
  const uint32_t req = ctx.r3.u32;
  const uint32_t word = Read32(req + 16);
  const int32_t who = int32_t(word) >> 28;
  int borrowed = -1;
  if ((who == 0 || who == 1) && LocalPlayers() > 2) {
    const uint32_t interactable = CallGame(__imp__sub_8214A080, ctx, base, req + 8);
    const uint32_t interactor = interactable ? Read32(interactable + 8) : 0;
    const int p = interactor ? int(int32_t(CallGame(__imp__sub_8226FCD8, ctx, base, kGameObject, interactor))) : -1;
    if (p >= 2 && p < LocalPlayers() && (p & 1) == who) {
      Write32(req + 16, word | 0xF0000000u);  // who = -1: every player
      borrowed = p;
    }
  }
  __imp__sub_822A2460(ctx, base);
  if (borrowed < 0) return;
  Write32(req + 16, word);  // its own "who" back
  if (ctx.r3.u32 & 0xFF) {
    g_interaction_player = borrowed;
    g_interaction_at = std::chrono::steady_clock::now();
    if (REXCVAR_GET(debug_coop_trace)) {
      REXLOG_INFO("Co-op: player {} counts for player {}'s interaction (requirement {:08X})", borrowed + 1,
                  who + 1, req);
    }
  }
}
// The front end's "open this screen for this player" (sub_82263620: r3 = the
// front end, r4 = the screen -> +0x222C, r5 = the player -> +0x2230; its
// callers: the open-menu action sub_82295E20 and a reset, sub_82262170).
// Right after a player 3-4 was accepted (same frame chain; 1 s at most), the
// screen is theirs: the menu owner rules (menu_input.cpp) and the chest's own
// page then see the right player.
extern "C" REX_FUNC(__imp__sub_82263620);
extern "C" REX_FUNC(sub_82263620) {
  if (g_interaction_player >= 0) {
    const int p = g_interaction_player;
    g_interaction_player = -1;
    if (int32_t(ctx.r5.u32) == (p & 1) &&
        std::chrono::steady_clock::now() - g_interaction_at < std::chrono::seconds(1)) {
      ctx.r5.u64 = uint32_t(p);
    }
  }
  __imp__sub_82263620(ctx, base);
}

// The partner check: for EVERY other player (joined), the original's test
// (their Crash's zone +40 in state 4 = being unloaded -> sub_82234E60 pulls
// them to the focus player as a mask).
extern "C" REX_FUNC(__imp__sub_82234F40);
extern "C" REX_FUNC(__imp__sub_82234E60);
extern "C" REX_FUNC(sub_82234F40) {
  // Online co-op: each player explores independently with their own camera/zones;
  // unloading a far zone on this PC must never pull a remote player into a mask!
  if (net::Active()) return;
  if (LocalPlayers() <= 2) {
    __imp__sub_82234F40(ctx, base);
    return;
  }
  const int32_t focus = int32_t(Read32(0x825B0008 + 40));
  for (int p = 0; p < LocalPlayers(); ++p) {
    if (p == focus || (p >= 2 && Read32(kState + 4 * p) == 0)) continue;
    const uint32_t crash = CharacterOf(p);
    if (!crash) continue;
    const uint32_t zone = Read32(crash + 40);
    if (zone && Read32(zone + 596) == 4) CallGame(__imp__sub_82234E60, ctx, base, crash);
  }
}

// The catch-up itself (sub_82234E60, r3 = the Crash), reached from the zone
// message above (Crash's handler, 0x821AE16C) as well as from sub_82234F40.
// SAFETY NET for the desert riders bug (see KeepRiderInHostZone): a player 3-4
// who hasn't joined (state 0) is only ever a hidden rider on a host; the
// catch-up would make that hidden Crash a visible stranger on the focus
// player's shoulders. They're put back on their host instead.
extern "C" REX_FUNC(sub_82234E60) {
  const uint32_t crash = ctx.r3.u32;
  const int p = PlayerOf(crash);
  if (p >= 2 && Read32(kState + 4 * p) == 0 && REXCVAR_GET(debug_coop_hidden_safety_nets)) {
    const auto it = g_host_of.find(crash);
    const uint32_t host = it == g_host_of.end() ? 0 : Read32(it->second + kHolderOwner);
    REXLOG_INFO("Co-op: catch-up for player {} (not joined) skipped: kept on its host {:08X}", p + 1, host);
    KeepRiderInHostZone(ctx, base, host, crash);
    return;
  }
  __imp__sub_82234E60(ctx, base);
}

// OFF-SCREEN CATCH-UP for 3-4 players (manifest: MorePlayersOffScreenGate;
// findings/28 s.4). sub_82235978 answers "this Crash is off screen" (the camera's
// visibility test) only while players 1 AND 2 are both in game (state 2 or 3);
// at 0x82235A20 r11 holds that check. With player 1 + player 3 (no player 2)
// nobody ever counted as off screen, so the game's catch-up (off screen + B
// released = become a mask on a partner, the nearest Crash on foot) never
// fired for them. Now: any two local players in game.
void MorePlayersOffScreenGate(PPCRegister& r11) {
  int in_game = 0;
  for (int p = 0; p < LocalPlayers(); ++p) {
    const uint32_t state = Read32(kState + 4 * p);
    in_game += state == 2 || state == 3;
  }
  r11.u64 = in_game >= 2 ? 1 : 0;
}

// Online helpers (net/mask_sync.h): whose Crash carries p's mask; move one mask.
int more_players::MaskHostOf(int p) {
  if (p < 0 || p >= kMaxPlayers) return -1;
  // The holder record first (exact: set at every attach / detach), else the
  // by-number memory (kept across levels).
  if (const uint32_t crash = CharacterOf(p)) {
    if (auto it = g_host_of.find(crash); it != g_host_of.end()) {
      const int host = PlayerOf(Read32(it->second + kHolderOwner));
      if (host >= 0) return host;
    }
  }
  return g_host_player[p];
}

// ONE VIEW PER PC (2026-12-24, findings/72 s.27). In a playtest a dead
// host watched a piece of ground instead of the guest, and cameras followed
// other PCs' players. Each place that needs "the" player had its own
// rule: the camera's target, its interest record, the listener, the drawn zone
// and the game's focus player (player 1 on every PC). They disagreed exactly
// when it mattered: dead (the camera stayed with the dead body for the 16 s of
// the countdown), a partner far away (the world was drawn from HIS zone, heard
// with HIS ears).
int more_players::OnlineViewPlayer() {
  const int local = net::LocalSlot();
  if (local < 0 || local >= kMaxPlayers) return -1;
  static int watched = -1;
  auto on_foot = [](int p) { return p >= 0 && p < kMaxPlayers && Read32(kState + 4 * p) == 2 && CharacterOf(p); };
  const uint32_t state = Read32(kState + 4 * local);
  int pick = local;
  if (state == 1) {
    const int host = MaskHostOf(local);
    if (host >= 0 && host != local && CharacterOf(host)) pick = host;
  } else if (state == 0) {
    // Out. The start of a level looks the same for a moment: only once
    // somebody else is in the game is there anybody to watch.
    if (on_foot(watched) && watched != local) {
      pick = watched;
    } else {
      auto place = [](int p, float at[3]) {
        const uint32_t crash = CharacterOf(p), m = crash ? Read32(crash + 44) : 0;
        if (m < 0x40000000) return false;
        for (int i = 0; i < 3; ++i) at[i] = std::bit_cast<float>(Read32(m + 48 + 4 * i));
        return true;
      };
      float mine[3], theirs[3], best = 1e30f;
      const bool known = place(local, mine);
      for (int p = 0; p < kMaxPlayers; ++p) {
        if (p == local || !on_foot(p) || !place(p, theirs)) continue;
        float d = 0;
        for (int i = 0; known && i < 3; ++i) d += (theirs[i] - mine[i]) * (theirs[i] - mine[i]);
        if (d < best) best = d, pick = p;
      }
    }
  }
  if (pick != watched) {
    REXLOG_INFO("Online: this PC's view (camera, ears, drawn area) follows player {} (ours is {}, state {})", pick + 1,
                local + 1, state);
    watched = pick;
  }
  return pick;
}

bool more_players::MoveMaskTo(PPCContext& ctx, uint8_t* base, int rider, int to) {
  const int from = MaskHostOf(rider);
  if (from < 0 || from == to || rider == to) return false;
  const uint32_t old_host = CharacterOf(from), new_host = CharacterOf(to), crash = CharacterOf(rider);
  if (!old_host || !new_host || !crash || !HolderOf(new_host)) return false;
  static uint32_t scratch = 0;  // one message (80 B), guest memory
  if (!scratch) scratch = rex::system::kernel_memory()->SystemHeapAlloc(128);
  if (!scratch) return false;
  std::memset(Guest(scratch), 0, 128);
  CallGame(__imp__sub_820B44D0, ctx, base, scratch, 5, old_host, crash);  // old holder lets go
  CallGame(__imp__sub_820B0B70, ctx, base, old_host, scratch);
  CallGame(__imp__sub_820B45C8, ctx, base, scratch);
  std::memset(Guest(scratch), 0, 128);
  CallGame(__imp__sub_820B44D0, ctx, base, scratch, 4, new_host, crash);  // onto the new one
  CallGame(__imp__sub_820B0B70, ctx, base, crash, scratch);
  CallGame(__imp__sub_820B0B70, ctx, base, new_host, scratch);
  CallGame(__imp__sub_820B45C8, ctx, base, scratch);
  return g_host_of.count(crash) && Read32(g_host_of[crash] + kHolderOwner) == new_host;
}

// MASKS CHANGE HOSTS (2026-11-05, findings/26 s.60): the disconnect box's
// "stepping in" (lost_controller.cpp): player `from` (the last player on
// foot, no controller) drops out, player `to` came out of its mask to carry
// on. The game's Drop Out would force every other mask off `from` (sub-state
// 4: all on foot). Instead each one moves to `to`, as masks:
//   * DETACH: the mask message kind 5 (sub_820B44D0: host = from's Crash,
//     rider = the mask) sent to from's Crash only: its handler lets its holder
//     go of that rider (sub_82239418 above, which also forgets "rides player
//     `from`", g_host_player). Not sent to the rider: that would be the mask
//     leaving on its own (on foot).
//   * ATTACH: kind 4 (host = to's Crash) to the rider and to `to`, as the
//     game's own "hide and attach to the other player" and the hidden-Crash
//     re-parking above do; it reaches to's holder through sub_822392A0 (up to
//     three masks per Crash).
// Then `from` carries nobody and its Drop Out takes the plain path (path A).
// Returns the number of masks moved. Game main thread.
int more_players::MoveMasks(PPCContext& ctx, uint8_t* base, int from, int to) {
  const uint32_t old_host = CharacterOf(from), new_host = CharacterOf(to);
  if (!old_host || !new_host || !HolderOf(new_host)) return 0;
  static uint32_t scratch = 0;  // one message (80 B), guest memory
  if (!scratch) scratch = rex::system::kernel_memory()->SystemHeapAlloc(128);
  if (!scratch) return 0;
  int moved = 0;
  for (int r : RidersOf(old_host)) {
    if (r == to) continue;
    const uint32_t rider = CharacterOf(r);
    std::memset(Guest(scratch), 0, 128);
    CallGame(__imp__sub_820B44D0, ctx, base, scratch, 5, old_host, rider);
    CallGame(__imp__sub_820B0B70, ctx, base, old_host, scratch);
    CallGame(__imp__sub_820B45C8, ctx, base, scratch);
    std::memset(Guest(scratch), 0, 128);
    CallGame(__imp__sub_820B44D0, ctx, base, scratch, 4, new_host, rider);  // (the rider then flies over, as any new mask)
    CallGame(__imp__sub_820B0B70, ctx, base, rider, scratch);
    CallGame(__imp__sub_820B0B70, ctx, base, new_host, scratch);
    CallGame(__imp__sub_820B45C8, ctx, base, scratch);
    if (g_host_of.count(rider) && Read32(g_host_of[rider] + kHolderOwner) == new_host) ++moved;
    REXLOG_INFO("Co-op: player {}'s mask moves from player {} to player {}{}", r + 1, from + 1, to + 1,
                g_host_of.count(rider) && Read32(g_host_of[rider] + kHolderOwner) == new_host ? "" : " (NOT attached)");
  }
  return moved;
}

// =============================================================================
// DIG SPOTS: THE OTHERS BECOME MASKS (findings/26 s.63). A dig spot's level
// data holds a CActionForceEnterBackpack event (CObjectiveEvent, vtable
// 0x8203F8E8; built by sub_82295A68, +8 = the player to force, +12 bit 0x80 =
// the "may leave the mask" byte it passes on to sub_82235CA8). It fires twice:
// when a Crash digs in (the dig worked: his tree enters node 827, "Success")
// and when he digs out (node 832, "DigExit"). Its run (slot 2, sub_82295B08):
// if players 1 AND 2 are both in game (state 2), the named player gets
// sub-state 5 (BEING_FORCED_INTO_MASK) -> its tree takes CoOpBecomeMask and it
// rides the Crash that stayed. The data names player 2 (index 1). So with two
// players: player 1 digs in -> player 2 on foot becomes his mask; both dig (a
// mask let go of a digging host: ExitDigging) and one digs out -> the one
// left underground becomes a mask. Players 3-4 were never named: left
// underground they came up still in the dig pose, stuck in the Digging state.
// Ours, for more than two players: the player whose tree entered 827 / 832 in
// that same moment STAYS, every other player in game who isn't already being
// forced in / dropped out (sub-state 5 / 6) gets 5, like player 2 did. With
// no such player seen, the original runs (= player 2, as before).
// Found 2026-11-07: a fight-tree trace (sub_820C1578 below) of a two-player
// dig on Wumpa Island, then the console's `who` on player 2's sub-state.
// =============================================================================
//
// SPLIT SCREEN: EVERYONE DIGS ALONE (2026-12-03, a player's request). With
// split screen on, every player has their own view and camera, so nobody is
// pulled along: the event forces no one into a mask (the digger goes under
// alone, the others stay where they are; a second player may dig too). When
// split screen is switched OFF while someone is underground, the original's
// rule is applied then and there (DigWhenSplitEnds below): every other player
// in game becomes a mask, as if the dig had just happened with one screen.
// Several players may be under (any spots) at once: DIG SPOTS FOR ANY
// NUMBER OF DIGGERS below makes the spots' objectives answer each digger.
// UNDERGROUND = the player's Crash tree is in the dig's nodes 827-831
// (Crash.bfig, game numbering: 827 "Success" branch, 828 its exit, 829
// "Digging" (also where a mask that lets go of a digging host lands, its
// ExitDigging exits), 830/831 Digging's exits); DigExit 832 = coming up.
// Read from Crash.bfig with notes/scratch-tools/fig_tree.py (its numbers are
// the game's minus one). Every player's last node is noted below.
// =============================================================================
namespace more_players {
namespace {
constexpr int16_t kNodeDigSuccess = 827, kNodeDigExit = 832;  // Crash.bfig
constexpr int16_t kNodeUndergroundFirst = 827, kNodeUndergroundLast = 831;
int g_dig_trigger = -1;                                       // player who just dug in / out
std::chrono::steady_clock::time_point g_dig_trigger_at;
int g_last_digger = -1;  // the same, kept (RecentDigPlayer: the dig's teleport asks, before or after the event)
bool g_last_dig_out = false;  // ... and it was digging OUT (node 832)
std::chrono::steady_clock::time_point g_last_digger_at;
// A player's Crash entered "take the titan out of the pocket" (Crash.bfig 517,
// the on-foot pocket press; seen in online traces as 517 -> the ride): when.
constexpr int16_t kNodeTitanOut = 517;
std::chrono::steady_clock::time_point g_titan_out_at{};
int16_t g_tree_node[kMaxPlayers] = {};       // every player's Crash tree: the last node entered
uint32_t g_tree_node_sets[kMaxPlayers] = {};  // PlayerSetsMade() when noted (a new level = stale)
bool g_split_was_on = false;                  // DigWhenSplitEnds: split screen on last frame
int g_snap_to_host[kMaxPlayers] = {-1, -1, -1, -1};  // a mask let go under ground: onto this player's spot
uint32_t g_tree_of[kMaxPlayers] = {};         // every player's Crash tree (as old as g_tree_node)
int8_t g_pocket_news[kMaxPlayers] = {-1, -1, -1, -1};  // 0 / 1: tell player p "pocket shut / open" next frame
}  // namespace

bool SplitDigRules() { return split_screen::On(); }
bool DigAloneRules() { return SplitDigRules() || net::Active(); }
bool DigSpotForThisPc(int player) { return !net::Active() || player == net::LocalSlot(); }

bool TakingTitanOut() {
  return g_titan_out_at != std::chrono::steady_clock::time_point{} &&
         std::chrono::steady_clock::now() - g_titan_out_at < std::chrono::seconds(4);
}

// The dig spot's script runs in the same frame as the digger's tree node, so
// this only has to outlast one long frame (100 ms was too short for a hitch:
// "nobody dug" then, and the original's rule moved everybody).
int RecentDigPlayer() {
  if (g_last_digger < 0 || std::chrono::steady_clock::now() - g_last_digger_at > std::chrono::milliseconds(400)) {
    return -1;
  }
  return g_last_digger;
}

bool Underground(int p) {
  if (p < 0 || p >= kMaxPlayers || g_tree_node_sets[p] != PlayerSetsMade()) return false;
  if (Read32(kState + 4 * p) != 2) return false;  // in the game (not a mask, not out)
  return g_tree_node[p] >= kNodeUndergroundFirst && g_tree_node[p] <= kNodeUndergroundLast;
}
}  // namespace more_players

// Fight tree node change (r3 = tree, +16 its actor; r4 = the node, +30 its
// number): remember a player's Crash reaching the dig's in / out nodes, and
// every player's current node (Underground above).
extern "C" REX_FUNC(__imp__sub_820C1578);
extern "C" REX_FUNC(sub_820C1578) {
  const uint32_t node = ctx.r4.u32;
  if (node && g_block) {
    const int16_t number = int16_t(Read32(node + 28) & 0xFFFF);
    const int p = PlayerOf(Read32(ctx.r3.u32 + 16));
    if (p >= 0 && p < kMaxPlayers) {
      const bool was = Underground(p);
      // A MASK LETTING GO OF A DIGGING HOST (ExitDigging: Digging 829 entered
      // while still a mask, state 1) lands 2 units off the host. Underground at
      // a dig spot nobody moves (checked solo: the stick does nothing there),
      // so they could never reach the spot's exit. In the original the host's
      // dig out turns them back into a mask; in split screen everyone digs out
      // alone (DIG SPOTS FOR ANY NUMBER OF DIGGERS), so they go onto the
      // host's spot, next frame (DigWhenSplitEnds), where the exit is.
      if (number == 829 && g_tree_node[p] != 829 && Read32(kState + 4 * p) == 1 && DigAloneRules() &&
          DigSpotForThisPc(p)) {
        g_pocket_news[p] = 0;  // (a digger now: LEFT DIGGING below)
        for (int q = 0; q < LocalPlayers(); ++q) {
          if (q != p && Underground(q)) g_snap_to_host[p] = q;
        }
      }
      if (REXCVAR_GET(debug_player_tree_trace)) {
        REXLOG_INFO("Tree: player {} enters node {}", p + 1, number);
      }
      g_tree_node[p] = number;
      g_tree_node_sets[p] = PlayerSetsMade();
      g_tree_of[p] = ctx.r3.u32;
      // Up without the dig spot's exit (a mask, a death): LEFT DIGGING below.
      if (was && !Underground(p) && number != kNodeDigExit && DigAloneRules() && DigSpotForThisPc(p)) {
        g_pocket_news[p] = 1;
      }
      if (number == kNodeTitanOut) g_titan_out_at = std::chrono::steady_clock::now();
      // (--debug_coop_trace: the dig's and the mask's nodes, Crash.bfig 820-840 / 990-1060)
      if (REXCVAR_GET(debug_coop_trace) && ((number >= 820 && number <= 840) || (number >= 990 && number <= 1060))) {
        REXLOG_INFO("Co-op: player {}'s tree enters node {} (state {})", p + 1, number, Read32(kState + 4 * p));
      }
      if (REXCVAR_GET(debug_coop_trace) && was != Underground(p)) {
        REXLOG_INFO("Co-op: player {} {} (node {})", p + 1, was ? "is no longer underground" : "is underground",
                    number);
      }
      if ((number == kNodeDigSuccess || number == kNodeDigExit) && !DigSpotForThisPc(p)) net::NoteCopyDig(p);
      // (Online only this PC's own player digs here: another player's copy
      // replaying its owner's dig must not answer for a dig spot, nor hide our
      // own dig of the same moment. DIG SPOTS FOR ANY NUMBER OF DIGGERS below.)
      if ((number == kNodeDigSuccess || number == kNodeDigExit) && DigSpotForThisPc(p)) {
        g_dig_trigger = p;
        g_dig_trigger_at = std::chrono::steady_clock::now();
        g_last_digger = p;
        g_last_digger_at = g_dig_trigger_at;
        g_last_dig_out = number == kNodeDigExit;
      }
    }
  }
  // Online: a copy driven by its owner's actions refuses its own state changes;
  // our player's new state goes out (net/action_sync.h).
  const uint32_t tree = ctx.r3.u32, exit = ctx.r5.u32;
  if (net::action_sync::BlockStateChange(tree)) return;
  if (net::action_sync::MissingRiderLink(tree, ctx.r4.u32, /*master_change=*/false)) return;
  __imp__sub_820C1578(ctx, base);
  net::action_sync::OnStateEntered(tree, exit);
}

extern "C" REX_FUNC(__imp__sub_82295B08);
extern "C" REX_FUNC(sub_82295B08) {
  const uint32_t event = ctx.r3.u32;
  const int32_t named = int32_t(Read32(event + 8));
  // Online co-op: digging areas NEVER force other players into masks or
  // teleport them -- every player stays independent and any player can hop into
  // or out of digging patches freely (CUndergroundViewerBehaviour below already
  // supports all 4 Crashes underground at once).
  if (net::Active()) {
    g_dig_trigger = -1;
    Write32(event + 8, uint32_t(-1));
    __imp__sub_82295B08(ctx, base);
    Write32(event + 8, uint32_t(named));
    return;
  }
  int keeper = g_dig_trigger;
  // the trigger is the same frame as the event (same game thread moment)
  if (std::chrono::steady_clock::now() - g_dig_trigger_at > std::chrono::milliseconds(100)) keeper = -1;
  g_dig_trigger = -1;
  // SPLIT SCREEN: nobody follows the digger (block above). The original's
  // tail runs with no player named (its "may leave the mask" byte).
  if (SplitDigRules()) {
    if (REXCVAR_GET(debug_coop_trace)) {
      REXLOG_INFO("Co-op: player {} dug {}: split screen, nobody becomes a mask", keeper + 1,
                  (*Guest(event + 12) & 0x80) ? "out" : "in");
    }
    Write32(event + 8, uint32_t(-1));
    __imp__sub_82295B08(ctx, base);
    Write32(event + 8, uint32_t(named));
    return;
  }
  if (LocalPlayers() <= 2 || named < 0 || keeper < 0 || Read32(kState + 4 * keeper) != 2) {
    __imp__sub_82295B08(ctx, base);
    return;
  }
  for (int q = 0; q < LocalPlayers(); ++q) {
    const uint32_t sub = Read32(kSubState + 4 * q);
    if (q == keeper || Read32(kState + 4 * q) != 2 || sub == kSubForcedIntoMask || sub == kSubDroppedOut) continue;
    Write32(kSubState + 4 * q, kSubForcedIntoMask);
    if (REXCVAR_GET(debug_coop_trace)) {
      REXLOG_INFO("Co-op: player {} dug {}: player {} becomes a mask", keeper + 1,
                  (*Guest(event + 12) & 0x80) ? "out" : "in", q + 1);
    }
  }
  // the original's tail (the "may leave the mask" byte), without its own write
  Write32(event + 8, uint32_t(-1));
  __imp__sub_82295B08(ctx, base);
  Write32(event + 8, uint32_t(named));
}

// =============================================================================
// DIG SPOTS FOR ANY NUMBER OF DIGGERS (2026-12-03; findings/70 s.17). What a
// dig spot is (read from the running game: the objective chains, the classes'
// slots, the flag's value before / during / after a dig):
//   * the spot and its exits are INTERACTABLES of type "DIG" / "DIG_EXIT";
//     Crash's dig decisions (sub_821A6120 dig in -> exit 825, sub_821A6200
//     dig out -> 831) ask his interaction part (controller +332: target +36,
//     its type key +72) and then "may I use it?" (sub_8214A9A8: message 2,
//     answer byte);
//   * the level's OBJECTIVES (CObjective vt 0x8203EC98, step chain +20 / next
//     +4, run by sub_82281CC8: slot 1 "done?", slot 2 "run") do the rest, two
//     per locator (one per player 1 / 2), the same six steps:
//       0  wait (vt 0x820413DC): the player's interaction with the spot
//          (CRequirementInteraction 0x82040E2C) AND a level FLAG
//          (vt 0x82040BF0, slot 1 sub_822A0AD8: flag object +8, its byte +4
//          bit 0x80 vs this +16 bit 0x40)
//       1  set that flag (vt 0x82040068, run sub_82299A90): dig in 0x80, out 0
//       2  DO_TeleportPlayer (0x820405C0) to the locator
//       3  CActionForceEnterBackpack (0x8203F8E8): the partner into a mask
//       4  message 3 with a byte (0 in / 1 out) to players 1-2 (vt 0x8203FFDC,
//          run sub_82299540: a "for p < 2" loop over game object +16 / +20)
//       5  restart the objective (vt 0x8203FD18)
//   * the flag (key 0x30B83B5C on Wumpa Island) is ONE for the whole level:
//     "someone is underground". Dig-in objectives wait for 0, dig-out ones for
//     0x80. A second digger was blocked going in (flag already 0x80), and one
//     still under after the first came up was never brought up (flag back to
//     0): stuck in the ground / under the map.
// Ours, with split screen's dig rules on (DigAloneRules: split screen, or
// online, where also only this PC's own player counts): the flag
// requirement of these objectives answers for THE PLAYER WHO JUST DUG (their
// tree entered 827 Success = in, 832 DigExit = out in this frame: dig-in
// objectives pass on an in, dig-out ones on an out), and step 4's message goes
// to that player alone (players 3-4 included: the original never sent it to
// them). The flag is still written (anything else reading it sees the last
// dig). Teleport and backpack: SPLIT SCREEN: EVERYONE DIGS ALONE above.
// Objectives are recognised by their chain (a teleport and a backpack step)
// once each per level, in sub_82281CC8's wrapper.
// =============================================================================
namespace more_players {
namespace {
constexpr uint32_t kObjectiveVtable = 0x8203EC98, kObjectiveStep = 20, kStepNext = 4;
constexpr uint32_t kStepTeleport = 0x820405C0, kStepBackpack = 0x8203F8E8, kStepMessage = 0x8203FFDC;
constexpr uint32_t kStepWait = 0x820413DC, kRequirementFlag = 0x82040BF0;
std::set<uint32_t> g_dig_objectives_seen;  // objectives looked at this level
std::set<uint32_t> g_dig_flag_checks;      // their flag requirements (vt 0x82040BF0)
std::set<uint32_t> g_dig_messages;         // their step 4s (vt 0x8203FFDC)
std::set<uint32_t> g_dig_objectives;       // the objectives themselves
uint32_t g_dig_scan_sets = 0;              // PlayerSetsMade() of the scans

void NoteDigObjective(uint32_t objective) {
  if (g_dig_scan_sets != PlayerSetsMade()) {
    g_dig_objectives_seen.clear(), g_dig_flag_checks.clear(), g_dig_messages.clear(), g_dig_objectives.clear();
    g_dig_scan_sets = PlayerSetsMade();
  }
  if (objective < 0x40000000 || !g_dig_objectives_seen.insert(objective).second) return;
  const uint32_t first = Read32(objective + kObjectiveStep);
  bool teleport = false, backpack = false;
  uint32_t message = 0, flag_check = 0;
  for (uint32_t s = first, n = 0; s >= 0x40000000 && n < 32; s = Read32(s + kStepNext), ++n) {
    const uint32_t vt = Read32(s);
    if (vt == kStepTeleport) teleport = true;
    if (vt == kStepBackpack) backpack = true;
    if (vt == kStepMessage) message = s;
    if (vt == kStepWait) {
      for (uint32_t o : {8u, 12u}) {
        const uint32_t r = Read32(s + o);
        if (r >= 0x40000000 && Read32(r) == kRequirementFlag) flag_check = r;
      }
    }
  }
  if (!teleport || !backpack) return;
  g_dig_objectives.insert(objective);
  if (flag_check) g_dig_flag_checks.insert(flag_check);
  if (message) g_dig_messages.insert(message);
}

// The player who dug in (827) / out (832) this moment, and which.
int DigNow(bool& out) {
  const int p = RecentDigPlayer();
  out = p >= 0 && g_last_dig_out;
  return p;
}
}  // namespace

bool IsDigObjective(uint32_t objective) { return objective && g_dig_objectives.count(objective) != 0; }
}  // namespace more_players

// The objective runner (r3 = the objective): its chain noted once per level.
extern "C" REX_FUNC(__imp__sub_82281CC8);
extern "C" REX_FUNC(sub_82281CC8) {
  if (g_block && Read32(ctx.r3.u32) == kObjectiveVtable) NoteDigObjective(ctx.r3.u32);
  const uint32_t objective = ctx.r3.u32;
  const uint32_t outer = split_screen::SetRunningObjective(objective);  // (debug traces)
  // ONLINE: a guest's shared scripts follow the host's (net/objective_sync.h).
  if (!net::objective_sync::Run(ctx, base)) {
    __imp__sub_82281CC8(ctx, base);
    net::objective_sync::AfterRun(objective);
  }
  split_screen::SetRunningObjective(outer);
}

// The flag requirement (vt 0x82040BF0 slot 1; r3 = it -> r3 = met).
extern "C" REX_FUNC(__imp__sub_822A0AD8);
extern "C" REX_FUNC(sub_822A0AD8) {
  const uint32_t check = ctx.r3.u32;
  __imp__sub_822A0AD8(ctx, base);
  if (!DigAloneRules() || !g_dig_flag_checks.count(check)) return;
  bool out = false;
  const int p = DigNow(out);
  if (p < 0) {
    // No dig this moment. Offline: the original's answer (nobody is using the
    // spot either). ONLINE: NO, always. A partner's dig arrives as two things,
    // the use of the spot and the copy's tree entering 827 / 832, some ms
    // apart; in the gap the level flag alone said yes and the original's
    // teleport pulled EVERYBODY into the ground on the other PC (2026-12-24
    // playtest, 9 of 10 digs; the partner was then lost under the ground and
    // both cameras with them, findings/72 s.27).
    if (net::Active()) ctx.r3.u64 = 0;
    return;
  }
  const bool wants_under = (*Guest(check + 16) & 0x40) != 0;  // a dig-OUT objective
  // ONLINE: another PC's player = never here. Its copy's tree replays its
  // owner's dig (net/action_sync.h) and its position comes from that PC; this
  // spot's teleport + "you're underground" message are the owner PC's job.
  // (2026-12-23 playtest, 200+ ms: the guest's dig pulled the host under on
  // the guest's PC, and the host's PC teleported the guest's copy under the
  // ground, where the host's PC then judged it dead -> the guest died.)
  const bool met = wants_under == out && DigSpotForThisPc(p);
  if (REXCVAR_GET(debug_coop_trace) && bool(ctx.r3.u32 & 0xFF) != met) {
    REXLOG_INFO("Co-op: dig spot flag for player {}'s dig {}: {} (the level flag said {})", p + 1,
                out ? "out" : "in", met ? "yes" : "no", (ctx.r3.u32 & 0xFF) ? "yes" : "no");
  }
  ctx.r3.u64 = met ? 1 : 0;
}

// Step 4 (vt 0x8203FFDC run; r3 = the step): message 3 to players 1-2 (game
// object +16 / +20, a "p < 2" loop) -> only the digger, whoever it is: the
// game object's two slots hold only the digger's Crash during the run.
extern "C" REX_FUNC(__imp__sub_82299540);
extern "C" REX_FUNC(sub_82299540) {
  bool out = false;
  const int p = DigNow(out);
  const uint32_t game = 0x825B0008;  // sub_82270608's singleton (its +16 / +20 = players 1-2's Crashes)
  if (!DigAloneRules() || !g_dig_messages.count(ctx.r3.u32) || p < 0) {
    __imp__sub_82299540(ctx, base);
    return;
  }
  const uint32_t slot1 = Read32(game + 16), slot2 = Read32(game + 20);
  Write32(game + 16, CharacterOfPlayer(p));
  Write32(game + 20, 0);
  __imp__sub_82299540(ctx, base);
  Write32(game + 16, slot1);
  Write32(game + 20, slot2);
  if (REXCVAR_GET(debug_coop_trace)) {
    REXLOG_INFO("Co-op: dig spot message (dig {}) sent to player {} only", out ? "out" : "in", p + 1);
  }
}

// =============================================================================
// LEFT DIGGING (2026-12-25, docs/findings/72 s.29). With one screen a digger is
// never alone: everybody else becomes his mask, so nobody can walk through a
// door while he is under, and whoever lets go of his mask is under too. With
// everyone digging alone (DigAloneRules) three things of the original no
// longer hold, all seen in one playtest:
//   1. A DOOR INSIDE THE LEVEL takes everybody along (victory_scenes.cpp). The
//      digger was left where he was. He is brought up first now
//      (BringUpDigger): his tree goes to 316, "Ground" (standing), and he is
//      moved with the others.
//   2. "PlayerDigging" IS ONE FLAG FOR THE LEVEL (0x82035188; the flag of the
//      dig objectives above). A mask letting go asks it (sub_821A8510: set ->
//      exit 1035, state 829 Digging; else 1036). So with a digger anywhere, or
//      one who left without the spot's exit, EVERY mask that let go anywhere
//      went into the digging state, standing in the open, over and over. The
//      question means "is the Crash carrying me digging?", and that is
//      answered now, per player.
//   3. THE POCKET (step 4, CActionSetMIPUnStoreActive: the mutant in the
//      pocket can't come out under ground) opened again only at a spot's
//      exit. A digger who leaves in any other way gets the same message.
// =============================================================================
namespace more_players {
namespace {
constexpr int kNodeGround = 316;                       // Crash.bfig "Ground": standing
constexpr uint32_t kTreeNodes = 0x1C;                  // tree +0x1C -> its nodes by number
constexpr uint32_t kDiggingName = 0x82035188;          // "PlayerDigging"
constexpr uint32_t kControllerMask = 0xD4, kMaskPlayer = 0x24;  // Crash's controller -> mask part -> player

// The dig spots' step 4 for one player: r3 = a step, of which it reads only
// the byte at +8 (0 = pocket shut, 1 = open).
void SetPocketOpen(PPCContext& ctx, uint8_t* base, int p, bool open) {
  static uint32_t step = 0;
  if (!step) step = rex::system::kernel_memory()->SystemHeapAlloc(32);
  const uint32_t crash = CharacterOfPlayer(p), game = 0x825B0008;
  if (!step || !crash) return;
  std::memset(Guest(step), 0, 32);
  *Guest(step + 8) = open;
  const uint32_t slot1 = Read32(game + 16), slot2 = Read32(game + 20);
  Write32(game + 16, crash);
  Write32(game + 20, 0);
  CallGame(__imp__sub_82299540, ctx, base, step);
  Write32(game + 16, slot1);
  Write32(game + 20, slot2);
}
}  // namespace

// (test: what a scene does to a digger, without the scene)
REXCVAR_DEFINE_INT32(debug_take_out_of_dig, 0, "CrashMoM", "Test: 1-4 = that player's dig ends the way a scene ends it")
    .range(0, 4);
// PUT BACK INTO THE DIG (2027-01-01, a playtest in split screen: player 2 was
// digging when player 1 won a fight; the celebration took player 2 out of the
// dig, and they walked about under the ground and attacked as if above it). A
// scene plays its own animation on every player's body and lets it go standing
// ("Ground"), wherever it is. A scene that MOVES everybody brings a digger up
// first (BringUpDigger); one that doesn't leaves them under ground, where the
// dig spot's way out only listens to a digger. So: whoever left the dig by
// another way than its exit, a mask, a titan or a death, and is still in the
// very same place once play goes on, goes back to "Digging" (829).
void KeepDiggersDigging(PPCContext& ctx, uint8_t* base) {
  using Clock = std::chrono::steady_clock;
  constexpr int kNodeDigging = 829;
  struct Dig { bool known = false; float at[3]{}; Clock::time_point out{}; };
  static std::array<Dig, kMaxPlayers> digs;
  for (int p = 0; p < kMaxPlayers; ++p) {
    Dig& d = digs[p];
    const uint32_t crash = CharacterOfPlayer(p);
    float at[3];
    if (Read32(kState + 4 * p) != 2 || TitanOfPlayer(p) || !DigSpotForThisPc(p) || !PositionOf(crash, at)) {
      d = {};
      continue;
    }
    if (Underground(p)) {
      d.known = g_tree_node[p] == kNodeDigging;  // (all the way in: the way down moves the body)
      std::memcpy(d.at, at, sizeof at);
      d.out = {};
      if (d.known && REXCVAR_GET(debug_take_out_of_dig) == p + 1) {
        REXCVAR_SET(debug_take_out_of_dig, 0);
        const uint32_t tree = g_tree_of[p], ground = Read32(Read32(Read32(tree + kTreeNodes)) + 4 * kNodeGround);
        CallGame(sub_820C1578, ctx, base, tree, ground, 0);
      }
      continue;
    }
    if (!d.known) continue;
    const float dx = at[0] - d.at[0], dy = at[1] - d.at[1], dz = at[2] - d.at[2];
    if (g_tree_node[p] == kNodeDigExit || dx * dx + dz * dz > 9.0f || std::fabs(dy) > 1.0f) {
      d = {};  // out the right way, or taken somewhere else
      continue;
    }
    // Once play goes on, and for a moment (a step of a scene or of a death in between isn't the end).
    if (!InPlay() || Loading() || fight_tree::CurrentFrontEnd().state != 489 ||
        *Guest(kGameObject + kGameObjectAlive + uint32_t(p)) == 0) {
      d.out = {};
      continue;
    }
    if (d.out == Clock::time_point{}) d.out = Clock::now();
    if (Clock::now() - d.out < std::chrono::milliseconds(250)) continue;
    d = {};
    const uint32_t tree = g_tree_of[p];
    if (!guest_memory::Readable(tree, 0x50) || Read32(tree + 16) != crash) continue;
    const uint32_t node = Read32(Read32(Read32(tree + kTreeNodes)) + 4 * kNodeDigging);
    if (!guest_memory::Readable(node, 0x20) || (Read32(node + 28) & 0xFFFF) != uint32_t(kNodeDigging)) continue;
    REXLOG_INFO("Co-op: player {} was taken out of a dig (now in state {}) and is still under ground: digging again",
                p + 1, g_tree_node[p]);
    CallGame(sub_820C1578, ctx, base, tree, node, 0);
    g_pocket_news[p] = 0;
  }
}

bool BringUpDigger(PPCContext& ctx, uint8_t* base, int p) {
  if (!Underground(p) || !DigSpotForThisPc(p)) return false;
  const uint32_t tree = g_tree_of[p], crash = CharacterOfPlayer(p);
  if (!guest_memory::Readable(tree, 0x50) || Read32(tree + 16) != crash) return false;
  const uint32_t nodes = Read32(Read32(tree + kTreeNodes)), node = Read32(nodes + 4 * kNodeGround);
  if (!guest_memory::Readable(node, 0x20) || (Read32(node + 28) & 0xFFFF) != uint32_t(kNodeGround)) return false;
  CallGame(sub_820C1578, ctx, base, tree, node, 0);
  g_pocket_news[p] = -1;
  SetPocketOpen(ctx, base, p, true);
  // Nobody left under: the level's flag too (one screen again = it counts).
  bool others = false;
  for (int q = 0; q < kMaxPlayers; ++q) others |= Underground(q);
  if (!others && !g_dig_flag_checks.empty()) {
    const uint32_t flag = Read32(*g_dig_flag_checks.begin() + 8);
    if (guest_memory::Readable(flag, 8)) *Guest(flag + 4) &= 0x7F;
  }
  REXLOG_INFO("Co-op: player {} comes up from digging: everybody is taken to another place", p + 1);
  return !Underground(p);
}
}  // namespace more_players

// A level flag by its name (r3 = the asking controller, r4 = the name).
extern "C" REX_FUNC(__imp__sub_8221F4B0);
extern "C" REX_FUNC(sub_8221F4B0) {
  const uint32_t controller = ctx.r3.u32, name = ctx.r4.u32;
  __imp__sub_8221F4B0(ctx, base);
  if (name != kDiggingName || !DigAloneRules()) return;
  const uint32_t mask = Read32(controller + kControllerMask);
  const int p = mask ? int(Read32(mask + kMaskPlayer)) : -1;
  if (p < 0 || p >= kMaxPlayers) return;
  const int host = MaskHostOf(p);
  const bool under = host >= 0 && host != p && Underground(host);
  if (((ctx.r3.u32 & 0xFF) != 0) != under) {
    REXLOG_INFO("Co-op: player {} lets go of the mask: player {} carrying it {} (the level's flag said {})", p + 1,
                host + 1, under ? "digs" : "doesn't dig", under ? "nobody digs" : "somebody digs");
  }
  ctx.r3.u64 = under ? 1 : 0;
}

// SPLIT SCREEN SWITCHED OFF WHILE SOMEONE DIGS (block above): one screen
// again, so the original's rule applies at once: every player in game who is
// NOT underground (and not already being forced in / dropped out) becomes a
// mask (sub-state 5, the same write the dig event makes; the tree then takes
// CoOpBecomeMask and the Crash rides "the other player": the digger for two
// players, the nearest Crash for more). Players underground stay there, as
// two can in the original (a mask that let go of a digging host). Every
// frame, from the HUD update.
void more_players::DigWhenSplitEnds(PPCContext& ctx, uint8_t* base) {
  for (int p = 0; p < kMaxPlayers; ++p) {  // the pocket of who went under / came up by another way (LEFT DIGGING)
    const int8_t open = std::exchange(g_pocket_news[p], int8_t(-1));
    if (open >= 0 && InPlay() && !Loading()) SetPocketOpen(ctx, base, p, open != 0);
  }
  if (DigAloneRules()) KeepDiggersDigging(ctx, base);
  // A mask that let go under ground: onto its host's dig spot (block above).
  for (int p = 0; p < kMaxPlayers; ++p) {
    const int host = g_snap_to_host[p];
    g_snap_to_host[p] = -1;
    if (host < 0 || !Underground(host)) continue;
    const uint32_t me = CharacterOfPlayer(p), there = CharacterOfPlayer(host);
    const uint32_t m = me ? Read32(me + 44) : 0, hm = there ? Read32(there + 44) : 0;
    if (m < 0x40000000 || hm < 0x40000000) continue;
    const uint32_t physics = Read32(me + 308);  // CPhysicsBehaviour (vt 0x82032FC4), its actor at +88
    const bool has_physics = physics >= 0x40000000 && Read32(physics) == 0x82032FC4 && Read32(physics + 88) == me;
    for (uint32_t i : {0u, 8u}) {  // x and z (the height is the underground one already)
      const uint32_t bits = Read32(hm + 48 + i);
      Write32(m + 48 + i, bits);
      if (has_physics) {
        Write32(physics + 140 + i, bits);
        Write32(physics + 104 + i, 0);
      }
    }
    REXLOG_INFO("Co-op: player {} let go of player {}'s mask under ground: put on their dig spot", p + 1, host + 1);
  }
  const bool on = split_screen::On();
  const bool was = g_split_was_on;
  g_split_was_on = on;
  // Only the SETTING being switched off: On() is also false for a moment in
  // cutscenes and loading screens, which must not force anyone.
  if (!was || on || split_screen::Wanted() || !InPlay() || Loading()) return;
  int digger = -1;
  for (int p = 0; p < LocalPlayers(); ++p) {
    if (Underground(p)) {
      digger = p;
      break;
    }
  }
  if (digger < 0) return;
  for (int q = 0; q < LocalPlayers(); ++q) {
    const uint32_t sub = Read32(kSubState + 4 * q);
    if (Underground(q) || Read32(kState + 4 * q) != 2 || sub == kSubForcedIntoMask || sub == kSubDroppedOut) {
      continue;
    }
    Write32(kSubState + 4 * q, kSubForcedIntoMask);
    REXLOG_INFO("Co-op: split screen off while player {} digs: player {} becomes a mask (the original's dig rule)",
                digger + 1, q + 1);
  }
}

// =============================================================================
// THREE OR MORE CRASHES UNDERGROUND (findings/26 s.64). Every Crash has a
// CUndergroundViewerBehaviour (vtable 0x82033C74, +52 = its slot, -1 = none):
// while he digs, the underground renderer (*(CRenderManager +76), sub_822B4EA0)
// gets his position each frame, for the see-through ground around him. That
// renderer keeps room for TWO viewers, as fixed arrays with end pointers:
//   +0  u8  [2] in use    (end +4)
//   +8  u32 [2] texture   (end +16)
//   +20 vec3[2] position  (end +44)
//   +48.. its draw passes (shader wrappers; the 4th pass at +48)
// Its slot finder sub_822BD5A8 reuses a free slot or appends while there are
// fewer than two, but when both are taken it still returns 2. The third
// digger's texture (sub_822BD598, +8 + 4 x slot) then overwrote the texture
// list's end pointer and its position (sub_822BD738, +20 + 12 x slot) the
// position list's end and the 4th pass pointer: the next frame's zone pass
// (sub_822BCFD8 -> sub_822F3378 -> sub_8237B238) read address 0 and the game
// crashed. Ours: no slot (-1) when both are taken; slot writes outside 0-1
// are dropped; a viewer without a slot asks again each frame, so the third
// digger takes over the see-through ground when one of the first two leaves.
// Found 2026-11-07 (players 1-3 at a Wumpa Island dig spot): crash report ->
// the pass at +48 held junk -> the console's `who` on it -> sub_822BD738 with
// slot 2. Only CUndergroundViewerBehaviour calls these four functions.
// =============================================================================
namespace more_players {
namespace {
constexpr uint32_t kViewerSlot = 52;  // CUndergroundViewerBehaviour: its slot in the renderer
constexpr int kViewerSlots = 2;       // the renderer's room
// A slot the finder can give without running past the arrays?
bool ViewerSlotFree(uint32_t renderer) {
  const uint32_t used = Read32(renderer + 4) - renderer;
  if (used < uint32_t(kViewerSlots)) return true;
  for (uint32_t i = 0; i < used && i < uint32_t(kViewerSlots); ++i) {
    if (*Guest(renderer + i) == 0) return true;
  }
  return false;
}
}  // namespace
}  // namespace more_players

extern "C" REX_FUNC(__imp__sub_822BD5A8);
extern "C" REX_FUNC(sub_822BD5A8) {  // r3 = renderer -> slot
  if (!ViewerSlotFree(ctx.r3.u32)) {
    ctx.r3.u64 = uint32_t(-1);
    return;
  }
  __imp__sub_822BD5A8(ctx, base);
}
extern "C" REX_FUNC(__imp__sub_822BD598);
extern "C" REX_FUNC(sub_822BD598) {  // r3 = renderer, r4 = slot, r5 = texture
  if (ctx.r4.u32 >= uint32_t(kViewerSlots)) return;
  __imp__sub_822BD598(ctx, base);
}
extern "C" REX_FUNC(__imp__sub_822BD738);
extern "C" REX_FUNC(sub_822BD738) {  // r3 = renderer, r4 = slot, r5 = position
  if (ctx.r4.u32 >= uint32_t(kViewerSlots)) return;
  more_players::NoteUndergroundViewer(ctx.r3.u32, int(ctx.r4.u32), ctx.r5.u32);
  __imp__sub_822BD738(ctx, base);
}

// =============================================================================
// SPLIT SCREEN: THE SEE-THROUGH GROUND ONLY FOR DIGGERS (2026-12-03, two
// playtests: (1) the player NOT digging saw the see-through circle and the
// flat mojo of the digger's underground in their own view; (2) after hiding
// every other player's dig per view, two diggers couldn't see each other, and
// a player on the surface lost the digger's own silhouette too). The renderer
// above draws every slot marked in use (+0, one byte per slot) into whatever
// view is being drawn. Each slot's player is noted when its viewer writes the
// slot's position (every frame, sub_822BD738: the digger's position, matched
// to the nearest player's Crash within 3 units). Around every view's world
// draw, the OTHER players' slots are marked unused and put back right after:
// each view shows only its own player's circle (none for a player on the
// surface). Not every digger's: with both slots in use in one view the
// renderer drew NO circle at all (photos, two diggers at the ice spot, save
// 10). The diggers' models are always drawn (the game's own look under the
// ground), so diggers see each other and surface players see the digger.
// =============================================================================
namespace more_players {
namespace {
uint32_t g_underground_renderer = 0;
uint32_t g_viewer_actor = 0;  // during a viewer's update (sub_8218E938): its Crash (r4)
int g_viewer_player[kViewerSlots] = {-1, -1};  // whose dig each slot shows
bool g_viewers_hidden = false;
}  // namespace

void NoteUndergroundViewer(uint32_t renderer, int slot, uint32_t position) {
  if (slot < 0 || slot >= kViewerSlots || position < 0x40000000) return;
  g_underground_renderer = renderer;
  if (REXCVAR_GET(debug_mojo_glow_trace)) {  // (the orb-blink hunt: a digger's point that jumps)
    static float last[kViewerSlots][3];
    float at[3];
    for (int i = 0; i < 3; ++i) {
      const uint32_t b = Read32(position + 4 * i);
      std::memcpy(&at[i], &b, 4);
    }
    const float dx = at[0] - last[slot][0], dy = at[1] - last[slot][1], dz = at[2] - last[slot][2];
    if (dx * dx + dy * dy + dz * dz > 1.0f) {
      REXLOG_INFO("Mojo glow: underground slot {} point ({:.2f} {:.2f} {:.2f}) -> ({:.2f} {:.2f} {:.2f}), viewer actor {:08X}",
                  slot, last[slot][0], last[slot][1], last[slot][2], at[0], at[1], at[2], g_viewer_actor);
    }
    for (int i = 0; i < 3; ++i) last[slot][i] = at[i];
  }
  // The viewer's own Crash, when its update is running (always, from the
  // original): by position alone two diggers at the same spot (the same
  // point under it) both matched the first one, and the per-view hiding then
  // left both slots on in one view and none in the other = no circle at all.
  if (g_viewer_actor) {
    const int p = PlayerOf(g_viewer_actor);
    if (p >= 0) {
      g_viewer_player[slot] = p;
      return;
    }
  }
  uint32_t bits[3];
  float at[3];
  for (int i = 0; i < 3; ++i) {
    bits[i] = Read32(position + 4 * i);
    std::memcpy(&at[i], &bits[i], 4);
  }
  int best = -1;
  float best_d2 = 3.0f * 3.0f;
  for (int p = 0; p < LocalPlayers(); ++p) {
    const uint32_t c = CharacterOfPlayer(p);
    const uint32_t m = c ? Read32(c + 44) : 0;
    if (m < 0x40000000) continue;
    float d2 = 0.0f;
    for (int i = 0; i < 3; ++i) {
      const uint32_t b = Read32(m + 48 + 4 * i);
      float v;
      std::memcpy(&v, &b, 4);
      d2 += (v - at[i]) * (v - at[i]);
    }
    if (d2 < best_d2) best_d2 = d2, best = p;
  }
  if (best >= 0) g_viewer_player[slot] = best;
}

// The renderer's three arrays and their end pointers (block "THREE OR MORE
// CRASHES UNDERGROUND" above): +0 in use (u8, end +4), +8 textures (u32, end
// +16), +20 positions (vec3, end +44). Saved whole around a view's draw.
struct ViewerArrays {
  uint8_t in_use[kViewerSlots];
  uint32_t texture[kViewerSlots];
  uint32_t position[kViewerSlots][3];
  uint32_t end_in_use, end_texture, end_position;
};
ViewerArrays g_viewer_arrays_saved;
int g_hidden_for = -1;  // the view player the arrays are swapped for (-1 = not swapped)

void HideOtherUndergroundViewers(int view_player) {
  // EACH VIEW AS IF ONLY ITS OWN PLAYER DUG: the view's player's slot (if
  // any) becomes slot 0 and the renderer holds ONE slot (none for a player on
  // the surface). Marking the other slot unused was not enough: with two
  // slots held, the renderer drew no circle even with only one in use (trace
  // + photos 2026-12-03, two diggers at the Ratcicle Kingdom spot; the
  // original, one screen with two players under the same spot, does draw
  // one). Put back by ShowUndergroundViewersAgain right after the draw.
  g_viewers_hidden = false;
  const uint32_t r = g_underground_renderer;
  if (!r || view_player < 0 || !REXCVAR_GET(debug_split_underground_per_view)) return;
  const uint32_t used = Read32(r + 4) - r;
  if (used == 0 || used > uint32_t(kViewerSlots)) return;
  ViewerArrays& a = g_viewer_arrays_saved;
  for (int s = 0; s < kViewerSlots; ++s) {
    a.in_use[s] = *Guest(r + s);
    a.texture[s] = Read32(r + 8 + 4 * s);
    for (int i = 0; i < 3; ++i) a.position[s][i] = Read32(r + 20 + 12 * s + 4 * i);
  }
  a.end_in_use = Read32(r + 4), a.end_texture = Read32(r + 16), a.end_position = Read32(r + 44);
  int own = -1;
  for (int s = 0; s < int(used); ++s) {
    if (a.in_use[s] && g_viewer_player[s] == view_player) own = s;
  }
  // A DIGGER SEES EVERY DIGGER (2026-12-04, playtest: two diggers couldn't
  // see each other's circle, nor the orbs around the other one): the view of
  // a player underground keeps the renderer as it is (all its slots). The
  // draw (sub_822BD028, read with Ghidra) makes one circle per slot when the
  // two are 8 units or more apart (x and z only), and ONE JOINED HOLE around
  // both when closer (a 6-corner shape built along the line between them, the
  // material's "DIS2" parameter; photo: two diggers 5 units apart, one long
  // hole). EXCEPT when both sit on the very same spot (both just dug in at
  // one locator): that shape has no width, all six corners on one pixel, and
  // nothing is drawn (draw list + photos, split screen on and off; the
  // original never has two diggers: the partner becomes a mask). Then the
  // view keeps only its own slot. A player on the surface gets none.
  bool other_close = false;
  if (own >= 0) {
    for (int s = 0; s < int(used); ++s) {
      if (s == own || !a.in_use[s]) continue;
      float d[3];
      for (int i = 0; i < 3; ++i) {
        float x, y;
        std::memcpy(&x, &a.position[s][i], 4);
        std::memcpy(&y, &a.position[own][i], 4);
        d[i] = x - y;
      }
      if (d[0] * d[0] + d[2] * d[2] < 0.25f) other_close = true;  // within 0.5 units
    }
    if (!other_close) {
      g_hidden_for = view_player;
      return;
    }
  }
  const uint32_t keep = own >= 0 ? 1 : 0;
  if (own > 0) {
    *Guest(r + 0) = a.in_use[own];
    Write32(r + 8, a.texture[own]);
    for (int i = 0; i < 3; ++i) Write32(r + 20 + 4 * i, a.position[own][i]);
  }
  Write32(r + 4, r + keep);
  Write32(r + 16, r + 8 + 4 * keep);
  Write32(r + 44, r + 20 + 12 * keep);
  g_viewers_hidden = true;
  g_hidden_for = view_player;
  if (REXCVAR_GET(debug_coop_trace)) {
    static std::chrono::steady_clock::time_point last[4];
    const auto now = std::chrono::steady_clock::now();
    if (now - last[view_player & 3] > std::chrono::seconds(1)) {
      last[view_player & 3] = now;
      REXLOG_INFO("Co-op: underground renderer in player {}'s view: {} slot(s) held, shown: {}", view_player + 1, used,
                  own >= 0 ? fmt::format("slot {} (their own)", own) : std::string("none"));
    }
  }
}

// THE FADES SEE EVERY DIGGER (2026-12-03, a playtest: the underground mojo
// orbs, drawn while someone digs, didn't show in the digger's own view in
// split screen, only their glow). The zone walk that fades the underground
// objects in and out (sub_822B4B08 -> sub_822F4CE0 -> sub_822F4908: each
// object's (fade, speed) at +0x178, by its distance to the renderer's
// diggers) runs INSIDE each view's world draw, so with the view's swap above
// the surface player's view faded them out again every frame. The walk now
// sees the renderer as it really is (split_screen.cpp's wrapper of
// sub_822B4B08 asks for it), the view's swap is put back right after.
void SuspendViewerHiding() {
  if (!g_viewers_hidden) return;
  const int view = g_hidden_for;
  ShowUndergroundViewersAgain();
  g_hidden_for = view;  // (ShowUndergroundViewersAgain cleared the swap)
}
void ResumeViewerHiding() {
  if (g_hidden_for < 0 || g_viewers_hidden) return;
  HideOtherUndergroundViewers(g_hidden_for);
}

// ONE FADE RUN AS ONE PLAYER (2026-12-04, split_screen.cpp "THE BURIED ORBS'
// FADE PER VIEW"): the renderer as if only player w dug, for one run of the
// zone walk; the view's own swap (g_hidden_for) is kept for afterwards.
namespace {
int g_hidden_for_before_run = -1;
}
void UndergroundViewersForFadeRun(int w) {
  g_hidden_for_before_run = g_hidden_for;
  HideOtherUndergroundViewers(w);
}
void EndUndergroundFadeRun() {
  ShowUndergroundViewersAgain();
  g_hidden_for = g_hidden_for_before_run;
}

void ShowUndergroundViewersAgain() {
  if (!g_viewers_hidden || !g_underground_renderer) return;
  const uint32_t r = g_underground_renderer;
  const ViewerArrays& a = g_viewer_arrays_saved;
  for (int s = 0; s < kViewerSlots; ++s) {
    *Guest(r + s) = a.in_use[s];
    Write32(r + 8 + 4 * s, a.texture[s]);
    for (int i = 0; i < 3; ++i) Write32(r + 20 + 12 * s + 4 * i, a.position[s][i]);
  }
  Write32(r + 4, a.end_in_use);
  Write32(r + 16, a.end_texture);
  Write32(r + 44, a.end_position);
  g_viewers_hidden = false;
  g_hidden_for = -1;
}
bool SomeoneCanCarry(int p) { return HasMaskHost(p); }
}  // namespace more_players
// The viewer's per-frame update (r3 = behaviour): without a slot, try to get
// one first (the original's own enable, sub_8218E978: slot + texture).
extern "C" REX_FUNC(__imp__sub_8218E938);
extern "C" REX_FUNC(__imp__sub_8218E978);
extern "C" REX_FUNC(__imp__sub_822B4EA0);
extern "C" REX_FUNC(sub_8218E938) {
  const uint32_t viewer = ctx.r3.u32;
  if (int32_t(Read32(viewer + kViewerSlot)) < 0) {
    const uint32_t render_manager = Read32(Read32(kGameGlobal) + 76);
    const uint32_t renderer = render_manager ? CallGame(__imp__sub_822B4EA0, ctx, base, render_manager) : 0;
    if (renderer && ViewerSlotFree(renderer)) {
      CallGame(__imp__sub_8218E978, ctx, base, viewer);
      if (REXCVAR_GET(debug_coop_trace))
        REXLOG_INFO("Co-op: underground viewer {:08X} gets slot {}", viewer, int32_t(Read32(viewer + kViewerSlot)));
    }
    ctx.r3.u64 = viewer;
  }
  // (r4 = the viewer's Crash: the slot's position is his. Noted for
  // NoteUndergroundViewer, which the original's sub_822BD738 call reaches.)
  g_viewer_actor = ctx.r4.u32;
  __imp__sub_8218E938(ctx, base);
  g_viewer_actor = 0;
}

// =============================================================================
// ONLY THE DIGGER HEARS THE DIG MUSIC (2026-12-29, report: one player digs and
// everybody's music changes). The music manager (CSoundMusicManager, vtable
// slot 0 = its update sub_822D96A8) has one byte for "somebody is under
// ground", +0x3D ("cue_digmusic" plays while it is set), written by whichever
// Crash digs in or out: on every PC, for every player. Online it is answered for
// the player this PC shows, during the manager's own update only.
// =============================================================================
extern "C" REX_FUNC(__imp__sub_822D96A8);
extern "C" REX_FUNC(sub_822D96A8) {
  const uint32_t manager = ctx.r3.u32;
  if (!net::Active() || !more_players::InPlay() || !guest_memory::Readable(manager + 0x3D, 1)) {
    __imp__sub_822D96A8(ctx, base);
    return;
  }
  uint8_t* const digging = GuestPtr(base, manager + 0x3D);
  const uint8_t said = *digging;
  const uint8_t ours = said && more_players::Underground(more_players::OnlineViewPlayer()) ? said : 0;
  *digging = ours;
  __imp__sub_822D96A8(ctx, base);
  if (*digging == ours) *digging = said;  // (else the game itself changed it: no level any more)
}
