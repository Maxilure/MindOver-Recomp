// =============================================================================
// net/objective_sync.cpp -- see objective_sync.h
// =============================================================================
//
// HOW IT WAS READ (Ghidra + xexdis, 2026-12-24):
//   runner sub_82281CC8(f1 dt, r3 objective): +0x1C |= 0x10; from the step at
//     +0x14: slot 1 (r3 step, r4 objective) -> 0 / 2 = wait (kept at +0x14),
//     1 = slot 2, then the next step unless the bit 0x10 went away (a step
//     restarted this script or sent it elsewhere), 3 = restart, more = next
//     step without slot 2; the end: +0x14 = 0.
//   IF (CObjectiveIfThenElseEnd) slot 1 sub_822A7640: +8 = 0 not decided, 1
//     then, 2 else; +0xC its question (1 -> its slot 2 too); +0x10 / +0x14
//     the branches; +0x18 the step the branch waits at. Its reset (slot 8)
//     clears +8 and +0x18.
//   restart sub_82281F80(objective, how): every step's slot 8, the bit 0x10
//     off, +0x14 = the first step.
//   end of an objective sub_82281B88 (destructor body).
// Both runners are written out again below (RunFollowing / AskIf) for a guest's
// following scripts only, because the questions inside an IF have to be
// answered too. Everything else goes through the game's own functions.
// =============================================================================
#include "objective_sync.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../guest_memory.h"
#include "../players/more_players.h"
#include "../world/objective_steps.h"
#include "state_sync.h"
#include "wave_sync.h"
#include "world_sync.h"

extern "C" REX_FUNC(sub_82281F80);         // restart an objective (players/split_screen.cpp)
extern "C" REX_FUNC(__imp__sub_82281B88);  // CObjective's destructor body

namespace net {
void BroadcastFromHost(const uint8_t* data, size_t size, bool reliable);
void SendToHost(const uint8_t* data, size_t size, bool reliable);
}

