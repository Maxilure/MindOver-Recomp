// =============================================================================
// net/state_sync.h -- host-authoritative state synchronization (Phase 1)
// =============================================================================
//
// WHAT: online co-op for up to 4 players built on state synchronization rather
// than deterministic lockstep.
//
// AUTHORITY MODEL:
//   * Players (owner-authoritative): each PC simulates its own local player
//     character natively (0 ms local input delay, independent FPS, own camera)
//     and sends timestamped snapshots (up to 60 Hz, unreliable UDP):
//     position, velocity, facing yaw, co-op state, and current gamepad state.
//   * Remote copies replay their owner's fight-tree states. The hooks around
//     CPhysicsBehaviour::Update (sub_8217D0A0) blend their motion toward
//     the owner's interpolated snapshots.
//   * Host (Player 1, slot 0) assigns slots 1..3, relays player snapshots to
//     other clients, and serves as the referee for shared world state (Phase 2).
//
// FLAGS (off by default -- original game untouched):
//   --online_host          host a LAN session on --online_port as Player 1
//   --online_join=<ip>     join a host at <ip>:--online_port as Player 2..4
//   --online_port=37373    UDP port (default 37373)
//   --online_rate=60       player snapshot rate in Hz (10..60, default 60)
// =============================================================================
#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

#include <rex/cvar.h>

struct PPCContext;

REXCVAR_DECLARE(bool, online_host);
REXCVAR_DECLARE(std::string, online_join);
REXCVAR_DECLARE(int32_t, online_port);
REXCVAR_DECLARE(int32_t, online_rate);

