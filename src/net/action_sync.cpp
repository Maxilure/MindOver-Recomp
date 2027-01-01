// =============================================================================
// net/action_sync.cpp -- online players by ACTIONS, not buttons (see the .h).
//
// The fight tree (decompiled 2026-11-27; notes online-coop.md s.11):
//   tree instance: +0x10 actor, **(+0x1C) node array (node N = *(**(tree+0x1C)
//     + 4N), sub_820C0738), +0x48 current STATE node, +0x90 exit the decision
//     picked this frame (-1 none), +0x9C flags byte (bit 0x80 = skip the
//     decision: sub_820C1170 tests it before calling sub_820C10A0)
//   node: +0x1C u16 type (0 state; 3/4/5 exits), +0x1E u16 number
//     (= the Crash.bfig / <titan>.bfig listing number)
//   sub_820C1170 (f1 dt, r3 tree)  = per-frame update: decision -> +0x90
//   sub_820C1578 (r3 tree, r4 node, r5 exit) = CHANGE STATE (the only way in;
//     wrapped in players/more_players.cpp, which calls us)
//   sub_820C0DF8 (r3 tree, r4 node) = "go to node" = what scripts' messages use
//     to force a state (CCharacterFightTreeBehaviour slot 5, message type 1)
// Probe results (offline, save 2, no buttons): forcing 429 AttackHeavyAWindup
// played the whole heavy attack (lunge, cooldown, back to Ground); 109 Jump =
// a real jump through the physics; health is never touched by a state.
// =============================================================================
#include "action_sync.h"
#include "copy_facing.h"

#include <algorithm>
#include <array>
#include <string>
#include <unordered_map>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../guest_memory.h"
#include "../input/prompt_icons.h"
#include "../players/more_players.h"
#include "mask_sync.h"
#include "state_sync.h"
#include "session_sync.h"
#include "world_sync.h"

// (2026-12-18, user: online features are not switches: "it's always on, that's the point
// of online". The flag online_action_sync was removed; this is always on online.)

extern "C" REX_FUNC(__imp__sub_820C1170);  // tree per-frame update (original)
extern "C" REX_FUNC(__imp__sub_820C1578);  // change state (original; our wrapper is in more_players.cpp)
extern "C" REX_FUNC(sub_820C1578);        // ... through that wrapper (it lets our own change through)
extern "C" REX_FUNC(sub_820C1BB8);        // (below)
extern "C" REX_FUNC(__imp__sub_820C0ED8);  // variant picker (original)
extern "C" REX_FUNC(__imp__sub_820C1BB8);  // change state of a master tree + its slave (original)
extern "C" REX_FUNC(__imp__sub_820C1210);  // set a tree's link mode (r3 tree, r4 mode, r5 other tree)

namespace tree_probe {  // debug/tree_probe.cpp (console `tree`)
void BeforeUpdate(PPCContext& ctx, uint8_t* base, uint32_t tree);
void AfterUpdate(uint32_t tree);
}  // namespace tree_probe