namespace net::objective_sync {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kName = 8, kFirst = 0x10, kCurrent = 0x14, kFlags = 0x1C;
constexpr uint8_t kGoOn = 0x10;
constexpr uint32_t kNext = 4;
constexpr uint32_t kIfDecided = 8, kIfQuestion = 0xC, kIfThen = 0x10, kIfElse = 0x14, kIfAt = 0x18;
constexpr uint32_t kSpawnEnemy = 0x82040300;
constexpr uint32_t kMaxSteps = 4096;     // a broken chain never loops us
constexpr uint32_t kFinished = 0xFFFF;   // "step" of a script that is over
constexpr size_t kHeader = 6, kEntry = 23, kPerPacket = 45;
constexpr uint8_t kEndedAtLoad = 1;
constexpr size_t kWarpBytes = 14;
// After a warp its script rests this long (the slowest PC may wait ~2 s for the
// destination's zone before its player and so its copy here arrives).
constexpr auto kWarpRest = std::chrono::seconds(5);

// What a step answers besides the game's 0..3.
constexpr uint32_t kSkip = 4;            // the original's own "go on without running it"
constexpr uint32_t kLeaveRound = 100;    // ours: the host left this round by a restart

enum class Mode : uint8_t { kOwn, kFollow, kCatchUp };
enum class Kind : uint8_t { kAction, kQuestion, kAskForReal };

struct Script {
  uint64_t name = 0;
  uint32_t first = 0;
  Mode mode = Mode::kOwn;
  bool old = false;       // of the level we are leaving (Reset): left alone
  uint16_t round = 0;     // restarts so far (host: counted; guest: which host round it is in)
  std::unordered_map<uint32_t, uint16_t> index;  // step -> its number
  std::unordered_map<uint32_t, Kind> kind;
  std::vector<uint32_t> ifs;                     // the IFs, in number order
  // Guest: when it restarted by itself, ahead of the host's round.
  Clock::time_point early_since{};
  uint32_t warp = 0;           // OWN: its warp step (0 = none)
  Clock::time_point warped{};  // when it last warped, here or on a partner's word
  uint32_t used_serial = 0;  // CATCH UP: host news up to here doesn't count any more
};

// Where the host's script stands.
struct Stand {
  uint16_t round = 0, step = 0, last = 0;
  uint8_t flags = 0;
  uint32_t ways = 0, last_ways = 0;
  uint32_t serial = 0;  // guest: count of news
  bool operator==(const Stand& o) const {
    return round == o.round && step == o.step && last == o.last && flags == o.flags && ways == o.ways &&
           last_ways == o.last_ways;
  }
};

std::unordered_map<uint32_t, Script> g_scripts;  // objective address -> (game main thread only)
std::unordered_map<uint64_t, uint32_t> g_by_name;
std::unordered_set<uint32_t> g_story_flags;  // lasting flags the level's story scripts set
bool g_mirroring = false;
bool g_scan = true;  // look through the manager's lists once (a new level)
std::atomic<bool> g_leaving{false};  // Reset (any thread): the scripts known now are the old area's

std::mutex g_mutex;  // the maps below: network and game thread
uint32_t g_epoch = 0, g_next_epoch = 0, g_serial = 0;
std::unordered_map<uint64_t, Stand> g_stand, g_next_stand;  // host: as sent; guest: as received
std::vector<uint64_t> g_news;                               // names whose stand changed
std::vector<std::pair<uint64_t, int>> g_warps;              // partners' warps: script, whose
uint64_t g_sent = 0, g_received = 0, g_yes = 0, g_mirrored = 0, g_skipped_spawns = 0;

uint8_t* Host(uint32_t a) { return rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a); }
uint32_t Read(uint32_t a) {
  if (a < 0x40000000 && a < 0x10000) return 0;
  const uint8_t* p = Host(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Write(uint32_t a, uint32_t v) {
  uint8_t* p = Host(a);
  for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (24 - 8 * i));
}

void Put16(uint8_t* p, uint32_t v) { p[0] = uint8_t(v), p[1] = uint8_t(v >> 8); }
void Put32(uint8_t* p, uint32_t v) { Put16(p, v), Put16(p + 2, v >> 16); }
uint16_t Get16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t Get32(const uint8_t* p) { return Get16(p) | uint32_t(Get16(p + 2)) << 16; }

// --- what a script is made of ------------------------------------------------

bool OneOf(std::string_view name, std::initializer_list<std::string_view> list) {
  return std::find(list.begin(), list.end(), name) != list.end();
}
// STORY steps (2026-12-24, findings/72 s.27): what the game remembers for
// everybody. A script with one of them that runs ONCE (no "start me again" of
// itself) follows the host even when it also shows a hint or a mission text.
// Before, one hint made it OWN: the host took the bridge's first capacitron,
// the guest's script went on waiting for ITS player to take one, and its
// screen said "Talk to Coco" for the rest of the level.
bool Story(std::string_view n) {
  return OneOf(n, {"CActionSetCurrentMission", "CActionSetMissionStatus", "CActionDisplayNewMission",
                   "CActionDisplayMissionComplete", "CActionMissionMessage", "CActionAddMission",
                   "CActionAddCollectableCounter", "CActionModifyCollectableCounterCurrentValue",
                   "CRequirementUniqueCollectableCollected", "CActionPlayMovie", "CRequirementPlayCinematic",
                   "CActionUnlockMove", "CActionForceReward", "CActionUnlockSkin", "CActionUnlockConceptArt",
                   "CActionUnlockEnemyInfo", "CActionSpawnVillager", "CActionSpawnActor", "CActionSpawnCollectable",
                   "CActionClearSpawnGroup"});
}
// ... unless one of these is in it: an exit, a dig spot, a screen or a
// checkpoint is one PC's business whatever else the script does (exits are
// session_sync's, warps: WarpStarts below).
bool OnePcOnly(std::string_view n) {
  return OneOf(n, {"CActionGoToFEScreenFromIngame", "CActionDisplaySavePrompt", "CActionForceEnterBackpack",
                   "CActionSetMIPUnStoreActive", "CActionBeginChangeLevel", "CActionChangeLevel",
                   "CActionRegisterCheckPoint", "CActionResetPlayer", "CRequirementDisplayGameCompleteScreen",
                   "CRequirementDisplayMiniGameMenu", "CRequirementLaunchMiniGame", "CRequirementTimedChallenge",
                   "CRequirementControllerInput"});
}
// Steps that belong to one player or one PC: a script with one of them is OWN.
bool Personal(std::string_view n) {
  return OneOf(n, {"CActionTutorialMessage", "CActionKillTutorialMessage", "CActionDisplayTutorial",
                   "CActionDisplayAnnouncement", "CActionDisplayAnnouncementKill", "CActionDisplayHint",
                   "CActionDisplayHintKill", "CActionGoToFEScreenFromIngame", "CActionDisplaySavePrompt",
                   "CActionForceEnterBackpack", "CActionSetMIPUnStoreActive", "CActionBeginChangeLevel",
                   "CActionChangeLevel", "CActionDisplayMapScreen", "CActionPlayVillagerDialog",
                   "CActionRegisterCheckPoint", "CActionSetPlayerResetPosition", "CActionResetPlayer",
                   "CActionTeleportActor", "CActionAddMission", "CActionXenonAchievement",
                   "CRequirementDisplayGameCompleteScreen", "CRequirementDisplayMiniGameMenu",
                   "CRequirementLaunchMiniGame", "CRequirementTimedChallenge", "CRequirementInteraction",
                   "CRequirementIsVillagerDialogComplete", "CRequirementControllerInput"});
}
// Steps that change the world everybody shares: CATCH UP.
bool Shared(std::string_view n) {
  return OneOf(n, {"CActionCombatBarrier", "CActionSpawnActor", "CActionSpawnCollectable", "CActionSpawnVillager",
                   "CActionSpawnDropper", "CActionSpawnLauncher", "CActionSetNamedFlag", "CActionClearSpawnGroup",
                   "CActionClearAllSpawnGroups", "CActionActivateTriggerVolume", "CActionActivateBossFightHUD",
                   "CActionAISetGuardInfo", "CActionKillJackedActor", "CRequirementPlayCinematic"});
}
// Questions that do something while they are asked.
bool AskForReal(std::string_view n) {
  return OneOf(n, {"CRequirementPlayCinematic", "CRequirementFade", "CRequirementDisplayGameCompleteScreen",
                   "CRequirementDisplayMiniGameMenu", "CRequirementLaunchMiniGame", "CRequirementTimedChallenge",
                   "CRequirementPlatformMessage", "CRequirementSequencerDone", "CRequirementWaitForever"});
}

// A question's kind; an AND / OR / NOT / TEST is as real as what's inside.
Kind KindOf(uint32_t step, int depth = 0) {
  const char* name = objective_steps::NameOf(Read(step));
  const std::string_view n = name ? name : "";
  if (n.starts_with("CRequirement")) return AskForReal(n) ? Kind::kAskForReal : Kind::kQuestion;
  if (!n.starts_with("CBoolean") && n != "CObjectiveBoolean") return Kind::kAction;
  for (const uint32_t w : {8u, 12u}) {
    const uint32_t inner = Read(step + w);
    if (inner < 0x40000000 || depth > 8 || !guest_memory::Readable(inner, 0x14)) continue;
    if (objective_steps::NameOf(Read(inner)) && KindOf(inner, depth + 1) != Kind::kQuestion) return Kind::kAskForReal;
  }
  return Kind::kQuestion;
}

struct Seen {
  bool enemy = false, personal = false, shared = false;
  bool story = false, one_pc = false, talk = false, loops = false, game = false, dig = false;
  uint32_t warp = 0;               // the first CActionTeleportActor
  std::vector<uint32_t> flags;     // the lasting level flags it sets (CActionSetNamedFlag +8 name, +0xC bit 0x20)
};
void NoteName(uint32_t step, Seen& seen, int depth = 0) {
  const char* name = objective_steps::NameOf(Read(step));
  if (!name) return;
  if (Read(step) == kSpawnEnemy) seen.enemy = true;
  if (Personal(name)) seen.personal = true;
  if (Shared(name)) seen.shared = true;
  if (Story(name)) seen.story = true;
  if (OnePcOnly(name)) seen.one_pc = true;
  const std::string_view what = name;
  if (what == "CActionPlayVillagerDialog") seen.talk = true;
  if (what == "CActionForceEnterBackpack") seen.dig = true;  // a dig spot's: more_players.cpp
  if (OneOf(what, {"CRequirementDisplayMiniGameMenu", "CRequirementLaunchMiniGame", "CRequirementTimedChallenge"})) {
    seen.game = true;
  }
  // (+8 / +0xC = the script to start again, 0 0 = this one)
  if (what == "CActionRestartObjective" && !Read(step + 8) && !Read(step + 12)) seen.loops = true;
  if (what == "CActionTeleportActor" && !seen.warp) seen.warp = step;
  if (what == "CActionSetNamedFlag" && (Read(step + 12) >> 24 & 0x20)) seen.flags.push_back(Read(step + 8));
  if (!std::string_view(name).starts_with("CBoolean") || depth > 8) return;
  for (const uint32_t w : {8u, 12u}) {
    const uint32_t inner = Read(step + w);
    if (inner >= 0x40000000 && guest_memory::Readable(inner, 0x14)) NoteName(inner, seen, depth + 1);
  }
}

void Number(uint32_t step, uint32_t& n, Script& s, Seen& seen, int depth) {
  for (; step >= 0x40000000 && n < kMaxSteps && depth < 16; step = Read(step + kNext)) {
    if (!guest_memory::Readable(step, 0x20)) return;
    s.index[step] = uint16_t(n++);
    s.kind[step] = KindOf(step);
    NoteName(step, seen);
    if (Read(step) == objective_steps::kIfThenElse) {
      s.ifs.push_back(step);
      NoteName(Read(step + kIfQuestion), seen);
      Number(Read(step + kIfThen), n, s, seen, depth + 1);
      Number(Read(step + kIfElse), n, s, seen, depth + 1);
    }
  }
}

// The script at `objective`, looked through the first time (and again when
// another script sits at that address). nullptr = not a script.
Script* Find(uint32_t objective) {
  if (g_leaving.exchange(false)) {
    for (auto& [address, s] : g_scripts) s.old = true;
    g_by_name.clear();  // (g_story_flags stays: flags are the game's, not a level's)
    g_scan = true;
  }
  if (objective < 0x40000000 || !guest_memory::Readable(objective, 0x20)) return nullptr;
  if (Read(objective) != objective_steps::kObjectiveVtable) return nullptr;
  const uint64_t name = uint64_t(Read(objective + kName)) << 32 | Read(objective + kName + 4);
  const uint32_t first = Read(objective + kFirst);
  const auto it = g_scripts.find(objective);
  if (it != g_scripts.end() && it->second.name == name && it->second.first == first) return &it->second;
  Script s;
  s.name = name, s.first = first;
  uint32_t n = 0;
  Seen seen;
  Number(first, n, s, seen, 0);
  // An enemy script is never personal (looked through: 45 of 45 in one level).
  // The story rule was looked through in six levels (~2,000 scripts): 81 more
  // follow the host; dig spots, warps, exits, side prompts, music and camera
  // spots, checkpoints and minigames stay as they were.
  const bool story = seen.story && !seen.loops && !seen.one_pc;
  s.mode = !name                                              ? Mode::kOwn
           : seen.enemy                                       ? Mode::kFollow
           : (seen.shared && !seen.personal) || story         ? Mode::kCatchUp
                                                              : Mode::kOwn;
  // A warp of its own ("whoever comes here: everybody goes there").
  if (s.mode == Mode::kOwn && seen.warp && !seen.game && !seen.dig) s.warp = seen.warp;
  // Flags that are the story's (progress_sync shares them); a tutorial's "I
  // told them" belongs to the player who heard it.
  if (!seen.dig && (s.mode != Mode::kOwn || seen.story || seen.talk)) {
    g_story_flags.insert(seen.flags.begin(), seen.flags.end());
  }
  Script& kept = g_scripts[objective] = std::move(s);
  if (name) g_by_name[name] = objective;
  return &kept;
}

// The number of the step a script waits at: inside an IF, the branch's step.
uint32_t StepOf(uint32_t objective, const Script& s) {
  uint32_t step = Read(objective + kCurrent);
  if (!step) return kFinished;
  for (int depth = 0; depth < 16 && Read(step) == objective_steps::kIfThenElse; ++depth) {
    const uint32_t at = Read(step + kIfAt);
    if (!at) break;
    step = at;
  }
  const auto it = s.index.find(step);
  return it == s.index.end() ? 0 : it->second;
}
// 2 bits per IF: which way it went (0 = not asked yet).
uint32_t WaysOf(const Script& s) {
  uint32_t ways = 0;
  for (size_t i = 0; i < s.ifs.size() && i < 16; ++i) ways |= (Read(s.ifs[i] + kIfDecided) & 3) << (2 * i);
  return ways;
}

bool Session() { return net::Active() && more_players::InPlay(); }

// --- the host: what moved ----------------------------------------------------

void Note(uint32_t objective, const Script& s, uint8_t flags = 0) {
  if (s.mode == Mode::kOwn || s.old) return;
  const uint32_t step = StepOf(objective, s), ways = WaysOf(s);
  std::lock_guard lock(g_mutex);
  auto it = g_stand.find(s.name);
  // Never sent and at its start = nothing to say.
  if (it == g_stand.end() && !step && !ways && !s.round) return;
  Stand& at = it == g_stand.end() ? g_stand[s.name] : it->second;
  Stand now = at;
  now.round = s.round, now.step = uint16_t(step), now.ways = ways;
  now.flags = step == kFinished ? uint8_t(at.flags | flags) : flags;
  if (now == at) return;
  at = now;
  g_news.push_back(s.name);
}

void Send() {
  std::vector<std::pair<uint64_t, Stand>> out;
  uint32_t epoch;
  {
    std::lock_guard lock(g_mutex);
    if (g_news.empty()) return;
    std::sort(g_news.begin(), g_news.end());
    g_news.erase(std::unique(g_news.begin(), g_news.end()), g_news.end());
    for (const uint64_t name : g_news) out.emplace_back(name, g_stand[name]);
    g_news.clear();
    epoch = g_epoch;
    g_sent += out.size();
  }
  for (size_t at = 0; at < out.size(); at += kPerPacket) {
    const size_t count = std::min(kPerPacket, out.size() - at);
    std::vector<uint8_t> pkt(kHeader + count * kEntry);
    pkt[0] = kMsgObjective;
    Put32(&pkt[1], epoch);
    pkt[5] = uint8_t(count);
    for (size_t i = 0; i < count; ++i) {
      const auto& [name, s] = out[at + i];
      uint8_t* w = &pkt[kHeader + i * kEntry];
      Put32(w, uint32_t(name >> 32)), Put32(w + 4, uint32_t(name));
      Put16(w + 8, s.round), Put16(w + 10, s.step), Put16(w + 12, s.last);
      w[14] = s.flags;
      Put32(w + 15, s.ways), Put32(w + 19, s.last_ways);
    }
    BroadcastFromHost(pkt.data(), pkt.size(), /*reliable=*/true);
  }
}

// --- the guest: following ----------------------------------------------------

uint32_t Slot(PPCContext& ctx, uint8_t* base, uint32_t step, int slot, uint32_t objective, double dt) {
  PPCFunc* f = rex::runtime::ResolveIndirectFunction(Read(Read(step) + 4 * uint32_t(slot)));
  if (!f) return kSkip;
  const PPCContext saved = ctx;
  ctx.r3.u64 = step;
  ctx.r4.u64 = objective;
  ctx.f1.f64 = dt;
  f(ctx, base);
  const uint32_t result = ctx.r3.u32;
  ctx = saved;
  return result;
}

struct Following {
  PPCContext& ctx;
  uint8_t* base;
  uint32_t objective;
  Script& s;
  double dt;
  bool strict;        // FOLLOW (else CATCH UP)
  bool early;         // this PC is a round ahead of the host's
  bool behind;        // the host has left our round by a restart
  uint32_t limit;     // the host is past every step below this number
  uint32_t ways;      // which way its IFs went, our round
  bool fresh;         // CATCH UP: the host's place counts (news since our restart)

  bool Past(uint32_t n) const { return !early && fresh && n < limit; }

  // The way the host's IF went, 0 = not known.
  uint32_t WayOf(uint32_t step) const {
    if (early || !fresh) return 0;
    const auto it = std::find(s.ifs.begin(), s.ifs.end(), step);
    const size_t i = size_t(it - s.ifs.begin());
    return i < 16 && it != s.ifs.end() ? (ways >> (2 * i)) & 3 : 0;
  }

  uint32_t Ask(uint32_t step) {
    const auto it = s.index.find(step);
    const uint32_t n = it == s.index.end() ? 0 : it->second;
    if (behind && n > limit) return kLeaveRound;  // the host never got here in this round
    uint32_t answer;
    if (Read(step) == objective_steps::kIfThenElse) {
      answer = AskIf(step);
    } else if (Read(step) == kSpawnEnemy && strict) {
      answer = AskSpawn(step, n);
    } else if (const auto k = s.kind.find(step); k != s.kind.end() && k->second == Kind::kQuestion) {
      if (Past(n)) {
        ++g_yes;
        answer = 1;
      } else {
        answer = strict ? 0 : Slot(ctx, base, step, 1, objective, dt);
      }
    } else {
      answer = Slot(ctx, base, step, 1, objective, dt);
    }
    if (behind && n >= limit && (answer == 0 || answer == 2)) return kLeaveRound;
    return answer;
  }

  // An enemy: only once the host has made it, and not when it is dead already.
  uint32_t AskSpawn(uint32_t step, uint32_t n) {
    uint32_t id = 0;
    if (!wave_sync::SpawnKnown(s.name, n, s.round, id)) {
      if (!Past(n)) return 0;
      ++g_skipped_spawns;  // the host went past without making one
      return kSkip;
    }
    if (world_sync::Gone(id)) {
      ++g_skipped_spawns;
      return kSkip;
    }
    return Slot(ctx, base, step, 1, objective, dt);
  }

  // The IF's slot 1, sub_822A7640, with our answers inside.
  uint32_t AskIf(uint32_t step) {
    if (!Read(step + kIfDecided)) {
      const uint32_t question = Read(step + kIfQuestion);
      uint32_t way = WayOf(step);
      if (!way) {
        if (strict) return 0;
        way = Slot(ctx, base, question, 1, objective, dt) == 1 ? 1 : 2;
      }
      if (way == 1) Slot(ctx, base, question, 2, objective, dt);
      Write(step + kIfDecided, way);
    }
    const uint32_t at = Read(step + kIfAt);
    uint32_t child = at ? at : Read(step + (Read(step + kIfDecided) == 1 ? kIfThen : kIfElse));
    for (uint32_t i = 0; child && i < kMaxSteps; ++i, child = Read(child + kNext)) {
      const uint32_t answer = Ask(child);
      if (answer == kLeaveRound) return kLeaveRound;
      if (answer != 1 && answer != kSkip) {
        Write(step + kIfAt, child);
        return 0;
      }
      if (answer == 1) Slot(ctx, base, child, 2, objective, dt);
      Write(step + kIfAt, 0);
    }
    return 1;
  }
};

void Restart(PPCContext& ctx, uint8_t* base, uint32_t objective, bool mirror) {
  const PPCContext saved = ctx;
  const bool outer = g_mirroring;
  g_mirroring = mirror;
  ctx.r3.u64 = objective;
  ctx.r4.u64 = 1;
  sub_82281F80(ctx, base);
  g_mirroring = outer;
  ctx = saved;
}

// The host's restart of a script, done here too: its steps reset (what they
// spawned goes), then it follows the host's new round from the top.
void Mirror(PPCContext& ctx, uint8_t* base, uint32_t objective, Script& s, const Stand& host) {
  ++g_mirrored;
  if (net::DebugTraceOn()) {
    REXLOG_INFO("OnlineTrace: script {:016X} restarted as on the host (round {} -> {}, was at step {})", s.name, s.round,
                host.round, StepOf(objective, s));
  }
  Restart(ctx, base, objective, /*mirror=*/true);
  s.round = host.round;
  s.early_since = {};
}

bool StandOf(uint64_t name, Stand& out) {
  std::lock_guard lock(g_mutex);
  const auto it = g_stand.find(name);
  if (it == g_stand.end()) return false;
  out = it->second;
  return true;
}

// Which round of the host's we are in, and what that means this frame.
// False = this script is dealt with for this frame.
bool Line(PPCContext& ctx, uint8_t* base, uint32_t objective, Script& s, Stand& host, Following& f) {
  const bool at_start = Read(objective + kCurrent) == s.first && !StepOf(objective, s) && !WaysOf(s);
  int ahead = int16_t(uint16_t(s.round - host.round));
  if (ahead < 0 && at_start) s.round = host.round, ahead = 0;  // nothing done yet: join its round
  if (ahead < -1) {
    Mirror(ctx, base, objective, s, host);
    return false;
  }
  if (ahead > 0) {
    // This PC restarted it by itself (its own player's checkpoint, an area's
    // clean-up). The host usually does the same a moment later. If not, the
    // host's round is the one that counts.
    const auto now = Clock::now();
    if (s.early_since == Clock::time_point{}) s.early_since = now;
    if (now - s.early_since < std::chrono::seconds(2)) {
      f.early = true;
      return true;
    }
    s.round = host.round;
    s.used_serial = host.serial;  // CATCH UP: don't race through a round we chose to leave
    ahead = 0;
  }
  s.early_since = {};
  f.behind = ahead < 0;
  f.limit = f.behind ? host.last : host.step;
  f.ways = f.behind ? host.last_ways : host.ways;
  f.fresh = f.strict || host.serial > s.used_serial;
  return true;
}

void RunFollowing(PPCContext& ctx, uint8_t* base, uint32_t objective, Script& s) {
  Stand host;
  const bool known = StandOf(s.name, host);
  Following f{ctx, base, objective, s, ctx.f1.f64, s.mode == Mode::kFollow, false, false, 0, 0, true};
  if (known && !Line(ctx, base, objective, s, host, f)) return;
  uint8_t* flags = Host(objective + kFlags);
  *flags |= kGoOn;
  uint32_t step = Read(objective + kCurrent);
  for (uint32_t i = 0; step && i < kMaxSteps; ++i) {
    const uint32_t answer = f.Ask(step);
    if (answer == kLeaveRound) {
      Mirror(ctx, base, objective, s, host);
      return;
    }
    if (answer == 0 || answer == 2) {
      Write(objective + kCurrent, step);
      return;
    }
    if (answer == 3) {
      Restart(ctx, base, objective, false);
      return;
    }
    if (answer == 1) {
      Slot(ctx, base, step, 2, objective, f.dt);
      if (!(*flags & kGoOn)) return;  // it restarted this script or sent it elsewhere
    }
    step = Read(step + kNext);
  }
  Write(objective + kCurrent, 0);
}

// Every script of the level, once: the host says which are over already (a
// loaded save), a guest learns their addresses.
void Scan() {
  const uint32_t uber = Read(0x8259B190);
  const uint32_t manager = uber ? Read(uber + 68) : 0;
  if (!manager || Read(manager) != objective_steps::kManagerVtable) return;
  for (const uint32_t list : {0x30u, 0x70u}) {
    const uint32_t begin = Read(manager + list), end = Read(manager + list + 4);
    for (uint32_t a = begin; a && a < end && a < begin + 4 * 4096; a += 4) {
      const uint32_t objective = Read(a);
      Script* s = Find(objective);
      if (s && net::IsHost()) Note(objective, *s, Read(objective + kCurrent) ? 0 : kEndedAtLoad);
    }
  }
}

}  // namespace

