// =============================================================================
// net/world_sync.h -- Phase 2: host-authoritative enemies, titans & combat
// =============================================================================
//
// WHAT: extends Phase 1's player state sync to cover the shared world:
//   * Enemies & titans (host-authoritative):
//     - Host tracks every active non-player CDamageableBehaviour actor updated
//       each frame (sub_82132F88), identifies each by its Radical Engine name
//       hash (CActor + 8, findings/27 & 69 -- never a guest heap pointer), and
//       streams compact snapshots (~20 Hz, unreliable UDP): position, velocity,
//       facing yaw, and current hitpoints.
//     - Clients suppress local enemy AI (sub_820B8688 in cheats.cpp), smoothly
//       blend enemy/titan physics & facing before CPhysicsBehaviour::Update
//       (sub_8217D0A0), and apply host's authoritative HP changes through
//       __imp__sub_821349E0 so health bars, knockdowns, and deaths stay in sync.
//   * Combat / Damage RPCs (reliable):
//     - When a client hits an enemy or titan locally (sub_821349E0 with delta < 0),
//       the client suppresses the local HP mutation and sends a reliable
//       kMsgDamageReq(entity_hash, delta_hp) to the host.
//     - The host applies the damage authoritatively via __imp__sub_821349E0 and
//       broadcasts the updated HP in the next snapshot.
//   * Player HP & Death Sync:
//     - Each player's owner PC tracks their own HP; remote PCs mirror it via
//       __imp__sub_821349E0 so death animations and 5-second respawn timers
//       trigger together on every screen.
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct PPCContext;

