// =============================================================================
// net/world_sync.cpp -- Phase 2: host-authoritative enemies, titans & combat
// =============================================================================
//
// ENTITY IDENTITY (1-to-1 NetID + nearest-neighbor same-hash binding):
//   Multiple pooled enemies/titans/crates can share the exact same Radical
//   Engine name hash at CActor + 8 (measured on Wumpa Island: 28 active
//   damageables across 9 distinct hashes). To keep identical-template actors
//   from colliding:
//     * Host assigns each active non-player actor a monotonic u32 `net_id`
//       and sends (net_id, name_hash, pos, vel, yaw, hp) at 20 Hz.
//     * Client binds each new `net_id` 1-to-1 to the nearest unassigned local
//       actor with the same `name_hash`, locking `net_id <-> local_actor` for
//       the actor's lifetime (released automatically if the actor goes stale).
//
// GUEST OFFSETS USED (all verified in docs/findings/22, 27, 40, 55, 69):
//   CActor + 8              u32    actor name hash (template/placement hash)
//   CActor + 44 (+0x2C)     ptr    4x4 big-endian world matrix
//   CActor + 308 (+0x134)   ptr    CPhysicsBehaviour (vtable 0x82032FC4)
//     +88  actor, +104 vel[3], +140 pos[3], +0xDC stuck timer
//   CDamageableBehaviour (vtable 0x8202D2E4):
//     +64  ptr -> float hitpoints (big-endian)
//   __imp__sub_821349E0(r3 = dmg, f1 = delta_hp) -- Radical's hitpoint mutator
// =============================================================================
#include "world_sync.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "../cheats/spawn.h"
#include "../guest_memory.h"
#include "../players/more_players.h"
#include "../world/breakable_hooks.h"
#include "action_sync.h"
#include "enemy_input.h"
#include "state_sync.h"
#include "wave_sync.h"

REXCVAR_DEFINE_BOOL(online_enemy_states, true, "CrashMoM",
                    "Online: ONE AI for every screen: only the host runs the enemies' AI; guests' enemies copy the "
                    "host's fight-tree STATES (net/action_sync.h) plus its positions, and make no decisions. Wins over "
                    "online_enemy_puppets / online_guest_enemy_ai");
// ENEMY STATES (2026-11-27 playtest, 5 Znus + titans): with every PC running
// its own enemy AI (puppets or guest AI), enemies chased different players,
// swung at nothing, died on one screen only, titans wandered apart. Now the
// guests' AI update is skipped (cheats.cpp sub_820B8688) and each enemy copy
// is put into the host's states the way players' copies are.
REXCVAR_DEFINE_BOOL(online_guest_enemy_ai, true, "CrashMoM",
                    "Online: enemies run their own AI on every PC (they walk, aim and attack on every screen; each "
                    "PC's enemies hurt that PC's own player); the host keeps their health and pulls them back when "
                    "they drift. false = guests copy the host's enemies only (no attacks seen there)");
REXCVAR_DEFINE_BOOL(online_enemy_puppets, true, "CrashMoM",
                    "Online: guests' enemies are PUPPETS of the host's: the host's AI drives them, its virtual "
                    "gamepad values (input channels) are sent, so they attack at the same moment and at the same "
                    "player on every screen (net/enemy_input.h). Off = online_guest_enemy_ai decides");


extern "C" REX_FUNC(__imp__sub_821349E0);  // CDamageableBehaviour: change hitpoints by f1
extern "C" REX_FUNC(__imp__sub_823807B8);  // StateProp: enter a state (r3 prop, r4 state)