bool Run(PPCContext& ctx, uint8_t* base) {
  if (!Session()) return false;
  const uint32_t objective = ctx.r3.u32;
  Script* s = Find(objective);
  if (g_scan && s && !s->old) {
    // The first script of a new level is about to run: nothing has moved yet.
    g_scan = false;
    Scan();
  }
  // A warp everybody just took: the script is back at "is somebody here?" and
  // a partner's copy may still stand there until its owner has arrived.
  if (s && s->warp && !s->old && Read(objective + kCurrent) == s->first && Clock::now() - s->warped < kWarpRest) return true;
  if (net::IsHost()) return false;
  if (!s || s->mode == Mode::kOwn || s->old || !Read(objective + kCurrent)) return false;
  const PPCContext saved = ctx;
  RunFollowing(ctx, base, objective, *s);
  ctx = saved;
  return true;
}

void AfterRun(uint32_t objective) {
  if (!Session() || !net::IsHost()) return;
  if (Script* s = Find(objective)) Note(objective, *s);
}

void BeforeRestart(uint32_t objective, uint32_t step) {
  if (!Session()) return;
  Script* s = Find(objective);
  if (!s || s->mode == Mode::kOwn || s->old || !net::IsHost()) return;
  // The step the round ended at: the script's own restart step, or where it waited.
  const auto it = s->index.find(step);
  const uint32_t last = it != s->index.end() ? it->second : StepOf(objective, *s);
  std::lock_guard lock(g_mutex);
  Stand& at = g_stand[s->name];
  at.last = uint16_t(last);
  at.last_ways = WaysOf(*s);
}

