// The same mojo on every screen: see orb_sync.h.
#include "orb_sync.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../debug/guest_stack.h"
#include "../guest_memory.h"
#include "../players/more_players.h"
#include "state_sync.h"
#include "world_sync.h"

extern "C" REX_FUNC(__imp__sub_82148300);  // heuristic spawner: decide (r3 spawner, r4 message)
extern "C" REX_FUNC(__imp__sub_82148990);  // ... make the orbs decided (r3 spawner, r4 budget)
extern "C" REX_FUNC(sub_821482C0);         // ... done (tells whoever waits)
extern "C" REX_FUNC(sub_82148FA8);         // ... set request r4 to string *r5, count r6
extern "C" REX_FUNC(sub_821B41E8);         // queue a spawner (r3)
extern "C" REX_FUNC(sub_8236AC98);         // copy a string handle (r3 to, r4 from)
extern "C" REX_FUNC(__imp__sub_821686C0);  // make an actor from a template (r3 = it)
extern "C" REX_FUNC(__imp__sub_821991B0);  // Collectable::SetState (r3 it, r4 actor, r5 state)
extern "C" REX_FUNC(__imp__sub_82131190);  // give the amount to the collector (r3 behaviour)
extern "C" REX_FUNC(__imp__sub_82131838);  // CCollectorBehaviour: message (r4 actor, r5 message)
extern "C" REX_FUNC(sub_820B1D10);         // set a reference (r3 where, r4 object)

namespace net {
void BroadcastFromHost(const uint8_t* data, size_t size, bool reliable);
void SendToHost(const uint8_t* data, size_t size, bool reliable);
}

REXCVAR_DEFINE_BOOL(debug_pickup_trace, false, "CrashMoM",
                    "Test: log every pickup's states (1-2 falling, 3 lies there, 4 flies to a player, 5 to the HUD, 0 gone)");

namespace net::orb_sync {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kSpawnerActor = 0xA4, kSpawnerDone = 0xB4;           // +0xB4 bit 0x80
constexpr uint32_t kSpawnerKinds = 0x1C, kSpawnerRequests = 0x74;       // 8 bytes each
constexpr int kKindCount = 11, kRequestCount = 6;
constexpr uint32_t kActorNameHash = 8, kActorMatrix = 44, kActorFlags = 0x34;
constexpr uint32_t kOrbState = 200, kOrbBehaviour = 0xB4;               // Collectable
constexpr uint32_t kBehaviourKind = 0x20, kBehaviourCollector = 0x24;   // CCollectableBehaviour
constexpr uint32_t kRandomZ = 0x825A5444, kRandomW = 0x825A5448;        // the orbs' random numbers (MWC)
constexpr size_t kDropBytes = 41, kTakenBytes = 29;

uint32_t Read32(uint32_t a) {
  const uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Write32(uint32_t a, uint32_t v) {
  uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
}
uint16_t Read16(uint32_t a) { return uint16_t(Read32(a & ~3u) >> ((a & 2) ? 0 : 16)); }
void Write16(uint32_t a, uint16_t v) {
  uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  p[0] = uint8_t(v >> 8), p[1] = uint8_t(v);
}
uint8_t& Byte(uint32_t a) { return *rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a); }
float ReadFloat(uint32_t a) {
  const uint32_t w = Read32(a);
  float f;
  std::memcpy(&f, &w, 4);
  return f;
}
bool Ok(uint32_t a, uint32_t bytes) { return a >= 0x40000000u && guest_memory::Readable(a, bytes); }

void Put32(uint8_t* p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}
uint32_t Get32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }
void PutF(uint8_t* p, float f) {
  uint32_t w;
  std::memcpy(&w, &f, 4);
  Put32(p, w);
}
float GetF(const uint8_t* p) {
  const uint32_t w = Get32(p);
  float f;
  std::memcpy(&f, &w, 4);
  return std::isfinite(f) ? f : 0.0f;
}

uint32_t Call(void (*fn)(PPCContext&, uint8_t*), PPCContext& ctx, uint8_t* base, uint32_t r3 = 0, uint32_t r4 = 0,
              uint32_t r5 = 0, uint32_t r6 = 0) {
  const PPCContext saved = ctx;
  ctx.r3.u64 = r3, ctx.r4.u64 = r4, ctx.r5.u64 = r5, ctx.r6.u64 = r6;
  fn(ctx, base);
  const uint32_t result = ctx.r3.u32;
  ctx = saved;
  return result;
}