namespace net {
void SendToHost(const uint8_t* data, size_t size, bool reliable);
void BroadcastFromHost(const uint8_t* data, size_t size, bool reliable);
void SendToPeerFromHost(uint32_t peer, const uint8_t* data, size_t size, bool reliable);
bool DebugTraceOn();

namespace world_sync {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kActorNameHash = 8;
constexpr uint32_t kActorMatrix = 44;
constexpr uint32_t kActorPhysics = 308;
constexpr uint32_t kPhysicsVtable = 0x82032FC4;
constexpr uint32_t kPhysicsActor = 88;
constexpr uint32_t kPhysicsVelocity = 104;
constexpr uint32_t kPhysicsPosition = 140;
constexpr uint32_t kPhysicsStuckTimer = 0xDC;
constexpr uint32_t kDmgHitpoints = 64;

constexpr int kWorldSendHz = 20;
constexpr size_t kMaxEntitiesPerPacket = 28;  // 28 * 37 + 10 = 1046 bytes (< 1200 MTU)
constexpr size_t kEntityWireBytes = 37;       // ID, hash, position, velocity XZ, yaw, HP, scripted flag
constexpr float kSnapDistSq = 24.0f * 24.0f;  // smooth catch-up instead of snapping during titan sprints
constexpr float kBlendRate = 18.0f;
constexpr size_t kWorldHeader = 10;  // type, count, snapshot sequence, area epoch
constexpr size_t kPropPacketSize = 26;  // type, epoch, id, name hash, position, stage byte
constexpr uint32_t kBreakableVtable = 0x820348EC;
constexpr uint32_t kBreakableDamageable = 180, kBreakableStateProp = 184;
// CStatePropBehaviour +0x50 -> drawable, drawable +0x1C -> Pure3D StateProp.
// StateProp +0x5C is the state byte. Its data +0x50 holds the state array
// begin/end (+20/+24), as checked by sub_8218DE38.
constexpr uint32_t kStatePropVtable = 0x8200C38C;
constexpr auto kStaleAfter = std::chrono::milliseconds(600);
constexpr auto kRebindAfter = std::chrono::seconds(3);  // client: silent binding -> match again
// GUEST ENEMY AI (online_guest_enemy_ai, 2026-11-27): with the enemies' own AI
// running on a guest, the host's position only pulls an enemy back once it
// has wandered further than this from it (and then gently, kDriftRate per
// second), so the local AI walks, turns and swings by itself.
constexpr float kDriftAllowed = 2.5f;
// An input object's value channels (findings/62 s.1): +0x2C, 18 of 12 bytes.
constexpr uint32_t kInputChannels = 0x2C;
constexpr uint32_t kInputChannelSize = 12;
constexpr uint32_t kInputChannelCount = 18;
constexpr float kDriftRate = 3.0f;

thread_local bool g_applying_net_hp = false;
thread_local bool g_applying_net_spawn = false;

bool ReadU32(uint8_t* base, uint32_t addr, uint32_t& out) {
  if (!addr || !guest_memory::Readable(addr, 4)) return false;
  const uint8_t* p = GuestPtr(base, addr);
  out = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
  return true;
}

bool ReadF32(uint8_t* base, uint32_t addr, float& out) {
  uint32_t bits = 0;
  if (!ReadU32(base, addr, bits)) return false;
  std::memcpy(&out, &bits, 4);
  return std::isfinite(out);
}

void WriteF32(uint8_t* base, uint32_t addr, float v) {
  if (!addr || !guest_memory::Readable(addr, 4) || !std::isfinite(v)) return;
  uint32_t bits = 0;
  std::memcpy(&bits, &v, 4);
  uint8_t* p = GuestPtr(base, addr);
  p[0] = uint8_t(bits >> 24);
  p[1] = uint8_t(bits >> 16);
  p[2] = uint8_t(bits >> 8);
  p[3] = uint8_t(bits);
}

void PutLE32(uint8_t* p, uint32_t v) {
  p[0] = uint8_t(v & 0xFFu);
  p[1] = uint8_t((v >> 8) & 0xFFu);
  p[2] = uint8_t((v >> 16) & 0xFFu);
  p[3] = uint8_t((v >> 24) & 0xFFu);
}
void PutF32(uint8_t* p, float v) {
  uint32_t b = 0;
  std::memcpy(&b, &v, 4);
  PutLE32(p, b);
}
uint32_t GetLE32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
bool Newer(uint32_t a, uint32_t b) { return a != b && uint32_t(a - b) < 0x80000000u; }
float GetF32(const uint8_t* p) {
  uint32_t b = GetLE32(p);
  float v = 0.0f;
  std::memcpy(&v, &b, 4);
  return v;
}

bool IsPlayerActor(uint32_t actor) {
  if (!actor) return false;
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (actor == more_players::CharacterOfPlayer(p) || actor == more_players::TitanOfPlayer(p)) {
      return true;
    }
  }
  return false;
}

// An NPC's input object: its behaviour controller (actor +0x1C, the same slot
// the free-jack code uses for Crash; a Znu's = class Fodder, read 2026-11-27)
// is an NPCBase
// (or a kind of it) when its "which input object?" slot 23 (+0x5C) is
// NPCBase's own sub_821B9720 = `return **(this + 0xB4)` (Ghidra). The move
// system asks every "pressed?" through that object (CheckInputEvent
// sub_8221F1E8 -> slot 23 -> sub_82272338), like a player's gamepad.
uint32_t InputOfActor(uint8_t* base, uint32_t actor) {
  uint32_t ctrl = 0, vt = 0, slot = 0, holder = 0, input = 0;
  if (!ReadU32(base, actor + 0x1C, ctrl) || !ctrl) return 0;
  if (!ReadU32(base, ctrl, vt) || !vt || !ReadU32(base, vt + 0x5C, slot)) return 0;
  if (slot != 0x821B9720u) return 0;
  if (!ReadU32(base, ctrl + 0xB4, holder) || !holder) return 0;
  if (!ReadU32(base, holder, input) || !input) return 0;
  return guest_memory::Readable(input + kInputChannels, kInputChannelCount * kInputChannelSize) ? input : 0;
}

uint32_t FindPhysicsOf(uint8_t* base, uint32_t actor) {
  if (!actor) return 0;
  uint32_t phys = 0, vtbl = 0, owner = 0;
  if (ReadU32(base, actor + kActorPhysics, phys) && phys &&
      ReadU32(base, phys, vtbl) && vtbl == kPhysicsVtable &&
      ReadU32(base, phys + kPhysicsActor, owner) && owner == actor) {
    return phys;
  }
  return net::LookupCachedPhysics(base, actor);
}

bool ReadDamageableHP(uint8_t* base, uint32_t dmg, float& out_hp) {
  uint32_t hp_ptr = 0;
  if (!ReadU32(base, dmg + kDmgHitpoints, hp_ptr) || !hp_ptr) return false;
  return ReadF32(base, hp_ptr, out_hp);
}

struct LocalEntity {
  uint32_t net_id = 0;  // Host: assigned ID; Client: bound remote net_id (0 = unbound)
  uint32_t actor = 0;
  uint32_t dmg = 0;
  uint32_t hash = 0;
  // Its INPUT OBJECT (the enemy's virtual gamepad: value channels at +0x2C,
  // 18 x 12 bytes; findings/62), 0 = not an AI-driven NPC. See InputOfActor.
  uint32_t input = 0;
  float pos[3] = {0, 0, 0};
  float vel[3] = {0, 0, 0};
  float yaw = 0.0f;
  float hp = 0.0f;
  bool has_pos = false;
  bool scripted = false;
  bool died_sent = false;  // host: kMsgEntityHp sent for this death (AfterHitpointsChange)
  Clock::time_point last_seen{};
  // Client: since when this live AI enemy has matched nothing of the host's
  // (ONLY HERE, see the warning in OnDamageableUpdate), and whether it was said.
  Clock::time_point unbound_since{};
  bool unbound_warned = false;
};

struct HostEntityState {
  uint32_t net_id = 0;
  uint32_t hash = 0;
  uint32_t bound_actor = 0;  // Client: local guest CActor bound to this net_id (0 = unbound)
  float pos[3] = {0, 0, 0};
  float vel[2] = {0, 0};
  float yaw = 0.0f;
  float hp = 0.0f;
  Clock::time_point recv_time{};
  uint32_t snapshot_seq = 0;
  uint32_t death_seq = 0;
  bool has_death = false;
  bool scripted = false;  // its native spawn action gives it an exact binding
};

struct PropState {
  uint32_t hash = 0;
  float pos[3] = {};
  uint8_t state = 0;
  bool changed = false;           // host: send these to late joiners
  uint32_t applied_entity = 0;   // guest: apply once per loaded StateProp
};

struct LocalProp {
  uint32_t entity = 0;  // native StateProp, replaced when the actor is recycled
  uint32_t hash = 0;
  float placement[3] = {};
  uint32_t id = 0;
};

struct PendingDamage {
  uint32_t net_id = 0;
  float delta = 0.0f;
  Clock::time_point when{};  // arrival: a request not applied within kDamageLife is dropped
};
// A client's hit the host couldn't apply soon (its entity not in the list for
// a while: a player's titan in its grace, unloaded, dead) is dropped, not
// applied seconds later (2026-11-27 playtest: two hits on a titan player 2 had
// just left landed 7 s late, after its own death).
constexpr auto kDamageLife = std::chrono::milliseconds(1500);

struct WorldSyncState {
  std::mutex mutex;
  uint32_t epoch = 0;
  uint32_t next_epoch = 0;  // client: announced area that is waiting to load
  uint32_t next_net_id = 1;
  // Host: an actor's net id for as long as it exists (until Reset), keyed by
  // actor with its name hash (a pooled actor reused as something else = new id).
  // Was: an entity not updated for kStaleAfter (pause menu, out of range) was
  // dropped and came back with a NEW id, while clients kept the old one: their
  // hits went to ids the host no longer had (2026-11-27 playtest: player 2
  // could not break plants after 25 area changes / pauses; host 41 = guest 12).
  std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> stable_ids;  // actor -> {hash, id}
  // Both: the last net id each actor had here, KEPT after the entity leaves the
  // list (a jacked titan becomes a player's and is forgotten as an entity): so
  // a titan's owner can name it, and the other PCs find their copy of it.
  std::unordered_map<uint32_t, uint32_t> last_net_id;  // actor -> id
  std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> scripted_actors;  // actor -> {hash, host id}
  std::unordered_map<uint32_t, LocalEntity> local_by_actor;
  std::unordered_map<uint32_t, uint32_t> dmg_to_actor;
  // Client: authoritative entities from host, keyed by unique `net_id`.
  std::unordered_map<uint32_t, HostEntityState> remote_by_id;
  std::unordered_map<uint32_t, HostEntityState> next_deaths;
  std::unordered_map<uint32_t, uint32_t> breakables;  // local damageable -> Breakable
  std::unordered_map<uint32_t, LocalProp> local_props;  // actor -> loaded prop and its placement
  std::unordered_map<uint32_t, PropState> props;     // host placement id -> last stage
  std::unordered_map<uint32_t, PropState> next_props;
  // Host: pending client damage requests keyed by `net_id`.
  std::vector<PendingDamage> pending_damage;
  // PLAYERS' TITANS (2026-11-27): actor -> last time it was ridden by a player
  // or sat in the pocket slot. Those are never synced as enemies (see
  // OnDamageableUpdate); a titan someone just left stays out for kOwnedGrace.
  std::unordered_map<uint32_t, Clock::time_point> player_titans;