void AfterRestart(uint32_t objective) {
  if (!Session()) return;
  Script* s = Find(objective);
  if (!s || s->mode == Mode::kOwn || s->old || g_mirroring) return;
  ++s->round;
  if (net::IsHost()) Note(objective, *s);
}

bool Mirroring() { return g_mirroring; }

// WARPS (2026-12-24, findings/72 s.27). "Somebody is in this spot -> move the
// players there" (cave doors, shafts; 19 on Wumpa Island) is a script of its
// own on every PC. The PC whose player walks in moves everybody at once, its
// copies too; the other PCs saw that player's copy at most for a moment inside
// the spot, usually not at all, and their player stayed behind. So the PC
// whose script reaches the warp says so, and the others' script goes straight
// to that step (its fade, its wait for the destination's zone, the move).
bool WarpStarts(uint32_t objective, uint32_t step) {
  if (!Session()) return false;
  Script* s = Find(objective);
  if (!s || s->old || s->warp != step) return false;
  const auto now = Clock::now();
  const bool known = now - s->warped < kWarpRest;  // on a partner's word
  s->warped = now;
  if (known) return true;
  uint8_t m[kWarpBytes] = {kMsgWarp, uint8_t(std::max(0, net::LocalSlot()))};
  Put32(m + 2, uint32_t(s->name >> 32)), Put32(m + 6, uint32_t(s->name)), Put32(m + 10, world_sync::Epoch());
  net::IsHost() ? BroadcastFromHost(m, sizeof(m), true) : SendToHost(m, sizeof(m), true);
  REXLOG_INFO("Online: a warp for everybody starts here (script {:016X})", s->name);
  return true;
}