using Place = std::array<float, 3>;
bool PlaceOf(uint32_t actor, Place& at) {
  if (!Ok(actor, 48)) return false;
  const uint32_t m = Read32(actor + kActorMatrix);
  if (!Ok(m + 48, 12)) return false;
  for (int i = 0; i < 3; ++i) at[size_t(i)] = ReadFloat(m + 48 + 4 * uint32_t(i));
  return true;
}
float Distance2(const Place& a, const Place& b) {
  float d2 = 0;
  for (size_t i = 0; i < 3; ++i) d2 += (a[i] - b[i]) * (a[i] - b[i]);
  return d2;
}

// What broke or died, the same on every PC.
struct Source {
  uint32_t id = 0;    // net id (a prop's or an enemy's), 0 = none known
  uint32_t hash = 0;  // the actor's name
  Place at{};
};
Source SourceOf(uint32_t actor) {
  Source s;
  if (!Ok(actor, 64)) return s;
  // (A breakable whose number a guest doesn't know yet has none: its place
  // decides. Not the number it may have had in the enemy list before.)
  if (!world_sync::PropIdOf(actor, s.id)) s.id = world_sync::LastNetIdOf(actor);
  s.hash = Read32(actor + kActorNameHash);
  PlaceOf(actor, s.at);
  return s;
}
// How far two sources are from being the same one: 0 = their number says so,
// else the units between them (up to 4, or 2.5 when the names differ too:
// enemies a script makes again and again are numbered per PC). Negative = no.
float Apart(const Source& a, const Source& b) {
  if (a.id && b.id) return a.id == b.id ? 0.0f : -1.0f;
  const float d = std::sqrt(Distance2(a.at, b.at));
  return d < (a.hash == b.hash ? 4.0f : 2.5f) ? d : -1.0f;
}

// One roll of the host's.
struct Drop {
  uint32_t number = 0;
  Source from;
  uint8_t kind[kRequestCount] = {}, count[kRequestCount] = {};
  bool used = false, forced = false;  // forced: this PC's own never asked, made by us
  Clock::time_point heard;
};
// A guest's spawner that waits for the host's roll. Its message (three odds:
// health, mojo, special) is kept, in case the host's never comes.
struct Waiting {
  uint32_t spawner = 0, vtable = 0, actor = 0;
  Source from;
  uint32_t odds[4] = {};
  Clock::time_point since;
};
// Which drop a spawner is making, and its next orb.
struct Making {
  uint32_t number = 0;
  uint16_t next = 0;
};
// An orb of this PC, by its actor.
struct Orb {
  uint32_t collectable = 0, vtable = 0;
  uint32_t drop = 0;  // 0 = belongs to no drop
  uint16_t k = 0;
};
struct Taken {
  uint8_t slot = 0;
  uint32_t drop = 0;
  uint16_t k = 0;
  uint32_t kind = 0;  // CCollectableBehaviour +0x20: kind << 24 | amount
  Place at{};
  Clock::time_point heard;
};

std::mutex g_mutex;  // the two lists the network fills
std::vector<Drop> g_drops_in;
std::vector<Taken> g_taken_in;
// Game main thread only:
std::deque<Drop> g_drops;
std::vector<Waiting> g_waiting;
std::vector<Taken> g_taken;
std::unordered_map<uint32_t, Making> g_making;  // spawner -> drop
std::unordered_map<uint32_t, Orb> g_orbs;       // actor -> orb
std::unordered_set<uint32_t> g_flying;          // CCollectableBehaviours flying to a partner's copy
uint32_t g_next_drop = 1, g_epoch = 0, g_scratch = 0;
Making* g_now = nullptr;  // the drop whose orbs are being made
int g_own_collector = 0;  // inside a question first asked to this PC's own player
uint32_t g_sent = 0, g_made = 0, g_late = 0, g_forced = 0, g_flown = 0, g_removed = 0, g_missed = 0;

bool On() { return net::Active() && more_players::InPlay() && !more_players::Loading(); }