  uint32_t snapshot_seq = 0;
  Clock::time_point last_broadcast{};
  uint64_t snapshots_sent = 0;
  uint64_t snapshots_recv = 0;
  uint64_t damage_reqs_sent = 0;
  uint64_t damage_reqs_applied = 0;
  uint64_t entity_physics_applied = 0;
};

WorldSyncState g_ws;

void ApplyHitpointDelta(PPCContext& ctx, uint8_t* base, uint32_t dmg, float delta) {
  if (!dmg || !std::isfinite(delta) || std::fabs(delta) < 1e-4f) return;
  const PPCContext saved = ctx;
  ctx.r3.u64 = dmg;
  ctx.f1.f64 = double(delta);
  g_applying_net_hp = true;
  __imp__sub_821349E0(ctx, base);
  g_applying_net_hp = false;
  ctx = saved;
  // Host: a client's hit that just broke / killed it -> tell every client now
  // (this path calls the original directly, not the cheats.cpp wrapper).
  AfterHitpointsChange(base, dmg);
}

// Client helper: bind `ent` (currently unbound) to the nearest unbound HostEntityState
// with the exact same `name_hash`. Called with g_ws.mutex held.
void TryBindClientEntityLocked(LocalEntity& ent, Clock::time_point now) {
  if (ent.net_id != 0 || !ent.has_pos) return;
  HostEntityState* best = nullptr;
  float best_dist_sq = std::numeric_limits<float>::max();
  for (auto& [id, hs] : g_ws.remote_by_id) {
    if (hs.scripted || hs.bound_actor != 0 || hs.hash != ent.hash) continue;
    if (now - hs.recv_time > kStaleAfter) continue;
    const float dx = hs.pos[0] - ent.pos[0];
    const float dy = hs.pos[1] - ent.pos[1];
    const float dz = hs.pos[2] - ent.pos[2];
    const float d2 = dx * dx + dy * dy + dz * dz;
    if (d2 < best_dist_sq) {
      best_dist_sq = d2;
      best = &hs;
    }
  }
  // SAME NAME FAMILY (2026-11-27 playtest: spawned titans never synced): an
  // actor's name hash is h*31+c of its instance name, and spawned actors are
  // numbered by a counter of their own PC ("...9A" on the host, "...99" on the
  // guest: only the trailing counter differs = a small hash difference). With
  // no exact match, the nearest unbound host entity of the same family (within
  // kFamilyReach) is taken; from then on the copy follows it like any other.
  if (!best) {
    constexpr uint32_t kFamilyDiff = 1024;     // a 1-2 character counter suffix
    constexpr float kFamilyReach = 80.0f * 80.0f;
    for (auto& [id, hs] : g_ws.remote_by_id) {
      if (hs.scripted || hs.bound_actor != 0 || hs.hash == ent.hash) continue;
      const uint32_t diff = hs.hash > ent.hash ? hs.hash - ent.hash : ent.hash - hs.hash;
      if (diff >= kFamilyDiff || now - hs.recv_time > kStaleAfter) continue;
      // Not one of our own local entities' exact twin (that one binds itself).
      bool twin = false;
      for (const auto& [a, other] : g_ws.local_by_actor) {
        if (a != ent.actor && other.hash == hs.hash) { twin = true; break; }
      }
      if (twin) continue;
      const float dx = hs.pos[0] - ent.pos[0], dy = hs.pos[1] - ent.pos[1], dz = hs.pos[2] - ent.pos[2];
      const float d2 = dx * dx + dy * dy + dz * dz;
      if (d2 < kFamilyReach && d2 < best_dist_sq) {
        best_dist_sq = d2;
        best = &hs;
      }
    }
    if (best && DebugTraceOn()) {
      REXLOG_INFO("OnlineTrace: entity {:08X} (hash {:08X}) bound to host {} (hash {:08X}) by name family", ent.actor,
                  ent.hash, best->net_id, best->hash);
    }
  }
  if (best) {
    best->bound_actor = ent.actor;
    ent.net_id = best->net_id;
  }
}

}  // namespace

void Reset(uint32_t epoch) {
  action_sync::ForgetEnemies(epoch);
  wave_sync::Reset(epoch);
  std::lock_guard lock(g_ws.mutex);
  g_ws.epoch = epoch;
  g_ws.next_net_id = 1;
  g_ws.stable_ids.clear();
  g_ws.scripted_actors.clear();
  g_ws.last_net_id.clear();
  g_ws.local_by_actor.clear();
  g_ws.dmg_to_actor.clear();
  g_ws.remote_by_id.clear();
  g_ws.breakables.clear();
  g_ws.local_props.clear();
  g_ws.props.clear();
  if (epoch != 0 && epoch == g_ws.next_epoch) {
    g_ws.remote_by_id.swap(g_ws.next_deaths);
    g_ws.props.swap(g_ws.next_props);
  }
  g_ws.next_epoch = 0;
  g_ws.next_deaths.clear();
  g_ws.next_props.clear();
  g_ws.pending_damage.clear();
  g_ws.player_titans.clear();
  g_ws.snapshot_seq = 0;
  g_ws.last_broadcast = {};
  g_ws.snapshots_sent = 0;
  g_ws.snapshots_recv = 0;
  g_ws.damage_reqs_sent = 0;
  g_ws.damage_reqs_applied = 0;
  g_ws.entity_physics_applied = 0;
}

uint32_t Epoch() {
  std::lock_guard lock(g_ws.mutex);
  return g_ws.epoch;
}

void ExpectArea(uint32_t epoch) {
  wave_sync::ExpectArea(epoch);
  std::lock_guard lock(g_ws.mutex);
  g_ws.next_epoch = epoch;
  g_ws.next_deaths.clear();
  g_ws.next_props.clear();
}

bool IsBreakable(uint8_t* base, uint32_t damageable) {
  std::lock_guard lock(g_ws.mutex);
  const auto it = g_ws.breakables.find(damageable);
  if (it == g_ws.breakables.end()) return false;
  uint32_t vtable = 0, current = 0;
  return ReadU32(base, it->second, vtable) && vtable == kBreakableVtable &&
         ReadU32(base, it->second + kBreakableDamageable, current) && current == damageable;
}

namespace {
uint32_t StableIdLocked(uint32_t actor, uint32_t hash) {
  auto& stable = g_ws.stable_ids[actor];
  if (stable.second == 0 || stable.first != hash) stable = {hash, g_ws.next_net_id++};
  return stable.second;
}

}  // namespace

uint32_t RegisterScriptedEnemy(uint8_t* base, uint32_t actor, uint32_t host_id) {
  uint32_t hash = 0;
  if (!ReadU32(base, actor + kActorNameHash, hash) || !hash) return 0;
  std::lock_guard lock(g_ws.mutex);
  const uint32_t id = net::IsHost() ? StableIdLocked(actor, hash) : host_id;
  if (id) g_ws.scripted_actors[actor] = {hash, id};
  return id;
}

