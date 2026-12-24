// Host-authoritative CActionSpawnEnemy results (findings/72 s.16). Match a
// local action by its objective's Pure3D name and its position in the event
// chain. Guest heap addresses, actor suffixes and local spawn budgets differ.
#include "wave_sync.h"

#include <deque>
#include <map>
#include <mutex>
#include <tuple>
#include <utility>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "../guest_memory.h"
#include "../native/guest.h"
#include "../players/more_players.h"
#include "state_sync.h"
#include "objective_sync.h"
#include "world_sync.h"

extern "C" REX_FUNC(__imp__sub_8229BEE8);  // CActionSpawnEnemy slot 1: ready?
extern "C" REX_FUNC(__imp__sub_8229BF40);  // CActionSpawnEnemy slot 2: execute
extern "C" REX_FUNC(__imp__sub_8229AAF0);  // CActionSpawnActor slot 1: local assets ready?
extern "C" REX_FUNC(__imp__sub_822A18A0);  // CRequirementDisplayMiniGameMenu slot 1

namespace net {
void BroadcastFromHost(const uint8_t* data, size_t size, bool reliable);
}

namespace net::wave_sync {
namespace {

namespace guest = native::guest;
using Event = std::pair<uint64_t, uint32_t>;
using MessageKey = std::tuple<uint8_t, uint64_t, uint32_t>;
constexpr size_t kPacketSize = 25;  // type, epoch, objective name, event index, outcome, round
constexpr uint32_t kMaxEvents = 4096;
constexpr uint32_t kUberGlobal = 0x8259B190, kFrontEnd = 52;  // CUberManager front end
// CRequirementLaunchMiniGame compares these two words to its configured
// game type and selected level, then consumes both (sub_822A2CA8).
constexpr uint32_t kMiniGameType = 8556, kMiniGameLevel = 8560;
std::mutex g_mutex;
uint32_t g_epoch = 0;
uint32_t g_next_epoch = 0;
std::map<MessageKey, std::deque<uint32_t>> g_pending;
std::map<MessageKey, std::deque<uint32_t>> g_next;

// The enemy each spawn step made on the host, and in which round of its script
// (objective_sync.h). KEPT, not used up: a guest's script that runs its round
// again (its own player's checkpoint) makes the same enemy again.
struct Made {
  uint32_t round = 0, id = 0;
};
std::map<Event, Made> g_made, g_next_made;

// (The numbering is objective_sync's: the static chain with an IF's branches
// inside it. The arena's enemy actions live in such branches, and the runner
// resumes at a step that differs between PCs.)
Event EventOf(uint8_t* base, uint32_t objective, uint32_t event) {
  const auto place = objective_sync::PlaceOf(base, objective, event);
  return {place.name, place.index};
}

uint32_t ReadLE(const uint8_t* p) {
  return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

void WriteLE(uint8_t* p, uint32_t value) {
  for (int i = 0; i < 4; ++i) p[i] = uint8_t(value >> (8 * i));
}

uint32_t Pending(uint8_t type, const Event& event) {
  std::lock_guard lock(g_mutex);
  const auto it = g_pending.find({type, event.first, event.second});
  return it == g_pending.end() ? 0 : it->second.front();
}

void Consume(uint8_t type, const Event& event, uint32_t outcome) {
  std::lock_guard lock(g_mutex);
  const auto it = g_pending.find({type, event.first, event.second});
  if (it == g_pending.end() || it->second.front() != outcome) return;
  it->second.pop_front();
  if (it->second.empty()) g_pending.erase(it);
}

void Announce(uint8_t type, const Event& event, uint32_t outcome, uint32_t round = 0) {
  uint8_t packet[kPacketSize] = {type};
  WriteLE(packet + 1, world_sync::Epoch());
  WriteLE(packet + 5, uint32_t(event.first >> 32));
  WriteLE(packet + 9, uint32_t(event.first));
  WriteLE(packet + 13, event.second);
  WriteLE(packet + 17, outcome);
  WriteLE(packet + 21, round);
  BroadcastFromHost(packet, sizeof(packet), /*reliable=*/true);
}

uint32_t FrontEnd(uint8_t* base) {
  const uint32_t uber = guest::Load32(base, kUberGlobal);
  if (!guest_memory::Readable(uber, kFrontEnd + 4)) return 0;
  const uint32_t fe = guest::Load32(base, uber + kFrontEnd);
  return guest_memory::Readable(fe, kMiniGameLevel + 4) ? fe : 0;
}

void StoreWord(uint8_t* base, uint32_t address, uint32_t value) {
  uint8_t* p = GuestPtr(base, address);
  for (int i = 0; i < 4; ++i) p[i] = uint8_t(value >> (24 - 8 * i));
}

}  // namespace

void OnReceive(const uint8_t* data, size_t size) {
  if (size != kPacketSize) return;
  const uint8_t type = data[0];
  const uint64_t name = uint64_t(ReadLE(data + 5)) << 32 | ReadLE(data + 9);
  const uint32_t index = ReadLE(data + 13), value = ReadLE(data + 17);
  if (!name || index >= kMaxEvents || !value || (type == kMsgMenuChoice && value > 12)) return;
  const MessageKey key{type, name, index};
  std::lock_guard lock(g_mutex);
  const uint32_t epoch = ReadLE(data + 1);
  const bool now = epoch == g_epoch, next = g_next_epoch && epoch == g_next_epoch;
  if (!now && !next) return;
  if (type == kMsgSpawn) (now ? g_made : g_next_made)[{name, index}] = {ReadLE(data + 21), value};
  else (now ? g_pending : g_next)[key].push_back(value);
}

bool SpawnKnown(uint64_t name, uint32_t index, uint32_t round, uint32_t& id) {
  std::lock_guard lock(g_mutex);
  const auto it = g_made.find({name, index});
  if (it == g_made.end() || it->second.round != round) return false;
  id = it->second.id;
  return true;
}

void ExpectArea(uint32_t epoch) {
  std::lock_guard lock(g_mutex);
  g_next_epoch = epoch;
  g_next.clear();
  g_next_made.clear();
}

void Reset(uint32_t epoch) {
  std::lock_guard lock(g_mutex);
  g_epoch = epoch;
  g_pending.clear();
  g_made.clear();
  if (epoch != 0 && epoch == g_next_epoch) g_pending.swap(g_next), g_made.swap(g_next_made);
  g_next_epoch = 0;
  g_next.clear();
  g_next_made.clear();
}

}  // namespace net::wave_sync

extern "C" REX_FUNC(sub_8229BEE8) {
  using namespace net::wave_sync;
  if (!net::Active() || net::IsHost() || !more_players::InPlay()) {
    __imp__sub_8229BEE8(ctx, base);
    return;
  }
  const Event event = EventOf(base, ctx.r4.u32, ctx.r3.u32);
  if (!event.first) {
    __imp__sub_8229BEE8(ctx, base);
    return;
  }
  uint32_t id = 0;
  if (!SpawnKnown(event.first, event.second, net::objective_sync::RoundOf(ctx.r4.u32), id)) {
    // A zero keeps the native objective on this event. Check the area's
    // local asset readiness once the host has actually spawned this enemy.
    ctx.r3.u64 = 0;
    return;
  }
  // The derived check also consumes a local per-frame enemy spawn budget.
  // The host has already made that scheduling decision.
  __imp__sub_8229AAF0(ctx, base);
}

extern "C" REX_FUNC(sub_8229BF40) {
  using namespace net::wave_sync;
  const uint32_t action = ctx.r3.u32;
  const Event event = net::Active() && more_players::InPlay() ? EventOf(base, ctx.r4.u32, action) : Event{};
  const uint32_t before = event.first ? native::guest::Load32(base, action + 16) : 0;
  const uint32_t round = event.first ? net::objective_sync::RoundOf(ctx.r4.u32) : 0;
  uint32_t host_id = 0;
  if (event.first && !net::IsHost()) SpawnKnown(event.first, event.second, round, host_id);
  __imp__sub_8229BF40(ctx, base);
  if (!event.first) return;
  const uint32_t actor = native::guest::Load32(base, action + 16);  // CActionSpawnActor result
  if (!actor || before == actor) return;
  const uint32_t id = net::world_sync::RegisterScriptedEnemy(base, actor, host_id);
  if (!id) return;
  if (net::IsHost()) {
    Announce(kMsgSpawn, event, id, round);
    if (net::DebugTraceOn()) {
      REXLOG_INFO("OnlineTrace: wave TX objective {:016X} event {} entity {} (round {})", event.first, event.second, id, round);
    }
  } else {
    if (net::DebugTraceOn()) {
      REXLOG_INFO("OnlineTrace: wave RX objective {:016X} event {} entity {} (round {})", event.first, event.second, id, round);
    }
  }
}

extern "C" REX_FUNC(sub_822A18A0) {
  using namespace net::wave_sync;
  const uint32_t action = ctx.r3.u32;
  const Event event = net::Active() ? EventOf(base, ctx.r4.u32, action) : Event{};
  const uint32_t fe = event.first ? FrontEnd(base) : 0;
  if (!fe) {
    __imp__sub_822A18A0(ctx, base);
    return;
  }
  if (net::IsHost()) {
    __imp__sub_822A18A0(ctx, base);
    if (ctx.r3.u32 == 1) {
      const int32_t level = int32_t(native::guest::Load32(base, fe + kMiniGameLevel));
      if (level >= -1 && level <= 10) {
        Announce(kMsgMenuChoice, event, uint32_t(level + 2));
        if (net::DebugTraceOn()) REXLOG_INFO("OnlineTrace: challenge TX choice {}", level);
      }
    }
    return;
  }
  const uint32_t choice = Pending(kMsgMenuChoice, event);
  if (!choice) {
    ctx.r3.u64 = 2;  // the native event waits while the host picker is open
    return;
  }
  Consume(kMsgMenuChoice, event, choice);
  // Apply the owner's menu result. The local launch requirement normalizes
  // and consumes it through the same path as a selection made on this PC.
  const int32_t level = int32_t(choice) - 2;
  const uint32_t kind = level < 0 ? UINT32_MAX : native::guest::Load32(base, action + 8);
  StoreWord(base, fe + kMiniGameType, kind);
  StoreWord(base, fe + kMiniGameLevel, uint32_t(level));
  ctx.r3.u64 = 1;
  if (net::DebugTraceOn()) REXLOG_INFO("OnlineTrace: challenge RX choice {}", level);
}