// Whose body is this (their Crash or the titan they ride)? -1 = nobody's.
int PlayerOfBody(uint32_t actor) {
  if (!actor) return -1;
  for (int p = 0; p < 4; ++p) {
    if (more_players::CharacterOfPlayer(p) == actor || more_players::TitanOfPlayer(p) == actor) return p;
  }
  return -1;
}

uint32_t Scratch() {
  if (!g_scratch) g_scratch = rex::system::kernel_memory()->SystemHeapAlloc(128);
  return g_scratch;
}

// The host's roll on this PC's spawner: the end of sub_82148300 with the six
// requests given instead of rolled.
void Apply(PPCContext& ctx, uint8_t* base, uint32_t spawner, const Drop& d) {
  int total = 0;
  for (int i = 0; i < kRequestCount; ++i) {
    const uint32_t request = spawner + kSpawnerRequests + 8 * uint32_t(i);
    if (!d.count[i] || d.kind[i] >= kKindCount) {
      Write16(request + 6, 0);
      continue;
    }
    total += d.count[i];
    // (the game's own way: a copy of the kind's name in a temporary, handed over)
    const uint32_t kind = spawner + kSpawnerKinds + 8 * uint32_t(d.kind[i]), tmp = Scratch();
    Call(sub_8236AC98, ctx, base, tmp, kind);
    Write32(tmp + 4, Read32(kind + 4));
    Call(sub_82148FA8, ctx, base, spawner, uint32_t(i), tmp, d.count[i]);
  }
  if (!total) {
    Call(sub_821482C0, ctx, base, spawner);  // nothing: done
    return;
  }
  Byte(spawner + kSpawnerDone) &= 0x7F;
  g_making[spawner] = {d.number, 0};
  Call(sub_821B41E8, ctx, base, spawner);
  ++g_made;
}

// The roll for this source that no spawner here has used yet: the nearest
// one, of several from the same spot the oldest. `forced` = among those this
// PC made by itself because its own never asked.
Drop* FindDrop(const Source& from, bool forced = false) {
  Drop* found = nullptr;
  float best = 1e9f;
  for (Drop& d : g_drops) {
    if (forced ? !d.forced : d.used) continue;
    const float apart = Apart(d.from, from);
    if (apart >= 0.0f && apart + 0.25f < best) best = apart, found = &d;
  }
  return found;
}

// An actor's own heuristic spawner (its behaviours lie in its own memory).
uint32_t SpawnerOf(uint32_t actor, uint32_t vtable) {
  if (!vtable) return 0;
  for (uint32_t a = actor; a < actor + 0x4000; a += 4) {
    if ((a & 0xFFF) == 0 || a == actor) {
      if (!Ok(a, 4)) return 0;
    }
    if (Read32(a) == vtable && Ok(a, 0xB8) && Read32(a + kSpawnerActor) == actor) return a;
  }
  return 0;
}
uint32_t g_spawner_vtable = 0;  // learned from the first one that asks

void SendTaken(const Taken& t) {
  uint8_t m[kTakenBytes] = {kMsgOrbTaken, t.slot};
  Put32(m + 2, t.drop);
  m[6] = uint8_t(t.k), m[7] = uint8_t(t.k >> 8);
  Put32(m + 8, t.kind);
  for (int i = 0; i < 3; ++i) PutF(m + 12 + 4 * i, t.at[size_t(i)]);
  Put32(m + 24, world_sync::Epoch());
  m[28] = uint8_t(std::max(0, net::LocalSlot()));
  if (net::IsHost()) {
    BroadcastFromHost(m, sizeof(m), true);
  } else {
    net::SendToHost(m, sizeof(m), true);
  }
}

// Still the orb we noted? (memory reused, or taken / faded meanwhile = no)
bool Alive(uint32_t actor, const Orb& o) {
  return Ok(o.collectable, 0xE8) && Read32(o.collectable) == o.vtable && Ok(actor, 64) &&
         !(Byte(actor + kActorFlags) & 0x60) && Read32(o.collectable + kOrbState) != 0;
}