namespace {

using PropPacket = std::array<uint8_t, kPropPacketSize>;
constexpr float kPropMatchDistanceSq = 0.5f * 0.5f;
float PropDistanceSq(const PropState& placed, const PropState& sample) {
  if (placed.hash != sample.hash) return std::numeric_limits<float>::max();
  float distance = 0.0f;
  for (int i = 0; i < 3; ++i) {
    const float offset = placed.pos[i] - sample.pos[i];
    distance += offset * offset;
  }
  return distance;
}

uint32_t FindPropLocked(const PropState& sample) {
  // Placement hashes can repeat. Only a nearby instance of the same prop
  // may consume the update. Guest pointers never go on the wire.
  uint32_t id = 0;
  float best = kPropMatchDistanceSq;
  for (const auto& [key, placed] : g_ws.props) {
    const float distance = PropDistanceSq(placed, sample);
    if (distance < best) {
      best = distance;
      id = key;
    }
  }
  return id;
}

PropPacket EncodePropState(uint32_t epoch, uint32_t id, const PropState& prop) {
  PropPacket packet = {kMsgPropState};
  PutLE32(packet.data() + 1, epoch);
  PutLE32(packet.data() + 5, id);
  PutLE32(packet.data() + 9, prop.hash);
  for (int i = 0; i < 3; ++i) PutF32(packet.data() + 13 + 4 * i, prop.pos[i]);
  packet[25] = prop.state;
  return packet;
}

void RegisterBreakable(uint8_t* base, uint32_t prop) {
  uint32_t dmg = 0;
  if (!net::Active() || !ReadU32(base, prop + kBreakableDamageable, dmg) || !dmg) return;
  std::lock_guard lock(g_ws.mutex);
  g_ws.breakables[dmg] = prop;
}

// Check the streamed instance before calling the game's setter. A breakable
// can update with no state prop loaded when its zone is asleep (findings/61).
void SyncBreakable(PPCContext& ctx, uint8_t* base, uint32_t prop) {
  if (!net::Active() || !more_players::InPlay() || more_players::Loading()) return;
  uint32_t dmg = 0, actor = 0, behaviour = 0, drawable = 0, entity = 0, vtable = 0, state = 0, mat = 0;
  PropState sample;
  if (!ReadU32(base, prop + kBreakableDamageable, dmg) || !ReadU32(base, dmg + 0x1C, actor) ||
      !ReadU32(base, actor + kActorNameHash, sample.hash) || !sample.hash ||
      !ReadU32(base, actor + kActorMatrix, mat) || !mat ||
      !ReadU32(base, prop + kBreakableStateProp, behaviour) || !ReadU32(base, behaviour + 0x50, drawable) ||
      !ReadU32(base, drawable + 0x1C, entity) || !ReadU32(base, entity, vtable) || vtable != kStatePropVtable ||
      !ReadU32(base, entity + 0x5C, state)) return;
  sample.state = uint8_t(state >> 24);
  if (sample.state == 0xFF) return;  // no loaded stage
  uint32_t epoch = 0;
  {
    std::lock_guard lock(g_ws.mutex);
    epoch = g_ws.epoch;
    g_ws.breakables[dmg] = prop;  // also cover a prop already loaded when hosting begins
    auto& local = g_ws.local_props[actor];
    // A launch or a break can move the actor's matrix. Sample the placement
    // once for this loaded instance so motion cannot create another prop ID.
    if (local.entity != entity || local.hash != sample.hash) {
      float placement[3];
      for (int i = 0; i < 3; ++i) {
        if (!ReadF32(base, mat + 48 + 4 * i, placement[i])) return;
      }
      local = {entity, sample.hash, {placement[0], placement[1], placement[2]}, 0};
    }
    std::copy_n(local.placement, 3, sample.pos);
  }
  if (net::IsHost()) {
    PropPacket packet{};
    uint32_t id = 0;
    {
      std::lock_guard lock(g_ws.mutex);
      if (epoch != g_ws.epoch) return;
      // Reuse the placement across stream-out and stream-in, including when
      // the engine recycles the old actor pointer for a different placement.
      auto& cached_id = g_ws.local_props[actor].id;
      if (!cached_id) {
        cached_id = FindPropLocked(sample);
        if (!cached_id) cached_id = g_ws.next_net_id++;
      }
      id = cached_id;
      auto& old = g_ws.props[id];
      if (old.hash && old.state == sample.state) return;
      sample.changed = old.hash != 0 || sample.state != 0;
      old = sample;
      if (sample.changed) packet = EncodePropState(g_ws.epoch, id, sample);
    }
    if (!sample.changed) return;
    BroadcastFromHost(packet.data(), packet.size(), /*reliable=*/true);
    if (DebugTraceOn()) REXLOG_INFO("OnlineTrace: TX prop {} hash {:08X} stage {}", id, sample.hash, sample.state);
    return;
  }

  uint32_t states = 0, begin = 0, end = 0;
  if (!ReadU32(base, entity + 0x50, states) || !ReadU32(base, states + 20, begin) ||
      !ReadU32(base, states + 24, end) || !begin || end <= begin) return;
  uint32_t id = 0;
  uint8_t target = sample.state;
  {
    std::lock_guard lock(g_ws.mutex);
    if (epoch != g_ws.epoch) return;
    id = FindPropLocked(sample);
    if (id == 0) return;
    auto& remote = g_ws.props.at(id);
    if (remote.applied_entity == entity || remote.state >= (end - begin) / 4) return;
    target = remote.state;
  }
  if (target != sample.state) {
    // The setter updates the state, drawable and collision callbacks. The
    // following native Breakable update applies that stage's protection.
    PPCContext call = ctx;
    call.r3.u64 = entity;
    call.r4.u64 = target;
    __imp__sub_823807B8(call, base);
  }
  uint32_t applied = 0;
  if (!ReadU32(base, entity + 0x5C, applied) || uint8_t(applied >> 24) != target) return;
  {
    std::lock_guard lock(g_ws.mutex);
    if (epoch != g_ws.epoch) return;
    const auto it = g_ws.props.find(id);
    if (it != g_ws.props.end() && it->second.state == target) it->second.applied_entity = entity;
  }
  if (DebugTraceOn()) REXLOG_INFO("OnlineTrace: applied prop {} hash {:08X} stage {}", id, sample.hash, target);
}
}  // namespace

void SendChangedProps(uint32_t peer) {
  std::vector<PropPacket> packets;
  {
    std::lock_guard lock(g_ws.mutex);
    for (const auto& [id, prop] : g_ws.props) {
      if (prop.changed) packets.push_back(EncodePropState(g_ws.epoch, id, prop));
    }
  }
  for (const auto& packet : packets) SendToPeerFromHost(peer, packet.data(), packet.size(), true);
}

// A titan a player rode or pocketed in the last kOwnedGrace stays a PLAYER's
// titan here: pocketing, taking out, swapping and dismount/remount flicker it
// in and out of "ridden", and in between it must not join the enemy list.
// 2.5 s (was 10): a titan a player GOT OFF stayed "a player's titan" for 10 s
// and every hit on it was dropped, so it never went down and could not be
// jacked again (2026-11-27 playtest). Pocket / take-out flicker lasts well
// under a second, and a titan IN the pocket is owned anyway (kPocketSlot).
constexpr auto kOwnedGrace = std::chrono::milliseconds(2500);
constexpr uint32_t kPocketSlot = 0x825B0008 + 32;  // game object: THE pocketed titan (one slot)