void OnWarp(const uint8_t* data, size_t size, bool is_host) {
  if (size < kWarpBytes || Get32(data + 10) != world_sync::Epoch()) return;
  if (is_host) BroadcastFromHost(data, size, true);  // the other guests (the sender skips its own)
  if (int(data[1]) == net::LocalSlot()) return;
  std::lock_guard lock(g_mutex);
  g_warps.emplace_back(uint64_t(Get32(data + 2)) << 32 | Get32(data + 6), int(data[1]));
}

const std::unordered_set<uint32_t>& StoryFlags() { return g_story_flags; }

namespace {
void TakeWarps() {
  std::vector<std::pair<uint64_t, int>> warps;
  {
    std::lock_guard lock(g_mutex);
    warps.swap(g_warps);
  }
  for (const auto& [name, slot] : warps) {
    const auto at = g_by_name.find(name);
    Script* s = at == g_by_name.end() ? nullptr : Find(at->second);
    const char* why = nullptr;
    if (!s || s->old || !s->warp) why = "no such warp here";
    else if (Clock::now() - s->warped < kWarpRest) why = "already on its way here";
    else if (Read(at->second + kCurrent) != s->first) why = "that script is under way here by itself";
    if (why) {
      REXLOG_INFO("Online: P{}'s warp (script {:016X}): {}", slot + 1, name, why);
      continue;
    }
    s->warped = Clock::now();
    Write(at->second + kCurrent, s->warp);
    uint8_t* state = Host(s->warp + 0x14);  // the step's own state (u16), 0 = not begun
    state[0] = state[1] = 0;
    REXLOG_INFO("Online: P{} takes everybody along to another place (script {:016X})", slot + 1, name);
  }
}
}  // namespace