// Kind << 24 | amount << 16. (The two bytes below are never written: whatever
// the memory held before. Compared whole, the same doll was "another kind" on
// the other PC, and lay there after a partner had taken it.)
uint32_t KindWord(uint32_t behaviour) { return Ok(behaviour, 0x28) ? Read32(behaviour + kBehaviourKind) & 0xFFFF0000u : 0; }
uint32_t KindOf(const Orb& o) { return KindWord(Read32(o.collectable + kOrbBehaviour)); }

// A partner took this: it flies to their copy here as it did on their screen,
// a voodoo doll like a mojo orb (state 4, half a second, the game's own move for
// everything that is picked up). What it GIVES is their PC's business
// (sub_82131190 below). Kind 3 alone has no flight in the original either: it is
// used up on the touch.
void FlyAway(PPCContext& ctx, uint8_t* base, uint32_t actor, Orb o, const Taken& t) {
  const uint32_t state = Read32(o.collectable + kOrbState);
  if (state == 4 || state == 5) return;  // our own player had it at the same moment
  const uint32_t behaviour = Read32(o.collectable + kOrbBehaviour);
  const uint32_t titan = more_players::TitanOfPlayer(t.slot);
  const uint32_t body = titan ? titan : more_players::CharacterOfPlayer(t.slot);
  Place orb, who;
  const bool flies = Ok(behaviour, 0x28) && (Read32(behaviour + kBehaviourKind) >> 24) != 3 && PlaceOf(actor, orb) &&
                     PlaceOf(body, who) && Distance2(orb, who) < 20.0f * 20.0f;
  if (flies) {
    Call(sub_820B1D10, ctx, base, behaviour + kBehaviourCollector, body);
    g_flying.insert(behaviour);
    Call(__imp__sub_821991B0, ctx, base, o.collectable, actor, 4);
    ++g_flown;
  } else {
    Call(__imp__sub_821991B0, ctx, base, o.collectable, actor, 0);
    g_orbs.erase(actor);
    ++g_removed;
  }
  if (net::DebugTraceOn()) {
    REXLOG_INFO("OnlineTrace: P{} took orb {}.{} (actor {:08X}): {} here", t.slot + 1, t.drop, t.k, actor,
                flies ? "flies to them" : "gone");
  }
}

// The orb a partner's pickup means here: by its number, else the nearest
// drop-less one of the kind.
uint32_t FindOrb(const Taken& t) {
  uint32_t found = 0;
  float best = 3.0f * 3.0f;
  for (const auto& [actor, o] : g_orbs) {
    if (o.drop != t.drop || !Alive(actor, o)) continue;
    if (t.drop) {
      if (o.k == t.k) return actor;
      continue;
    }
    Place at;
    if (KindOf(o) != t.kind || !PlaceOf(actor, at)) continue;
    const float d2 = Distance2(at, t.at);
    if (d2 < best) best = d2, found = actor;
  }
  return found;
}

}  // namespace

void OnReceive(const uint8_t* data, size_t size, bool is_host) {
  if (size < 1) return;
  std::lock_guard lock(g_mutex);
  if (data[0] == kMsgDrop && !is_host && size >= kDropBytes) {
    if (Get32(data + 5) != world_sync::Epoch()) return;
    Drop d;
    d.number = Get32(data + 1);
    d.from.id = Get32(data + 9);
    d.from.hash = Get32(data + 13);
    for (int i = 0; i < 3; ++i) d.from.at[size_t(i)] = GetF(data + 17 + 4 * i);
    for (int i = 0; i < kRequestCount; ++i) d.kind[i] = data[29 + 2 * i], d.count[i] = data[30 + 2 * i];
    d.heard = Clock::now();
    g_drops_in.push_back(d);
  } else if (data[0] == kMsgOrbTaken && size >= kTakenBytes) {
    if (is_host) BroadcastFromHost(data, size, true);  // the other guests (the sender skips its own)
    Taken t;
    t.slot = data[1];
    if (t.slot >= 4 || int(data[28]) == net::LocalSlot() || Get32(data + 24) != world_sync::Epoch()) return;
    t.drop = Get32(data + 2);
    t.k = uint16_t(data[6] | data[7] << 8);
    t.kind = Get32(data + 8);
    for (int i = 0; i < 3; ++i) t.at[size_t(i)] = GetF(data + 12 + 4 * i);
    t.heard = Clock::now();
    g_taken_in.push_back(t);
  }
}