namespace net {

// Protocol message IDs handled by world_sync (dispatched from state_sync.cpp).
constexpr uint8_t kMsgWorldSnapshot = 10;  // Host -> Clients (unreliable @ 20 Hz)
constexpr uint8_t kMsgDamageReq = 11;      // Client -> Host (reliable): hit an enemy/titan
constexpr uint8_t kMsgCheatSpawn = 12;     // Any -> Host -> All (reliable): F5 cheat spawn
// Host -> clients (reliable): entity ID, zero HP, snapshot sequence, area
// epoch. A death can arrive before the corresponding world snapshot.
constexpr uint8_t kMsgEntityHp = 15;
constexpr uint8_t kMsgPropState = 36;  // Host -> guests: native breakable state, findings/72 s.15

namespace world_sync {

// Reset tracked actors and RPCs on session or area changes.
void Reset(uint32_t epoch = 0);
uint32_t Epoch();
uint32_t RegisterScriptedEnemy(uint8_t* base, uint32_t actor, uint32_t host_id);
void ExpectArea(uint32_t epoch);
bool IsBreakable(uint8_t* base, uint32_t damageable);
void SendChangedProps(uint32_t peer);

// Called from cheats/spawn.cpp when a player spawns an enemy/titan/pickup via
// F5 Cheats so every connected PC spawns the same actor(s) too.
// `spot` = where the row's middle went on this PC (the others spawn there).
void BroadcastCheatSpawn(const std::string& template_name, int player, int count, bool knocked_out,
                         const float spot[3]);

// Called from CDamageableBehaviour::Update (sub_82132F88 in cheats.cpp) for
// every active damageable actor each frame (players, enemies, titans).
// On Host: records the actor for the next world snapshot and applies any
// queued client damage requests to it.
// On Client: records the actor's local address/hash and reconciles its HP
// toward the host's authoritative HP via __imp__sub_821349E0.
void OnDamageableUpdate(PPCContext& ctx, uint8_t* base, uint32_t dmg, uint32_t actor);

// Called from sub_821349E0 (CDamageableBehaviour::ChangeHitpoints) in cheats.cpp.
// Returns true if the local HP change should be SUPPRESSED (e.g. a client hit
// an enemy locally and forwarded a kMsgDamageReq to the host instead).
bool InterceptHitpointsChange(uint8_t* base, uint32_t dmg, float delta);

// Called right after a hitpoints change ran (cheats.cpp sub_821349E0): on the
// host, a synced entity whose health just reached 0 -> kMsgEntityHp to all.
void AfterHitpointsChange(uint8_t* base, uint32_t dmg);

// Called from ground_physics.cpp around CPhysicsBehaviour::Update (sub_8217D0A0)
// for non-player actors on clients: smoothly blends enemy/titan positions &
// facing toward the host's interpolated snapshots.
void PrepareRemoteEntityPhysics(uint8_t* base, uint32_t physics_behaviour, float dt);
void FinishRemoteEntityPhysics(uint8_t* base, uint32_t physics_behaviour);
// Guest: this enemy's copy is held up away from the host's (a wall, another
// enemy, a player's body only this PC has there): its next physics update puts
// it at the host's spot instead of walking.
void JumpToHost(uint32_t actor);

// Called once per frame from state_sync::TickNetworkLocked:
// On Host: serializes and broadcasts kMsgWorldSnapshot at ~20 Hz.
void TickHostBroadcast(uint8_t* base);

// Handle incoming kMsgWorldSnapshot (client) or kMsgDamageReq (host).
void HandlePacket(const uint8_t* data, size_t size, bool is_host);

// Host: true if `actor` is an enemy/titan in this PC's synced list (not a
// player's, not a prop) -- an attacker whose hits on a remote player count.
bool IsSyncedEnemy(uint32_t actor);

// online_guest_enemy_ai: enemies run their own AI on guests too (and are
// only reined in when they drift). Never while online_enemy_puppets is on.
bool GuestEnemyAi();
// online_enemy_puppets: guests' enemies are driven by the host's AI inputs.
bool EnemyPuppets();
// online_enemy_states (default): only the host runs enemy AI; guests' enemies
// copy its fight-tree states (net/action_sync.h). Wins over the two above.
bool EnemyStates();
// The net id of a synced entity actor on this PC (host: its id; client: the
// host id it is bound to); 0 = not synced / not bound.
uint32_t NetIdOfActor(uint32_t actor);
// The last net id an actor had here (kept after it left the entity list, e.g.
// a titan a player jacked), and this PC's actor for a net id (0 = none).
uint32_t LastNetIdOf(uint32_t actor);
uint32_t ActorOfNetId(uint32_t net_id);
// The same for breakables: the host's number for the prop this actor is, and
// this PC's actor for it (0 = none; a guest knows only those that changed).
// PropIdOf: is this actor a breakable at all?
bool PropIdOf(uint32_t actor, uint32_t& id);
uint32_t ActorOfProp(uint32_t id);
// What is the same for a breakable on every PC from the start: its name's hash
// and the place it was put at. false = not a (noted) breakable; 0 = none here.
bool PropPlacement(uint32_t actor, uint32_t& hash, float place[3]);
uint32_t ActorOfPlacement(uint32_t hash, const float place[3]);
// This actor stands for that id from now on (session_sync SpawnTitanFor).
void NameTitan(uint32_t actor, uint32_t net_id);
// A PLAYER GOT OFF THIS TITAN (titan_sync.cpp): it is an enemy like any other
// from now on, and every PC must know which of its actors it is. They used to
// find out by name and place, which fails for a titan whose name differs per
// PC (one spawned, taken out of the pocket or out of the save): the host's
// stood around alone, the guest's didn't move ("exists only on this PC"), and
// jacking it again named no titan at all. Host: gives it its number (the one
// it had before, else a new one). Guest: `host_id` as the host said, 0 = the
// one it had. Returns the number, 0 = none known yet.
uint32_t LinkLeftTitan(uint8_t* base, uint32_t actor, uint32_t host_id);
// The living enemies here within `reach` of a place, nearest first.
std::vector<uint32_t> EnemiesNear(const float at[3], float reach);
// Enemies attack on guests' screens (either mode): each PC's enemies hurt
// that PC's own player, the host forwards nothing.
bool GuestEnemiesAttack();

// ENEMY INPUTS (net/enemy_input.cpp). Host: the synced enemy whose input
// object owns this value channel (its net_id, `index` 0-17), 0 = none.
uint32_t HostEnemyOfChannel(uint32_t channel, int& index);
// Host: the synced enemy owning this input object (its net_id), 0 = none.
uint32_t HostEnemyOfInput(uint32_t input);
// Guest: true if this input object is a bound (puppet) enemy's.
bool IsPuppetEnemyInput(uint32_t input);
// Guest: the input object of the enemy bound to net_id, 0 = none.
uint32_t PuppetInputOf(uint32_t net_id);
// Guest: true if this value channel belongs to a bound (puppet) enemy.
bool IsPuppetEnemyChannel(uint32_t channel);
// Guest: the address of channel `index` of the enemy bound to net_id, 0 = none.
uint32_t PuppetChannelOf(uint32_t net_id, int index);

// AN ENEMY THAT IS GONE ON THE HOST IS GONE EVERYWHERE (2026-12-24). The
// original removes a dead enemy from its AI's script (after the fall, the
// flash and the mojo). A guest's enemies run no AI (EnemyStates), so nothing
// removed them: invisible, at 0 health, they still counted in their spawn
// group, and a fight script waiting for "one left" waited forever.
// Host, from the actor removal sub_820B0C58 (players/split_screen.cpp): tells
// the guests, once per entity (not a player's titan, not a level unloading).
constexpr uint8_t kMsgEntityGone = 45;  // Host -> guests (reliable): [1..4] net id, [5..8] epoch (LE)
void HostActorGone(uint8_t* base, uint32_t actor);
// The game is destroying EVERY actor: the level goes away on this PC
// (sub_820B2D10, wrapped in world_sync.cpp). Nothing "went" in the world then.
bool LevelGoesAway();
// Guest, from the same place: our own game removed it; forgotten at once.
void GuestActorGone(uint8_t* base, uint32_t actor);
// Guest, once a frame: remove our copies of them, the game's own way.
void TickGone(PPCContext& ctx, uint8_t* base);
// Guest: did the host's entity with this id go already?
bool Gone(uint32_t net_id);

// Append Phase 2 enemy/titan sync summary to the `online` debug console command.
std::string DebugStatus();
// Console `online props`: the breakables loaded here (stage, health, place).
std::string PropList(uint8_t* base);

// The stun meter over a titan's head is the host's (THE STUN METER,
// world_sync.cpp): around the jacking behaviour's Update; does the host's word
// stand for this one (then nothing here drains it)?
void ShowHostStun(uint8_t* base, uint32_t jacking);
bool StunIsTheHosts(uint8_t* base, uint32_t jacking);
// Host: a guest's damage to an enemy, applied at its next update (hit_sync:
// a reported hit that couldn't be made here).
void QueueDamage(uint32_t net_id, float delta);

}  // namespace world_sync
}  // namespace net