void Tick(PPCContext& ctx, uint8_t* base) {
  if (!Session()) return;
  TakeWarps();
  if (net::IsHost()) {
    Send();
    return;
  }
  std::vector<uint64_t> news;
  {
    std::lock_guard lock(g_mutex);
    news.swap(g_news);
  }
  for (const uint64_t name : news) {
    const auto at = g_by_name.find(name);
    Script* s = at == g_by_name.end() ? nullptr : Find(at->second);
    Stand host;
    if (!s || s->name != name || s->old || s->mode == Mode::kOwn || !StandOf(name, host)) continue;
    const uint32_t objective = at->second, current = Read(objective + kCurrent);
    if (current && (host.flags & kEndedAtLoad) && host.step == kFinished && host.round == s->round &&
        current == s->first && !StepOf(objective, *s)) {
      // Over on the host since before this level was loaded: over here too.
      Write(objective + kCurrent, 0);
      if (net::DebugTraceOn()) REXLOG_INFO("OnlineTrace: script {:016X} was over on the host at the start", name);
    } else if (!current && int16_t(uint16_t(host.round - s->round)) > 0) {
      Mirror(ctx, base, objective, *s, host);  // ended here (it isn't run any more), started again there
    }
  }
}

void OnReceive(const uint8_t* data, size_t size) {
  if (size < kHeader || size != kHeader + data[5] * kEntry) return;
  const uint32_t epoch = Get32(data + 1);
  std::lock_guard lock(g_mutex);
  const bool next = epoch != g_epoch && g_next_epoch && epoch == g_next_epoch;
  if (epoch != g_epoch && !next) return;
  for (size_t i = 0; i < data[5]; ++i) {
    const uint8_t* r = data + kHeader + i * kEntry;
    const uint64_t name = uint64_t(Get32(r)) << 32 | Get32(r + 4);
    if (!name) continue;
    Stand s;
    s.round = Get16(r + 8), s.step = Get16(r + 10), s.last = Get16(r + 12);
    s.flags = r[14], s.ways = Get32(r + 15), s.last_ways = Get32(r + 19);
    s.serial = ++g_serial;
    (next ? g_next_stand : g_stand)[name] = s;
    if (!next) g_news.push_back(name);
    ++g_received;
  }
}