void Reset() {
  std::lock_guard lock(g_mutex);
  g_drops_in.clear(), g_taken_in.clear();
  g_drops.clear(), g_waiting.clear(), g_taken.clear();
  g_making.clear(), g_orbs.clear(), g_flying.clear();
}

void Tick(PPCContext& ctx, uint8_t* base) {
  if (g_epoch != world_sync::Epoch()) {
    // Another area: the last one's drops are over. (The orbs noted while it
    // loaded stay; a drop's number on an old one means nothing any more.)
    g_epoch = world_sync::Epoch();
    g_drops.clear(), g_waiting.clear(), g_taken.clear();
    g_making.clear(), g_flying.clear();
    for (auto& [actor, o] : g_orbs) o.drop = 0, o.k = 0;
  }
  if (!On()) return;
  {
    std::lock_guard lock(g_mutex);
    g_drops.insert(g_drops.end(), g_drops_in.begin(), g_drops_in.end());
    g_taken.insert(g_taken.end(), g_taken_in.begin(), g_taken_in.end());
    g_drops_in.clear(), g_taken_in.clear();
  }
  const auto now = Clock::now();

  // Guests: the host's roll is here for a spawner that waits.
  for (auto it = g_waiting.begin(); it != g_waiting.end();) {
    const Waiting w = *it;
    if (!Ok(w.spawner, 0xB8) || Read32(w.spawner) != w.vtable || Read32(w.spawner + kSpawnerActor) != w.actor) {
      it = g_waiting.erase(it);  // it left the world meanwhile
      continue;
    }
    if (Drop* d = FindDrop(w.from)) {
      d->used = true;
      it = g_waiting.erase(it);
      Apply(ctx, base, w.spawner, *d);
      continue;
    }
    if (now - w.since > std::chrono::seconds(2)) {
      // The host's never broke or died: this PC's own roll, as before.
      it = g_waiting.erase(it);
      ++g_late;
      const uint32_t odds = Scratch() + 0x20, message = Scratch() + 0x40;
      for (int i = 0; i < 4; ++i) Write32(odds + 4 * uint32_t(i), w.odds[i]);
      Write32(message + 4, 0x35), Write32(message + 0x10, 0), Write32(message + 0x14, odds);
      Call(__imp__sub_82148300, ctx, base, w.spawner, message);
      REXLOG_INFO("Online: no word from the host about a drop (id {} name {:08X} at {:.1f} {:.1f} {:.1f}): this PC's own",
                  w.from.id, w.from.hash, w.from.at[0], w.from.at[1], w.from.at[2]);
      continue;
    }
    ++it;
  }
  // ... and a roll nobody here asked for (the prop's stage or the enemy's
  // death was skipped on this PC): its orbs come all the same.
  for (Drop& d : g_drops) {
    if (d.used || now - d.heard < std::chrono::milliseconds(1500)) continue;
    d.used = d.forced = true;
    uint32_t actor = world_sync::ActorOfNetId(d.from.id);
    if (!actor) actor = world_sync::ActorOfProp(d.from.id);
    // (Made by us only where we know what it is; one without a number, far
    // away on this PC, is nobody's loss here.)
    const uint32_t spawner = actor ? SpawnerOf(actor, g_spawner_vtable) : 0;
    int total = 0;
    for (const uint8_t c : d.count) total += c;
    if (total) {
      REXLOG_INFO("Online: drop {} (id {} name {:08X} at {:.1f} {:.1f} {:.1f}, {} orbs) never happened here: {}", d.number,
                  d.from.id, d.from.hash, d.from.at[0], d.from.at[1], d.from.at[2], total,
                  spawner ? "made now" : actor ? "it has no spawner on this PC" : "it isn't on this PC");
    }
    if (spawner && total) Apply(ctx, base, spawner, d), ++g_forced;
  }
  while (!g_drops.empty() && now - g_drops.front().heard > std::chrono::seconds(20)) g_drops.pop_front();

  // Partners' pickups. One that comes before its orb waits for it.
  for (auto it = g_taken.begin(); it != g_taken.end();) {
    if (const uint32_t actor = FindOrb(*it)) {
      FlyAway(ctx, base, actor, g_orbs[actor], *it);
      it = g_taken.erase(it);
    } else if (now - it->heard > std::chrono::seconds(it->drop ? 10 : 3)) {
      if (net::DebugTraceOn()) {
        REXLOG_INFO("OnlineTrace: P{} took orb {}.{} (kind {:08X}): not here", it->slot + 1, it->drop, it->k, it->kind);
      }
      ++g_missed;
      it = g_taken.erase(it);
    } else {
      ++it;
    }
  }
  static int sweep = 0;
  if (++sweep % 300 == 0) std::erase_if(g_orbs, [](const auto& o) { return !Alive(o.first, o.second); });
}