void OnDamageableUpdate(PPCContext& ctx, uint8_t* base, uint32_t dmg, uint32_t actor) {
  if (!net::Active() || !more_players::InPlay() || more_players::Loading()) return;
  if (!dmg || !actor) return;
  if (IsBreakable(base, dmg)) {
    // Stationary props have their own state messages. Leaving them in the
    // enemy list lets their HP or physics updates race the native stage.
    std::lock_guard lock(g_ws.mutex);
    g_ws.local_by_actor.erase(actor);
    g_ws.dmg_to_actor.erase(dmg);
    return;
  }
  // PLAYERS' TITANS ARE NOT ENEMIES (2026-11-27 playtest): when a player's
  // Ratcicle was left riderless for a moment (pocket, take-out), it entered
  // this list; the client bound its copy to the host's entity, steered it like
  // an enemy, and player 2's hits on it went to the host as enemy damage and
  // landed on player 1's own titan (70 -> 66). A player's titan is synced by
  // state_sync / session_sync (owner, position, health) and nowhere else.
  {
    const auto now = Clock::now();
    uint32_t pocketed = 0;
    ReadU32(base, kPocketSlot, pocketed);
    std::lock_guard lock(g_ws.mutex);
    const bool owned_now = IsPlayerActor(actor) || actor == pocketed;
    if (owned_now) g_ws.player_titans[actor] = now;
    const auto it = g_ws.player_titans.find(actor);
    if (it != g_ws.player_titans.end()) {
      if (owned_now || now - it->second < kOwnedGrace) {
        // Forget it as an entity, both ways (host: no snapshot, no damage
        // requests applied; client: unbound, never steered or intercepted).
        const auto e = g_ws.local_by_actor.find(actor);
        if (e != g_ws.local_by_actor.end()) {
          for (auto& [id, hs] : g_ws.remote_by_id) {
            if (hs.bound_actor == actor) hs.bound_actor = 0;
          }
          g_ws.local_by_actor.erase(e);
        }
        g_ws.dmg_to_actor.erase(dmg);
        return;
      }
      g_ws.player_titans.erase(it);  // left alone long enough: an ordinary titan again
    }
  }

  uint32_t hash = 0;
  if (!ReadU32(base, actor + kActorNameHash, hash) || !hash) return;

  float hp = 0.0f;
  if (!ReadDamageableHP(base, dmg, hp)) return;

  const auto now = Clock::now();
  LocalEntity sample;
  sample.actor = actor;
  sample.dmg = dmg;
  sample.hash = hash;
  sample.hp = hp;
  sample.last_seen = now;
  sample.input = InputOfActor(base, actor);

  const uint32_t phys = FindPhysicsOf(base, actor);
  if (phys) {
    sample.has_pos = ReadF32(base, phys + kPhysicsPosition, sample.pos[0]) &&
                     ReadF32(base, phys + kPhysicsPosition + 4, sample.pos[1]) &&
                     ReadF32(base, phys + kPhysicsPosition + 8, sample.pos[2]);
    ReadF32(base, phys + kPhysicsVelocity, sample.vel[0]);
    ReadF32(base, phys + kPhysicsVelocity + 4, sample.vel[1]);
    ReadF32(base, phys + kPhysicsVelocity + 8, sample.vel[2]);
  }
  uint32_t mat = 0;
  if (ReadU32(base, actor + kActorMatrix, mat) && mat) {
    if (!sample.has_pos) {
      sample.has_pos = ReadF32(base, mat + 48, sample.pos[0]) &&
                       ReadF32(base, mat + 52, sample.pos[1]) &&
                       ReadF32(base, mat + 56, sample.pos[2]);
    }
    float fx = 0.0f, fz = 1.0f;
    if (ReadF32(base, mat + 32, fx) && ReadF32(base, mat + 40, fz)) {
      if (fx * fx + fz * fz > 1e-6f) sample.yaw = std::atan2(fx, fz);
    }
  }

  float hp_delta_to_apply = 0.0f;
  {
    std::lock_guard lock(g_ws.mutex);
    auto& ent = g_ws.local_by_actor[actor];
    if (ent.net_id) g_ws.last_net_id[actor] = ent.net_id;
    const uint32_t prev_net_id = ent.net_id;
    const bool prev_died = ent.hash == hash && ent.died_sent && hp <= 0.0f;
    const auto prev_unbound_since = ent.unbound_since;
    const bool prev_unbound_warned = ent.unbound_warned;
    ent = sample;
    ent.net_id = prev_net_id;
    ent.died_sent = prev_died;
    ent.unbound_since = prev_unbound_since;
    ent.unbound_warned = prev_unbound_warned;
    g_ws.dmg_to_actor[dmg] = actor;
    const auto script = g_ws.scripted_actors.find(actor);
    ent.scripted = script != g_ws.scripted_actors.end() && script->second.first == hash;

    if (net::IsHost()) {
      ent.net_id = StableIdLocked(actor, hash);
      for (auto it = g_ws.pending_damage.begin(); it != g_ws.pending_damage.end();) {
        if (now - it->when > kDamageLife) {  // too late to be that hit (kDamageLife)
          it = g_ws.pending_damage.erase(it);
          continue;
        }
        if (it->net_id == ent.net_id) {
          if (hp > 0.0f) {
            hp_delta_to_apply += it->delta;
            g_ws.damage_reqs_applied++;
          }
          it = g_ws.pending_damage.erase(it);
        } else {
          ++it;
        }
      }
    } else if (ent.scripted) {
      ent.net_id = script->second.second;
      auto& authoritative = g_ws.remote_by_id[ent.net_id];
      authoritative.scripted = true;
      authoritative.bound_actor = actor;
    } else {
      // A binding the host has been silent about for kRebindAfter (its id
      // gone: an older host build renumbered, the entity died there, a reload)
      // is dropped so the entity can be matched again by name + nearest.
      if (ent.net_id != 0) {
        const auto it = g_ws.remote_by_id.find(ent.net_id);
        if (it == g_ws.remote_by_id.end() || now - it->second.recv_time > kRebindAfter) {
          if (it != g_ws.remote_by_id.end() && it->second.bound_actor == actor) it->second.bound_actor = 0;
          ent.net_id = 0;
        }
      }
      TryBindClientEntityLocked(ent, now);
      // ENEMIES ONLY HERE (playtest 2026-11-28: after the guest died with the
      // host masked on them, enemies came back on the guest's screen only and
      // stood still: a guest's enemy copies only move as the host's do). A
      // live AI enemy matched to nothing of the host's for 3 s, while the
      // host IS sending its world, is reported once with where it is.
      if (ent.net_id == 0 && ent.input != 0 && hp > 0.0f && ent.has_pos) {
        bool host_streaming = false;
        for (const auto& [id, hs] : g_ws.remote_by_id) {
          if (now - hs.recv_time < std::chrono::seconds(1)) { host_streaming = true; break; }
        }
        if (!host_streaming) {
          ent.unbound_since = {};
        } else if (ent.unbound_since == Clock::time_point{}) {
          ent.unbound_since = now;
        } else if (!ent.unbound_warned && now - ent.unbound_since > std::chrono::seconds(3)) {
          ent.unbound_warned = true;
          REXLOG_WARN("Online: enemy {:08X} (name hash {:08X}) at ({:.1f}, {:.1f}, {:.1f}), health {:.1f}, exists only "
                      "on this PC: the host has nothing like it (3 s). It stands still here.",
                      actor, hash, ent.pos[0], ent.pos[1], ent.pos[2], hp);
        }
      } else {
        ent.unbound_since = {};
      }
    }
    if (!net::IsHost()) {
      if (ent.net_id != 0) {
        const auto it = g_ws.remote_by_id.find(ent.net_id);
        if (it != g_ws.remote_by_id.end() &&
            (it->second.has_death || now - it->second.recv_time < kStaleAfter)) {
          const float diff = it->second.hp - hp;
          if (std::fabs(diff) > 0.25f) {
            hp_delta_to_apply = diff;
            if (DebugTraceOn()) REXLOG_INFO("OnlineTrace: mirror entity {} HP {:.1f} -> {:.1f}", ent.net_id, hp, it->second.hp);
          }
        }
      }
    }
  }

  if (std::fabs(hp_delta_to_apply) > 1e-4f) {
    ApplyHitpointDelta(ctx, base, dmg, hp_delta_to_apply);
  } else if (net::IsHost() && hp <= 0.0f) {
    // Some scripted deaths set HP without going through the damage hook.
    AfterHitpointsChange(base, dmg);
  }
}

bool IsSyncedEnemy(uint32_t actor) {
  if (!actor) return false;
  std::lock_guard lock(g_ws.mutex);
  return g_ws.local_by_actor.count(actor) != 0;
}

bool EnemyStates() { return REXCVAR_GET(online_enemy_states); }
bool EnemyPuppets() { return !EnemyStates() && REXCVAR_GET(online_enemy_puppets); }
bool GuestEnemyAi() { return !EnemyStates() && !EnemyPuppets() && REXCVAR_GET(online_guest_enemy_ai); }
// With enemy states, the copies attack the host's way at the host's spot: each
// PC's copies hit that PC's own player (owner decides its health), the host
// forwards nothing (it would be a second hit).
bool GuestEnemiesAttack() {
  return EnemyStates() || EnemyPuppets() || REXCVAR_GET(online_guest_enemy_ai);
}

uint32_t LastNetIdOf(uint32_t actor) {
  if (!actor) return 0;
  std::lock_guard lock(g_ws.mutex);
  const auto it = g_ws.last_net_id.find(actor);
  return it == g_ws.last_net_id.end() ? 0 : it->second;
}

uint32_t ActorOfNetId(uint32_t net_id) {
  if (!net_id) return 0;
  std::lock_guard lock(g_ws.mutex);
  for (const auto& [actor, e] : g_ws.local_by_actor) {
    if (e.net_id == net_id) return actor;
  }
  for (const auto& [actor, id] : g_ws.last_net_id) {
    if (id == net_id) return actor;
  }
  return 0;
}