void ExpectArea(uint32_t epoch) {
  std::lock_guard lock(g_mutex);
  g_next_epoch = epoch;
  g_next_stand.clear();
}

// Called right before this PC leaves for the area (or at a session's start).
// The scripts running until the level is torn down belong to the old area.
void Reset(uint32_t epoch) {
  g_leaving = true;  // (g_scripts belongs to the game's thread: Find does it)
  std::lock_guard lock(g_mutex);
  g_epoch = epoch;
  g_stand.clear();
  g_news.clear();
  g_warps.clear();
  if (epoch != 0 && epoch == g_next_epoch) {
    g_stand.swap(g_next_stand);
    for (const auto& [name, s] : g_stand) g_news.push_back(name);
  }
  g_next_epoch = 0;
  g_next_stand.clear();
}

void SendAll() {
  std::lock_guard lock(g_mutex);
  for (const auto& [name, s] : g_stand) g_news.push_back(name);
}

Place PlaceOf(uint8_t*, uint32_t objective, uint32_t step) {
  const Script* s = Find(objective);
  if (!s || !s->name) return {};
  const auto it = s->index.find(step);
  return it == s->index.end() ? Place{} : Place{s->name, it->second};
}

uint32_t RoundOf(uint32_t objective) {
  const Script* s = Find(objective);
  return s ? s->round : 0;
}

std::string DebugStatus() {
  size_t follow = 0, catch_up = 0, old = 0;
  for (const auto& [objective, s] : g_scripts) {
    if (s.old) ++old;
    else if (s.mode == Mode::kFollow) ++follow;
    else if (s.mode == Mode::kCatchUp) ++catch_up;
  }
  std::lock_guard lock(g_mutex);
  return fmt::format("  objective_sync: {} follow, {} catch up, {} own ({} of the last level) | sent {} received {} | "
                     "answered from the host {} | restarts mirrored {} | spawns skipped {}\n",
                     follow, catch_up, g_scripts.size() - follow - catch_up - old, old, g_sent, g_received, g_yes,
                     g_mirrored, g_skipped_spawns);
}

}  // namespace net::objective_sync

// A script is taken down with its level: forget it (its address may be the
// next level's).
extern "C" REX_FUNC(sub_82281B88) {
  net::objective_sync::g_scripts.erase(ctx.r3.u32);
  __imp__sub_82281B88(ctx, base);
}