std::string DebugStatus() {
  size_t lying = 0;
  for (const auto& [actor, o] : g_orbs) lying += Alive(actor, o);
  return fmt::format(
      "  orb_sync: drops sent {} made {} (own roll {}, made late {}) | orbs here {} | partners' pickups: flew {} "
      "gone {} not here {} | waiting {}\n",
      g_sent, g_made, g_late, g_forced, lying, g_flown, g_removed, g_missed, g_waiting.size());
}

std::string OrbList() {
  std::string out;
  for (const auto& [actor, o] : g_orbs) {
    Place at;
    if (!Alive(actor, o) || !PlaceOf(actor, at)) continue;
    out += fmt::format("orb {}.{} kind {:08X} state {} at ({:.1f}, {:.1f}, {:.1f})\n", o.drop, o.k, KindOf(o),
                       Read32(o.collectable + kOrbState), at[0], at[1], at[2]);
  }
  return out;
}

}  // namespace net::orb_sync

// -----------------------------------------------------------------------------
// The game's functions
// -----------------------------------------------------------------------------

// ONE ROLL (orb_sync.h).
extern "C" REX_FUNC(sub_82148300) {
  using namespace net::orb_sync;
  const uint32_t spawner = ctx.r3.u32, message = ctx.r4.u32;
  if (!On()) {
    __imp__sub_82148300(ctx, base);
    return;
  }
  g_spawner_vtable = Read32(spawner);
  const uint32_t actor = Read32(spawner + kSpawnerActor);
  Drop d;
  d.from = SourceOf(actor);
  if (!net::IsHost()) {
    if (Drop* known = FindDrop(d.from)) {
      known->used = true;
      Apply(ctx, base, spawner, *known);
      return;
    }
    // (One we made ourselves because this PC seemed to have missed it: this
    // is it, late. Not twice.)
    if (Drop* made = FindDrop(d.from, true)) {
      made->forced = false;
      if (!g_making.count(spawner)) Call(sub_821482C0, ctx, base, spawner);
      return;
    }
    Waiting w{spawner, g_spawner_vtable, actor, d.from, {}, Clock::now()};
    const uint32_t odds = Ok(message, 0x18) ? Read32(message + 0x14) : 0;
    for (int i = 0; i < 4 && guest_memory::Readable(odds, 16); ++i) w.odds[i] = Read32(odds + 4 * uint32_t(i));
    g_waiting.push_back(w);
    return;
  }
  __imp__sub_82148300(ctx, base);
  // What it decided, as numbers of its own kinds (the name handles are shared
  // strings: the same pointer).
  const bool nothing = (Byte(spawner + kSpawnerDone) & 0x80) != 0;
  for (int i = 0; i < kRequestCount && !nothing; ++i) {
    const uint32_t request = spawner + kSpawnerRequests + 8 * uint32_t(i);
    const int count = int16_t(Read16(request + 6));
    if (count <= 0) continue;
    const uint32_t name = Read32(request);
    int kind = -1;
    for (int k = 0; k < kKindCount && kind < 0; ++k) {
      if (Read32(spawner + kSpawnerKinds + 8 * uint32_t(k)) == name) kind = k;
    }
    if (kind < 0) {
      static int told = 0;
      if (told++ < 5) REXLOG_WARN("Online: a drop's kind {:08X} is none of its spawner's own", name);
      continue;
    }
    d.kind[i] = uint8_t(kind), d.count[i] = uint8_t(std::min(count, 255));
  }
  d.number = g_next_drop++;
  g_making[spawner] = {d.number, 0};
  uint8_t m[kDropBytes] = {kMsgDrop};
  Put32(m + 1, d.number), Put32(m + 5, net::world_sync::Epoch()), Put32(m + 9, d.from.id), Put32(m + 13, d.from.hash);
  for (int i = 0; i < 3; ++i) PutF(m + 17 + 4 * i, d.from.at[size_t(i)]);
  for (int i = 0; i < kRequestCount; ++i) m[29 + 2 * i] = d.kind[i], m[30 + 2 * i] = d.count[i];
  net::BroadcastFromHost(m, sizeof(m), true);
  ++g_sent;
}