namespace net {

constexpr int kMaxPlayers = 4;

// Called once at startup (CrashMomApp::OnPreLaunchModule). Starts hosting or
// connecting if --online_host or --online_join was passed on the command line.
void Install();

// Clean shutdown (sends disconnect notice and closes the socket).
void Shutdown();

// Start / stop sessions at run time (from debug console or F1 Tools menu).
bool StartHost(uint16_t port);
bool StartJoin(std::string_view address, uint16_t port);
// Another PC's player dug in or out (its copy's tree entered the dig's
// 827 / 832 here): for the next 2 s its copy JUMPS to the owner's spot instead
// of walking there. A dig moves the body through the ground (the dig spot's
// teleport on the owner's PC), which the blend can't follow: the copy stayed
// under the ground after the owner came up (2026-12-23 test). Game main thread.
void NoteCopyDig(int slot);
void Leave();

// True while an online session is open (hosting or joining/connected).
bool Active();
bool IsHost();

// Which player slot (0..3) this PC controls locally. 0 on host, 1..3 on client
// once welcomed by the host (-1 while still waiting for Welcome).
int LocalSlot();
// Did state_sync press START for player p's automatic join in the last 0.3 s?
// (Such a START must never open the pause screen: background_input.cpp.)
bool JoinPulsing(int p);
// Player p's PC (another one) has sent nothing for `ms` (gone, frozen or
// crashed: the transport itself drops a peer only after 16 s).
bool SilentFor(int p, int ms);

// Where a REMOTE player's own PC last said their body is (x, y, z); false for
// this PC's player, a slot not connected, or no snapshot yet. Used by the zone
// streaming (players/split_screen.cpp: their copy can't walk into ground this
// PC hasn't loaded, so the owner's spot decides what to load).
bool GetRemoteOwnerPosition(int player, float out[3]);

// Bitmask of currently connected player slots (bit p = slot p connected).
uint32_t ConnectedMask();
// The measured time there and back, in ms (host: the guests' average; 0 = not yet).
double RttMs();

// True if `user` (0..3) should appear as a connected virtual controller to the
// game's XInputGetCapabilities (sub_824742E8) and PlayerAssignment::PresentMask.
bool HasVirtualController(uint32_t user);

// Called from the game's XInputGetState wrapper (sub_824742F0) for each socket
// 0..3. When `user == 0`, also drives the network poll and sends snapshots
// when the local body is not producing them after physics.
//   gamepad_be12: 12-byte big-endian XINPUT_GAMEPAD inside guest memory.
//   xinput_result: in/out X_ERROR_* return code (0 = connected, 1167 = absent).
void FilterControllerState(uint32_t user, uint8_t* gamepad_be12, uint32_t& xinput_result,
                           uint8_t* base);

// Called right BEFORE __imp__sub_8217D0A0 (CPhysicsBehaviour::Update) in
// ground_physics.cpp. Caches `actor -> physics_behaviour` (since Titans do not
// store CPhysicsBehaviour at actor +308 like Crash does, findings/55) and moves
// a remote player's physics position/velocity toward the owner's interpolated
// snapshot so Radical's own ground sweep establishes real ground contact.
void NotePhysicsBehaviour(uint8_t* base, uint32_t physics_behaviour);
uint32_t LookupCachedPhysics(uint8_t* base, uint32_t actor);
void PrepareRemotePhysics(uint8_t* base, uint32_t physics_behaviour, float dt);

// Online menu immunity & transition gating: true when `player` (local or remote)
// currently has an in-game menu (Pause, Save Totem/List, Outfit Chest, Upgrade)
// open, or when ANY connected player in the session is in a menu.
bool IsPlayerInMenu(int player, uint8_t* base);
bool AnyPlayerInMenu(uint8_t* base);

// Called right AFTER __imp__sub_8217D0A0 (CPhysicsBehaviour::Update) in
// ground_physics.cpp. Clears the "floating, stuck" safety timer (+0xDC,
// findings/55) on remote puppets so they never locally auto-respawn, and
// applies the owner's interpolated facing yaw to the world matrix.
void FinishRemotePhysics(uint8_t* base, uint32_t physics_behaviour);

// Called after sub_8217D0A0 (ground_physics.cpp). Records the active local
// body's ground contact and publishes its new snapshot if due. Remote copies
// use that contact answer in sub_82182B18 IsOnGround.
void FinishLocalPhysics(uint8_t* base, uint32_t physics_behaviour, bool on_ground);
int RemoteOnGroundOverride(uint8_t* base, uint32_t physics_behaviour);

// Spin replication (gameplay/game_mods.cpp): Spin is a stick-circle gesture or
// C++ simple-spin hook (HasControlDone360), not a plain XInput button. The owner
// notifies NoteLocalSpin() whenever their Crash starts a spin, and remote PCs
// consume TakeRemoteSpin() / RemoteSpinHolding() so spinning + dizziness sync.
void NoteLocalSpin(int player);
void SetLocalSpinHolding(int player, bool holding);
bool TakeRemoteSpin(int player);
bool RemoteSpinHolding(int player);

// Titan pocket/swap replication (session_sync.cpp, CheckInputEvent: map 6 event
// 37 riding, map 5 event 14 on foot): the owner's game decides (with its 1.25 s cooldown) and NoteLocalPocket
// sends each ACCEPTED swap; a remote puppet's pocket event answers yes only
// through TakeRemotePocket (one per accepted swap), never from its raw RB.
// `event` = 37 (riding: pocket/swap) or 14 (on foot: take it back out).
void NoteLocalPocket(int player, uint8_t event);

bool TakeRemotePocket(int player, uint8_t event);
// Titans by outcome (titan_sync.h): player p's copy is let to hear ONE titan
// press `event` (37 RB riding = pocket, 14 RB on foot = take out) through
// TakeRemotePocket, as a received kMsgPocket did; its own decisions on 0.7 s.
void GrantRemotePress(int player, uint8_t event);
// The replayed titan presses (2026-11-27: B while riding joined RB): index 0-3
// for events 37, 14, 23, 2; -1 = not one of them.
int PocketKind(uint8_t event);
// When the last replayed titan press (RB / riding B) of a remote player arrived.
std::chrono::steady_clock::time_point LastRemoteTitanPress(int player);

// Once per game frame (session_sync::TickFrame): every remote player's body
// here is set to the health their own PC reported (kFlagHasHealth).
void ApplyRemoteHealth(PPCContext& ctx, uint8_t* base);
// ... and their combo meters to the counts their PCs sent (game thread).
void ApplyRemoteCombos(PPCContext& ctx, uint8_t* base);

// ONLINE HITS (gameplay/game_mods.cpp sub_82132FF8, cheats.cpp sub_821349E0).
// One hit message being handled on the game thread: who is involved.
//   remote_hitter_on_enemy: host, another PC's player hit an enemy here;
//   remote_victim: another PC's player (0-3) was hit here, else -1;
//   forward: host, that hit came from an enemy -> its damage goes to the
//   victim's PC (kMsgPlayerHit) when the scope ends.
// --debug_online_trace (state_sync.cpp).
bool DebugTraceOn();

// Is remote player p's copy "ours to drive by actions" right now (action_sync.cpp)?
// On foot / riding on BOTH PCs (co-op state 2 here and in their snapshot), same
// area, no loading / cutscene grace. Takes the network lock: never call with it held.
bool PuppetOnFoot(int p);

class OnlineHitScope {
 public:
  // `by` = the hitting player (0-3), -1 = an enemy / the world.
  OnlineHitScope(bool remote_hitter_on_enemy, int remote_victim, bool forward, int by);
  ~OnlineHitScope();
  OnlineHitScope(const OnlineHitScope&) = delete;
  OnlineHitScope& operator=(const OnlineHitScope&) = delete;
};
// While one of these lives, a hit on another PC's player is only SHOWN here
// (game_mods.cpp): the game's hit routine runs, but takes no health.
class ShownHitScope {
 public:
  ShownHitScope();
  ~ShownHitScope();
  ShownHitScope(const ShownHitScope&) = delete;
  ShownHitScope& operator=(const ShownHitScope&) = delete;
};
bool HitOnlyShown();
bool HitByRemotePlayerOnEnemy();          // inside a scope of that kind
bool HitByLocalOnThisPc();                // inside a scope whose hitter is our player
bool HitByNonLocalOnThisPc();             // inside a scope whose hitter isn't our player
void NoteRemotePlayerDamage(float delta);  // a remote victim's damage (before the "for show" clamp)

// Mask aiming reticle sync (input/mouse_reticle.cpp): the owner records their
// 2D canvas reticle spot (reticle +0x14 / +0x28), and remote PCs apply it to
// that player's CReticleController so their mask looks and shoots where they
// aim while players/reticle_idle.cpp hides remote crosshairs from view.
void SetLocalReticle(int player, float x, float y);
bool GetRemoteReticle(int player, float& out_x, float& out_y);
// Another PC's player's camera (position, forward) as their controls were sent
// with; false = none known. Their stick is meant in it.
bool GetRemoteCamera(int player, float eye[3], float forward[3]);

// Mask entry gate (players/more_players.cpp: sub_82235CB8 and sub_82235978).
// Returns true when `player` is a remote online player whose own PC has NOT
// entered mask state (authoritative coop_state is neither 1=mask nor 3=entering
// mask). Prevents a remote player pressing B near a totem/NPC or off-screen
// from accidentally turning into a mask on another PC while leaving titan
// interactions and mounting completely untouched.
bool BlockRemoteMaskEntry(int player);

// ---------------------------------------------------------------------------
// HOST LINK (2026-11-28, notes/online-coop.md s.16.6 / stage S1): how a GUEST
// hears its host. Any packet from the host = fine. Silent 3 s = "waiting for
// the host" (players/lost_controller.cpp shows the game's question box, the
// game paused here); 15 s = gone (box: "The host isn't responding"); the
// host's goodbye (its Close()) = ended at once. Host / not online = kNone.
enum class HostLink { kNone, kFine, kSilent, kGone, kEnded, kRefused };
// `seconds_left` (may be null): while kSilent, whole seconds until kGone.
HostLink GetHostLink(int* seconds_left = nullptr);
// kRefused: why the host turned us away (version check, session full),
// one English line for the box / banner. Any thread.
std::u16string RefusedReason();

// SESSION RULES the host owns, sent to every guest (kMsgSessionInfo):
//   cheats allowed = setting online_allow_cheats (HOST's value; off = the F5
//     cheat menu refuses on every PC);
//   cheats used = someone in the session used one (each PC then counts as
//     "with cheats": no achievements anywhere, cheats.h CHEAT RULE).
bool CheatsAllowed();
// A cheat was used on THIS PC (cheats.cpp marks its own flag first): tells the
// host, which tells everyone. Any thread.
void NoteCheatsUsed();
bool SessionCheatsUsed();

// THE LOBBY (net/lobby.h): the host removes the guest in `slot` (told with a
// refusal, then dropped like a guest who left).
void HostKickSlot(int slot);
// The network's turn while a level loads (more_players_loading.cpp).
void PollWhileLoading(uint8_t* base);
// ... or for never finishing a level load (loading_sync.h).
void HostKickSlow(int slot);
// The refusal that closed this PC's last session as a guest (the host's
// version check, a full session, a kick, the game already started), once; "" =
// none. The main menu says it (net/online_menu.h). `reason` = its number;
// kRefusedStarted gets the full-screen message.
constexpr int kRefusedStarted = 6;
std::u16string TakeLastRefusal(int* reason = nullptr);

// The port's version line the version check compares (VERSION.txt).
const char* PortVersion();

// One-line / multi-line status string for the debug console (`online` command)
// and ImGui diagnostics.
std::string DebugStatus(uint8_t* base);

}  // namespace net