uint32_t NetIdOfActor(uint32_t actor) {
  if (!actor) return 0;
  std::lock_guard lock(g_ws.mutex);
  const auto it = g_ws.local_by_actor.find(actor);
  return it == g_ws.local_by_actor.end() ? 0 : it->second.net_id;
}

uint32_t HostEnemyOfChannel(uint32_t channel, int& index) {
  std::lock_guard lock(g_ws.mutex);
  for (const auto& [actor, e] : g_ws.local_by_actor) {
    if (!e.input || !e.net_id || channel < e.input + kInputChannels) continue;
    const uint32_t off = channel - e.input - kInputChannels;
    if (off >= kInputChannelCount * kInputChannelSize || off % kInputChannelSize) continue;
    index = int(off / kInputChannelSize);
    return e.net_id;
  }
  return 0;
}

uint32_t HostEnemyOfInput(uint32_t input) {
  if (!input) return 0;
  std::lock_guard lock(g_ws.mutex);
  for (const auto& [actor, e] : g_ws.local_by_actor) {
    if (e.input == input && e.net_id) return e.net_id;
  }
  return 0;
}

bool IsPuppetEnemyInput(uint32_t input) {
  if (!input) return false;
  std::lock_guard lock(g_ws.mutex);
  for (const auto& [actor, e] : g_ws.local_by_actor) {
    if (e.input == input && e.net_id) return true;
  }
  return false;
}

uint32_t PuppetInputOf(uint32_t net_id) {
  std::lock_guard lock(g_ws.mutex);
  const auto it = g_ws.remote_by_id.find(net_id);
  if (it == g_ws.remote_by_id.end() || !it->second.bound_actor) return 0;
  const auto e = g_ws.local_by_actor.find(it->second.bound_actor);
  return e == g_ws.local_by_actor.end() ? 0 : e->second.input;
}

bool IsPuppetEnemyChannel(uint32_t channel) {
  std::lock_guard lock(g_ws.mutex);
  for (const auto& [actor, e] : g_ws.local_by_actor) {
    if (!e.input || !e.net_id || channel < e.input + kInputChannels) continue;
    if (channel - e.input - kInputChannels < kInputChannelCount * kInputChannelSize) return true;
  }
  return false;
}

uint32_t PuppetChannelOf(uint32_t net_id, int index) {
  if (index < 0 || index >= int(kInputChannelCount)) return 0;
  std::lock_guard lock(g_ws.mutex);
  const auto it = g_ws.remote_by_id.find(net_id);
  if (it == g_ws.remote_by_id.end() || !it->second.bound_actor) return 0;
  const auto e = g_ws.local_by_actor.find(it->second.bound_actor);
  if (e == g_ws.local_by_actor.end() || !e->second.input) return 0;
  return e->second.input + kInputChannels + kInputChannelSize * uint32_t(index);
}

bool InterceptHitpointsChange(uint8_t* base, uint32_t dmg, float delta) {
  if (g_applying_net_hp || !net::Active() || net::IsHost()) return false;
  if (!more_players::InPlay() || more_players::Loading()) return false;
  if (IsBreakable(base, dmg)) return true;

  uint32_t net_id = 0;
  {
    std::lock_guard lock(g_ws.mutex);
    const auto it_a = g_ws.dmg_to_actor.find(dmg);
    if (it_a == g_ws.dmg_to_actor.end()) return false;
    const auto it_e = g_ws.local_by_actor.find(it_a->second);
    if (it_e == g_ws.local_by_actor.end() || it_e->second.net_id == 0) return false;
    net_id = it_e->second.net_id;
  }

  // Only OUR player's hits go to the host. Another player's copy hitting it
  // here (their real hit is sent by their own PC), an enemy or the world:
  // the host decides those; here they change nothing (else double damage).
  if (delta < -1e-4f && !net::HitByNonLocalOnThisPc()) {
    uint8_t msg[13];
    msg[0] = kMsgDamageReq;
    PutLE32(msg + 1, net_id);
    PutF32(msg + 5, delta);
    PutLE32(msg + 9, Epoch());
    SendToHost(msg, sizeof(msg), /*reliable=*/true);
    {
      std::lock_guard lock(g_ws.mutex);
      g_ws.damage_reqs_sent++;
    }
    if (DebugTraceOn()) {
      REXLOG_INFO("OnlineTrace: TX kMsgDamageReq net_id={} delta={:.1f}", net_id, delta);
    }
  }
  return true;
}

void AfterHitpointsChange(uint8_t* base, uint32_t dmg) {
  if (!net::Active() || !net::IsHost() || !more_players::InPlay()) return;
  if (IsBreakable(base, dmg)) return;  // its state, not its HP, decides what broke
  float hp = 0.0f;
  if (!ReadDamageableHP(base, dmg, hp) || hp > 0.0f) return;
  uint32_t net_id = 0, seq = 0, epoch = 0;
  {
    std::lock_guard lock(g_ws.mutex);
    const auto it_a = g_ws.dmg_to_actor.find(dmg);
    if (it_a == g_ws.dmg_to_actor.end()) return;
    const auto it_e = g_ws.local_by_actor.find(it_a->second);
    if (it_e == g_ws.local_by_actor.end() || it_e->second.net_id == 0) return;
    LocalEntity& e = it_e->second;
    if (e.died_sent) return;  // once per death
    e.died_sent = true;
    e.hp = hp;
    net_id = e.net_id;
    seq = g_ws.snapshot_seq;
    epoch = g_ws.epoch;
  }
  uint8_t msg[17];
  msg[0] = kMsgEntityHp;
  PutLE32(msg + 1, net_id);
  PutF32(msg + 5, hp);
  PutLE32(msg + 9, seq);
  PutLE32(msg + 13, epoch);
  BroadcastFromHost(msg, sizeof(msg), /*reliable=*/true);
  if (DebugTraceOn()) REXLOG_INFO("OnlineTrace: TX entity {} died (hp {:.1f})", net_id, hp);
}