// The orbs of a drop being made: a few per frame, the rest next frame.
extern "C" REX_FUNC(sub_82148990) {
  using namespace net::orb_sync;
  const uint32_t spawner = ctx.r3.u32;
  const auto it = On() ? g_making.find(spawner) : g_making.end();
  if (it == g_making.end()) {
    __imp__sub_82148990(ctx, base);
    return;
  }
  g_now = &it->second;
  const uint32_t z = Read32(kRandomZ), w = Read32(kRandomW);
  __imp__sub_82148990(ctx, base);
  Write32(kRandomZ, z), Write32(kRandomW, w);  // (the game's own series goes on where it was)
  g_now = nullptr;
  if (Byte(spawner + kSpawnerDone) & 0x80) g_making.erase(spawner);
}

// Every actor made. Inside a drop: orb k. Its direction, height and speed are
// the random numbers drawn right after this call: started from (drop, k).
extern "C" REX_FUNC(sub_821686C0) {
  using namespace net::orb_sync;
  __imp__sub_821686C0(ctx, base);
  const uint32_t actor = ctx.r3.u32;
  if (!g_now) {
    if (!g_orbs.empty()) {
      if (const auto it = g_orbs.find(actor); it != g_orbs.end()) it->second.drop = 0, it->second.k = 0;
    }
    return;
  }
  const uint16_t k = g_now->next++;
  if (actor) {
    Orb& o = g_orbs[actor];  // (its first state change just noted it)
    o.drop = g_now->number, o.k = k;
  }
  uint64_t seed = (uint64_t(g_now->number) << 16 | k) * 0x9E3779B97F4A7C15ull;
  seed ^= seed >> 29;
  seed *= 0xBF58476D1CE4E5B9ull;
  seed ^= seed >> 32;
  Write32(kRandomZ, uint32_t(seed) | 1), Write32(kRandomW, uint32_t(seed >> 32) | 1);
}

// A PARTNER'S COPY ATTRACTS NOTHING. "May I come to you?" (message 8, 0) is
// answered by the collector that says yes; for another PC's player nobody
// answers here: their own PC does. Asked on from this PC's own player (a mask
// passes the question to the Crash carrying it), the answer stands.
extern "C" REX_FUNC(sub_82131838) {
  using namespace net::orb_sync;
  const uint32_t actor = ctx.r4.u32, message = ctx.r5.u32;
  if (!On() || Read32(message + 4) != 8 || Read32(message + 0x10) != 0) {
    __imp__sub_82131838(ctx, base);
    return;
  }
  const int p = PlayerOfBody(actor);
  if (p == net::LocalSlot()) {
    ++g_own_collector;
    __imp__sub_82131838(ctx, base);
    --g_own_collector;
    return;
  }
  if (p >= 0 && !g_own_collector) return;
  __imp__sub_82131838(ctx, base);
}

// The amount: given on the collector's own PC only. But for THE GLOVES (kind
// 0x0C, "damage multiplier", Collectables:c_quadDamage; 2026-12-29, report: a
// guest took them and hit no harder): they change what the player's blows DO,
// and the host counts a guest's blows by its own copy of that player
// (hit_sync.h). That copy had no gloves: 1 health per punch where the host's
// own player with gloves took 4. The copy gets them on every PC now, so the
// others also see them on.
extern "C" REX_FUNC(sub_82131190) {
  constexpr uint32_t kGloves = 0x0C;
  if (!net::orb_sync::g_flying.empty() && net::orb_sync::g_flying.count(ctx.r3.u32) &&
      net::orb_sync::KindWord(ctx.r3.u32) >> 24 != kGloves) {
    return;
  }
  __imp__sub_82131190(ctx, base);
}

