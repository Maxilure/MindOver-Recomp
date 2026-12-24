// The story's lists, the same on every PC: see progress_sync.h.
#include "progress_sync.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <vector>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../guest_memory.h"
#include "../players/more_players.h"
#include "../world/objective_steps.h"
#include "objective_sync.h"
#include "state_sync.h"
#include "world_sync.h"

extern "C" REX_FUNC(__imp__sub_822E1050);  // statistics: a one-of-a-kind item was collected (r3 stats, r4 &hash)
extern "C" REX_FUNC(__imp__sub_822A0C90);  // a level flag: find or add (r3 &hash, r4 start value, r5 1 = lasting)

namespace net {
void BroadcastFromHost(const uint8_t* data, size_t size, bool reliable);
void SendToHost(const uint8_t* data, size_t size, bool reliable);
}

namespace net::progress_sync {
namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t kUber = 0x8259B190;
constexpr uint32_t kBools = 0x480, kBoolCount = 135, kItems = 0x508, kItemsEnd = 0x828, kItemRoom = 200;
constexpr uint32_t kFlagsBegin = 0x825A72D4, kFlagsEnd = 0x825A72D8;
constexpr uint8_t kFlagSet = 0x80, kFlagLasts = 0x20;
constexpr uint32_t kMissions = 0x40, kMissionsEnd = 0x44, kCurrentMission = 0x50, kMissionName = 0x10, kStatus = 0x24;
constexpr uint32_t kMoves = 0x82598348, kMoveRoom = 33;

enum Kind : uint8_t { kItem = 1, kBool = 2, kFlag = 3, kMission = 4, kCurrent = 5, kMove = 6 };
struct Entry {
  uint8_t kind = 0;
  uint64_t key = 0;
  uint8_t value = 0;
};
constexpr size_t kHeader = 8, kEntry = 10, kPerPacket = 100;
// A PC's own scripts get this much time to set a flag or a mission themselves.
constexpr float kOwnChance = 8.0f;

std::mutex g_mutex;             // g_in: network thread -> game thread
std::vector<Entry> g_in;        // news
std::vector<Entry> g_whole_in;  // the host's whole lists, waiting for our loading screen
uint32_t g_whole_epoch = 0;
Clock::time_point g_whole_heard{};

// Game main thread:
struct Wait {
  uint8_t value = 0;
  float played = 0;  // seconds of play since we heard
};
std::map<std::pair<uint8_t, uint64_t>, Wait> g_waiting;
bool g_have_base = false;
std::set<uint32_t> g_items;
std::array<uint8_t, kBoolCount> g_bools{};
std::map<uint32_t, uint8_t> g_flags;       // story flags: their value
std::map<uint64_t, uint8_t> g_missions;    // status by name
uint64_t g_current = 0;                    // the current mission's name
uint32_t g_host_epoch = 0;                 // host: the epoch the whole lists were sent for
uint32_t g_scratch = 0;
Clock::time_point g_last_tick{};
uint64_t g_sent = 0, g_taken = 0, g_rescued = 0;

uint8_t* Host(uint32_t a) { return rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a); }
uint32_t Read(uint32_t a) {
  const uint8_t* p = Host(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Write(uint32_t a, uint32_t v) {
  uint8_t* p = Host(a);
  p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
}
void PutLE(uint8_t* p, uint64_t v, int n) {
  for (int i = 0; i < n; ++i) p[i] = uint8_t(v >> (8 * i));
}
uint64_t GetLE(const uint8_t* p, int n) {
  uint64_t v = 0;
  for (int i = 0; i < n; ++i) v |= uint64_t(p[i]) << (8 * i);
  return v;
}

uint32_t CallGame(void (*f)(PPCContext&, uint8_t*), PPCContext& ctx, uint8_t* base, uint32_t r3, uint32_t r4,
                  uint32_t r5 = 0) {
  const PPCContext saved = ctx;
  ctx.r3.u64 = r3, ctx.r4.u64 = r4, ctx.r5.u64 = r5;
  f(ctx, base);
  const uint32_t result = ctx.r3.u32;
  ctx = saved;
  return result;
}
// A guest word holding `hash` (the game's functions take a name by address).
uint32_t NameAt(uint32_t hash) {
  if (!g_scratch) g_scratch = rex::system::kernel_memory()->SystemHeapAlloc(64);
  if (g_scratch) Write(g_scratch, hash);
  return g_scratch;
}

uint32_t Stats() {
  const uint32_t uber = Read(kUber);
  return uber ? Read(uber + 0x60) : 0;
}
uint32_t Manager() {
  const uint32_t uber = Read(kUber);
  const uint32_t manager = uber ? Read(uber + 0x44) : 0;
  return manager && Read(manager) == objective_steps::kManagerVtable ? manager : 0;
}

std::set<uint32_t> Items(uint32_t stats) {
  std::set<uint32_t> out;
  const uint32_t begin = stats + kItems, end = Read(stats + kItemsEnd);
  for (uint32_t a = begin; a < end && a < begin + 4 * (kItemRoom + 1); a += 4) out.insert(Read(a));
  return out;
}
// A level flag's record, 0 = the game has none of that name.
uint32_t FlagAt(uint32_t hash) {
  const uint32_t begin = Read(kFlagsBegin), end = Read(kFlagsEnd);
  if (!begin || end < begin || end - begin > 8 * 4096) return 0;
  for (uint32_t a = begin; a < end; a += 8) {
    if (Read(a) == hash) return a;
  }
  return 0;
}
std::map<uint32_t, uint8_t> StoryFlagValues() {
  std::map<uint32_t, uint8_t> out;
  const auto& story = objective_sync::StoryFlags();
  const uint32_t begin = Read(kFlagsBegin), end = Read(kFlagsEnd);
  if (!begin || end < begin || end - begin > 8 * 4096) return out;
  for (uint32_t a = begin; a < end; a += 8) {
    const uint8_t bits = *Host(a + 4);
    if ((bits & kFlagLasts) && story.count(Read(a))) out[Read(a)] = (bits & kFlagSet) ? 1 : 0;
  }
  return out;
}
// Missions: {name -> its object}.
std::map<uint64_t, uint32_t> Missions() {
  std::map<uint64_t, uint32_t> out;
  const uint32_t manager = Manager();
  if (!manager) return out;
  const uint32_t begin = Read(manager + kMissions), end = Read(manager + kMissionsEnd);
  if (!begin || end < begin || end - begin > 4 * 1024) return out;
  for (uint32_t a = begin; a < end; a += 4) {
    const uint32_t m = Read(a);
    if (!guest_memory::Readable(m, 0x28)) continue;
    const uint64_t name = uint64_t(Read(m + kMissionName)) << 32 | Read(m + kMissionName + 4);
    if (name) out[name] = m;
  }
  return out;
}
uint64_t CurrentMission() {
  const uint32_t manager = Manager(), m = manager ? Read(manager + kCurrentMission) : 0;
  return m && guest_memory::Readable(m, 0x28) ? uint64_t(Read(m + kMissionName)) << 32 | Read(m + kMissionName + 4) : 0;
}

void Send(const std::vector<Entry>& entries, bool whole) {
  for (size_t at = 0; at < entries.size(); at += kPerPacket) {
    const size_t count = std::min(kPerPacket, entries.size() - at);
    std::vector<uint8_t> m(kHeader + count * kEntry);
    m[0] = kMsgProgress, m[1] = uint8_t(std::max(0, net::LocalSlot())), m[2] = whole;
    PutLE(&m[3], world_sync::Epoch(), 4);
    m[7] = uint8_t(count);
    for (size_t i = 0; i < count; ++i) {
      uint8_t* w = &m[kHeader + i * kEntry];
      w[0] = entries[at + i].kind;
      PutLE(w + 1, entries[at + i].key, 8);
      w[9] = entries[at + i].value;
    }
    net::IsHost() ? BroadcastFromHost(m.data(), m.size(), true) : SendToHost(m.data(), m.size(), true);
  }
  g_sent += entries.size();
}

// The host's four lists, whole.
std::vector<Entry> Whole() {
  std::vector<Entry> out;
  const uint32_t stats = Stats();
  if (!stats) return out;
  for (const uint32_t item : Items(stats)) out.push_back({kItem, item, 1});
  for (uint32_t i = 0; i < kBoolCount; ++i) {
    if (*Host(stats + kBools + i)) out.push_back({kBool, i, 1});
  }
  for (const auto& [hash, value] : StoryFlagValues()) out.push_back({kFlag, hash, value});
  for (const auto& [name, m] : Missions()) out.push_back({kMission, name, uint8_t(Read(m + kStatus))});
  out.push_back({kCurrent, CurrentMission(), 0});
  for (uint32_t i = 0; i < kMoveRoom; ++i) {
    const uint32_t move = Read(kMoves + 4 * i);
    if (move != 0xFFFFFFFF && move < 256) out.push_back({kMove, move, 1});
  }
  return out;
}

// One entry taken over here. False = it was so already (or can't be).
bool Take(PPCContext& ctx, uint8_t* base, const Entry& e) {
  const uint32_t stats = Stats();
  if (!stats) return false;
  switch (e.kind) {
    case kItem: {
      const uint32_t hash = uint32_t(e.key);
      if (!hash || Items(stats).count(hash)) return false;
      CallGame(__imp__sub_822E1050, ctx, base, stats, NameAt(hash));
      g_items.insert(hash);
      return true;
    }
    case kBool:
      if (e.key >= kBoolCount || !e.value || *Host(stats + kBools + uint32_t(e.key))) return false;
      *Host(stats + kBools + uint32_t(e.key)) = g_bools[size_t(e.key)] = 1;
      return true;
    case kFlag: {
      const uint32_t hash = uint32_t(e.key);
      uint32_t at = FlagAt(hash);
      if (!at && e.value) at = CallGame(__imp__sub_822A0C90, ctx, base, NameAt(hash), 0, 1);
      if (!at || (*Host(at + 4) >> 7) == e.value) return false;
      *Host(at + 4) = uint8_t((*Host(at + 4) & ~kFlagSet) | (e.value ? kFlagSet : 0));
      g_flags[hash] = e.value;
      return true;
    }
    case kMission: {
      const auto missions = Missions();
      const auto it = missions.find(e.key);
      if (it == missions.end() || Read(it->second + kStatus) == e.value) return false;
      Write(it->second + kStatus, e.value);
      g_missions[e.key] = e.value;
      return true;
    }
    case kCurrent: {
      const uint32_t manager = Manager();
      if (!manager || CurrentMission() == e.key) return false;
      const auto missions = Missions();
      const auto it = missions.find(e.key);
      if (e.key && it == missions.end()) return false;
      Write(manager + kCurrentMission, e.key ? it->second : 0);
      g_current = e.key;
      return true;
    }
    case kMove:
      for (uint32_t i = 0; i < kMoveRoom; ++i) {
        const uint32_t have = Read(kMoves + 4 * i);
        if (have == uint32_t(e.key)) return false;
        if (have != 0xFFFFFFFF) continue;
        Write(kMoves + 4 * i, uint32_t(e.key));
        return true;
      }
      return false;
    default:
      return false;
  }
}

const char* NameOf(uint8_t kind) {
  constexpr const char* kNames[] = {"?", "item", "yes/no stat", "level flag", "mission", "current mission", "move"};
  return kind < std::size(kNames) ? kNames[kind] : "?";
}

}  // namespace

void OnReceive(const uint8_t* data, size_t size, bool is_host) {
  if (size < kHeader || size != kHeader + data[7] * kEntry) return;
  const bool whole = data[2] != 0;
  if (is_host) {
    if (whole) return;  // the host's lists are the ones that count
    BroadcastFromHost(data, size, true);  // the other guests (the sender skips its own)
  }
  if (int(data[1]) == net::LocalSlot()) return;
  const uint32_t epoch = uint32_t(GetLE(data + 3, 4));
  // The upper half = which game of this session (another save = other lists).
  if (epoch >> 16 != world_sync::Epoch() >> 16) return;
  std::lock_guard lock(g_mutex);
  if (whole && epoch != g_whole_epoch) g_whole_in.clear(), g_whole_epoch = epoch;
  if (whole) g_whole_heard = Clock::now();
  for (size_t i = 0; i < data[7]; ++i) {
    const uint8_t* r = data + kHeader + i * kEntry;
    (whole ? g_whole_in : g_in).push_back({r[0], GetLE(r + 1, 8), r[9]});
  }
}

void Reset() {
  std::lock_guard lock(g_mutex);
  g_in.clear(), g_whole_in.clear(), g_waiting.clear();
  g_whole_epoch = g_host_epoch = 0;
  g_have_base = false;
}

void Tick(PPCContext& ctx, uint8_t* base) {
  const auto now = Clock::now();
  const float dt = std::min(0.1f, std::chrono::duration<float>(now - g_last_tick).count());
  g_last_tick = now;
  const uint32_t stats = Stats(), epoch = world_sync::Epoch();
  if (!stats || !epoch) return;
  const bool playing = more_players::InPlay() && !more_players::Loading();

  // An area change: the host's whole lists. It sends them the moment it leaves
  // (its scripts have done what they will do there); a guest takes them while
  // its own screen loads. (Not for a session's first level: that is the
  // host's save, on every PC.)
  if (net::IsHost()) {
    if (epoch != g_host_epoch) {
      if (g_host_epoch >> 16 == epoch >> 16) Send(Whole(), /*whole=*/true);
      g_host_epoch = epoch;
    }
  } else if (more_players::Loading()) {
    std::vector<Entry> whole;
    {
      std::lock_guard lock(g_mutex);
      if (g_whole_epoch == epoch) whole.swap(g_whole_in);
    }
    int changed = 0;
    for (const Entry& e : whole) {
      if (!Take(ctx, base, e)) continue;
      ++changed;
      if (net::DebugTraceOn()) REXLOG_INFO("OnlineTrace: area change: {} {:X} -> {}", NameOf(e.kind), e.key, e.value);
    }
    if (!whole.empty()) {
      REXLOG_INFO("Online: the story so far, from the host: {} entries, {} were different here", whole.size(), changed);
    }
  }
  if (!playing) {
    g_have_base = false;
    g_waiting.clear();
    return;
  }

  // Partners' news.
  std::vector<Entry> in;
  {
    std::lock_guard lock(g_mutex);
    in.swap(g_in);
    // (Lists of an area we never loaded for: old by now.)
    if (!g_whole_in.empty() && now - g_whole_heard > std::chrono::seconds(20)) g_whole_in.clear();
  }
  for (const Entry& e : in) {
    if (e.kind == kItem || e.kind == kBool) {
      if (!Take(ctx, base, e)) continue;
      ++g_taken;
      REXLOG_INFO("Online: {} {:X}: a partner has it, so it counts here too", NameOf(e.kind), e.key);
    } else {
      if (e.kind == kCurrent) std::erase_if(g_waiting, [](const auto& w) { return w.first.first == kCurrent; });
      g_waiting[{e.kind, e.key}] = {e.value, 0};
    }
  }

  // Ours (after theirs: what we just took over is no news).
  const std::set<uint32_t> items = Items(stats);
  std::vector<Entry> news;
  if (!g_have_base) {
    g_have_base = true;
    g_items = items;
    std::memcpy(g_bools.data(), Host(stats + kBools), kBoolCount);
    g_flags = StoryFlagValues();
    g_missions.clear();
    for (const auto& [name, m] : Missions()) g_missions[name] = uint8_t(Read(m + kStatus));
    g_current = CurrentMission();
  } else {
    if (items.size() != g_items.size()) {
      for (const uint32_t item : items) {
        if (g_items.insert(item).second) news.push_back({kItem, item, 1});
      }
    }
    for (uint32_t i = 0; i < kBoolCount; ++i) {
      const uint8_t v = *Host(stats + kBools + i);
      if (v == g_bools[i]) continue;
      g_bools[i] = v;
      if (v) news.push_back({kBool, i, 1});
    }
    static int turn = 0;
    if (++turn % 6 == 0) {
      for (const auto& [hash, value] : StoryFlagValues()) {
        const auto [it, fresh] = g_flags.try_emplace(hash, value);
        if (it->second == value && !(fresh && value)) continue;
        it->second = value;
        g_waiting.erase({kFlag, hash});
        news.push_back({kFlag, hash, value});
      }
      for (const auto& [name, m] : Missions()) {
        const uint8_t status = uint8_t(Read(m + kStatus));
        const auto [it, fresh] = g_missions.try_emplace(name, status);
        if (it->second == status && !fresh) continue;
        it->second = status;
        g_waiting.erase({kMission, name});
        if (!fresh) news.push_back({kMission, name, status});
      }
      if (const uint64_t current = CurrentMission(); current != g_current) {
        g_current = current;
        std::erase_if(g_waiting, [](const auto& w) { return w.first.first == kCurrent; });
        news.push_back({kCurrent, current, 0});
      }
    }
  }
  if (!news.empty()) {
    if (net::DebugTraceOn()) {
      for (const Entry& e : news) REXLOG_INFO("OnlineTrace: news: {} {:X} -> {}", NameOf(e.kind), e.key, e.value);
    }
    Send(news, false);
  }

  // The safety net: our scripts had their chance.
  for (auto it = g_waiting.begin(); it != g_waiting.end();) {
    it->second.played += dt;
    if (it->second.played < kOwnChance) {
      ++it;
      continue;
    }
    if (Take(ctx, base, {it->first.first, it->first.second, it->second.value})) {
      ++g_rescued;
      REXLOG_INFO("Online: {} {:X} -> {} on a partner's word (this PC's own script never got there)",
                  NameOf(it->first.first), it->first.second, it->second.value);
    }
    it = g_waiting.erase(it);
  }
}

std::string DebugStatus() {
  return fmt::format("  progress_sync: items {} | sent {} taken {} | flags and missions set by the safety net {}, waiting {}\n",
                     g_items.size(), g_sent, g_taken, g_rescued, g_waiting.size());
}

}  // namespace net::progress_sync