void PrepareRemoteEntityPhysics(uint8_t* base, uint32_t physics_behaviour, float dt) {
  if (!net::Active() || net::IsHost() || !more_players::InPlay() || more_players::Loading()) {
    return;
  }
  uint32_t actor = 0;
  if (!ReadU32(base, physics_behaviour + kPhysicsActor, actor) || !actor) return;
  if (IsPlayerActor(actor)) return;

  HostEntityState target;
  {
    std::lock_guard lock(g_ws.mutex);
    const auto it_e = g_ws.local_by_actor.find(actor);
    if (it_e == g_ws.local_by_actor.end() || it_e->second.net_id == 0) return;
    const auto it_h = g_ws.remote_by_id.find(it_e->second.net_id);
    if (it_h == g_ws.remote_by_id.end()) return;
    if (Clock::now() - it_h->second.recv_time > kStaleAfter) return;
    target = it_h->second;
  }

  float cur_pos[3] = {0, 0, 0};
  const bool have_cur = ReadF32(base, physics_behaviour + kPhysicsPosition, cur_pos[0]) &&
                        ReadF32(base, physics_behaviour + kPhysicsPosition + 4, cur_pos[1]) &&
                        ReadF32(base, physics_behaviour + kPhysicsPosition + 8, cur_pos[2]);

  float new_pos[3] = {target.pos[0], target.pos[1], target.pos[2]};
  if (have_cur && GuestEnemyAi()) {
    // The local AI moves it; the host's spot only reins it in past
    // kDriftAllowed (a gentle pull, never its velocity), and a real teleport
    // (past kSnapDistSq) still snaps.
    const float dx = target.pos[0] - cur_pos[0];
    const float dy = target.pos[1] - cur_pos[1];
    const float dz = target.pos[2] - cur_pos[2];
    const float dist_sq = dx * dx + dy * dy + dz * dz;
    if (dist_sq < kSnapDistSq) {
      const float dist = std::sqrt(dist_sq);
      if (dist <= kDriftAllowed) return;
      const float clamped_dt = std::clamp(dt, 0.001f, 0.1f);
      const float excess = (dist - kDriftAllowed) / dist;  // only the part past the allowance
      const float alpha = 1.0f - std::exp(-kDriftRate * clamped_dt);
      new_pos[0] = cur_pos[0] + dx * excess * alpha;
      new_pos[1] = cur_pos[1];
      new_pos[2] = cur_pos[2] + dz * excess * alpha;
      for (int i = 0; i < 3; ++i) WriteF32(base, physics_behaviour + kPhysicsPosition + 4 * i, new_pos[i]);
      std::lock_guard lock(g_ws.mutex);
      g_ws.entity_physics_applied++;
      return;
    }
  } else if (have_cur) {
    const float dx = target.pos[0] - cur_pos[0];
    const float dy = target.pos[1] - cur_pos[1];
    const float dz = target.pos[2] - cur_pos[2];
    const float dist_sq = dx * dx + dy * dy + dz * dz;
    if (dist_sq < kSnapDistSq) {
      const float clamped_dt = std::clamp(dt, 0.001f, 0.1f);
      const float dist = std::sqrt(dist_sq);
      const float adaptive_rate = kBlendRate + std::clamp((dist - 1.5f) * 1.2f, 0.0f, 18.0f);
      const float alpha = 1.0f - std::exp(-adaptive_rate * clamped_dt);
      new_pos[0] = cur_pos[0] + dx * alpha;
      new_pos[1] = (std::fabs(dy) < 0.35f) ? cur_pos[1] : (cur_pos[1] + dy * alpha);
      new_pos[2] = cur_pos[2] + dz * alpha;
    }
  }

  for (int i = 0; i < 3; ++i) {
    WriteF32(base, physics_behaviour + kPhysicsPosition + 4 * i, new_pos[i]);
  }
  WriteF32(base, physics_behaviour + kPhysicsVelocity, target.vel[0]);
  WriteF32(base, physics_behaviour + kPhysicsVelocity + 8, target.vel[1]);
  WriteF32(base, physics_behaviour + kPhysicsStuckTimer, 0.0f);

  std::lock_guard lock(g_ws.mutex);
  g_ws.entity_physics_applied++;
}

void FinishRemoteEntityPhysics(uint8_t* base, uint32_t physics_behaviour) {
  if (!net::Active() || net::IsHost() || !more_players::InPlay() || more_players::Loading()) {
    return;
  }
  uint32_t actor = 0;
  if (!ReadU32(base, physics_behaviour + kPhysicsActor, actor) || !actor) return;
  if (IsPlayerActor(actor)) return;

  if (GuestEnemyAi()) return;  // the local AI turns it to face its own target
  float yaw = 0.0f;
  {
    std::lock_guard lock(g_ws.mutex);
    const auto it_e = g_ws.local_by_actor.find(actor);
    if (it_e == g_ws.local_by_actor.end() || it_e->second.net_id == 0) return;
    const auto it_h = g_ws.remote_by_id.find(it_e->second.net_id);
    if (it_h == g_ws.remote_by_id.end()) return;
    if (Clock::now() - it_h->second.recv_time > kStaleAfter) return;
    yaw = it_h->second.yaw;
  }

  WriteF32(base, physics_behaviour + kPhysicsStuckTimer, 0.0f);
  uint32_t mat = 0;
  if (ReadU32(base, actor + kActorMatrix, mat) && mat) {
    const float s = std::sin(yaw);
    const float c = std::cos(yaw);
    WriteF32(base, mat + 0, c);
    WriteF32(base, mat + 4, 0.0f);
    WriteF32(base, mat + 8, -s);
    WriteF32(base, mat + 32, s);
    WriteF32(base, mat + 36, 0.0f);
    WriteF32(base, mat + 40, c);
  }
}

void TickHostBroadcast(uint8_t* /*base*/) {
  if (!net::Active() || !net::IsHost() || !more_players::InPlay() || more_players::Loading()) {
    return;
  }
  // The frame's enemy AI inputs go out every frame (net/enemy_input.h).
  enemy_input::FlushHost();
  const auto now = Clock::now();
  std::vector<LocalEntity> active;
  uint32_t seq = 0, epoch = 0;
  {
    std::lock_guard lock(g_ws.mutex);
    if (now - g_ws.last_broadcast < std::chrono::milliseconds(1000 / kWorldSendHz)) return;
    g_ws.last_broadcast = now;

    for (auto it = g_ws.local_by_actor.begin(); it != g_ws.local_by_actor.end();) {
      if (now - it->second.last_seen > kStaleAfter) {
        g_ws.dmg_to_actor.erase(it->second.dmg);
        it = g_ws.local_by_actor.erase(it);
      } else {
        if (it->second.has_pos && it->second.net_id != 0) active.push_back(it->second);
        ++it;
      }
    }
    if (active.empty()) return;
    seq = ++g_ws.snapshot_seq;
    epoch = g_ws.epoch;
    g_ws.snapshots_sent++;
  }

  for (size_t offset = 0; offset < active.size(); offset += kMaxEntitiesPerPacket) {
    const size_t count = std::min(kMaxEntitiesPerPacket, active.size() - offset);
    std::vector<uint8_t> pkt(kWorldHeader + count * kEntityWireBytes);
    pkt[0] = kMsgWorldSnapshot;
    pkt[1] = uint8_t(count);
    PutLE32(pkt.data() + 2, seq);
    PutLE32(pkt.data() + 6, epoch);
    for (size_t i = 0; i < count; ++i) {
      const LocalEntity& e = active[offset + i];
      uint8_t* w = pkt.data() + kWorldHeader + i * kEntityWireBytes;
      PutLE32(w + 0, e.net_id);
      PutLE32(w + 4, e.hash);
      PutF32(w + 8, e.pos[0]);
      PutF32(w + 12, e.pos[1]);
      PutF32(w + 16, e.pos[2]);
      PutF32(w + 20, e.vel[0]);
      PutF32(w + 24, e.vel[2]);
      PutF32(w + 28, e.yaw);
      PutF32(w + 32, e.hp);
      w[36] = e.scripted ? 1 : 0;
    }
    BroadcastFromHost(pkt.data(), pkt.size(), /*reliable=*/false);
  }
}

