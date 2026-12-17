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
constexpr size_t kPacketSize = 21;  // type, epoch, objective name, event index, outcome
constexpr uint32_t kObjectiveVtable = 0x8203EC98;
constexpr uint32_t kIfThenElseVtable = 0x820414B8;
constexpr uint32_t kMaxEvents = 4096;  // bound the walk if a chain is cyclic
constexpr uint32_t kUberGlobal = 0x8259B190, kFrontEnd = 52;  // CUberManager front end
// CRequirementLaunchMiniGame compares these two words to its configured
// game type and selected level, then consumes both (sub_822A2CA8).
constexpr uint32_t kMiniGameType = 8556, kMiniGameLevel = 8560;
std::mutex g_mutex;
uint32_t g_epoch = 0;
uint32_t g_next_epoch = 0;
std::map<MessageKey, std::deque<uint32_t>> g_pending;
std::map<MessageKey, std::deque<uint32_t>> g_next;

bool FindEvent(uint8_t* base, uint32_t node, uint32_t wanted, uint32_t& index, unsigned depth = 0) {
  if (depth > 16) return false;
  for (; index < kMaxEvents && guest_memory::Readable(node, 8); node = guest::Load32(base, node + 4)) {
    if (node == wanted) return true;
    ++index;
    // The arena's enemy actions live in the IF's own THEN/ELSE chains.
    // The native runner sub_822A7640 resumes at +0x18, which varies per
    // peer. Index the static branch heads at +0x10 and +0x14 instead.
    if (guest::Load32(base, node) == kIfThenElseVtable && guest_memory::Readable(node, 0x18)) {
      if (FindEvent(base, guest::Load32(base, node + 0x10), wanted, index, depth + 1) ||
          FindEvent(base, guest::Load32(base, node + 0x14), wanted, index, depth + 1)) return true;
    }
  }
  return false;
}

Event EventOf(uint8_t* base, uint32_t objective, uint32_t event) {
  if (!guest_memory::Readable(objective, 0x20) || !guest_memory::Readable(event, 0x14) ||
      guest::Load32(base, objective) != kObjectiveVtable) return {};
  // Pure3D entity name at +8/+12 and the objective's first event at +0x10.
  const uint64_t name = uint64_t(guest::Load32(base, objective + 8)) << 32 |
                        guest::Load32(base, objective + 12);
  uint32_t index = 0;
  return name && FindEvent(base, guest::Load32(base, objective + 0x10), event, index) ? Event{name, index} : Event{};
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

void Announce(uint8_t type, const Event& event, uint32_t outcome) {
  uint8_t packet[kPacketSize] = {type};
  WriteLE(packet + 1, world_sync::Epoch());
  WriteLE(packet + 5, uint32_t(event.first >> 32));
  WriteLE(packet + 9, uint32_t(event.first));
  WriteLE(packet + 13, event.second);
  WriteLE(packet + 17, outcome);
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
  if (epoch == g_epoch) g_pending[key].push_back(value);
  else if (g_next_epoch && epoch == g_next_epoch) g_next[key].push_back(value);
}

void ExpectArea(uint32_t epoch) {
  std::lock_guard lock(g_mutex);
  g_next_epoch = epoch;
  g_next.clear();
}

void Reset(uint32_t epoch) {
  std::lock_guard lock(g_mutex);
  g_epoch = epoch;
  g_pending.clear();
  if (epoch != 0 && epoch == g_next_epoch) g_pending.swap(g_next);
  g_next_epoch = 0;
  g_next.clear();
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
  if (!Pending(kMsgSpawn, event)) {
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
  const uint32_t host_id = event.first && !net::IsHost() ? Pending(kMsgSpawn, event) : 0;
  __imp__sub_8229BF40(ctx, base);
  if (!event.first) return;
  const uint32_t actor = native::guest::Load32(base, action + 16);  // CActionSpawnActor result
  if (!actor || before == actor) return;
  const uint32_t id = net::world_sync::RegisterScriptedEnemy(base, actor, host_id);
  if (!id) return;
  if (net::IsHost()) {
    Announce(kMsgSpawn, event, id);
    if (net::DebugTraceOn()) {
      REXLOG_INFO("OnlineTrace: wave TX objective {:016X} event {} entity {}", event.first, event.second, id);
    }
  } else {
    Consume(kMsgSpawn, event, id);
    if (net::DebugTraceOn()) {
      REXLOG_INFO("OnlineTrace: wave RX objective {:016X} event {} entity {}", event.first, event.second, id);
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