// Collectable::SetState: notes every orb, tells the others about ours.
extern "C" REX_FUNC(sub_821991B0) {
  using namespace net::orb_sync;
  const uint32_t collectable = ctx.r3.u32, actor = ctx.r4.u32;
  uint32_t state = ctx.r5.u32;
  if (REXCVAR_GET(debug_pickup_trace) && collectable && Read32(collectable + kOrbState) != state) {
    const uint32_t b = Read32(collectable + kOrbBehaviour);
    Place at;
    PlaceOf(actor, at);
    REXLOG_INFO("Pickup: actor {:08X} kind {:02X} at {:.1f} {:.1f} {:.1f} state {} -> {} collector {:08X}", actor,
                Read32(b + kBehaviourKind) >> 24, at[0], at[1], at[2],
                Read32(collectable + kOrbState), state, Read32(b + kBehaviourCollector) ? Read32(Read32(b + kBehaviourCollector)) : 0);
  }
  if (!net::Active() || !actor || !collectable) {
    __imp__sub_821991B0(ctx, base);
    return;
  }
  const uint32_t old_state = Read32(collectable + kOrbState);
  const uint32_t behaviour = Read32(collectable + kOrbBehaviour);
  const bool flying = g_flying.count(behaviour) != 0;
  // At a partner's copy: gone. (State 5 = the flight to the collector's corner
  // of the screen; that is for the collector's own picture.)
  if (flying && state == 5) ctx.r5.u64 = state = 0;
  // The same for an orb this PC gave to a partner's copy without their word
  // (2026-12-29, report: some mojo others collected still flew to a guest's
  // corner): a script's reward hands its orbs straight to a player on every PC.
  // What it gives is given as at the end of that flight (sub_82199480), only
  // the flight across this PC's screen is left out. NOT when our own player
  // collected it as a mask for the Crash carrying it: that one is ours to see.
  const int collector = Ok(behaviour, 0x28) ? PlayerOfBody(Read32(behaviour + kBehaviourCollector)) : -1;
  const bool partners = On() && collector >= 0 && collector != net::LocalSlot() &&
                        more_players::OnlineViewPlayer() != collector;
  if (!flying && state == 5 && partners) {
    Call(__imp__sub_82131190, ctx, base, behaviour, actor, 0);
    ctx.r5.u64 = state = 0;
  }
  // (Not for a partner's: their own PC says so. Said by us too, their PC took it
  // for "somebody else took this" and gave them nothing.)
  if (On() && state == 4 && old_state != 4 && !flying && !partners) {
    Taken t;
    const int who = Ok(behaviour, 0x28) ? PlayerOfBody(Read32(behaviour + kBehaviourCollector)) : -1;
    t.slot = uint8_t(who >= 0 ? who : std::max(0, net::LocalSlot()));
    if (const auto it = g_orbs.find(actor); it != g_orbs.end()) t.drop = it->second.drop, t.k = it->second.k;
    t.kind = KindWord(behaviour);
    if (PlaceOf(actor, t.at)) SendTaken(t);
  }
  __imp__sub_821991B0(ctx, base);
  if (state == 0) {
    g_flying.erase(behaviour);
    g_orbs.erase(actor);
  } else {
    if (state == 3 && old_state != 2) g_flying.erase(behaviour);  // made new from the pool
    Orb& o = g_orbs[actor];
    o.collectable = collectable, o.vtable = Read32(collectable);
  }
  if (net::DebugTraceOn() && old_state != state) {
    // A new orb: who dropped it (a break / death / script).
    std::string chain;
    if (old_state == 0 || (old_state == 1 && state == 3)) {
      uint32_t callers[10];
      const int n = guest_stack::Callers(ctx.r1.u32, callers, 10);
      for (int i = 0; i < n; ++i) chain += fmt::format(" {:08X}", callers[i]);
    }
    const auto it = g_orbs.find(actor);
    REXLOG_INFO("OnlineTrace: collectable {:08X} (actor {:08X}, hash {:08X}) orb {}.{} state {} -> {}{}{}", collectable,
                actor, Read32(actor + kActorNameHash), it == g_orbs.end() ? 0 : it->second.drop,
                it == g_orbs.end() ? 0 : it->second.k, old_state, state, chain.empty() ? "" : " from", chain);
  }
}
