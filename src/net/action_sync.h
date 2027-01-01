// =============================================================================
// net/action_sync.h -- ONLINE PLAYERS BY ACTIONS, NOT BUTTONS (2026-11-27)
//
// Before: every PC fed the other players' BUTTONS to its copy of their Crash,
// and each copy decided for itself what those buttons meant (which enemy an
// attack homes on, whether a jump continues, ...). Copies parted ways: attacks
// pointed elsewhere, a copy kept jumping while its owner had died.
//
// Now: the OWNER's PC sends every fight-tree STATE its player's body enters
// (one small reliable message per state: Jump, AttackHeavyAWindup,
// AttackHeavyA, SpinAttack, GetHit..., Dead, ...), and the other PCs put their
// copy into that same state with the game's own "go to node" (sub_820C0DF8,
// what scripts use). The copy then makes NO decisions of its own: its tree's
// decision is switched off (tree +0x9C bit 0x80, the game's own "no decision"
// flag) and any other state change is refused. So:
//   * chains (heavy A -> B -> C, light A -> B -> C) = each step is its own
//     state, sent when the owner takes it;
//   * HELD moves (a heavy windup charged as long as the button is held) = the
//     copy stays in the windup until the owner's next state arrives;
//   * spins (simple-spin presses, repeated spin presses, stick circles that
//     keep spinning) = every ENTRY is sent, a re-entry of the same state too
//     (sequence number), so the copy spins exactly as often.
// Position, facing and health keep coming from the snapshots (state_sync).
// Only while the player is on foot / riding on BOTH PCs, in the same area,
// outside cutscenes (masks, drop-outs and cutscenes keep the old way).
// Found + tested: notes (private) online-coop.md s.11; probe debug/tree_probe.cpp.
// Always on online (the switch online_action_sync was removed 2026-12-18).
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include <rex/cvar.h>


namespace net::action_sync {

constexpr uint8_t kMsgTreeState = 14;  // Owner -> Host -> others (reliable):
// [0] 14, [1] slot, [2] body (0 = character, 1 = titan), [3] how: 0 = sub_820C1578,
//   1 = sub_820C1BB8 (a MASTER tree changing with its slave: a ridden titan's tree
//   carries the rider's tree at +0x98 and moves both at once),
// [4..7] u32 LE sequence (per owner, +1 per state entry), [8..9] u16 LE state node,
// [10..11] u16 LE VARIANT node (tree +0x4C, 0 = none), [12..13] u16 LE EXIT taken (0 = none),
// [14..15] u16 LE second variant (tree +0x50, = the slave's variant; 0 = none).
// Variant + exit (2026-11-27 playtest round 2): a state picks its variant by a
// compiled test of the character's situation (tree +0x2C via sub_820C0ED8): the
// copy, put in "Jump" from wherever it stood, picked the LEDGE jump; the exit's
// own actions (blend time, effects) ran only on the owner (spin effects missing).
// [16..31] THE PLACE the body entered it at: f32 LE yaw, x, y, z.
// (Playtesting showed a guest's attack going another way on the host's screen
// than on their own. Facing and place came with the 30 Hz snapshots, smoothed a little
// behind the owner, while a fight state is put on at once: a copy that hadn't
// finished turning, or was held up by something its owner had walked around,
// began the attack from its old facing or spot, and what an attack throws or
// spreads keeps the direction it began with.)
constexpr size_t kTreeStateSize = 32;

// ENEMIES (online_enemy_states, world_sync.h): host -> guests (reliable):
// [0] 17, [1..4] u32 LE host net id, [5..8] u32 LE sequence (host-wide),
// [9..16] state, variant, exit, second variant (u16 LE each), [17] how (as [3] above).
// [18..21] u32 LE area epoch because entity IDs restart on a transition.
// Guests' enemy AI is off (cheats.cpp sub_820B8688); each enemy copy is put
// into the host's states and makes no decisions (like a player's copy).
constexpr uint8_t kMsgEnemyState = 17;
// [22..37] the place it entered the state at (as [16..31] of kMsgTreeState).
constexpr size_t kEnemyStateSize = 38;
// The facing a copy's fight state began with holds until the snapshots' own
// path has turned that far (they run a little behind it): true = use `yaw`
// (which comes in as the snapshots' facing). Asked by both physics writers.
bool HeldFacing(uint32_t actor, float& yaw);
void OnReceiveEnemy(const uint8_t* data, size_t size);

// --- game thread (fight tree hooks) -----------------------------------------
// After a state change (sub_820C1578): our player's body -> queue a message.
void OnStateEntered(uint32_t tree, uint32_t exit, bool with_slave = false);
// Before a state change: true = a copy we drive refuses it (we didn't ask).
bool BlockStateChange(uint32_t tree);
// Online: a change that needs the rider's tree (+0x98) while none is linked on
// this PC (node type 6, or `master_change` = sub_820C1BB8): true = skip it.
bool MissingRiderLink(uint32_t tree, uint32_t node, bool master_change);

// --- network side (state_sync, under its lock) --------------------------------
// Queue another reliable message in OUR order (mask_sync: a co-op state
// change must reach the others in order with the fight-tree states around it).
void QueueMessage(std::vector<uint8_t> msg);
// Messages waiting to be sent (moved out).
std::vector<std::vector<uint8_t>> TakeOutgoing();
// A message for a remote player's copy.
void OnReceive(const uint8_t* data, size_t size);
// Let player p's copy make its OWN decisions for `ms` (an accepted pocket
// press: the game's pocket / take-out runs through the copy's decision on the
// replayed press, state_sync kMsgPocket). Not driven meanwhile.
void AllowOwnDecisions(int p, int ms);
// Player p's copy got on a titan by a titan step: the owner's titan state is put
// on it at once (action_sync.cpp, A TITAN JUST MOUNTED).
void TitanMounted(int player);
// Let an ENEMY copy (actor) make its own decisions for `ms`: OUR player is
// jacking it (B on foot at the game's jack target). Being jacked is the titan's
// own decision; a copy driven by the host's states made none, so the jack
// started and aborted (2026-11-27 playtest: re-jacking a titan just got off,
// which the host already drives as an enemy again).
void FreeEnemyCopy(uint32_t actor, int ms);
// Connection gone / new session: forget everything.
// Retire both body counters when a remote player leaves a reusable slot.
void Forget(int slot);
void ForgetEnemies(uint32_t epoch);
void Reset();

}  // namespace net::action_sync