void HandlePacket(const uint8_t* data, size_t size, bool is_host) {
  if (!data || size == 0) return;
  const uint8_t type = data[0];

  if (type == kMsgWorldSnapshot && !is_host) {
    if (size < kWorldHeader) return;
    const size_t count = data[1];
    if (size < kWorldHeader + count * kEntityWireBytes) return;
    const uint32_t seq = GetLE32(data + 2);
    const auto now = Clock::now();
    std::lock_guard lock(g_ws.mutex);
    if (GetLE32(data + 6) != g_ws.epoch) return;
    g_ws.snapshots_recv++;
    for (size_t i = 0; i < count; ++i) {
      const uint8_t* r = data + kWorldHeader + i * kEntityWireBytes;
      const uint32_t net_id = GetLE32(r + 0);
      const uint32_t hash = GetLE32(r + 4);
      const float px = GetF32(r + 8), py = GetF32(r + 12), pz = GetF32(r + 16);
      const float vx = GetF32(r + 20), vz = GetF32(r + 24);
      const float yaw = GetF32(r + 28), hp = GetF32(r + 32);
      if (!net_id || !hash || !std::isfinite(px) || !std::isfinite(py) || !std::isfinite(pz) ||
          !std::isfinite(hp)) {
        continue;
      }
      auto& st = g_ws.remote_by_id[net_id];
      if (st.hash != 0 && !Newer(seq, st.snapshot_seq)) continue;
      st.snapshot_seq = seq;
      st.net_id = net_id;
      st.hash = hash;
      st.scripted = r[36] != 0;
      st.pos[0] = px;
      st.pos[1] = py;
      st.pos[2] = pz;
      st.vel[0] = std::isfinite(vx) ? vx : 0.0f;
      st.vel[1] = std::isfinite(vz) ? vz : 0.0f;
      st.yaw = std::isfinite(yaw) ? yaw : 0.0f;
      // Reliable death can overtake an older snapshot. A newer sample may
      // reflect a legitimate respawn, but an old one cannot resurrect it.
      if (!st.has_death || Newer(seq, st.death_seq)) {
        st.hp = hp;
        st.has_death = hp <= 0.0f;
        if (st.has_death) st.death_seq = seq;
      }
      st.recv_time = now;
    }
    return;
  }

  if (type == kMsgEntityHp && !is_host) {
    if (size < 17) return;
    const uint32_t net_id = GetLE32(data + 1);
    const float hp = GetF32(data + 5);
    if (!net_id || !std::isfinite(hp) || hp > 0.0f) return;
    const uint32_t seq = GetLE32(data + 9);
    std::lock_guard lock(g_ws.mutex);
    const uint32_t epoch = GetLE32(data + 13);
    // A guest can still be loading when a reliable result arrives. Retain
    // results from the announced next area until the game switches areas.
    const bool next = g_ws.next_epoch != 0 && epoch == g_ws.next_epoch;
    if (!next && epoch != g_ws.epoch) return;
    auto& st = (next ? g_ws.next_deaths : g_ws.remote_by_id)[net_id];
    if (st.hash && Newer(st.snapshot_seq, seq)) return;
    st.hp = 0.0f;
    st.death_seq = seq;
    st.has_death = true;  // retain even if identity/position has not arrived yet
    if (DebugTraceOn()) REXLOG_INFO("OnlineTrace: RX entity {} died (hp {:.1f})", net_id, hp);
    return;
  }

  if (type == kMsgDamageReq && is_host) {
    if (size < 13) return;
    const uint32_t net_id = GetLE32(data + 1);
    const float delta = GetF32(data + 5);
    if (!net_id || !std::isfinite(delta) || delta >= 0.0f) return;
    {
      std::lock_guard lock(g_ws.mutex);
      if (GetLE32(data + 9) != g_ws.epoch) return;
      g_ws.pending_damage.push_back({net_id, delta, Clock::now()});
    }
    if (DebugTraceOn()) {
      REXLOG_INFO("OnlineTrace: RX kMsgDamageReq net_id={} delta={:.1f}", net_id, delta);
    }
    return;
  }

  if (type == kMsgPropState && !is_host) {
    if (size < kPropPacketSize) return;
    const uint32_t id = GetLE32(data + 5);
    PropState prop;
    prop.hash = GetLE32(data + 9);
    prop.state = data[25];
    if (!id || !prop.hash || prop.state == 0xFF) return;
    for (int i = 0; i < 3; ++i) {
      prop.pos[i] = GetF32(data + 13 + 4 * i);
      if (!std::isfinite(prop.pos[i])) return;
    }
    std::lock_guard lock(g_ws.mutex);
    const uint32_t epoch = GetLE32(data + 1);
    if (epoch == g_ws.epoch) g_ws.props[id] = prop;
    else if (g_ws.next_epoch != 0 && epoch == g_ws.next_epoch) g_ws.next_props[id] = prop;
    return;
  }

  if (type == kMsgCheatSpawn) {
    if (size < 6) return;
    const int sender_slot = int(data[1]);
    const int player = int(data[2]);
    const int count = int(data[3]);
    const bool knocked_out = data[4] != 0;
    const size_t len = data[5];
    if (len == 0 || 6 + len > size) return;
    if (sender_slot == net::LocalSlot()) return;  // ignore our own relayed spawn
    const std::string tmpl(reinterpret_cast<const char*>(data + 6), len);
    if (is_host) {
      BroadcastFromHost(data, size, /*reliable=*/true);
    }
    REXLOG_INFO("Online: RX cheat spawn '{}' x{} (ko={}) at P{}", tmpl, count, knocked_out,
                player + 1);
    g_applying_net_spawn = true;
    spawn::Request(tmpl, player, count, knocked_out, nullptr, /*as_cheat=*/false);
    g_applying_net_spawn = false;
  }
}

void BroadcastCheatSpawn(const std::string& template_name, int player, int count,
                         bool knocked_out) {
  if (g_applying_net_spawn || !net::Active() || template_name.empty() ||
      template_name.size() > 200) {
    return;
  }
  std::vector<uint8_t> msg(6 + template_name.size());
  msg[0] = kMsgCheatSpawn;
  msg[1] = uint8_t(std::clamp(net::LocalSlot(), 0, kMaxPlayers - 1));
  msg[2] = uint8_t(std::clamp(player, 0, kMaxPlayers - 1));
  msg[3] = uint8_t(std::clamp(count, 1, 20));
  msg[4] = knocked_out ? 1 : 0;
  msg[5] = uint8_t(template_name.size());
  std::memcpy(msg.data() + 6, template_name.data(), template_name.size());
  if (net::IsHost()) {
    BroadcastFromHost(msg.data(), msg.size(), /*reliable=*/true);
  } else {
    SendToHost(msg.data(), msg.size(), /*reliable=*/true);
  }
  REXLOG_INFO("Online: TX cheat spawn '{}' x{} (ko={}) at P{}", template_name, count, knocked_out,
              player + 1);
}

// The `online` console command's enemy lines: every synced enemy/titan seen
// in the last second here, with its id, position and health (tests: double
// damage = the host's health drop vs the hits sent). Called with g_ws.mutex held.
std::string EnemyList() {
  std::string out;
  const auto now = Clock::now();
  for (const auto& [actor, e] : g_ws.local_by_actor) {
    if (now - e.last_seen > std::chrono::seconds(1)) continue;
    out += fmt::format("    enemy {:08X} net_id={} hash={:08X} hp={:.1f} at ({:.1f}, {:.1f}, {:.1f})\n", actor,
                       e.net_id, e.hash, e.hp, e.pos[0], e.pos[1], e.pos[2]);
  }
  return out;
}

std::string DebugStatus() {
  std::lock_guard lock(g_ws.mutex);
  size_t bound = 0;
  for (const auto& [id, hs] : g_ws.remote_by_id) {
    if (hs.bound_actor != 0) ++bound;
  }
  return fmt::format(
      "  world_sync: local={} remote={} bound={} | snap_tx={} snap_rx={} | "
      "dmg_tx={} dmg_applied={} | entity_phys={}\n",
      g_ws.local_by_actor.size(), g_ws.remote_by_id.size(), bound, g_ws.snapshots_sent,
      g_ws.snapshots_recv, g_ws.damage_reqs_sent, g_ws.damage_reqs_applied,
      g_ws.entity_physics_applied) + EnemyList();
}

}  // namespace world_sync
}  // namespace net

// The Breakable class's two game functions (world/breakable_hooks.h: one owner
// for every feature): note each breakable when its protection is applied; a
// guest applies the host's stage BEFORE the prop's own update, the host reads
// the stage its update produced AFTER it.
namespace {
using namespace net::world_sync;
void NoteBreakable(PPCContext&, uint8_t* base, uint32_t prop) { RegisterBreakable(base, prop); }
void GuestStageFirst(PPCContext& ctx, uint8_t* base, uint32_t prop) {
  if (net::Active() && !net::IsHost()) SyncBreakable(ctx, base, prop);
}
void HostStageAfter(PPCContext& ctx, uint8_t* base, uint32_t prop) {
  if (net::IsHost()) SyncBreakable(ctx, base, prop);
}
const breakable_hooks::Register kNoteBreakable(&breakable_hooks::AfterApply, &NoteBreakable);
const breakable_hooks::Register kGuestStage(&breakable_hooks::BeforeUpdate, &GuestStageFirst);
const breakable_hooks::Register kHostStage(&breakable_hooks::AfterUpdate, &HostStageAfter);
}  // namespace