namespace net::action_sync {
namespace {

constexpr int kPlayers = 4;
constexpr uint32_t kTreeActor = 0x10, kTreeNodes = 0x1C, kTreeState = 0x48, kTreeExit = 0x90,
                   kTreeFlags = 0x9C;
constexpr uint8_t kNoDecision = 0x80;
constexpr uint32_t kNodeNumber = 0x1E;
constexpr uint32_t kTreeVariant = 0x4C, kTreeVariant2 = 0x50;
// Link mode (+0x94; set by sub_820C1210): 2 = MASTER, its slave tree at +0x98
// (a ridden titan's tree carries the rider's); 3 = a SLAVE (its own update is
// skipped, sub_820C1170): it follows its master and is never driven by us.
constexpr uint32_t kTreeMode = 0x94;
constexpr uint32_t kModeSlave = 3;
// A state message older than this when its copy could first take it was meant
// for another moment (e.g. on foot before the ride): skipped, not applied.
constexpr auto kTooOld = std::chrono::milliseconds(2000);
// These are transitions, so keep short bursts, including two that arrive
// in one poll. Bound catch-up after a stall (findings/72 s.13).
constexpr size_t kMaxPendingStates = 16;
constexpr auto kStateBurstWindow = std::chrono::milliseconds(250);

uint8_t* Guest(uint32_t a) { return rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a); }
uint32_t Read32(uint32_t a) {
  const uint8_t* p = Guest(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Write32(uint32_t a, uint32_t v) {
  uint8_t* p = Guest(a);
  p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}
int NodeNumber(uint32_t node) {
  if (!node || !guest_memory::Readable(node, 0x20)) return -1;
  const uint8_t* p = Guest(node + kNodeNumber);
  return int(p[0] << 8 | p[1]);
}

struct Wanted {        // one state an owner entered
  bool valid = false;
  uint32_t seq = 0;    // owner's counter (re-entries of one state differ)
  int node = 0;
  int variant = 0;     // tree +0x4C node the owner's state picked (0 none)
  int exit = 0;        // exit node the owner took into it (0 none)
  int variant2 = 0;    // tree +0x50 (the slave's variant)
  bool with_slave = false;  // owner changed it through sub_820C1BB8
  uint8_t body = 0;    // 0 character, 1 titan
  float yaw = 0.0f, pos[3] = {};  // where the owner's body entered it
  bool has_place = false;
  std::chrono::steady_clock::time_point received;
};

std::mutex g_mutex;
struct StateBuffer {
  Wanted newest;  // kept after draining for sequence checks and the drive gate
  std::vector<Wanted> pending;  // received in owner's order on the reliable channel
};
// A rider and its titan have separate trees. Neither may consume the other's
// transitions, even when both are run on the same game update.
std::array<std::array<StateBuffer, 2>, kPlayers> g_player_states{};
uint32_t g_local_seq = 0;
std::vector<std::vector<uint8_t>> g_outgoing;
bool g_forcing = false;  // game thread: our own state change is running
uint32_t g_forcing_tree = 0;
int g_forcing_variant = 0;   // the variant picker's answers for that tree meanwhile
int g_forcing_variant2 = 0;
int g_inside_slave_change = 0;  // owner: inside sub_820C1BB8 (its inner sub_820C1578 isn't sent alone)
uint32_t g_refused = 0;   // copy state changes refused (for the trace)
// ENEMIES (host -> guests, online_enemy_states): ordered states per host net id,
// and the sequence last put on each local copy (by actor).
std::unordered_map<uint32_t, StateBuffer> g_enemy_states;
std::unordered_map<uint32_t, uint32_t> g_enemy_applied;
uint32_t g_enemy_seq = 0;
uint32_t g_enemy_epoch = 0;
// RIDER LINKS (2026-11-27 playtest crash): jacking links the rider's tree to
// the titan's (titan = master +0x94 2, slave at +0x98; rider = slave mode 3);
// the game unlinks them when the titan's tree runs out of states (sub_820C20A8
// -> sub_820C2138), which a forced copy never does. Seen per frame: slave
// tree -> its master, and since when it has been a slave.
std::unordered_map<uint32_t, uint32_t> g_master_of;
std::unordered_map<uint32_t, std::chrono::steady_clock::time_point> g_slave_since;
// OWN DECISIONS for a while (pocketing): until then the copy is not driven.
std::array<std::chrono::steady_clock::time_point, kPlayers> g_free_until{};
std::unordered_map<uint32_t, std::chrono::steady_clock::time_point> g_enemy_free_until;  // actor -> until

// THE PLACE (action_sync.h): the facing each copy's last fight state began with.
struct Facing {
  float yaw = 0.0f;
  std::chrono::steady_clock::time_point since{};
  float off = NAN;  // how far the snapshots' facing was from it at the last look
};
std::unordered_map<uint32_t, Facing> g_facing;  // copy's actor -> held facing (g_mutex)
constexpr auto kFacingHeld = std::chrono::milliseconds(300);  // at most (the snapshots' lag is 60-150 ms)
constexpr float kFacingMet = 0.12f;                           // 7 degrees: the snapshots got there
// Farther from its owner's spot than this = held up by something here: it
// jumps there (running copies trail by 0.5 to 1.5 units).
constexpr float kPlaceJump = 3.0f;

void PutF32Le(std::vector<uint8_t>& msg, size_t at, float v) {
  uint32_t u;
  std::memcpy(&u, &v, 4);
  for (int i = 0; i < 4; ++i) msg[at + i] = uint8_t(u >> (8 * i));
}
float F32Le(const uint8_t* p) {
  const uint32_t u = p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24;
  float v;
  std::memcpy(&v, &u, 4);
  return v;
}

bool SeqNewer(uint32_t a, uint32_t b) { return int32_t(a - b) > 0; }

void QueueState(StateBuffer& states, const Wanted& incoming) {
  if (states.newest.valid && !SeqNewer(incoming.seq, states.newest.seq)) return;
  states.newest = incoming;
  auto& pending = states.pending;
  // Retain only a recent tail if the receiver has been unable to drain it.
  while (!pending.empty() &&
         (pending.size() >= kMaxPendingStates || incoming.received - pending.front().received > kStateBurstWindow)) {
    pending.erase(pending.begin());
  }
  pending.push_back(incoming);
}

// Which player's body is `actor`, and is it their titan?
int PlayerOfActor(uint32_t actor, uint8_t& body) {
  if (!actor) return -1;
  for (int p = 0; p < kPlayers; ++p) {
    if (actor == more_players::TitanOfPlayer(p)) { body = 1; return p; }
    if (actor == more_players::CharacterOfPlayer(p)) { body = 0; return p; }
  }
  return -1;
}

int PlayerOfTree(uint32_t tree, uint8_t& body) {
  if (!tree || !guest_memory::Readable(tree, 0xA0)) return -1;
  return PlayerOfActor(Read32(tree + kTreeActor), body);
}

// Do we drive player p's copy right now (this tree being its body `body`)?
// Needs a message for that same body (a titan tree's numbers mean nothing to a
// Crash tree) and state_sync's "on foot on both PCs, same area, no cutscene".
bool IsSlave(uint32_t tree) { return Read32(tree + kTreeMode) == kModeSlave; }

std::array<bool, kPlayers> g_was_driven_trace{};  // trace: driven since the last "not driven" line
std::array<std::chrono::steady_clock::time_point, kPlayers> g_mounted_until{};  // A TITAN JUST MOUNTED (main thread)
bool Free(int p) { return std::chrono::steady_clock::now() < g_free_until[p]; }

bool Driving(int p, uint8_t body) {
  if (!net::Active() || p == net::LocalSlot()) return false;
  if (Free(p)) return false;
  {
    std::lock_guard lock(g_mutex);
    if (!g_player_states[p][body].newest.valid) return false;
  }
  return net::PuppetOnFoot(p);
}

bool Trace() { return net::DebugTraceOn(); }

// During a mask, load or link change, a copy won't run the owner's on-foot
// tree. Retain a current destination without replaying that old path on return.
void KeepLatestPending(int player, uint8_t body) {
  std::lock_guard lock(g_mutex);
  auto& pending = g_player_states[player][body].pending;
  if (pending.size() > 1) pending.erase(pending.begin(), pending.end() - 1);
}

Wanted TakeMaskLeave(int player, std::chrono::steady_clock::time_point now) {
  std::lock_guard lock(g_mutex);
  auto& pending = g_player_states[player][0].pending;
  // A backflip can be followed by an on-foot state in the same poll. Consume
  // through the backflip, keeping any later state for the on-foot tree.
  for (size_t i = pending.size(); i > 0; --i) {
    const Wanted leave = pending[i - 1];
    if (leave.node == 1037 && now - leave.received <= kTooOld) {
      pending.erase(pending.begin(), pending.begin() + i);
      return leave;
    }
  }
  return {};
}

std::vector<Wanted> TakePlayerStates(int player, uint8_t body) {
  std::vector<Wanted> batch;
  std::lock_guard lock(g_mutex);
  batch.swap(g_player_states[player][body].pending);
  return batch;
}

// Something players TALK TO or USE (a villager like Coco: it owns a
// CInteractableBehaviour, vtable 0x8202EA6C) is not an enemy, even though it
// can be hit and so sits in world_sync's entity list. Its fight tree only
// reacts to who stands near it ON THIS PC (idle state 3 -> "noticed" 197 when
// its in-range list +0x20..+0x40 holds someone: villager decision
// sub_82222AE8, which also checks a "Waving" animation): the "!" over its head
// goes away and the player's B shows. 2026-11-28 playtest: the host sent
// Coco's states to the guest like an enemy's, so the HOST walking up to her
// switched her to "noticed" on the guest's screen too ("!" gone, no B for the
// guest), and the guest walking up did nothing there (state 3 forced back).
// Found with `tree actor` + the online trace line "enemy 27 copy put in
// state 197". Each PC now runs such an NPC's tree itself, for its own player.
bool IsUsableNpc(uint32_t actor) {
  return actor && prompt_icons::InteractableOf(Guest(0), actor) != 0;
}

// Guest: is this tree an enemy copy we drive (host net id in `net_id`)? Its
// actor is synced (bound to a host entity), not a player's body, and the host
// has told us a state for it; play is on, no loading / cutscene grace.
bool EnemyDriving(uint32_t tree, uint32_t& net_id) {
  if (!net::Active() || net::IsHost() || !net::world_sync::EnemyStates()) return false;
  if (!more_players::InPlay() || more_players::Loading() || net::session_sync::InTransitionOrCutsceneGrace()) {
    return false;
  }
  if (!tree || !guest_memory::Readable(tree, 0xA0)) return false;
  const uint32_t actor = Read32(tree + kTreeActor);
  uint8_t body = 0;
  if (!actor || PlayerOfActor(actor, body) >= 0) return false;
  if (IsUsableNpc(actor)) return false;  // villagers: this PC decides (IsUsableNpc)
  {
    std::lock_guard lock(g_mutex);
    const auto f = g_enemy_free_until.find(actor);
    if (f != g_enemy_free_until.end()) {
      if (std::chrono::steady_clock::now() < f->second) return false;  // being jacked here
      g_enemy_free_until.erase(f);
    }
  }
  net_id = net::world_sync::NetIdOfActor(actor);
  if (!net_id) return false;
  std::lock_guard lock(g_mutex);
  return g_enemy_states.count(net_id) != 0;
}

std::vector<Wanted> TakeEnemyStates(uint32_t id, uint32_t actor, std::chrono::steady_clock::time_point now) {
  std::vector<Wanted> batch;
  std::lock_guard lock(g_mutex);
  const auto it = g_enemy_states.find(id);
  if (it == g_enemy_states.end()) return batch;
  auto& states = it->second;
  batch.swap(states.pending);
  std::erase_if(batch, [now](const Wanted& w) { return now - w.received > kStateBurstWindow; });
  const auto applied = g_enemy_applied.find(actor);
  // A reloaded copy still needs the last known state even after its burst
  // expired, or when a former copy already consumed the queue.
  if (batch.empty() && (applied == g_enemy_applied.end() || applied->second != states.newest.seq)) {
    batch.push_back(states.newest);
  }
  return batch;
}

// The state, variant, exit and second variant of `tree` into msg[at..at+7].
void PutState(std::vector<uint8_t>& msg, size_t at, uint32_t tree, int node, uint32_t exit) {
  const int variant = std::max(0, NodeNumber(Read32(tree + kTreeVariant)));
  const int exit_number = std::max(0, NodeNumber(exit));
  const int variant2 = std::max(0, NodeNumber(Read32(tree + kTreeVariant2)));
  const int v[4] = {node, variant, exit_number, variant2};
  for (int i = 0; i < 4; ++i) {
    msg[at + 2 * i] = uint8_t(v[i]);
    msg[at + 2 * i + 1] = uint8_t(v[i] >> 8);
  }
}

float ReadF32Be(uint32_t a) {
  const uint32_t u = Read32(a);
  float v;
  std::memcpy(&v, &u, 4);
  return v;
}
void WriteF32Be(uint32_t a, float v) {
  uint32_t u;
  std::memcpy(&u, &v, 4);
  Write32(a, u);
}

// THE PLACE: actor +0x2C -> its world matrix (rows of 4 floats: 0 = right,
// 2 = forward, 3 = position). An owner's body -> msg[at..at+15].
void PutPlace(std::vector<uint8_t>& msg, size_t at, uint32_t actor) {
  float v[4] = {NAN, 0.0f, 0.0f, 0.0f};
  if (actor && guest_memory::Readable(actor + 0x2C, 4)) {
    const uint32_t m = Read32(actor + 0x2C);
    if (m && guest_memory::Readable(m, 64)) {
      const float fx = ReadF32Be(m + 32), fz = ReadF32Be(m + 40);
      if (fx * fx + fz * fz > 1e-6f) v[0] = std::atan2(fx, fz);
      for (int i = 0; i < 3; ++i) v[1 + i] = ReadF32Be(m + 48 + 4 * i);
    }
  }
  for (int i = 0; i < 4; ++i) PutF32Le(msg, at + 4 * i, v[i]);
}

void ReadPlace(const uint8_t* data, Wanted& w) {
  const float v[4] = {F32Le(data), F32Le(data + 4), F32Le(data + 8), F32Le(data + 12)};
  w.has_place = true;
  for (float x : v) w.has_place = w.has_place && std::isfinite(x);
  if (w.has_place) w.yaw = v[0], w.pos[0] = v[1], w.pos[1] = v[2], w.pos[2] = v[3];
}

// Turn a copy the way its owner faced, right before it enters the owner's
// state; one that is held up elsewhere jumps to the spot (`player` -1 = an enemy).
void TakePlace(uint32_t actor, int player, const Wanted& w) {
  if (!w.has_place || !guest_memory::Readable(actor + 0x2C, 4)) return;
  const uint32_t m = Read32(actor + 0x2C);
  if (!m || !guest_memory::Readable(m, 64)) return;
  net::WriteCopyFacing(Guest(0), actor, m, w.yaw);
  {
    std::lock_guard lock(g_mutex);
    if (g_facing.size() > 256) g_facing.clear();  // actors come and go
    g_facing[actor] = {w.yaw, std::chrono::steady_clock::now()};
  }
  const float dx = w.pos[0] - ReadF32Be(m + 48), dy = w.pos[1] - ReadF32Be(m + 52), dz = w.pos[2] - ReadF32Be(m + 56);
  const float off = std::sqrt(dx * dx + dy * dy + dz * dz);
  if (off <= kPlaceJump || std::chrono::steady_clock::now() - w.received > kStateBurstWindow) return;
  if (player >= 0) {
    net::NoteCopyDig(player);  // its next physics update jumps to the owner's spot
  } else {
    net::world_sync::JumpToHost(actor);
  }
  if (Trace()) {
    REXLOG_INFO("OnlineTrace: {} copy is {:.1f} units from where it enters state {}: it jumps there",
                player >= 0 ? "P" + std::to_string(player + 1) : std::string("enemy"), off, w.node);
  }
}

// Put a copy's tree into an owner's state, the game's own way (the owner's
// exit + variants answered to the picker); `who` names it in the trace.
void ForceState(PPCContext& ctx, uint8_t* base, uint32_t tree, const Wanted& w, const std::string& who) {
  const uint32_t nodes = Read32(Read32(tree + kTreeNodes));
  const uint32_t node = Read32(nodes + 4 * uint32_t(w.node));
  const uint32_t exit = w.exit > 0 ? Read32(nodes + 4 * uint32_t(w.exit)) : 0;
  if (NodeNumber(node) != w.node || (w.exit > 0 && NodeNumber(exit) != w.exit)) {
    REXLOG_WARN("Online: {} copy has no node {} / exit {} (state from its owner skipped)", who, w.node, w.exit);
    return;
  }
  // A LINKED change (the owner's tree had its rider/slave tree: a sub-tree node,
  // type 6, or a master change) needs this copy's link too: the game reads the
  // slave tree (+0x98) without a check. Here it may not be linked (yet / any
  // more): skipped, the next state comes. (2026-11-27 guest crash: read of
  // 0x48 in sub_820C1BB8 from our forced change.)
  const uint16_t type = uint16_t(Guest(node + 0x1C)[0] << 8 | Guest(node + 0x1C)[1]);
  const uint32_t slave = Read32(tree + 0x98);
  if ((w.with_slave || type == 6) && (!slave || !guest_memory::Readable(slave, 0xA0))) {
    if (Trace()) REXLOG_INFO("OnlineTrace: {} linked state {} skipped (no rider linked here)", who, w.node);
    return;
  }
  const PPCContext saved = ctx;
  ctx.r3.u64 = tree;
  ctx.r4.u64 = node;
  ctx.r5.u64 = exit;
  g_forcing = true;
  g_forcing_tree = tree;
  g_forcing_variant = w.variant;
  g_forcing_variant2 = w.variant2;
  if (w.with_slave) {
    sub_820C1BB8(ctx, base);  // the owner's way: master + slave together
  } else {
    sub_820C1578(ctx, base);
  }
  g_forcing = false;
  g_forcing_tree = 0;
  ctx = saved;
  if (Trace()) {
    REXLOG_INFO("OnlineTrace: {} copy put in state {} variant {} exit {} (#{}), now {} variant {}", who, w.node,
                w.variant, w.exit, w.seq, NodeNumber(Read32(tree + kTreeState)),
                NodeNumber(Read32(tree + kTreeVariant)));
  }
}

}  // namespace

void OnStateEntered(uint32_t tree, uint32_t exit, bool with_slave) {
  if (!net::Active() || g_forcing) return;
  if (g_inside_slave_change && !with_slave) return;  // the master change sends once, after
  if (IsSlave(tree)) return;  // follows its master: the master's state is sent
  const int local = net::LocalSlot();
  if (local < 0 || !more_players::InPlay()) return;
  uint8_t body = 0;
  const int owner = PlayerOfTree(tree, body);
  if (owner < 0) {
    // HOST: a synced enemy's state goes to the guests (online_enemy_states).
    if (!net::IsHost() || !net::world_sync::EnemyStates() || !guest_memory::Readable(tree, 0xA0)) return;
    if (IsUsableNpc(Read32(tree + kTreeActor))) return;  // villagers: each PC decides
    const uint32_t net_id = net::world_sync::NetIdOfActor(Read32(tree + kTreeActor));
    const int enode = NodeNumber(Read32(tree + kTreeState));
    if (!net_id || enode <= 0) return;
    std::vector<uint8_t> msg(kEnemyStateSize, 0);
    msg[0] = kMsgEnemyState;
    for (int i = 0; i < 4; ++i) msg[1 + i] = uint8_t(net_id >> (8 * i));
    msg[17] = with_slave ? 1 : 0;
    PutState(msg, 9, tree, enode, exit);
    PutPlace(msg, 22, Read32(tree + kTreeActor));
    std::lock_guard lock(g_mutex);
    const uint32_t seq = ++g_enemy_seq;
    for (int i = 0; i < 4; ++i) msg[5 + i] = uint8_t(seq >> (8 * i));
    for (int i = 0; i < 4; ++i) msg[18 + i] = uint8_t(g_enemy_epoch >> (8 * i));
    g_outgoing.push_back(std::move(msg));
    if (Trace()) REXLOG_INFO("OnlineTrace: enemy {} state {} sent (#{})", net_id, enode, seq);
    return;
  }
  if (owner != local) return;
  const int node = NodeNumber(Read32(tree + kTreeState));
  if (node <= 0) return;
  std::vector<uint8_t> msg(kTreeStateSize, 0);
  msg[0] = kMsgTreeState;
  msg[1] = uint8_t(local);
  msg[2] = body;
  msg[3] = with_slave ? 1 : 0;
  std::lock_guard lock(g_mutex);
  const uint32_t seq = ++g_local_seq;
  for (int i = 0; i < 4; ++i) msg[4 + i] = uint8_t(seq >> (8 * i));
  const int variant = std::max(0, NodeNumber(Read32(tree + kTreeVariant)));
  const int exit_number = std::max(0, NodeNumber(exit));
  msg[8] = uint8_t(node);
  msg[9] = uint8_t(node >> 8);
  msg[10] = uint8_t(variant);
  msg[11] = uint8_t(variant >> 8);
  msg[12] = uint8_t(exit_number);
  msg[13] = uint8_t(exit_number >> 8);
  const int variant2 = std::max(0, NodeNumber(Read32(tree + kTreeVariant2)));
  msg[14] = uint8_t(variant2);
  msg[15] = uint8_t(variant2 >> 8);
  PutPlace(msg, 16, Read32(tree + kTreeActor));
  g_outgoing.push_back(std::move(msg));
  if (Trace()) {
    REXLOG_INFO("OnlineTrace: P{} {} state {} variant {} exit {} sent (#{})", local + 1,
                body ? "titan" : "body", node, variant, exit_number, seq);
  }
}

// A RIDER LINK THAT ISN'T THERE (2026-12-18, guest crash, reproduced every
// time: save 10, the host's player 1 on a Ratcicle moved far by a console goto,
// fell into the ice pit and died while riding). A master change (sub_820C1BB8,
// or sub_820C1578 with a node of type 6 = "with the rider's tree") uses the
// slave tree at +0x98 without a check. On the host the titan's eject went the
// original way. On the guest the titan's copy was still in the ridden state it
// was last given (139), its rider's copy had already turned into a mask, the
// link was empty, and a message to the titan took a type-6 exit: read of 0x48
// in sub_820C1BB8 = the game ended. The original never reaches such a change
// with no rider. Online only: such a change is skipped (the owner's next state
// follows); offline untouched.
bool MissingRiderLink(uint32_t tree, uint32_t node, bool master_change) {
  if (!net::Active() || !tree || !guest_memory::Readable(tree, 0xA0)) return false;
  if (!master_change) {
    if (!node || !guest_memory::Readable(node, 0x20)) return false;
    const uint16_t type = uint16_t(Guest(node + 0x1C)[0] << 8 | Guest(node + 0x1C)[1]);
    if (type != 6) return false;
  }
  const uint32_t slave = Read32(tree + 0x98);
  if (slave && guest_memory::Readable(slave, 0xA0)) return false;
  static int told = 0;
  if (told < 20) {
    ++told;
    REXLOG_WARN("Online: tree {:08X} (actor {:08X}) asked for a change with its rider's tree, but no rider is "
                "linked here: skipped (the owner's next state follows)", tree, Read32(tree + kTreeActor));
  }
  return true;
}

bool BlockStateChange(uint32_t tree) {
  if (g_forcing) return false;
  uint8_t body = 0;
  const int p = PlayerOfTree(tree, body);
  if (p < 0) {
    // Enemy copies: their DECISIONS are off (the update below), but changes
    // that come from messages are let through: a player's JACK links the
    // titan's tree to the rider's by message (sub_8212EF40 type 1), and the
    // first version refused it here -> on the other PC the titan was never
    // jacked and session_sync's repair spawned a second one to mount (the
    // "fake titan", 2026-11-27 playtest). A local hit's stagger may show for a
    // moment; the host's next state follows.
    return false;
  }
  if (IsSlave(tree) || !Driving(p, body)) return false;
  if (Read32(tree + kTreeState) == 0) return false;  // the tree's own start-up: let it set up
  ++g_refused;
  if (Trace() && (g_refused & 63) == 1) {
    REXLOG_INFO("OnlineTrace: P{} copy's own state change refused ({} so far)", p + 1, g_refused);
  }
  return true;
}

bool HeldFacing(uint32_t actor, float& yaw) {
  std::lock_guard lock(g_mutex);
  const auto it = g_facing.find(actor);
  if (it == g_facing.end()) return false;
  // Held until the snapshots have caught up with the moment the state began:
  // they reach that facing, step over it, or already move away from it.
  // (2026-12-24, findings/72 s.27: only "reach it, within 7 degrees" was asked.
  // Crash turns 15 degrees a frame, so a player who hit WHILE turning round was
  // stepped over: the copy kept the half-way facing for the whole 300 ms, which
  // is most of a hit. Every half turn, no quarter turn: "some directions".)
  const float off = std::remainder(yaw - it->second.yaw, 6.2831853f);
  const float before = it->second.off;
  const bool stepped_over = std::isfinite(before) && (off < 0.0f) != (before < 0.0f) &&
                            std::fabs(off) + std::fabs(before) < 3.1415927f;
  const bool moving_away = std::isfinite(before) && std::fabs(off) > std::fabs(before) + 0.02f;
  if (std::fabs(off) < kFacingMet || stepped_over || moving_away ||
      std::chrono::steady_clock::now() - it->second.since > kFacingHeld) {
    g_facing.erase(it);
    return false;
  }
  it->second.off = off;
  yaw = it->second.yaw;
  return true;
}

void FreeEnemyCopy(uint32_t actor, int ms) {
  if (!actor) return;
  std::lock_guard lock(g_mutex);
  g_enemy_free_until[actor] = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
}

void AllowOwnDecisions(int p, int ms) {
  if (p < 0 || p >= kPlayers) return;
  std::lock_guard lock(g_mutex);
  // Extends, never shortens: a titan press's hold (1.2 s) must outlast the
  // shorter window its answer opens a frame later (titan_sync.h).
  g_free_until[p] = std::max(g_free_until[p], std::chrono::steady_clock::now() + std::chrono::milliseconds(ms));
}

void QueueMessage(std::vector<uint8_t> msg) {
  std::lock_guard lock(g_mutex);
  g_outgoing.push_back(std::move(msg));
}

std::vector<std::vector<uint8_t>> TakeOutgoing() {
  std::lock_guard lock(g_mutex);
  std::vector<std::vector<uint8_t>> out;
  out.swap(g_outgoing);
  return out;
}

void OnReceive(const uint8_t* data, size_t size) {
  if (size < kTreeStateSize) return;
  const int p = data[1];
  if (p >= kPlayers || data[2] >= 2) return;
  uint32_t seq = 0;
  for (int i = 0; i < 4; ++i) seq |= uint32_t(data[4 + i]) << (8 * i);
  Wanted in;
  in.valid = true;
  in.seq = seq;
  in.node = data[8] | data[9] << 8;
  in.variant = data[10] | data[11] << 8;
  in.exit = data[12] | data[13] << 8;
  in.body = data[2];
  in.with_slave = data[3] == 1;
  in.variant2 = data[14] | data[15] << 8;
  ReadPlace(data + 16, in);
  in.received = std::chrono::steady_clock::now();
  std::lock_guard lock(g_mutex);
  QueueState(g_player_states[p][in.body], in);
}

void OnReceiveEnemy(const uint8_t* data, size_t size) {
  if (size < kEnemyStateSize) return;
  uint32_t net_id = 0, seq = 0, epoch = 0;
  for (int i = 0; i < 4; ++i) {
    net_id |= uint32_t(data[1 + i]) << (8 * i);
    seq |= uint32_t(data[5 + i]) << (8 * i);
    epoch |= uint32_t(data[18 + i]) << (8 * i);
  }
  if (!net_id) return;
  Wanted in;
  in.valid = true;
  in.seq = seq;
  in.node = data[9] | data[10] << 8;
  in.variant = data[11] | data[12] << 8;
  in.exit = data[13] | data[14] << 8;
  in.variant2 = data[15] | data[16] << 8;
  ReadPlace(data + 22, in);
  in.with_slave = data[17] == 1;
  in.received = std::chrono::steady_clock::now();
  std::lock_guard lock(g_mutex);
  if (epoch != g_enemy_epoch) return;
  QueueState(g_enemy_states[net_id], in);
}

void Forget(int slot) {
  if (slot < 0 || slot >= kPlayers) return;
  std::lock_guard lock(g_mutex);
  // Retire the old guest's sequence and any queued transitions together.
  g_player_states[slot] = {};
  g_free_until[slot] = {};
  g_was_driven_trace[slot] = false;
}

void TitanMounted(int player) {
  if (player >= 0 && player < kPlayers) {
    g_mounted_until[size_t(player)] = std::chrono::steady_clock::now() + std::chrono::seconds(4);
  }
}

void ForgetEnemies(uint32_t epoch) {
  std::lock_guard lock(g_mutex);
  g_enemy_epoch = epoch;
  g_enemy_states.clear();
  g_enemy_applied.clear();
  g_enemy_free_until.clear();
  g_facing.clear();
  std::erase_if(g_outgoing, [](const auto& msg) { return !msg.empty() && msg[0] == kMsgEnemyState; });
}

void Reset() {
  std::lock_guard lock(g_mutex);
  g_player_states = {};
  g_enemy_states.clear();
  g_enemy_applied.clear();
  g_master_of.clear();
  g_enemy_free_until.clear();
  g_facing.clear();
  g_slave_since.clear();
  g_free_until = {};
  g_outgoing.clear();
}

}  // namespace net::action_sync

// For a driven copy, apply the owner's queued transitions before running the
// regular tree update once, with its own decisions off. Each transition gets
// its native enter/exit actions even if the renderer only sees the final state.
extern "C" REX_FUNC(sub_820C1170) {
  using namespace net::action_sync;
  const uint32_t tree = ctx.r3.u32;
  tree_probe::BeforeUpdate(ctx, base, tree);
  uint8_t body = 0;
  const int p = PlayerOfTree(tree, body);
  // Links seen this frame (see RIDER LINKS).
  const auto now = std::chrono::steady_clock::now();
  if (guest_memory::Readable(tree, 0xA0)) {
    if (Read32(tree + kTreeMode) == 2 && Read32(tree + 0x98)) g_master_of[Read32(tree + 0x98)] = tree;
    if (IsSlave(tree)) {
      g_slave_since.emplace(tree, now);
    } else {
      g_slave_since.erase(tree);
    }
  }
  if (p >= 0 && Free(p)) {
    // Own decisions for a moment (an accepted pocket press): what the owner
    // did meanwhile is not replayed afterwards (the copy did it itself).
    std::lock_guard lock(g_mutex);
    g_player_states[p][body].pending.clear();
  }
  // A copy's rider still linked to its titan here, while its OWNER has sent a
  // state for the rider since (the owner sends a rider's states only when it
  // is free) = the link is over there: unlink here the game's way, then drive.
  // ONLY once the game itself has let go of the titan (TitanOfPlayer 0): cut
  // while the titan still holds its rider, the titan's next message reads the
  // rider through freed state (guest crash, read of 0x34 in sub_820CD6B8 under
  // sub_8212EE90; 2026-11-28 two-PC test). A copy still riding gets off by a
  // titan_sync step (the game's own dismount), not by this.
  if (p >= 0 && body == 0 && IsSlave(tree) && Driving(p, 0) && more_players::TitanOfPlayer(p) == 0) {
    Wanted w;
    {
      std::lock_guard lock(g_mutex);
      const auto& pending = g_player_states[p][0].pending;
      if (!pending.empty()) w = pending.back();
    }
    const auto since = g_slave_since.find(tree);
    if (w.valid && since != g_slave_since.end() && w.received > since->second) {
      {
        std::lock_guard lock(g_mutex);
        auto& pending = g_player_states[p][0].pending;
        // Only the owner's free-rider states belong after this unlink.
        std::erase_if(pending, [&](const Wanted& entry) { return entry.received <= since->second; });
      }
      const auto m = g_master_of.find(tree);
      const PPCContext saved = ctx;
      if (m != g_master_of.end() && guest_memory::Readable(m->second, 0xA0) &&
          Read32(m->second + 0x98) == tree) {
        ctx.r3.u64 = m->second; ctx.r4.u64 = 0; ctx.r5.u64 = 0;
        __imp__sub_820C1210(ctx, base);
      }
      ctx.r3.u64 = tree; ctx.r4.u64 = 0; ctx.r5.u64 = 0;
      __imp__sub_820C1210(ctx, base);
      ctx = saved;
      g_slave_since.erase(tree);
      if (Trace()) REXLOG_INFO("OnlineTrace: P{} copy's rider unlinked from its titan (owner's is free)", p + 1);
    }
  }
  bool drive = p >= 0 && !IsSlave(tree) && Driving(p, body);
  if (p >= 0 && !drive && body == 0 && p != net::LocalSlot() && net::Active() && Trace()) {
    // why a remote player's Crash copy is NOT driven (test trace, 2026-11-27)
    static std::array<int, kPlayers> last_reason{-1, -1, -1, -1};
    bool wanted = false;
    {
      std::lock_guard lock(g_mutex);
      wanted = g_player_states[p][0].newest.valid;
    }
    const int reason = Free(p) ? 1 : IsSlave(tree) ? 2 : !wanted ? 3 : !net::PuppetOnFoot(p) ? 4 : 5;
    if (reason != last_reason[p] || g_was_driven_trace[p]) {
      g_was_driven_trace[p] = false;
      last_reason[p] = reason;
      static const char* names[] = {"", "own decisions window", "linked to a titan (slave)", "no state yet",
                                    "not on foot on both PCs / area / cutscene", "?"};
      REXLOG_INFO("OnlineTrace: P{} copy not driven: {}", p + 1, names[reason]);
    }
  }
  if (p >= 0 && body == 0 && p != net::LocalSlot() && net::Active() && Trace()) {
    static std::array<int, kPlayers> was{-1, -1, -1, -1};
    if (drive && was[p] != 1) REXLOG_INFO("OnlineTrace: P{} copy driven again", p + 1);
    // (The "not driven: <reason>" line above repeats only on a new reason or
    // after being driven; it never knew the latter: every later stop of the
    // same kind went unlogged, 2026-11-28.)
    if (drive) g_was_driven_trace[p] = true;
    was[p] = drive ? 1 : 0;
  }
  uint32_t enemy_id = 0;
  if (p < 0 && !IsSlave(tree) && EnemyDriving(tree, enemy_id)) {
    // Play each recent enter/exit while the tree still represents this
    // enemy, then run its normal update with local decisions disabled.
    drive = true;
    const uint32_t actor = Read32(tree + kTreeActor);
    const auto batch = TakeEnemyStates(enemy_id, actor, now);
    for (const Wanted& ew : batch) {
      if (&ew != &batch.front()) {
        uint32_t current_id = 0;
        if (!EnemyDriving(tree, current_id) || current_id != enemy_id || IsSlave(tree) ||
            Read32(tree + kTreeActor) != actor) break;
      }
      {
        std::lock_guard lock(g_mutex);
        g_enemy_applied[actor] = ew.seq;
      }
      TakePlace(actor, -1, ew);
      ForceState(ctx, base, tree, ew, "enemy " + std::to_string(enemy_id));
    }
  }
  // LEAVING A MASK THE OWNER'S WAY (2026-11-27): a copy that is a mask here isn't
  // driven (not on foot), so its owner's leave state 1037 (B: the backflip) was
  // never replayed and the forced switch popped it out plainly. That one state
  // is put on the copy here, once, while it is fresh; the forced switch in
  // mask_sync waits 0.6 s for it and stays the fallback.
  if (!drive && p >= 0 && body == 0 && p != net::LocalSlot() && net::Active() &&
      net::mask_sync::On() && net::mask_sync::CopyIsMask(p) && !IsSlave(tree)) {
    const Wanted w = TakeMaskLeave(p, now);
    if (w.valid) {
      ForceState(ctx, base, tree, w, "P" + std::to_string(p + 1) + " (leaving the mask)");
    }
  }
  // A TITAN JUST MOUNTED leaves its stun at once (2026-12-31, a guest crash
  // each time the first Ratcicle was jacked). A copy gets on by a titan step, not
  // through the jack's own states, and the stunned state (1632) it was in has an
  // end of its own: some 9 s later the titan DIES, under its rider, and the death
  // calls an enemy's script function (SpawnStuff) on Crash, who has none. As a
  // rule the owner's next titan state comes at once; during a scene no states are
  // taken. So the newest one the owner sent is put on it here, scene or not,
  // once per mount; the copy goes on from there by itself until the scene is over.
  if (!drive && p >= 0 && body == 1 && p != net::LocalSlot() && net::Active() && !IsSlave(tree) &&
      now < g_mounted_until[size_t(p)] && Read32(tree + kTreeMode) == 2 && Read32(tree + 0x98)) {
    Wanted w;
    {
      std::lock_guard lock(g_mutex);
      const auto& pending = g_player_states[p][1].pending;
      if (!pending.empty() && now - pending.back().received < std::chrono::seconds(6)) w = pending.back();
    }
    if (w.valid) {
      g_mounted_until[size_t(p)] = {};
      ForceState(ctx, base, tree, w, "P" + std::to_string(p + 1) + " titan (just mounted)");
    }
  }
  if (!drive && p >= 0 && p != net::LocalSlot()) KeepLatestPending(p, body);
  if (drive && p >= 0) {
    const auto batch = TakePlayerStates(p, body);
    if (batch.size() > 1 && Trace()) {
      REXLOG_INFO("OnlineTrace: P{} body {} replaying {} queued states (#{} through #{})",
                  p + 1, body, batch.size(), batch.front().seq, batch.back().seq);
    }
    for (const Wanted& w : batch) {
      // THE NEWEST ONE OF A TITAN IS NEVER TOO OLD (2026-12-31): nothing came
      // after it, so the titan is still in it over there. A titan jacked while a
      // scene played here is mounted after the scene, seconds later; its state
      // (835, standing with its rider) was skipped, and the copy stayed in the
      // middle of being jacked: it couldn't be moved to its owner's spot, and
      // the game crashed when that state's own time was up (sub_820C13C8, an
      // exit that leads nowhere).
      const bool still_in_it = body == 1 && &w == &batch.back();
      if (now - w.received > kTooOld && !still_in_it) {
        if (Trace()) REXLOG_INFO("OnlineTrace: P{} old state {} (#{}) skipped", p + 1, w.node, w.seq);
        continue;
      }
      // An enter action can change the body or its rider link. The remaining
      // entries belonged to the original tree and must not drive a new one.
      if (&w != &batch.front()) {
        uint8_t current_body = 0;
        if (PlayerOfTree(tree, current_body) != p || current_body != body || IsSlave(tree) || Free(p)) break;
      }
      // A player's mask round trip (enter 995 / mask 999 / leave 1037) is played
      // on the copy by the game's forced switch (net/mask_sync.h), not forced
      // here: the owner sends 995 while still on foot, so a copy got it before
      // its co-op code had any reason to be a mask.
      // EXCEPT leaving a mask (1037) while the copy IS a mask here: that state is the
      // owner's own way out (B: the backflip, variant 1039); the forced switch
      // (sub-state 4) took the copy 999 -> 316 instead = a plain pop-out on the
      // other screens (2026-11-27 playtest). Replayed, the copy flips like its owner;
      // mask_sync's forced switch stays the fallback (net/mask_sync.cpp Follow).
      const bool leave_as_owner = w.node == 1037 && net::mask_sync::CopyIsMask(p);
      if (body == 0 && net::mask_sync::On() && net::mask_sync::IsMaskTransitionNode(w.node) &&
          !leave_as_owner) {
        if (Trace()) REXLOG_INFO("OnlineTrace: P{} mask state {} left to the mask switch", p + 1, w.node);
      } else {
        TakePlace(Read32(tree + kTreeActor), p, w);
        ForceState(ctx, base, tree, w, "P" + std::to_string(p + 1));
      }
    }
  }
  if (drive) {
    // The game's own "no decision this frame" flag + no picked exit.
    uint8_t* flags = Guest(tree + kTreeFlags);
    const uint8_t old = *flags;
    *flags = uint8_t(old | kNoDecision);
    Write32(tree + kTreeExit, uint32_t(-1));
    __imp__sub_820C1170(ctx, base);
    flags = Guest(tree + kTreeFlags);
    *flags = uint8_t((*flags & ~kNoDecision) | (old & kNoDecision));
    Write32(tree + kTreeExit, uint32_t(-1));
  } else {
    __imp__sub_820C1170(ctx, base);
  }
  tree_probe::AfterUpdate(tree);
}

// The variant picker (r3 tree; calls the tree's compiled test +0x2C, answers a
// node number or -1). While we put a copy into its owner's state, the answer is
// the OWNER's variant, not one from the copy's own situation.
extern "C" REX_FUNC(sub_820C0ED8) {
  using namespace net::action_sync;
  // ONLY the call made by the state change itself (sub_820C1578 at 0x820C1680):
  // the new state's enter actions can play high-level states, which ask the
  // picker about ANOTHER bank's nodes through the same tree (sub_8213E700);
  // answering those with our variant crashed (read of 0x1C, 2026-11-27).
  // Same for the master change sub_820C1BB8: its variant (0x820C1D88) and its
  // second variant (+0x50 = the slave's, 0x820C1DB4).
  if (g_forcing && ctx.r3.u32 == g_forcing_tree) {
    int answer = 0;
    bool ours = true;
    if (ctx.lr == 0x820C1684 || ctx.lr == 0x820C1D8C) {
      answer = g_forcing_variant;
    } else if (ctx.lr == 0x820C1DB8) {
      answer = g_forcing_variant2;
    } else {
      ours = false;
    }
    if (ours) {
      ctx.r3.u64 = answer > 0 ? uint32_t(answer) : uint32_t(-1);
      return;
    }
  }
  __imp__sub_820C0ED8(ctx, base);
}

// A MASTER tree's state change with its slave (a ridden titan + its rider).
// Owner: sent once, after (an inner sub_820C1578 call isn't sent on its own).
// Copy we drive: refused unless it's our own forcing.
extern "C" REX_FUNC(sub_820C1BB8) {
  using namespace net::action_sync;
  const uint32_t tree = ctx.r3.u32, exit = ctx.r5.u32;
  if (BlockStateChange(tree)) return;
  if (MissingRiderLink(tree, ctx.r4.u32, /*master_change=*/true)) return;
  ++g_inside_slave_change;
  __imp__sub_820C1BB8(ctx, base);
  --g_inside_slave_change;
  OnStateEntered(tree, exit, /*with_slave=*/true);
}
