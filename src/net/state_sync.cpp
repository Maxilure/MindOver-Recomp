// =============================================================================
// net/state_sync.cpp -- host-authoritative state synchronization (Phase 1)
// =============================================================================
//
// GUEST OFFSETS USED (all verified in docs/findings/22, 26, 29):
//   0x8259B11C              u32[4] ECoOpPlayerState (0=out, 1=mask, 2=in game, 3=entering mask)
//   CActor + 44 (+0x2C)     ptr    4x4 big-endian world matrix:
//                                    row 0 (+0..+12)  = right
//                                    row 1 (+16..+28) = up
//                                    row 2 (+32..+44) = forward
//                                    row 3 (+48..+60) = position (x, y, z)
//   CActor + 308 (+0x134)   ptr    CPhysicsBehaviour (vtable 0x82032FC4):
//                                    +88  ptr to owning CActor
//                                    +104 float[3] velocity (vx, vy, vz)
//                                    +140 float[3] position (x, y, z)
//
// All guest memory accesses go through GuestPtr() + guest_memory::Readable()
// so Windows' 4 KB shift on 0xE0000000+ works identically to Linux.
// =============================================================================
#include "state_sync.h"
#include "../build_version.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../cheats/cheats.h"     // PlayerHealth / SetPlayerHealthFromNetwork
#include "cutscene_sync.h"
#include "talk_sync.h"
#include "achievement_sync.h"
#include "../data/fight_tree.h"  // CurrentFrontEnd: GameRunning vs a real level load
#include "../guest_memory.h"
#include "../input/players.h"
#include "../players/coop_camera.h"
#include "../players/split_screen.h"
#include "../players/more_players.h"
#include "leave_session.h"
#include "lobby.h"
#include "online_menu.h"
#include "session_start.h"
#include "session_sync.h"
#include "transport.h"
#include "steam_api.h"  // optional Steam: Init at boot, Tick every frame
#include "enemy_input.h"
#include "world_sync.h"
#include "wave_sync.h"
#include "objective_sync.h"
#include "progress_sync.h"
#include "loading_sync.h"
#include "hit_sync.h"
#include "orb_sync.h"
#include "platform_sync.h"
#include "trigger_sync.h"
#include "action_sync.h"
#include "copy_facing.h"
#include "mask_sync.h"
#include "titan_sync.h"
#include "../players/lost_controller.h"
#include "aim_sync.h"
#include "../achievements/achievements.h"
#include "../overlay_banner.h"  // ShowNotice: "Player 2 joined the game" cards
#include "../language/texts.h"

REXCVAR_DEFINE_BOOL(online_host, false, "CrashMoM",
                    "Online co-op (state sync): host a LAN session on --online_port as Player 1");
REXCVAR_DEFINE_STRING(online_join, "", "CrashMoM",
                      "Online co-op (state sync): connect to a host IP/hostname on --online_port");
REXCVAR_DEFINE_INT32(online_port, 37373, "CrashMoM", "Online co-op: UDP port (default 37373)")
    .range(1024, 65535);
REXCVAR_DEFINE_INT32(online_rate, 60, "CrashMoM",
                     "Online co-op: player snapshot send rate in Hz (default 60)")
    .range(10, 60);
REXCVAR_DEFINE_BOOL(online_allow_cheats, false, "CrashMoM",
                    "Online co-op: the HOST allows the F5 cheat menu in its sessions (off = refused on every PC)");
REXCVAR_DEFINE_STRING(debug_online_version, "", "CrashMoM",
                      "Online co-op TEST: pretend to be this port version in the version check (\"\" = the real one)");
REXCVAR_DEFINE_BOOL(debug_online_trace, false, "CrashMoM",
                    "Online co-op: log spins, mask state changes, and sync events to the game log");
REXCVAR_DEFINE_BOOL(debug_online_movement, false, "CrashMoM",
                    "Online co-op: log movement snapshots and physics positions for latency tests");

namespace net {
namespace {

using Clock = std::chrono::steady_clock;

// Guest constants (findings/22, 26, 29).
constexpr uint32_t kCoOpStateTable = 0x8259B11C;
constexpr uint32_t kActorMatrix = 44;
constexpr uint32_t kActorPhysics = 308;
constexpr uint32_t kPhysicsVtable = 0x82032FC4;
constexpr uint32_t kPhysicsActor = 88;
constexpr uint32_t kPhysicsVelocity = 104;
constexpr uint32_t kPhysicsPosition = 140;
constexpr uint32_t kPhysicsStuckTimer = 0xDC;  // "floating, stuck" 5 s respawn timer (findings/55)

constexpr uint32_t kXErrorSuccess = 0;
constexpr uint32_t kXErrorNotConnected = 1167;  // ERROR_DEVICE_NOT_CONNECTED

// XInput button bitmasks (in big-endian u16 at gamepad[0..1]).
constexpr uint16_t kBtnStart = 0x0010;
constexpr uint16_t kBtnBack = 0x0020;
constexpr uint16_t kBtnB = 0x2000;

// Protocol message IDs (first byte of payload).
enum MsgType : uint8_t {
  kMsgHello = 1,        // C -> H (reliable): request a slot
  kMsgWelcome = 2,      // H -> C (reliable): [1] slot, [2] connected_mask, [3..6] area epoch
  kMsgRoster = 3,       // H -> C (reliable): [1] connected_mask
  kMsgPlayerState = 4,  // Owner -> H -> others (unreliable @ 30 Hz)
  kMsgPing = 5,         // bidirectional (unreliable @ 1 Hz): [1..8] timestamp_us
  kMsgPong = 6,         // reply to Ping: [1..8] echoed timestamp_us
  kMsgSpin = 7,         // Owner -> H -> others (immediate unreliable): [1] slot
  kMsgPlayerHit = 9,    // Host -> all (reliable): [1] slot [2..5] f32 damage = an enemy's hit on that player
  kMsgPocket = 8,       // Owner -> H -> others (reliable): [1] slot [2] event = one accepted titan pocket press
  // S1 (2026-11-28, notes/online-coop.md s.16): version check + session rules.
  kMsgRefuse = 29,       // H -> C (reliable): [1] reason (RefuseReason) [2] len [3..] host's version
  kMsgSessionInfo = 30,  // H -> C (reliable): [1] bit 0 cheats allowed, bit 1 cheats used
  kMsgCheatsUsed = 31,   // C -> H (reliable): a cheat was used on that PC
};

// Wire layout for kMsgPlayerState (78 bytes):
//   +0  u8       type = kMsgPlayerState
//   +1  u8       slot (0..3)
//   +2  u8       coop_state (0..4)
//   +3  u8       flags (bit 0 = has_actor, bit 1 = riding_titan, bit 2 = spin_pulse,
//                       bit 3 = spin_hold, bit 4 = has_reticle, bit 5 = on_ground)
//   +4  u32      seq
//   +8  f32[3]   pos (x, y, z)
//   +20 f32[3]   vel (vx, vy, vz)
//   +32 f32      yaw (radians, atan2(fwd.x, fwd.z))
//   +36 u8[12]   gamepad (big-endian XINPUT_GAMEPAD)
//   +48 f32[2]   reticle (x, y on 640x480 canvas)
//   +56 s8       level_id (loaded level ID on owner's PC, -1 if not in level)
//   +57 u8       digging_byte (0x8259B124 + slot per-player digging flag)
//   +58 f32      hitpoints of the owner's body (valid with kFlagHasHealth)
//   +62 u16      combo hits of the owner's combo meter (2026-11-28, with kFlag2HasCombo)
//   +78 3 x i16  the owner's camera from their player, 1/256 units (2026-12-24, kFlag2HasCamera)
//   +84 3 x i16  its forward x 32767: what their stick is meant in
//   +64 u8       combo level (the multiplier step, meter +3136)
//   +65 u8       flags2 (bit 0 = has combo)
//   +66 u64      owner snapshot time in steady-clock microseconds (LE)
//   +74 f32      the most hitpoints that body can have = which body it is about
constexpr size_t kPlayerStateWireSize = 90;
constexpr uint8_t kFlag2HasCamera = 1u << 1;
constexpr uint8_t kFlag2HasCombo = 1u << 0;
constexpr int32_t kFrontEndGameRunning = 489;  // Frontend.bfig "GameRunning"
constexpr uint32_t kDiggingFlagTable = 0x8259B124;
constexpr uint8_t kFlagHasActor = 1u << 0;
constexpr uint8_t kFlagRidingTitan = 1u << 1;
constexpr uint8_t kFlagSpinPulse = 1u << 2;
constexpr uint8_t kFlagSpinHold = 1u << 3;
constexpr uint8_t kFlagHasReticle = 1u << 4;
constexpr uint8_t kFlagOnGround = 1u << 5;
constexpr uint8_t kFlagInMenu = 1u << 6;
// HEALTH (2026-11-27): each player's OWN PC decides their health (a hit counts
// where it lands on the victim's screen); every other PC mirrors that number.
// Before, nobody else ever heard it: the attacker saw only a push, while the
// victim lost health on their screen alone.
constexpr uint8_t kFlagHasHealth = 1u << 7;

// THE VERSION CHECK (S1, 2026-11-28). A guest's Hello carries:
//   +0 u8  kMsgHello
//   +1 u16 kProtocolVersion (LE): bump it whenever a message's layout changes
//   +3 u32 code hash (LE): FNV-1a of the game's code in guest memory
//          (0x820B0000-0x824D0000, the recompiled image's code: the SAME disc
//          gives the same bytes; a different disc revision / region doesn't)
//   +7 u8  length, then the port's version line (VERSION.txt)
//   then (protocol 3, the lobby: net/lobby.h) [8] the install's client id,
//          [1] length, the player's name
// The host compares all three and answers kMsgRefuse on any difference (an
// old build's 1-byte Hello = "older version"). Two different builds of the
// same version with the same protocol number play together (by design).
// Version 9 adds "dying" to the mask announcement (findings/72 s.21.3).
// Version 8 adds shared challenge choices, scripted spawn IDs and movie outcomes.
// Version 7 adds area-scoped enemy state and native prop outcomes
// (findings/72 s.15). Version 6 adds the owner's capture timestamp to motion snapshots
// (findings/72 s.14). Version 5 introduced defender-authoritative partner hits.
// Version 11 adds who can join, the player limit and "started" to the lobby
// state, and the friends-of-friends question (lobby.h, findings/72 s.22).
constexpr uint16_t kProtocolVersion = 18;  // 18: the host's tilt of the balancing platforms (platform_sync), a fourth session rule; 17: kMsgTalkSkip names the line; 16: items, story flags and missions are everybody's (progress_sync), warps take everybody (kMsgWarp), scripts' additions with the numbers, stick directions in world space; 15: a left titan's number, the pocketed one's health (titan_sync); 14: one roll per drop, a pickup names its orb (orb_sync); 13: one loading screen (kMsgLoading); 12: level scripts follow the host, enemies removed, spawn rounds; 10: kMsgTalkSkip, only the talker is held; 9: kMsgMask state byte carries "dying"
constexpr uint32_t kCodeStart = 0x820B0000, kCodeEnd = 0x824D0000;
// kRefuseKicked: the host removed this player (net/lobby.h Kick); sent to a
// guest who is IN the session too, and to its later Hellos (by client id).
// kRefuseStarted: the host's game runs already (lobby.h STARTED);
// kRefuseNotFriend / kRefuseNotInvited: who can join (lobby.h CheckAccess).
enum RefuseReason : uint8_t {
  kRefuseFull = 1, kRefuseVersion = 2, kRefuseProtocol = 3, kRefuseDisc = 4, kRefuseKicked = 5,
  kRefuseStarted = kRefusedStarted, kRefuseNotFriend = 7, kRefuseNotInvited = 8,
  kRefuseTooSlow = 9  // a level load the others waited for too long (loading_sync.h)
};

// HOST LINK timings (notes/online-coop.md s.16.6): the transport's own peer
// timeout is 16 s (udp_transport.cpp), so the guest decides first.
constexpr auto kHostSilentAfter = std::chrono::seconds(3);
constexpr auto kHostGoneAfter = std::chrono::seconds(15);

// Interpolation buffer tuning (cubic Hermite + adaptive smooth catch-up).
constexpr int64_t kMotionGapUs = 250000;         // stop interpolating across a paused stream
constexpr int64_t kBaseMotionDelayUs = 8000;    // short buffer for a steady stream
constexpr int64_t kMaxExtraMotionDelayUs = 24000;
constexpr auto kPhysicsSnapshotFallback = std::chrono::milliseconds(100);
constexpr float kCoastSec = 0.025f;             // keep velocity for a short frame or packet gap
constexpr float kMaxExtrapSec = 0.085f;          // fade velocity to zero by the prediction limit
// NoteCopyDig (state_sync.h): until when a copy jumps instead of walking.
std::array<std::chrono::steady_clock::time_point, 4> g_dig_jump_until{};
constexpr float kSnapDistanceSq = 28.0f * 28.0f; // > 28 units: real teleport only (never snaps during titan sprints)
constexpr float kBlendRate = 32.0f;              // follow the target more closely between physics ticks

int64_t MotionUs(Clock::time_point t) {
  return std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count();
}

struct PlayerSnapshot {
  uint32_t seq = 0;
  uint8_t coop_state = 0;
  uint8_t flags = 0;
  int8_t level_id = -1;
  uint8_t digging_byte = 0;
  float hitpoints = 0.0f;      // with kFlagHasHealth
  float max_hitpoints = 0.0f;  // ...
  uint8_t flags2 = 0;
  uint16_t combo_hits = 0;   // with kFlag2HasCombo
  uint8_t combo_level = 0;
  float pos[3] = {0, 0, 0};
  float vel[3] = {0, 0, 0};
  float yaw = 0.0f;
  uint8_t gamepad[12] = {};
  float reticle_x = 320.0f;
  float reticle_y = 240.0f;
  // Their camera (with kFlag2HasCamera): from the player to it in 1/256 units
  // and its forward x 32767. What their stick is meant in.
  int16_t camera_offset[3] = {};
  int16_t camera_forward[3] = {};
  int64_t sample_us = 0;          // owner's clock, never used for receive timeouts
  Clock::time_point recv_time;
};

struct MotionClock {
  int64_t offset_us = 0;  // receiver minus sender clock, including minimum path delay
  int64_t last_arrival_us = 0;
  double jitter_us = 0.0;

  void Observe(int64_t sample, int64_t arrival) {
    const int64_t observed = arrival - sample;
    const int64_t elapsed = arrival - last_arrival_us;
    if (last_arrival_us == 0 || elapsed > kMotionGapUs) {
      offset_us = observed;
      jitter_us = 0.0;
    } else {
      // An early arrival can reduce the offset immediately. Let the floor
      // rise slowly (12 ms per second) so one late poll does not shift time.
      offset_us = std::min(observed, offset_us + elapsed * 12 / 1000);
      const double late = double(std::clamp(observed - offset_us, int64_t(0), int64_t(64000)));
      const double weight = 1.0 - std::exp(-double(elapsed) / 180000.0);
      jitter_us += (late - jitter_us) * weight;
    }
    last_arrival_us = arrival;
  }

  int64_t Target(Clock::time_point now) const {
    const auto extra = std::min(int64_t(jitter_us * 0.75), kMaxExtraMotionDelayUs);
    return MotionUs(now) - offset_us - kBaseMotionDelayUs - extra;
  }
};

struct RemoteSlot {
  // Host only. Hello reserves a slot. LobbyInfo is sent only after Welcome
  // reached the guest, so a one-way connection never earns a join card.
  bool confirmed = false;
  bool connected = false;
  PeerId peer = kInvalidPeer;  // used on host to map slot -> client peer
  uint32_t latest_seq = 0;
  bool has_snapshot = false;
  std::deque<PlayerSnapshot> history;  // newest at back, up to 8 entries
  MotionClock motion_clock;
  uint32_t join_pulse_frames = 0;
  std::chrono::steady_clock::time_point out_since{};  // copy not joined here since (see JoinPulseDue)
  bool copy_out = false;                              // ... and it still isn't
  uint32_t mask_pulse_frames = 0;
  bool pending_spin = false;
  // Titan pocket/swap presses the owner's game accepted, not yet used by the
  // puppet here (TakeRemotePocket). Counted, not a bool: two quick accepted
  // swaps (1.25 s apart) must both happen. Old ones expire (kPocketLifetime).
  // ONLY for our own slot: enemy damage the host saw land on us (kMsgPlayerHit),
  // applied on the game thread by ApplyRemoteHealth.
  float incoming_hit = 0.0f;
  // [0] = riding event 37 (pocket / swap), [1] = on-foot event 14 (take out).
  std::array<int, 4> pending_pockets{};  // by kind: PocketKind() (37 / 14 / 23 / 2)
  std::array<Clock::time_point, 4> pocket_at{};
  bool spin_holding = false;
};

struct SessionState {
  std::recursive_mutex mutex;
  std::unique_ptr<ITransport> transport;
  std::atomic<bool> active{false};
  std::atomic<bool> is_host{false};
  std::atomic<int> local_slot{-1};
  std::atomic<uint32_t> connected_mask{0};
  PeerId host_peer = 1;  // UdpTransport assigns PeerId 1 to the host on clients

  std::array<RemoteSlot, kMaxPlayers> slots{};
  std::array<uint8_t, 12> cached_local_gamepad{};
  // Latch short 1-frame button taps between 30 Hz snapshots so Jump/Attack/B
  // presses at 60+ fps are never dropped between snapshot ticks.
  uint16_t latched_local_buttons = 0;
  bool latched_local_spin = false;
  bool local_spin_holding = false;
  bool local_on_ground = true;
  bool has_local_reticle = false;
  float local_reticle_x = 320.0f;
  float local_reticle_y = 240.0f;
  uint32_t local_seq = 0;
  uint32_t local_join_pulse_frames = 0;
  std::chrono::steady_clock::time_point local_out_since{};

  // HOST LINK (guest only): when the host was last heard, and how it ended.
  Clock::time_point last_host_heard{};
  Clock::time_point last_poll{};  // TickNetworkLocked ran (PollWhileLoading)
  std::atomic<int> host_end{0};  // 0 = not ended, else HostLink (kGone / kEnded / kRefused)
  std::u16string refused_reason;  // under `mutex`
  std::u16string last_refusal;    // the refusal that closed the last session (TakeLastRefusal)
  uint8_t refused_code = 0;       // ... its RefuseReason
  uint8_t last_refusal_code = 0;
  // Session rules (kMsgSessionInfo): the host's values, guests' copy.
  std::atomic<bool> cheats_allowed{false};
  std::atomic<bool> cheats_used{false};
  Clock::time_point last_send_time{};
  Clock::time_point next_send_time{};
  std::chrono::microseconds snapshot_period{};
  Clock::time_point last_local_physics_time{};
  Clock::time_point last_hello_time{};
  Clock::time_point last_ping_time{};
  double rtt_ms = 0.0;
  uint64_t packets_sent = 0;
  uint64_t packets_recv = 0;
  uint64_t remote_physics_applied = 0;
};

SessionState g_net;

// Big-endian guest helpers (safe against unmapped memory).
bool ReadGuestU32(uint8_t* base, uint32_t addr, uint32_t& out) {
  if (!addr || !guest_memory::Readable(addr, 4)) return false;
  const uint8_t* p = GuestPtr(base, addr);
  out = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
  return true;
}

bool ReadGuestF32(uint8_t* base, uint32_t addr, float& out) {
  uint32_t bits = 0;
  if (!ReadGuestU32(base, addr, bits)) return false;
  std::memcpy(&out, &bits, 4);
  return std::isfinite(out);
}

void WriteGuestF32(uint8_t* base, uint32_t addr, float value) {
  if (!addr || !guest_memory::Readable(addr, 4) || !std::isfinite(value)) return;
  uint32_t bits = 0;
  std::memcpy(&bits, &value, 4);
  uint8_t* p = GuestPtr(base, addr);
  p[0] = uint8_t(bits >> 24);
  p[1] = uint8_t(bits >> 16);
  p[2] = uint8_t(bits >> 8);
  p[3] = uint8_t(bits);
}

// Little-endian wire helpers.
void PutLE16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v), p[1] = uint8_t(v >> 8); }
uint16_t GetLE16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
void PutLE32(uint8_t* p, uint32_t v) {
  p[0] = uint8_t(v & 0xFFu);
  p[1] = uint8_t((v >> 8) & 0xFFu);
  p[2] = uint8_t((v >> 16) & 0xFFu);
  p[3] = uint8_t((v >> 24) & 0xFFu);
}
void PutLE64(uint8_t* p, uint64_t v) {
  PutLE32(p, uint32_t(v & 0xFFFFFFFFu));
  PutLE32(p + 4, uint32_t(v >> 32));
}
void PutF32(uint8_t* p, float v) {
  uint32_t bits = 0;
  std::memcpy(&bits, &v, 4);
  PutLE32(p, bits);
}
uint32_t GetLE32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
uint64_t GetLE64(const uint8_t* p) { return uint64_t(GetLE32(p)) | (uint64_t(GetLE32(p + 4)) << 32); }
float GetF32(const uint8_t* p) {
  uint32_t bits = GetLE32(p);
  float v = 0.0f;
  std::memcpy(&v, &bits, 4);
  return v;
}

bool SeqNewer32(uint32_t a, uint32_t b) { return a != b && uint32_t(a - b) < 0x80000000u; }

float LerpAngle(float a, float b, float t) {
  constexpr float kPi = 3.14159265358979323846f;
  float diff = std::fmod(b - a + kPi, 2.0f * kPi);
  if (diff < 0.0f) diff += 2.0f * kPi;
  diff -= kPi;
  return a + diff * t;
}

uint32_t FindPhysicsOf(uint8_t* base, uint32_t actor) {
  if (!actor) return 0;
  uint32_t phys = 0, vtbl = 0, owner = 0;
  if (ReadGuestU32(base, actor + kActorPhysics, phys) && phys &&
      ReadGuestU32(base, phys, vtbl) && vtbl == kPhysicsVtable &&
      ReadGuestU32(base, phys + kPhysicsActor, owner) && owner == actor) {
    return phys;
  }
  // Titans and enemies do NOT store CPhysicsBehaviour at actor +308 like Crash
  // does (findings/55). Fall back to the live actor -> physics map populated by
  // CPhysicsBehaviour::Update (sub_8217D0A0).
  return LookupCachedPhysics(base, actor);
}

uint32_t ReadCoOpState(uint8_t* base, int slot) {
  if (slot < 0 || slot >= kMaxPlayers) return 0;
  uint32_t st = 0;
  ReadGuestU32(base, kCoOpStateTable + uint32_t(slot) * 4, st);
  return st;
}

void SerializePlayerState(uint8_t* out, uint8_t slot, const PlayerSnapshot& snap) {
  out[0] = kMsgPlayerState;
  out[1] = slot;
  out[2] = snap.coop_state;
  out[3] = snap.flags;
  PutLE32(out + 4, snap.seq);
  for (int i = 0; i < 3; ++i) PutF32(out + 8 + 4 * i, snap.pos[i]);
  for (int i = 0; i < 3; ++i) PutF32(out + 20 + 4 * i, snap.vel[i]);
  PutF32(out + 32, snap.yaw);
  std::memcpy(out + 36, snap.gamepad, 12);
  PutF32(out + 48, snap.reticle_x);
  PutF32(out + 52, snap.reticle_y);
  out[56] = uint8_t(snap.level_id);
  out[57] = snap.digging_byte;
  PutF32(out + 58, snap.hitpoints);
  out[62] = uint8_t(snap.combo_hits);
  out[63] = uint8_t(snap.combo_hits >> 8);
  out[64] = snap.combo_level;
  out[65] = snap.flags2;
  PutLE64(out + 66, uint64_t(snap.sample_us));
  PutF32(out + 74, snap.max_hitpoints);
  for (int i = 0; i < 3; ++i) {
    PutLE16(out + 78 + 2 * i, uint16_t(snap.camera_offset[i]));
    PutLE16(out + 84 + 2 * i, uint16_t(snap.camera_forward[i]));
  }
}

bool DeserializePlayerState(const uint8_t* data, size_t size, uint8_t& slot, PlayerSnapshot& out) {
  if (size < kPlayerStateWireSize || data[0] != kMsgPlayerState) return false;
  slot = data[1];
  if (slot >= kMaxPlayers) return false;
  out.coop_state = data[2];
  out.flags = data[3];
  out.seq = GetLE32(data + 4);
  for (int i = 0; i < 3; ++i) {
    out.pos[i] = GetF32(data + 8 + 4 * i);
    out.vel[i] = GetF32(data + 20 + 4 * i);
    if (!std::isfinite(out.pos[i]) || !std::isfinite(out.vel[i])) return false;
  }
  out.yaw = GetF32(data + 32);
  if (!std::isfinite(out.yaw)) out.yaw = 0.0f;
  std::memcpy(out.gamepad, data + 36, 12);
  out.reticle_x = GetF32(data + 48);
  out.reticle_y = GetF32(data + 52);
  if (!std::isfinite(out.reticle_x) || !std::isfinite(out.reticle_y)) {
    out.flags &= ~kFlagHasReticle;
    out.reticle_x = 320.0f;
    out.reticle_y = 240.0f;
  }
  out.level_id = int8_t(data[56]);
  out.digging_byte = data[57];
  out.hitpoints = GetF32(data + 58);
  out.max_hitpoints = GetF32(data + 74);
  if (!std::isfinite(out.hitpoints) || !std::isfinite(out.max_hitpoints)) out.flags &= ~kFlagHasHealth;
  out.combo_hits = uint16_t(data[62] | data[63] << 8);
  out.combo_level = data[64];
  out.flags2 = data[65];
  const uint64_t sample = GetLE64(data + 66);
  // Keep elapsed-time and clock-offset arithmetic in signed range.
  if (sample > uint64_t(INT64_MAX / 4)) return false;
  out.sample_us = int64_t(sample);
  for (int i = 0; i < 3; ++i) {
    out.camera_offset[i] = int16_t(GetLE16(data + 78 + 2 * i));
    out.camera_forward[i] = int16_t(GetLE16(data + 84 + 2 * i));
  }
  return true;
}

// Recompute connected_mask on host and broadcast kMsgRoster to all clients.
// kMsgRoster: [1] connected mask, then (S1) [2] the slot that just LEFT
// (0xFF = none) and [3] how: 1 = said goodbye, 2 = lost connection. Guests
// put up the matching card (an older build's 2-byte roster: no card).
enum RosterHow : uint8_t { kRosterLeft = 1, kRosterLost = 2 };
void HostBroadcastRosterLocked(int left_slot = -1, RosterHow how = kRosterLeft) {
  uint32_t mask = 1u;  // Host is always slot 0.
  for (int s = 1; s < kMaxPlayers; ++s) {
    if (g_net.slots[s].confirmed) mask |= (1u << s);
  }
  g_net.connected_mask = mask;
  uint8_t msg[4] = {kMsgRoster, uint8_t(mask), uint8_t(left_slot < 0 ? 0xFF : left_slot), uint8_t(how)};
  g_net.transport->Broadcast(msg, sizeof(msg), /*reliable=*/true);
}

// The message bar card (achievements.h ShowNotice: shown once a level is
// played) for player `slot` (0-3): "Player 2" / "joined the game".
void PlayerCard(int slot, const char16_t* what) {
  achievements::ShowNotice(trf(tr(u"Player {0}"), {std::u16string(1, char16_t(u'1' + slot))}), tr(what));
}

// Someone in the session used a cheat (kMsgSessionInfo): achievements are
// off on every PC for the rest of it (cheats.cpp AchievementsBlocked asks
// SessionCheatsUsed); the bar says so once.
void SessionCheatCard() {
  achievements::ShowNotice(tr(u"Cheats Enabled"), tr(u"A player used a cheat: no achievements this session"));
}

// Log text of a UTF-16 line (the refusal texts: ASCII in English).
std::string ToUtf8(const std::u16string& t) {
  std::string out;
  for (char16_t c : t) out += c < 0x80 ? char(c) : '?';
  return out;
}

// FNV-1a of the game's code in guest memory (the version check above);
// once, the first time it's asked (the image is loaded long before).
uint32_t CodeHash() {
  static uint32_t hash = 0;
  if (hash) return hash;
  uint8_t* base = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(0);
  if (!guest_memory::Readable(kCodeStart, kCodeEnd - kCodeStart)) return 0;
  uint32_t h = 2166136261u;
  const uint8_t* p = GuestPtr(base, kCodeStart);
  for (uint32_t i = 0; i < kCodeEnd - kCodeStart; ++i) h = (h ^ p[i]) * 16777619u;
  hash = h ? h : 1;
  return hash;
}

void HostSendSessionInfoLocked(PeerId to) {
  const uint8_t flags = uint8_t((g_net.cheats_allowed ? 1 : 0) | (g_net.cheats_used ? 2 : 0));
  uint8_t msg[2] = {kMsgSessionInfo, flags};
  if (to == kInvalidPeer) {
    g_net.transport->Broadcast(msg, sizeof(msg), /*reliable=*/true);
  } else {
    g_net.transport->Send(to, msg, sizeof(msg), /*reliable=*/true);
  }
}

// The host's check of a Hello (VERSION CHECK above): 0 = welcome, else why not.
uint8_t CheckHello(const uint8_t* d, size_t n) {
  if (n < 8) return kRefuseVersion;  // an older build (1-byte Hello)
  const uint16_t protocol = uint16_t(d[1] | d[2] << 8);
  const uint32_t hash = uint32_t(d[3]) | uint32_t(d[4]) << 8 | uint32_t(d[5]) << 16 | uint32_t(d[6]) << 24;
  const size_t len = d[7];
  if (n < 8 + len) return kRefuseVersion;
  const std::string version(reinterpret_cast<const char*>(d + 8), len);
  if (version != PortVersion()) return kRefuseVersion;
  if (protocol != kProtocolVersion) return kRefuseProtocol;
  if (hash != CodeHash()) return kRefuseDisc;
  return 0;
}

std::u16string RefuseText(uint8_t reason, const std::string& host_version) {
  const std::u16string hv(host_version.begin(), host_version.end());  // (ASCII version line)
  const std::u16string ours(PortVersion(), PortVersion() + std::strlen(PortVersion()));
  switch (reason) {
    case kRefuseFull: return tr(u"The session is full.");
    case kRefuseVersion:
      return trf(tr(u"The host plays version {0}, you have {1}. Both need the same version."), {hv, ours});
    case kRefuseProtocol: return tr(u"The host's build talks differently. Update both games to the same build.");
    case kRefuseDisc: return tr(u"The host's game disc is different from yours (another region or revision).");
    // TR: Online: the host removed this player from the session (lobby or game).
    case kRefuseKicked: return tr(u"The host removed you from the session.");
    // TR: Online: this player's PC hadn't loaded the level after two minutes; the others went on (full-screen message).
    case kRefuseTooSlow: return tr(u"Your game took too long to load.");
    // TR: Online: joining a session whose game is already running (full-screen message; nobody can join mid-game).
    case kRefuseStarted: return tr(u"The host has started the session.");
    // TR: Online over Steam: the session only takes the host's friends (or friends of its players).
    case kRefuseNotFriend: return tr(u"This session is for friends only.");
    // TR: Online over Steam: the session only takes players invited through Steam.
    case kRefuseNotInvited: return tr(u"This session is invite only.");
  }
  return tr(u"The host turned the connection down.");
}

int HostFindSlotByPeerLocked(PeerId peer) {
  for (int s = 1; s < kMaxPlayers; ++s) {
    if (g_net.slots[s].connected && g_net.slots[s].peer == peer) return s;
  }
  return -1;
}

void ClearRemoteSlotLocked(int slot) {
  g_net.slots[slot] = RemoteSlot{};
  // These modules cache owners' sequences outside RemoteSlot. Retire them with
  // the old occupant on the host and on each guest (findings/72 s.9).
  action_sync::Forget(slot);
  mask_sync::Forget(slot);
  titan_sync::Forget(slot);
}

void HandlePacketLocked(const PeerEvent& ev, Clock::time_point now) {
  if (ev.type == PeerEvent::Type::kDisconnected) {
    if (g_net.is_host) {
      const int s = HostFindSlotByPeerLocked(ev.peer);
      if (s > 0) {
        REXLOG_INFO("Online: Player {} (peer {}) {}", s + 1, ev.peer,
                    ev.closed_by_peer ? "left the session" : "lost connection (timed out)");
        const bool announced = g_net.slots[s].confirmed;
        ClearRemoteSlotLocked(s);
        lobby::Forget(s);
        if (!announced) return;  // no matching join was shown
        lost_controller::NetworkLeft(s);  // their copy drops out (lost_controller.h ONLINE)
        HostBroadcastRosterLocked(s, ev.closed_by_peer ? kRosterLeft : kRosterLost);
        PlayerCard(s, ev.closed_by_peer ? u"left the game" : u"lost connection");
      }
    } else if (g_net.host_end.load() == 0) {
      // HOST LINK: the host is gone. Our slot is KEPT (every system still asks
      // "which player am I?" until we are back in the menus: net::Leave then);
      // the other players' copies stay where they are meanwhile.
      REXLOG_WARN("Online: {}", ev.closed_by_peer ? "the host ended the session" : "the host timed out");
      g_net.host_end = int(ev.closed_by_peer ? HostLink::kEnded : HostLink::kGone);
    }
    return;
  }

  if (ev.type != PeerEvent::Type::kPacket || !ev.data || ev.size == 0) return;
  g_net.packets_recv++;
  if (!g_net.is_host && ev.peer == g_net.host_peer) g_net.last_host_heard = now;  // HOST LINK
  const uint8_t msg_type = ev.data[0];
  // A STRANGER (no place in the session): only its Hello counts. Since the
  // host's Steam door hears everyone (steam_api.cpp OnSessionRequest), nothing
  // else they send may touch the game.
  if (g_net.is_host && msg_type != kMsgHello && HostFindSlotByPeerLocked(ev.peer) < 0) return;

  switch (msg_type) {
    case kMsgHello: {
      if (!g_net.is_host) break;
      int slot = HostFindSlotByPeerLocked(ev.peer);
      // VERSION CHECK (above): refused = no slot, the guest is told why.
      if (const uint8_t why = slot < 0 ? CheckHello(ev.data, ev.size) : 0; why) {
        const std::string v = PortVersion();
        std::vector<uint8_t> msg = {kMsgRefuse, why, uint8_t(v.size())};
        msg.insert(msg.end(), v.begin(), v.end());
        g_net.transport->Send(ev.peer, msg.data(), msg.size(), /*reliable=*/true);
        static Clock::time_point last_log{};
        if (now - last_log > std::chrono::seconds(5)) {  // (the guest asks 4x a second)
          last_log = now;
          REXLOG_WARN("Online: refused peer {} ({})", ev.peer,
                      why == kRefuseVersion ? "another version" : why == kRefuseProtocol ? "another protocol" : "another disc");
        }
        break;
      }
      // The lobby's part (net/lobby.h): the install's client id and the name.
      uint64_t client_id = 0;
      std::string hello_name;
      {
        const size_t after_version = 8 + size_t(ev.size >= 8 ? ev.data[7] : 0);
        if (ev.size > after_version) {
          lobby::ReadHelloTail(ev.data + after_version, ev.size - after_version, &client_id, &hello_name);
        }
      }
      // THE DOOR, for a newcomer (a guest who has a place just gets its
      // Welcome again): removed by the host? started? full? may they join?
      if (slot < 0) {
        uint8_t why = 0;
        const char* log = "";
        lobby::Door door = lobby::Door::kOpen;
        int taken = 1;
        for (int s = 1; s < kMaxPlayers; ++s) taken += g_net.slots[s].connected ? 1 : 0;
        if (lobby::Refused(client_id)) {
          why = kRefuseKicked, log = "removed by the host this session";
        } else {
          door = lobby::CheckAccess(g_net.transport->PeerSteamId(ev.peer));
          if (door == lobby::Door::kWait) break;  // the guests are asked; the Hello comes again
          if (door == lobby::Door::kStarted) {
            why = kRefuseStarted, log = "the game has started";
          } else if (taken >= lobby::MaxPlayers()) {
            why = kRefuseFull, log = "session full";
          } else if (door == lobby::Door::kNotFriend) {
            why = kRefuseNotFriend, log = "not a friend";
          } else if (door == lobby::Door::kNotInvited) {
            why = kRefuseNotInvited, log = "not invited";
          }
        }
        if (why) {
          uint8_t msg[3] = {kMsgRefuse, why, 0};
          g_net.transport->Send(ev.peer, msg, sizeof(msg), /*reliable=*/true);
          static Clock::time_point last_log{};
          if (now - last_log > std::chrono::seconds(2)) {
            last_log = now;
            REXLOG_INFO("Online: refused peer {} ('{}'): {}", ev.peer, hello_name, log);
          }
          break;
        }
        for (int s = 1; s < kMaxPlayers && slot < 0; ++s) {
          if (!g_net.slots[s].connected) slot = s;
        }
        if (slot < 0) break;  // (taken < limit <= 4: there is one)
      }
      g_net.slots[slot].connected = true;
      g_net.slots[slot].peer = ev.peer;
      g_net.transport->Admit(ev.peer, true);
      lobby::NoteHello(slot, client_id, hello_name);
      // Only the joining guest sees its reservation. Everyone else sees
      // it once the guest answers (findings/31 s.14).
      uint8_t welcome[7] = {kMsgWelcome, uint8_t(slot), uint8_t(g_net.connected_mask | (1u << slot))};
      PutLE32(welcome + 3, world_sync::Epoch());
      g_net.transport->Send(ev.peer, welcome, sizeof(welcome), /*reliable=*/true);
      HostSendSessionInfoLocked(ev.peer);
      REXLOG_INFO("Online: assigned Player {} to peer {} (roster=0x{:X})", slot + 1, ev.peer,
                  g_net.connected_mask.load());
      break;
    }

    case kMsgRefuse: {
      // (A refusal only counts before the welcome, except a KICK: anytime.)
      if (g_net.is_host || ev.size < 3 || g_net.host_end.load()) break;
      if (g_net.local_slot >= 0 && ev.data[1] != kRefuseKicked && ev.data[1] != kRefuseTooSlow) break;
      const size_t len = std::min<size_t>(ev.data[2], ev.size - 3);
      const std::string host_version(reinterpret_cast<const char*>(ev.data + 3), len);
      g_net.refused_reason = RefuseText(ev.data[1], host_version);
      g_net.refused_code = ev.data[1];
      g_net.host_end = int(HostLink::kRefused);
      REXLOG_WARN("Online: the host refused us: {}", ToUtf8(g_net.refused_reason));
      break;
    }

    case kMsgSessionInfo: {
      if (g_net.is_host || ev.size < 2) break;
      g_net.cheats_allowed = (ev.data[1] & 1) != 0;
      const bool used = (ev.data[1] & 2) != 0;
      if (used && !g_net.cheats_used.exchange(true)) SessionCheatCard();
      break;
    }

    case kMsgCheatsUsed: {
      if (!g_net.is_host || HostFindSlotByPeerLocked(ev.peer) < 0) break;
      if (!g_net.cheats_used.exchange(true)) {
        SessionCheatCard();
        HostSendSessionInfoLocked(kInvalidPeer);
      }
      break;
    }

    case kMsgWelcome: {
      if (g_net.is_host || ev.size < 7) break;
      const int assigned = int(ev.data[1]);
      if (assigned < 1 || assigned >= kMaxPlayers) break;
      const uint32_t epoch = GetLE32(ev.data + 3);
      if (g_net.local_slot < 0 && world_sync::Epoch() != epoch) world_sync::Reset(epoch);
      g_net.local_slot = assigned;
      g_net.connected_mask = ev.data[2];
      for (int s = 0; s < kMaxPlayers; ++s) {
        g_net.slots[s].connected = (g_net.connected_mask & (1u << s)) != 0;
      }
      REXLOG_INFO("Online: welcomed by host as Player {} (roster=0x{:X})", assigned + 1,
                  g_net.connected_mask.load());
      break;
    }

    case kMsgRoster: {
      if (g_net.is_host || ev.size < 2) break;
      const uint32_t old_mask = g_net.connected_mask;
      g_net.connected_mask = ev.data[1];
      // Cards (S1): a newcomer joined / someone left (how: the host says).
      if (g_net.local_slot >= 0) {
        for (int s = 0; s < kMaxPlayers; ++s) {
          if (s == g_net.local_slot) continue;
          const bool was = (old_mask >> s) & 1, is = (ev.data[1] >> s) & 1;
          if (!was && is && old_mask) PlayerCard(s, u"joined the game");
          if (was && !is && ev.size >= 4 && ev.data[2] == s) {
            PlayerCard(s, ev.data[3] == kRosterLost ? u"lost connection" : u"left the game");
          }
        }
      }
      for (int s = 0; s < kMaxPlayers; ++s) {
        const bool now_conn = (g_net.connected_mask & (1u << s)) != 0;
        if (!now_conn && g_net.slots[s].connected) {
          ClearRemoteSlotLocked(s);
          lost_controller::NetworkLeft(s);
        } else {
          g_net.slots[s].connected = now_conn;
        }
      }
      REXLOG_INFO("Online: roster updated (0x{:X})", g_net.connected_mask.load());
      break;
    }

    case kMsgPlayerState: {
      uint8_t slot = 0;
      PlayerSnapshot snap;
      if (!DeserializePlayerState(ev.data, ev.size, slot, snap)) break;
      if (int(slot) == g_net.local_slot) break;  // ignore echoed self-state
      RemoteSlot& rs = g_net.slots[slot];
      if (rs.has_snapshot && (!SeqNewer32(snap.seq, rs.latest_seq) ||
                              snap.sample_us <= rs.history.back().sample_us)) break;

      // Host validates sender owns `slot` and relays to all other connected clients.
      if (g_net.is_host) {
        if (slot == 0 || !g_net.slots[slot].connected || g_net.slots[slot].peer != ev.peer) {
          break;
        }
        g_net.transport->Broadcast(ev.data, ev.size, /*reliable=*/false, /*exclude=*/ev.peer);
      }

      rs.connected = true;
      snap.recv_time = now;
      if (REXCVAR_GET(debug_online_movement) && (snap.flags & kFlagHasActor) && snap.coop_state == 2) {
        REXLOG_INFO("Movement: RX {} {} {}", MotionUs(now), slot + 1, snap.seq);
      }
      // PLAYTEST LOGS (2026-11-28): their menu opening / closing, as they say it.
      if (rs.has_snapshot && !rs.history.empty() &&
          ((rs.history.back().flags ^ snap.flags) & kFlagInMenu)) {
        REXLOG_INFO("Online: P{} says their menu is {}", slot + 1, (snap.flags & kFlagInMenu) ? "OPEN" : "closed");
      }
      rs.latest_seq = snap.seq;
      rs.has_snapshot = true;
      // The OLD spin channel (pulse + hold flag -> game_mods TakeButtonSpin /
      // Holding) is off while copies obey their owner's states
      // (action_sync.h): its pulse waited unasked (the driven copy makes no
      // decisions) and fired a SECOND spin once the copy decided again (2026-11-27
      // playtest: simple spinning while walking).
      rs.spin_holding = false;
      if (!rs.history.empty()) {
        const auto& prev = rs.history.back();
        const float dx = snap.pos[0] - prev.pos[0], dy = snap.pos[1] - prev.pos[1],
                    dz = snap.pos[2] - prev.pos[2];
        // A mount, mask or area change starts a new spatial path. So does a
        // teleport or a pause in capture. Keep the owner's clock across them.
        if (prev.level_id != snap.level_id || prev.coop_state != snap.coop_state ||
            ((prev.flags ^ snap.flags) & (kFlagHasActor | kFlagRidingTitan)) ||
            snap.sample_us - prev.sample_us > kMotionGapUs ||
            dx * dx + dy * dy + dz * dz >= kSnapDistanceSq) {
          rs.history.clear();
        }
      }
      rs.history.push_back(snap);
      while (rs.history.size() > 8) rs.history.pop_front();
      break;
    }

    case kMsgPing: {
      if (ev.size < 9) break;
      uint8_t pong[9];
      pong[0] = kMsgPong;
      std::memcpy(pong + 1, ev.data + 1, 8);
      g_net.transport->Send(ev.peer, pong, sizeof(pong), /*reliable=*/false);
      break;
    }

    case kMsgPong: {
      if (ev.size < 9) break;
      const uint64_t sent_us = GetLE64(ev.data + 1);
      const uint64_t now_us = uint64_t(
          std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count());
      if (now_us >= sent_us) {
        const double sample_ms = double(now_us - sent_us) * 0.001;
        g_net.rtt_ms = (g_net.rtt_ms == 0.0) ? sample_ms : (g_net.rtt_ms * 0.8 + sample_ms * 0.2);
      }
      break;
    }

    case kMsgSpin: {
      if (ev.size < 2) break;
      const uint8_t slot = ev.data[1];
      if (slot >= kMaxPlayers || int(slot) == g_net.local_slot) break;
      if (g_net.is_host) {
        if (slot == 0 || !g_net.slots[slot].connected || g_net.slots[slot].peer != ev.peer) break;
        g_net.transport->Broadcast(ev.data, ev.size, /*reliable=*/false, /*exclude=*/ev.peer);
      }
      if (REXCVAR_GET(debug_online_trace)) {
        REXLOG_INFO("OnlineTrace: RX kMsgSpin for P{}", slot + 1);
      }
      break;
    }

    case kMsgPocket: {
      if (ev.size < 3) break;
      const uint8_t slot = ev.data[1];
      if (slot >= kMaxPlayers || int(slot) == g_net.local_slot) break;
      if (PocketKind(ev.data[2]) < 0) break;
      if (g_net.is_host) {
        if (slot == 0 || !g_net.slots[slot].connected || g_net.slots[slot].peer != ev.peer) break;
        g_net.transport->Broadcast(ev.data, ev.size, /*reliable=*/true, /*exclude=*/ev.peer);
      }
      RemoteSlot& rs = g_net.slots[slot];
      const size_t e = size_t(PocketKind(ev.data[2]));
      if (titan_sync::On()) {
        // Titans by outcome (titan_sync.h): the press is a HOLD only: the copy
        // decides for itself meanwhile (no forced states: a pocket keeps rider
        // and titan linked), and hears nothing until the owner's announced
        // result picks its answer (GrantRemotePress).
        rs.pocket_at[e] = now;  // (session_sync's repair keeps out meanwhile)
        action_sync::AllowOwnDecisions(slot, 1200);
        if (REXCVAR_GET(debug_online_trace)) {
          REXLOG_INFO("OnlineTrace: RX titan press hold for P{} (event {})", slot + 1, ev.data[2]);
        }
        break;
      }
      rs.pending_pockets[e] = std::min(rs.pending_pockets[e] + 1, 2);
      rs.pocket_at[e] = now;
      action_sync::AllowOwnDecisions(slot, 700);  // the copy decides the pocket itself (action_sync.h)
      if (REXCVAR_GET(debug_online_trace)) {
        REXLOG_INFO("OnlineTrace: RX kMsgPocket for P{} (event {})", slot + 1, ev.data[2]);
      }
      break;
    }

    case kMsgPlayerHit: {
      if (ev.size < 6) break;
      const uint8_t slot = ev.data[1];
      if (slot >= kMaxPlayers) break;
      if (g_net.is_host) break;  // the host only sends these
      const float dmg = GetF32(ev.data + 2);
      if (int(slot) != g_net.local_slot || !std::isfinite(dmg) || dmg >= 0.0f) break;
      g_net.slots[slot].incoming_hit += std::max(dmg, -1000.0f);
      if (REXCVAR_GET(debug_online_trace)) {
        REXLOG_INFO("OnlineTrace: RX kMsgPlayerHit for P{} ({:.1f})", slot + 1, dmg);
      }
      break;
    }

    case kMsgEnemyInput: {
      if (!g_net.is_host) enemy_input::HandlePacket(ev.data, ev.size);
      break;
    }

    case aim_sync::kMsgAim: {  // an owner's mask aim segment (aim_sync.h)
      if (ev.size < aim_sync::kAimSize) break;
      const uint8_t slot = ev.data[1];
      if (slot >= kMaxPlayers || int(slot) == g_net.local_slot) break;
      if (g_net.is_host) {
        if (slot == 0 || !g_net.slots[slot].connected || g_net.slots[slot].peer != ev.peer) break;
        g_net.transport->Broadcast(ev.data, ev.size, /*reliable=*/false, /*exclude=*/ev.peer);
      }
      aim_sync::OnReceive(ev.data, ev.size);
      break;
    }

    case action_sync::kMsgEnemyState: {  // the host's enemy states (guests only)
      if (g_net.is_host) break;
      action_sync::OnReceiveEnemy(ev.data, ev.size);
      break;
    }

    case mask_sync::kMsgMask: {  // an owner's co-op state change: mask / on foot (mask_sync.h)
      if (ev.size < mask_sync::kMaskSize) break;
      const uint8_t slot = ev.data[1];
      if (slot >= kMaxPlayers || int(slot) == g_net.local_slot) break;
      if (g_net.is_host) {
        if (slot == 0 || !g_net.slots[slot].connected || g_net.slots[slot].peer != ev.peer) break;
        g_net.transport->Broadcast(ev.data, ev.size, /*reliable=*/true, /*exclude=*/ev.peer);
      }
      mask_sync::OnReceive(ev.data, ev.size);
      break;
    }

    case cutscene_sync::kMsgSkipVote: {  // a player's skip vote (cutscene_sync.h)
      if (ev.size < cutscene_sync::kVoteSize) break;
      const uint8_t slot = ev.data[1];
      if (slot >= kMaxPlayers || int(slot) == g_net.local_slot) break;
      if (g_net.is_host) {
        if (slot == 0 || !g_net.slots[slot].connected || g_net.slots[slot].peer != ev.peer) break;
        g_net.transport->Broadcast(ev.data, ev.size, /*reliable=*/true, /*exclude=*/ev.peer);
      }
      cutscene_sync::OnReceive(ev.data, ev.size);
      break;
    }

    case talk_sync::kMsgTalkSkip: {  // a player skipped their conversation (talk_sync.h)
      if (ev.size < talk_sync::kSkipSize) break;
      const uint8_t slot = ev.data[1];
      if (slot >= kMaxPlayers || int(slot) == g_net.local_slot) break;
      if (g_net.is_host) {
        if (slot == 0 || !g_net.slots[slot].connected || g_net.slots[slot].peer != ev.peer) break;
        g_net.transport->Broadcast(ev.data, ev.size, /*reliable=*/true, /*exclude=*/ev.peer);
      }
      talk_sync::OnReceive(ev.data, ev.size);
      break;
    }

    case achievement_sync::kMsgAchievement: {  // a player's PC earned one (achievement_sync.h)
      if (ev.size < achievement_sync::kSize) break;
      const uint8_t slot = ev.data[1];
      if (slot >= kMaxPlayers || int(slot) == g_net.local_slot) break;
      if (g_net.is_host) {
        if (slot == 0 || !g_net.slots[slot].connected || g_net.slots[slot].peer != ev.peer) break;
        g_net.transport->Broadcast(ev.data, ev.size, /*reliable=*/true, /*exclude=*/ev.peer);
      }
      achievement_sync::OnReceive(ev.data, ev.size);
      break;
    }

    case titan_sync::kMsgTitan: {  // an owner's titans: ridden + pocketed (titan_sync.h)
      if (ev.size < titan_sync::kTitanSize) break;
      const uint8_t slot = ev.data[1];
      if (slot >= kMaxPlayers || int(slot) == g_net.local_slot) break;
      if (g_net.is_host) {
        if (slot == 0 || !g_net.slots[slot].connected || g_net.slots[slot].peer != ev.peer) break;
        g_net.transport->Broadcast(ev.data, ev.size, /*reliable=*/true, /*exclude=*/ev.peer);
      }
      titan_sync::OnReceive(ev.data, ev.size);
      break;
    }

    case titan_sync::kMsgTitanLeft:  // the host's word about a left / the pocketed titan (titan_sync.h)
    case titan_sync::kMsgPocketHealth:
    case titan_sync::kMsgTitanTimeUp:
      if (!g_net.is_host) titan_sync::OnHostWord(ev.data, ev.size);
      break;
    case titan_sync::kMsgTitanJacking:
      if (g_net.is_host && ev.size > 1 && ev.data[1] > 0 && ev.data[1] < kMaxPlayers &&
          g_net.slots[ev.data[1]].peer == ev.peer) {
        titan_sync::OnGuestJack(ev.data, ev.size);
      }
      break;

    case action_sync::kMsgTreeState: {  // an owner's fight-tree state (action_sync.h)
      if (ev.size < action_sync::kTreeStateSize) break;
      const uint8_t slot = ev.data[1];
      if (slot >= kMaxPlayers || int(slot) == g_net.local_slot) break;
      if (g_net.is_host) {
        if (slot == 0 || !g_net.slots[slot].connected || g_net.slots[slot].peer != ev.peer) break;
        g_net.transport->Broadcast(ev.data, ev.size, /*reliable=*/true, /*exclude=*/ev.peer);
      }
      action_sync::OnReceive(ev.data, ev.size);
      break;
    }

    case leave_session::kMsgBackToLobby: {  // the host quit its level (leave_session.h)
      if (g_net.is_host) break;
      leave_session::OnReceive(ev.data, ev.size);
      break;
    }

    case lobby::kMsgVouchAsk:
    case lobby::kMsgVouch:
    case lobby::kMsgLobbyInfo:
    case lobby::kMsgLobbyState: {  // the lobby's cards (lobby.h)
      const int slot = g_net.is_host ? HostFindSlotByPeerLocked(ev.peer) : -1;
      if (msg_type == lobby::kMsgLobbyInfo && slot > 0 && !g_net.slots[slot].confirmed) {
        // LobbyInfo: five fixed bytes, length + name, then the in-game flag.
        if (ev.size < 7 || ev.size != 7u + ev.data[5]) break;
        g_net.slots[slot].confirmed = true;
        HostBroadcastRosterLocked();
        world_sync::SendChangedProps(ev.peer);
        objective_sync::SendAll();
        PlayerCard(slot, more_players::InPlay() ? u"is waiting in the lobby" : u"joined the game");
      }
      lobby::OnReceive(ev.data, ev.size, slot);
      break;
    }

    case session_start::kMsgStartGame: {  // the host starts the game: its save (session_start.h)
      if (g_net.is_host) break;
      session_start::OnReceive(ev.data, ev.size);
      break;
    }

    case wave_sync::kMsgMenuChoice:
    case wave_sync::kMsgSpawn: {
      if (!g_net.is_host) wave_sync::OnReceive(ev.data, ev.size);
      break;
    }

    case objective_sync::kMsgObjective: {  // the host's level scripts (objective_sync.h)
      if (!g_net.is_host) objective_sync::OnReceive(ev.data, ev.size);
      break;
    }

    case progress_sync::kMsgProgress:  // items, story flags, missions (progress_sync.h)
      if (g_net.is_host && HostFindSlotByPeerLocked(ev.peer) != int(ev.size > 1 ? ev.data[1] : 255)) break;
      progress_sync::OnReceive(ev.data, ev.size, g_net.is_host);
      break;
    case objective_sync::kMsgWarp:  // somebody's player takes everybody along (objective_sync.h)
      if (g_net.is_host && HostFindSlotByPeerLocked(ev.peer) != int(ev.size > 1 ? ev.data[1] : 255)) break;
      objective_sync::OnWarp(ev.data, ev.size, g_net.is_host);
      break;
    case loading_sync::kMsgLoading:  // who has loaded the level (loading_sync.h)
      loading_sync::OnReceive(ev.data, ev.size);
      break;
    case trigger_sync::kMsgInVolume:  // a guest's player stands in a story spot (trigger_sync.h)
      if (g_net.is_host) trigger_sync::OnReceive(ev.data, ev.size, HostFindSlotByPeerLocked(ev.peer));
      break;
    case hit_sync::kMsgHit:           // one player's punch on another (hit_sync.h)
      if (g_net.is_host && HostFindSlotByPeerLocked(ev.peer) != int(ev.size > 3 ? ev.data[3] : 255)) break;
      hit_sync::OnReceive(ev.data, ev.size, g_net.is_host);
      break;
    case platform_sync::kMsgPlatforms:  // the balancing platforms' tilt (platform_sync.h)
      platform_sync::OnReceive(ev.data, ev.size, g_net.is_host);
      break;
    case orb_sync::kMsgDrop:      // what broke or died drops, and who took what (orb_sync.h)
    case orb_sync::kMsgOrbTaken:
      if (msg_type == orb_sync::kMsgOrbTaken && g_net.is_host && HostFindSlotByPeerLocked(ev.peer) < 0) break;
      orb_sync::OnReceive(ev.data, ev.size, g_net.is_host);
      break;
    case world_sync::kMsgEntityGone:
    case kMsgWorldSnapshot:
    case kMsgDamageReq:
    case kMsgEntityHp:
    case kMsgPropState:
    case kMsgCheatSpawn: {
      if (msg_type == kMsgDamageReq && g_net.is_host && HostFindSlotByPeerLocked(ev.peer) < 0) break;
      world_sync::HandlePacket(ev.data, ev.size, g_net.is_host);
      break;
    }

    case kMsgAreaTransition:
    case kMsgCutsceneSync:
    case kMsgTitanOwnership:
    case kMsgPickupEvent:
    case kMsgStatsSync:
    case kMsgRequestHostSave:
    case kMsgHostSaveChunk:
    case kMsgWorldInteract:
    case kMsgOutfitSync: {
      session_sync::HandlePacket(ev.data, ev.size, g_net.is_host, ev.peer);
      break;
    }

    default:
      break;
  }
}

// Compute velocity-assisted cubic Hermite interpolated target state for remote
// slot `slot` at `now` so curved paths and stops stay smooth without corners or jitter.
bool SampleRemoteStateLocked(int slot, Clock::time_point now, float out_pos[3], float out_vel[3],
                             float& out_yaw) {
  const RemoteSlot& rs = g_net.slots[slot];
  if (!rs.connected || !rs.has_snapshot || rs.history.empty()) return false;
  const PlayerSnapshot& latest = rs.history.back();
  if (!(latest.flags & kFlagHasActor)) return false;

  const int64_t target_us = rs.motion_clock.Target(now);

  // The owner sampled a and b on different ticks even if we drained both
  // packets in a single poll. The curve uses their actual capture interval.
  if (target_us < latest.sample_us) {
    for (size_t i = rs.history.size() - 1; i > 0; --i) {
      const PlayerSnapshot& b = rs.history[i];
      const PlayerSnapshot& a = rs.history[i - 1];
      if (a.sample_us <= target_us && target_us <= b.sample_us) {
        const int64_t span_us = b.sample_us - a.sample_us;  // strictly increasing
        const float dt_seg = float(span_us) * 1e-6f;
        const float t = float(target_us - a.sample_us) / float(span_us);
        // Cubic Hermite with bounded tangents. The equivalent Bezier control
        // points stay ordered on each axis so a stop or reversal can't bulge
        // past either recorded endpoint.
        const float t2 = t * t;
        const float t3 = t2 * t;
        const float h10 = t3 - 2.0f * t2 + t;
        const float h01 = -2.0f * t3 + 3.0f * t2;
        const float h11 = t3 - t2;
        for (int k = 0; k < 3; ++k) {
          // Retain the owner's continuous velocity at shared endpoints.
          // Limited curve tangents can differ on either side of a reversal.
          out_vel[k] = std::lerp(a.vel[k], b.vel[k], t);
          const float delta = b.pos[k] - a.pos[k];
          if (std::fabs(delta) <= 1e-5f || dt_seg <= 1e-4f) {
            out_pos[k] = std::lerp(a.pos[k], b.pos[k], t);
            continue;
          }
          float m0 = std::clamp(a.vel[k] * dt_seg / delta, 0.0f, 3.0f);
          float m1 = std::clamp(b.vel[k] * dt_seg / delta, 0.0f, 3.0f);
          const float scale = 3.0f / std::max(3.0f, m0 + m1);
          m0 *= scale;
          m1 *= scale;
          out_pos[k] = a.pos[k] + delta * (h01 + h10 * m0 + h11 * m1);
        }
        out_yaw = LerpAngle(a.yaw, b.yaw, t);
        return true;
      }
    }
    // Older than oldest snapshot: return oldest.
    const PlayerSnapshot& first = rs.history.front();
    std::memcpy(out_pos, first.pos, 12);
    std::memcpy(out_vel, first.vel, 12);
    out_yaw = first.yaw;
    return true;
  }

  // Predict short gaps at full speed. Integrate a linear fade after that so
  // position and velocity agree and a missing stream eventually stops.
  const float extrap = std::clamp(float(target_us - latest.sample_us) * 1e-6f, 0.0f, kMaxExtrapSec);
  const float fade_span = kMaxExtrapSec - kCoastSec;
  const float fade = std::max(0.0f, extrap - kCoastSec) / fade_span;
  const float projected = std::min(extrap, kCoastSec) + fade_span * fade * (1.0f - 0.5f * fade);
  for (int k = 0; k < 3; ++k) {
    out_pos[k] = latest.pos[k] + latest.vel[k] * projected;
    out_vel[k] = latest.vel[k] * (1.0f - fade);
  }
  out_yaw = latest.yaw;
  return true;
}

// Where player p's body is on THIS PC (titan when riding, else Crash):
// physics position, else the world matrix. False = no body / not readable.
bool BodyPositionHere(uint8_t* base, int p, float out[3]) {
  const uint32_t titan = more_players::TitanOfPlayer(p);
  const uint32_t body = titan ? titan : more_players::CharacterOfPlayer(p);
  if (!body) return false;
  if (const uint32_t phys = FindPhysicsOf(base, body)) {
    if (ReadGuestF32(base, phys + kPhysicsPosition, out[0]) && ReadGuestF32(base, phys + kPhysicsPosition + 4, out[1]) &&
        ReadGuestF32(base, phys + kPhysicsPosition + 8, out[2])) {
      return true;
    }
  }
  uint32_t mat = 0;
  return ReadGuestU32(base, body + kActorMatrix, mat) && mat && ReadGuestF32(base, mat + 48, out[0]) &&
         ReadGuestF32(base, mat + 52, out[1]) && ReadGuestF32(base, mat + 56, out[2]);
}

void TraceMovementBody(uint8_t* base, const char* role, int player, uint32_t seq) {
  float pos[3];
  if (BodyPositionHere(base, player, pos)) {
    REXLOG_INFO("Movement: {} {} {} {} {:.6f} {:.6f} {:.6f}", role, MotionUs(Clock::now()),
                player + 1, seq, pos[0], pos[1], pos[2]);
  }
}

// SYNC CHECK (playtest logs, 2026-11-28: "add more logs to see where they
// were"). Once a second (with --debug_online_trace) one line per PC:
//   Sync: P1 me (x, y, z) s2 menu 0 | P2 copy (x, y, z) owner (x, y, z) off 0.4 u s2/2 menu 0 age 18 ms
// = every player's body HERE, and for the other players what their own PC
// last said (owner), how far apart (off), co-op state here/theirs, their menu
// flag, the snapshot's age. Compare the two PCs' lines by time. Always (trace
// or not): a WARNING when a copy stays > 3 units from its owner's word, or in
// another co-op state, for 1 s ("drifted"), and an INFO when it's back.
struct DriftWatch {
  Clock::time_point since{};
  bool warned = false;
  bool jump_asked = false;  // "stuck: it jumps" logged once per drift
};
std::array<DriftWatch, kMaxPlayers> g_drift{};
Clock::time_point g_last_sync_line{};

void SyncCheckLocked(uint8_t* base, Clock::time_point now) {
  if (!base || g_net.local_slot < 0 || !more_players::InPlay() || more_players::Loading()) return;
  const bool line_due = DebugTraceOn() && now - g_last_sync_line >= std::chrono::seconds(1);
  std::string line;
  for (int p = 0; p < kMaxPlayers; ++p) {
    const uint32_t here_state = ReadCoOpState(base, p);
    const RemoteSlot& rs = g_net.slots[p];
    if (p != g_net.local_slot && !rs.connected) continue;
    float here[3] = {0, 0, 0};
    const bool have_here = here_state != 0 && BodyPositionHere(base, p, here);
    if (p == g_net.local_slot) {
      if (line_due) {
        line += fmt::format("{}P{} me ({:.1f}, {:.1f}, {:.1f}) s{} menu {}", line.empty() ? "" : " | ", p + 1, here[0],
                            here[1], here[2], here_state, session_sync::IsLocalMenuOpenCached() ? 1 : 0);
      }
      continue;
    }
    if (!rs.has_snapshot || rs.history.empty()) continue;
    const PlayerSnapshot& last = rs.history.back();
    const float dx = here[0] - last.pos[0], dy = here[1] - last.pos[1], dz = here[2] - last.pos[2];
    const float off = std::sqrt(dx * dx + dy * dy + dz * dz);
    const int age_ms = int(std::chrono::duration_cast<std::chrono::milliseconds>(now - last.recv_time).count());
    if (line_due) {
      line += fmt::format("{}P{} copy ({:.1f}, {:.1f}, {:.1f}) owner ({:.1f}, {:.1f}, {:.1f}) off {:.1f} u s{}/{} menu {} age {} ms",
                          line.empty() ? "" : " | ", p + 1, here[0], here[1], here[2], last.pos[0], last.pos[1],
                          last.pos[2], have_here ? off : -1.0f, here_state, last.coop_state,
                          (last.flags & kFlagInMenu) ? 1 : 0, age_ms);
    }
    // Drift: same level, both have a body, fresh word from the owner.
    const bool comparable = have_here && (last.flags & kFlagHasActor) && age_ms < 500 &&
                            last.level_id == int8_t(session_sync::CurrentLevelId(base));
    // (Distance only while on foot on both: a mask's place comes from its
    // carrier, and a respawn moves the carrier first; a state mismatch counts.)
    const bool bad = comparable && ((off > 3.0f && here_state == 2 && last.coop_state == 2) ||
                                    here_state != last.coop_state);
    DriftWatch& w = g_drift[p];
    if (!bad) {
      if (w.warned) {
        REXLOG_INFO("Online: P{}'s copy is back in step after {:.1f} s", p + 1,
                    std::chrono::duration<double>(now - w.since).count());
      }
      w = DriftWatch{};
      continue;
    }
    if (w.since == Clock::time_point{}) w.since = now;
    if (!w.warned && now - w.since >= std::chrono::seconds(1)) {
      w.warned = true;
      REXLOG_WARN("Online: P{}'s copy DRIFTED: here ({:.1f}, {:.1f}, {:.1f}) co-op state {}, their PC says "
                  "({:.1f}, {:.1f}, {:.1f}) state {} = {:.1f} units apart (menu {}, ground {})",
                  p + 1, here[0], here[1], here[2], here_state, last.pos[0], last.pos[1], last.pos[2],
                  last.coop_state, off, (last.flags & kFlagInMenu) ? 1 : 0, (last.flags & kFlagOnGround) ? 1 : 0);
    }
    // STUCK BEHIND SOLID GROUND OR A WALL: a copy on foot that has stayed
    // more than 3 units off its owner (who stands on the ground) for a whole
    // 0.35 s isn't catching up by walking; it jumps there (the next physics
    // update's jump path, NoteCopyDig's window). Seen 2026-12-23: after a
    // dig out the copy stayed 6.7 units under the ground for good, where the
    // underground's "dead?" checks found it.
    // (asked every frame while it lasts: the copy's physics may be off, as
    // underground, and the jump comes at its next update)
    // (It was a whole second until 2026-12-24: a titan's copy that ran into an
    // enemy its rider had gone around then fought from up to 10 units away.
    // A copy that isn't held up closes 3 units in 0.1 s, kBlendRate.)
    if (now - w.since >= std::chrono::milliseconds(350) && here_state == 2 && last.coop_state == 2 &&
        (last.flags & kFlagOnGround)) {
      NoteCopyDig(p);
      if (!w.jump_asked) REXLOG_INFO("Online: P{}'s copy is stuck: it jumps to its owner's spot", p + 1);
      w.jump_asked = true;
    }
  }
  if (line_due) {
    g_last_sync_line = now;
    REXLOG_INFO("Sync: {}", line);
  }
}

void SendLocalSnapshotLocked(uint8_t* base, Clock::time_point now, uint32_t updated_physics = 0) {
  if (g_net.local_slot < 0 || !g_net.transport || !g_net.transport->IsOpen()) return;
  const int hz = std::clamp(REXCVAR_GET(online_rate), 10, 60);
  const auto period = std::chrono::microseconds(1000000 / hz);
  if (period != g_net.snapshot_period || g_net.next_send_time == Clock::time_point{}) {
    g_net.snapshot_period = period;
    g_net.next_send_time = now;
  }
  if (now < g_net.next_send_time || now - g_net.last_send_time < period / 2) return;
  // Preserve the schedule after a late controller poll. Skip elapsed
  // deadlines and send one current sample, with no catch-up packet bursts.
  g_net.next_send_time += period * (1 + (now - g_net.next_send_time) / period);
  g_net.last_send_time = now;

  PlayerSnapshot snap;
  snap.seq = ++g_net.local_seq;
  snap.sample_us = MotionUs(Clock::now());
  snap.coop_state = uint8_t(ReadCoOpState(base, g_net.local_slot));
  snap.level_id = int8_t(session_sync::CurrentLevelId(base));
  if (base && guest_memory::Readable(kDiggingFlagTable + uint32_t(g_net.local_slot), 1)) {
    snap.digging_byte = *GuestPtr(base, kDiggingFlagTable + uint32_t(g_net.local_slot));
  }
  // While our local player has an in-game menu / confirm box / outfit picker up
  // (or during the brief button-release window right as it closes), send neutral
  // controls so menu navigation never moves or attacks on remote screens!
  if (session_sync::ShouldBlockLocalGameplayInput(base)) {
    std::memset(snap.gamepad, 0, 12);
    g_net.latched_local_buttons = 0;
    g_net.latched_local_spin = false;
    g_net.local_spin_holding = false;
  } else {
    std::memcpy(snap.gamepad, g_net.cached_local_gamepad.data(), 12);
    const uint16_t merged_btns =
        ((uint16_t(snap.gamepad[0]) << 8) | snap.gamepad[1]) | g_net.latched_local_buttons;
    snap.gamepad[0] = uint8_t(merged_btns >> 8);
    snap.gamepad[1] = uint8_t(merged_btns & 0xFFu);
    g_net.latched_local_buttons = 0;
  }
  if (session_sync::IsLocalMenuOpen(base)) snap.flags |= kFlagInMenu;
  // PLAYTEST LOGS: our own menu as we tell the others (and why "open").
  static bool was_open = false;
  if (bool(snap.flags & kFlagInMenu) != was_open) {
    was_open = (snap.flags & kFlagInMenu) != 0;
    REXLOG_INFO("Online: my menu is {} (we tell the others) [{}]", was_open ? "OPEN" : "closed",
                session_sync::DescribeLocalMenu(base));
  }
  if (g_net.latched_local_spin) {
    snap.flags |= kFlagSpinPulse;
    g_net.latched_local_spin = false;
  }
  if (g_net.local_spin_holding) snap.flags |= kFlagSpinHold;
  if (g_net.local_on_ground) snap.flags |= kFlagOnGround;
  if (g_net.has_local_reticle) {
    snap.flags |= kFlagHasReticle;
    snap.reticle_x = g_net.local_reticle_x;
    snap.reticle_y = g_net.local_reticle_y;
  }

  // A loading screen while the front end is in GameRunning (489) is NOT a level
  // load: the world runs on (e.g. a black fade drawn under the loading screen,
  // 2026-11-27: the old check sent no position for 15 minutes and the other PC
  // showed this player at 0,0,0). Real loads leave 489; the receiver also
  // ignores snapshots from another level (level_id).
  const bool real_load =
      more_players::Loading() && fight_tree::CurrentFrontEnd().state != kFrontEndGameRunning;
  if (more_players::InPlay() && !real_load) {
    const uint32_t titan = more_players::TitanOfPlayer(g_net.local_slot);
    const uint32_t body = titan ? titan : more_players::CharacterOfPlayer(g_net.local_slot);
    if (body) {
      uint32_t mat = 0;
      // The post-physics caller already matched this behaviour to our actor.
      const uint32_t phys = updated_physics ? updated_physics : FindPhysicsOf(base, body);
      bool got_pos = false;
      if (phys) {
        got_pos = ReadGuestF32(base, phys + kPhysicsPosition, snap.pos[0]) &&
                  ReadGuestF32(base, phys + kPhysicsPosition + 4, snap.pos[1]) &&
                  ReadGuestF32(base, phys + kPhysicsPosition + 8, snap.pos[2]);
        ReadGuestF32(base, phys + kPhysicsVelocity, snap.vel[0]);
        ReadGuestF32(base, phys + kPhysicsVelocity + 4, snap.vel[1]);
        ReadGuestF32(base, phys + kPhysicsVelocity + 8, snap.vel[2]);
      }
      if (ReadGuestU32(base, body + kActorMatrix, mat) && mat) {
        if (!got_pos) {
          got_pos = ReadGuestF32(base, mat + 48, snap.pos[0]) &&
                    ReadGuestF32(base, mat + 52, snap.pos[1]) &&
                    ReadGuestF32(base, mat + 56, snap.pos[2]);
        }
        float fx = 0.0f, fz = 1.0f;
        if (ReadGuestF32(base, mat + 32, fx) && ReadGuestF32(base, mat + 40, fz)) {
          if (fx * fx + fz * fz > 1e-6f) snap.yaw = std::atan2(fx, fz);
        }
      }
      // Guard against uninitialized origin (0,0,0) right as a level finishes loading.
      const bool non_zero = (snap.pos[0] * snap.pos[0] + snap.pos[1] * snap.pos[1] +
                             snap.pos[2] * snap.pos[2]) > 1e-4f;
      if (got_pos && non_zero) {
        snap.flags |= kFlagHasActor;
        if (titan) snap.flags |= kFlagRidingTitan;
      }
      float hp = 0.0f, max_hp = 0.0f;
      if (cheats::PlayerHealth(g_net.local_slot, hp, max_hp)) {
        snap.hitpoints = hp;
        snap.max_hitpoints = max_hp;
        snap.flags |= kFlagHasHealth;
      }
      // COMBO (2026-11-28 playtest: "the combo multiplier isn't synced"): our
      // own meter is the true one (players/more_players_frontend.h ComboOf).
      int hits = 0, level = 0;
      if (more_players_frontend::ComboOf(g_net.local_slot, hits, level)) {
        snap.combo_hits = uint16_t(std::clamp(hits, 0, 65535));
        snap.combo_level = uint8_t(std::clamp(level, 0, 255));
        snap.flags2 |= kFlag2HasCombo;
      }
      // The camera our stick is meant in (the game's own of this frame).
      float eye[3], forward[3];
      if (got_pos && split_screen::GameCamera(eye, forward)) {
        for (int i = 0; i < 3; ++i) {
          snap.camera_offset[i] = int16_t(std::lround(std::clamp((eye[i] - snap.pos[i]) * 256.0f, -32767.0f, 32767.0f)));
          snap.camera_forward[i] = int16_t(std::lround(std::clamp(forward[i], -1.0f, 1.0f) * 32767.0f));
        }
        snap.flags2 |= kFlag2HasCamera;
      }
    }
  }

  uint8_t wire[kPlayerStateWireSize];
  if (REXCVAR_GET(debug_online_movement) && (snap.flags & kFlagHasActor) && snap.coop_state == 2) {
    REXLOG_INFO("Movement: TX {} {} {} {:.6f} {:.6f} {:.6f}", snap.sample_us, g_net.local_slot + 1,
                snap.seq, snap.pos[0], snap.pos[1], snap.pos[2]);
  }
  SerializePlayerState(wire, uint8_t(g_net.local_slot), snap);

  if (g_net.is_host) {
    g_net.transport->Broadcast(wire, sizeof(wire), /*reliable=*/false);
  } else {
    g_net.transport->Send(g_net.host_peer, wire, sizeof(wire), /*reliable=*/false);
  }
  g_net.packets_sent++;
}

void TickNetworkLocked(uint8_t* base) {
  if (!g_net.active || !g_net.transport || !g_net.transport->IsOpen()) return;
  const auto now = Clock::now();

  g_net.transport->Poll([&](const PeerEvent& ev) { HandlePacketLocked(ev, now); });

  // For clock alignment, observe just the newest snapshot per slot in this
  // poll. Earlier snapshots in a batch naturally look later than they were.
  for (auto& rs : g_net.slots) {
    if (!rs.history.empty() && rs.history.back().recv_time == now) {
      rs.motion_clock.Observe(rs.history.back().sample_us, MotionUs(now));
    }
  }

  // Refused by the host (version check / full): the session closes here, the
  // player is told (a banner for now: the Join screen of stage S2 will say it
  // in the game's look). Not inside Poll: Leave destroys the transport.
  // (Kicked while in = refused too, any time.) The main menu says it
  // (online_menu.h: TakeLastRefusal).
  if (!g_net.is_host && g_net.host_end.load() == int(HostLink::kRefused) &&
      (g_net.local_slot < 0 ||
       // KICKED IN A LEVEL (2026-12-18): not here; the level quits the game's
       // own way first (lost_controller TickNetworkBox -> leave_session), the
       // session closes once it is gone. Closing now left a solo level with a
       // "Player 2's controller disconnected" box (4-PC test).
       ((g_net.refused_code == kRefuseKicked || g_net.refused_code == kRefuseTooSlow) && !more_players::InPlay()))) {
    g_net.last_refusal = g_net.refused_reason;
    g_net.last_refusal_code = g_net.refused_code;
    REXLOG_INFO("Online: refused ({}): leaving", ToUtf8(g_net.refused_reason));
    Leave();
    return;
  }

  // Client: send Hello periodically until welcomed with a slot.
  // (Not once the host is gone / refused us: HOST LINK.)
  if (!g_net.is_host && g_net.host_end.load()) return;
  if (!g_net.is_host && g_net.local_slot < 0) {
    if (now - g_net.last_hello_time >= std::chrono::milliseconds(250)) {
      // VERSION CHECK layout above.
      const std::string v = PortVersion();
      const uint32_t hash = CodeHash();
      std::vector<uint8_t> hello = {kMsgHello, uint8_t(kProtocolVersion), uint8_t(kProtocolVersion >> 8),
                                    uint8_t(hash), uint8_t(hash >> 8), uint8_t(hash >> 16), uint8_t(hash >> 24),
                                    uint8_t(v.size())};
      hello.insert(hello.end(), v.begin(), v.end());
      const std::vector<uint8_t> tail = lobby::HelloTail();  // client id + name (lobby.h)
      hello.insert(hello.end(), tail.begin(), tail.end());
      g_net.transport->Send(g_net.host_peer, hello.data(), hello.size(), /*reliable=*/true);
      g_net.last_hello_time = now;
      g_net.packets_sent++;
    }
    return;
  }

  // The lobby's cards: this PC's info / the host's lobby state (lobby.h).
  lobby::Tick(g_net.rtt_ms);

  // Heartbeat / RTT measurement (1 Hz).
  if (now - g_net.last_ping_time >= std::chrono::seconds(1)) {
    g_net.last_ping_time = now;
    uint8_t ping[9];
    ping[0] = kMsgPing;
    const uint64_t now_us = uint64_t(
        std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count());
    PutLE64(ping + 1, now_us);
    if (g_net.is_host) {
      g_net.transport->Broadcast(ping, sizeof(ping), /*reliable=*/false);
    } else {
      g_net.transport->Send(g_net.host_peer, ping, sizeof(ping), /*reliable=*/false);
    }
  }

  // Our mask's aim segments (aim_sync.h): unreliable, newest wins.
  for (const auto& msg : aim_sync::TakeOutgoing()) {
    if (g_net.is_host) {
      g_net.transport->Broadcast(msg.data(), msg.size(), /*reliable=*/false);
    } else {
      g_net.transport->Send(g_net.host_peer, msg.data(), msg.size(), /*reliable=*/false);
    }
    g_net.packets_sent++;
  }

  // Our player's fight-tree states (action_sync.h): reliable, in the order taken.
  for (const auto& msg : action_sync::TakeOutgoing()) {
    if (g_net.is_host) {
      g_net.transport->Broadcast(msg.data(), msg.size(), /*reliable=*/true);
    } else {
      g_net.transport->Send(g_net.host_peer, msg.data(), msg.size(), /*reliable=*/true);
    }
    g_net.packets_sent++;
  }

  // During ordinary play, the owner's physics hook sends a fresh pose after
  // simulation. Keep the poll as the producer for menus, loading and when
  // there is no independently simulated body (such as the co-op mask).
  if (!more_players::InPlay() || more_players::Loading() || ReadCoOpState(base, g_net.local_slot) != 2 ||
      now - g_net.last_local_physics_time >= kPhysicsSnapshotFallback) {
    SendLocalSnapshotLocked(base, Clock::now());
  }
  SyncCheckLocked(base, now);
}

void SetBeButtons(uint8_t* gamepad_be12, uint16_t buttons) {
  gamepad_be12[0] = uint8_t(buttons >> 8);
  gamepad_be12[1] = uint8_t(buttons & 0xFFu);
}

uint16_t GetBeButtons(const uint8_t* gamepad_be12) {
  return (uint16_t(gamepad_be12[0]) << 8) | gamepad_be12[1];
}

}  // namespace

void Install() {
  // Steam (optional, loaded at run time): started at boot so a friend's
  // "hosting" shows up by the time Join Game asks (net/steam_api.h).
  steam::Init();
  session_start::Install();
  loading_sync::Install();
  online_menu::Install();
  leave_session::Install();
  const uint16_t port = uint16_t(std::clamp(REXCVAR_GET(online_port), 1024, 65535));
  if (REXCVAR_GET(online_host)) {
    StartHost(port);
  } else if (!REXCVAR_GET(online_join).empty()) {
    StartJoin(REXCVAR_GET(online_join), port);
  }
}

void Shutdown() { Leave(); }

void NoteCopyDig(int slot) {
  if (slot < 0 || slot >= 4) return;
  g_dig_jump_until[size_t(slot)] = std::chrono::steady_clock::now() + std::chrono::seconds(2);
}

bool StartHost(uint16_t port) {
  {
    std::lock_guard lock(g_net.mutex);
    if (g_net.transport) g_net.transport->Close();
    g_net.slots = {};
    g_net.last_send_time = {};
    g_net.next_send_time = {};
    g_net.last_local_physics_time = {};
    // ONE network: Steam when it's picked and usable (Play Online -> Network),
    // else UDP on `port`. Not both (2026-12-24): a typed address walked past
    // "Friends Only" / "Invite Only" (net/lobby.h).
    g_net.transport = steam::Available() ? CreateSteamTransport() : CreateUdpTransport();
    if (!g_net.transport->Host(port)) {
      REXLOG_ERROR("Online: failed to host on port {}: {}", port, g_net.transport->LastError());
      g_net.transport.reset();
      g_net.active = false;
      return false;
    }
    g_net.active = true;
    g_net.is_host = true;
    g_net.local_slot = 0;
    g_net.connected_mask = 1u;
    g_net.slots[0].connected = true;
    g_net.host_end = 0;
    g_net.cheats_allowed = REXCVAR_GET(online_allow_cheats);
    g_net.cheats_used = false;
    g_net.rtt_ms = 0.0;
    g_net.packets_sent = 0;
    g_net.packets_recv = 0;
    g_net.remote_physics_applied = 0;
    world_sync::Reset();
    orb_sync::Reset();
    trigger_sync::Reset();
    progress_sync::Reset();
    hit_sync::Reset();
    platform_sync::Reset();
    action_sync::Reset();
    enemy_input::Reset();
    session_sync::Reset();
    session_start::Reset();
    lobby::Reset();
    mask_sync::Reset();
    titan_sync::Reset();
  }
  if (auto* pa = kbm::PlayerAssignment::Get()) pa->AnnounceIfChanged();
  return true;
}

bool StartJoin(std::string_view address, uint16_t port) {
  {
    std::lock_guard lock(g_net.mutex);
    if (g_net.transport) g_net.transport->Close();
    g_net.slots = {};
    g_net.last_send_time = {};
    g_net.next_send_time = {};
    g_net.last_local_physics_time = {};
    // "steam:<Steam ID>" = over Steam (a lobby picked in Join Game, an invite:
    // online_menu.cpp), anything else = direct IP over UDP.
    if (address.substr(0, kSteamAddressPrefix.size()) == kSteamAddressPrefix) {
      address.remove_prefix(kSteamAddressPrefix.size());
      g_net.transport = CreateSteamTransport();
    } else {
      g_net.transport = CreateUdpTransport();
    }
    if (!g_net.transport->Connect(address, port)) {
      REXLOG_ERROR("Online: failed to connect to {}:{}: {}", address, port,
                   g_net.transport->LastError());
      g_net.transport.reset();
      g_net.active = false;
      return false;
    }
    g_net.active = true;
    g_net.is_host = false;
    g_net.local_slot = -1;  // assigned upon kMsgWelcome
    g_net.connected_mask = 0;
    g_net.host_end = 0;
    g_net.refused_reason.clear();
    g_net.refused_code = 0;
    g_net.last_host_heard = Clock::now();
    g_net.cheats_allowed = false;  // until the host's kMsgSessionInfo
    g_net.cheats_used = false;
    g_net.last_hello_time = {};
    g_net.rtt_ms = 0.0;
    g_net.packets_sent = 0;
    g_net.packets_recv = 0;
    g_net.remote_physics_applied = 0;
    world_sync::Reset();
    orb_sync::Reset();
    trigger_sync::Reset();
    progress_sync::Reset();
    hit_sync::Reset();
    platform_sync::Reset();
    action_sync::Reset();
    enemy_input::Reset();
    session_sync::Reset();
    session_start::Reset();
    lobby::Reset();
    mask_sync::Reset();
    titan_sync::Reset();
  }
  if (auto* pa = kbm::PlayerAssignment::Get()) pa->AnnounceIfChanged();
  return true;
}

void Leave() {
  {
    std::lock_guard lock(g_net.mutex);
    if (g_net.transport) {
      g_net.transport->Close();
      g_net.transport.reset();
    }
    g_net.active = false;
    g_net.is_host = false;
    g_net.local_slot = -1;
    g_net.connected_mask = 0;
    g_net.slots = {};
    world_sync::Reset();
    orb_sync::Reset();
    trigger_sync::Reset();
    progress_sync::Reset();
    hit_sync::Reset();
    platform_sync::Reset();
    action_sync::Reset();
    aim_sync::Reset();
    mask_sync::Reset();
    titan_sync::Reset();
    enemy_input::Reset();
    session_sync::Reset();
    session_start::Reset();
    loading_sync::Reset();
    lobby::Reset();
  }
  // Immediately restore normal local multi-controller routing (P1..P4) on leave!
  if (auto* pa = kbm::PlayerAssignment::Get()) pa->AnnounceIfChanged();
}

bool Active() { return g_net.active.load(std::memory_order_relaxed); }

const char* PortVersion() {
  // (A test of the version check: two copies of one build, one pretending.)
  static const std::string fake = REXCVAR_GET(debug_online_version);
  if (!fake.empty()) return fake.c_str();
  return build_version::OnlineVersion();
}

HostLink GetHostLink(int* seconds_left) {
  if (seconds_left) *seconds_left = 0;
  if (!Active() || g_net.is_host.load()) return HostLink::kNone;
  if (const int end = g_net.host_end.load()) return HostLink(end);
  std::lock_guard lock(g_net.mutex);
  if (g_net.local_slot < 0) return HostLink::kNone;  // still connecting (no level to protect yet)
  const auto silent = Clock::now() - g_net.last_host_heard;
  if (silent >= kHostGoneAfter) {
    REXLOG_WARN("Online: the host has been silent for {} s: gone",
                std::chrono::duration_cast<std::chrono::seconds>(kHostGoneAfter).count());
    g_net.host_end = int(HostLink::kGone);
    return HostLink::kGone;
  }
  if (silent < kHostSilentAfter) return HostLink::kFine;
  if (seconds_left) {
    *seconds_left = int(std::chrono::duration_cast<std::chrono::seconds>(kHostGoneAfter - silent).count()) + 1;
  }
  return HostLink::kSilent;
}

std::u16string RefusedReason() {
  std::lock_guard lock(g_net.mutex);
  return g_net.refused_reason;
}

bool CheatsAllowed() {
  if (!Active()) return true;
  return g_net.is_host.load() ? REXCVAR_GET(online_allow_cheats) : g_net.cheats_allowed.load();
}

bool SessionCheatsUsed() { return Active() && g_net.cheats_used.load(); }

void NoteCheatsUsed() {
  if (!Active() || g_net.cheats_used.exchange(true)) return;
  std::lock_guard lock(g_net.mutex);
  if (!g_net.transport) return;
  if (g_net.is_host) {
    HostSendSessionInfoLocked(kInvalidPeer);
  } else {
    uint8_t msg[1] = {kMsgCheatsUsed};
    g_net.transport->Send(g_net.host_peer, msg, sizeof(msg), /*reliable=*/true);
  }
}

bool IsHost() {
  return g_net.active.load(std::memory_order_relaxed) &&
         g_net.is_host.load(std::memory_order_relaxed);
}

int LocalSlot() {
  return g_net.active.load(std::memory_order_relaxed)
             ? g_net.local_slot.load(std::memory_order_relaxed)
             : -1;
}

double RttMs() {
  std::lock_guard lock(g_net.mutex);
  return g_net.rtt_ms;
}

uint32_t ConnectedMask() {
  return g_net.active.load(std::memory_order_relaxed)
             ? g_net.connected_mask.load(std::memory_order_relaxed)
             : 0;
}

bool SilentFor(int p, int ms) {
  if (p < 0 || p >= kMaxPlayers) return true;
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || p == g_net.local_slot) return false;
  const RemoteSlot& rs = g_net.slots[size_t(p)];
  if (!rs.connected || rs.history.empty()) return true;
  return Clock::now() - rs.history.back().recv_time > std::chrono::milliseconds(ms);
}

bool HasVirtualController(uint32_t user) {
  if (user >= kMaxPlayers) return false;
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active) return false;
  // Expose all connected slots (and our own slot) as present pads so the game
  // creates controller objects for remote players and lets them spawn/join.
  return (g_net.connected_mask & (1u << user)) != 0 || int(user) == g_net.local_slot;
}

// JOIN PULSES WAIT 1 S (2026-12-18, 4-PC desert test). A player who just died
// is "not joined" (co-op state 0) at once, and the pulses below pressed START
// in that very frame; but the in-play decision (GameRunning 489) still counted
// the dying player as in game that frame, so START = THE PAUSE MENU, owned by
// that player. On the dying player's own PC it closed again; on every other PC
// it belonged to a REMOTE player whose START / B never arrive there: the game
// stayed paused for good on 3 of 4 PCs. The game's own countdown ("Please
// Wait 5..1") refuses START for longer than this after a death anyway, so the
// join is not delayed in practice; at a level start it costs 1 s.
static bool JoinPulseDue(std::chrono::steady_clock::time_point out_since) {
  return std::chrono::steady_clock::now() - out_since >= std::chrono::seconds(1);
}

// ...AND A JOIN PULSE NEVER PAUSES (same test, the dying player's own PC):
// during the game's "Please Wait" countdown the join is refused, but the same
// START reached the in-play decision as "a player pressed START" and the pause
// screen opened and closed with every pulse. background_input.cpp refuses a
// pause whose START was one of these pulses (JoinPulsing).
static std::array<std::atomic<int64_t>, kMaxPlayers> g_join_pulse_at{};  // steady_clock ticks of the last pulse
static void NoteJoinPulse(uint32_t user) {
  if (user < kMaxPlayers) g_join_pulse_at[user] = std::chrono::steady_clock::now().time_since_epoch().count();
}

bool JoinPulsing(int p) {
  if (p < 0 || p >= int(kMaxPlayers)) return false;
  const int64_t at = g_join_pulse_at[size_t(p)];
  if (!at) return false;
  const auto then = std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(at));
  return std::chrono::steady_clock::now() - then < std::chrono::milliseconds(300);
}

// WHILE A LEVEL LOADS the game hardly asks for controllers, and never once it
// has loaded and waits for the others (loading_sync.h): the loading screen's
// update calls this instead. Without it nobody was heard for as long as the
// load took, and a load of 16 s would have looked like a lost connection.
void PollWhileLoading(uint8_t* base) {
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || Clock::now() - g_net.last_poll < std::chrono::milliseconds(15)) return;
  g_net.last_poll = Clock::now();
  TickNetworkLocked(base);
}

void FilterControllerState(uint32_t user, uint8_t* gamepad_be12, uint32_t& xinput_result,
                           uint8_t* base) {
  if (user >= kMaxPlayers || !gamepad_be12) return;
  // Phase 2: broadcast host's active enemy/titan snapshots outside g_net.mutex
  // (world_sync acquires its own mutex and calls BroadcastFromHost).
  if (user == 0) {
    world_sync::TickHostBroadcast(base);
  }
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active) return;

  // Drive network poll + snapshot send once per frame (on socket 0).
  if (user == 0) {
    g_net.last_poll = Clock::now();
    TickNetworkLocked(base);
  }

  // Outside a level (title/main menu/loading), let normal local input work.
  if (!more_players::InPlay() || g_net.local_slot < 0) return;

  // Capture local player's input from socket 0 (keyboard + primary pad).
  if (user == 0) {
    if (xinput_result == kXErrorSuccess) {
      std::memcpy(g_net.cached_local_gamepad.data(), gamepad_be12, 12);
      g_net.latched_local_buttons |= GetBeButtons(gamepad_be12);
    } else {
      g_net.cached_local_gamepad.fill(0);
    }
  }

  // Local player's own slot:
  if (int(user) == g_net.local_slot) {
    std::memcpy(gamepad_be12, g_net.cached_local_gamepad.data(), 12);
    xinput_result = kXErrorSuccess;
    // On a client (slot 1..3), if our Crash hasn't joined this level yet,
    // pulse START automatically so our player spawns into the world.
    // (The host's own only when nobody but a lost PC's player is left in.)
    // (Not during a cutscene or movie: START is also "show me the Skip prompt"
    // there and hides it again, so the prompt flashed twice a second for as
    // long as the join waited: 2026-12-25 playtest, the opening movie. Nobody
    // can join in one; the join follows right after it.)
    if ((g_net.local_slot > 0 || lost_controller::LocalPlayerWanted()) &&
        ReadCoOpState(base, g_net.local_slot) == 0 && !more_players::Loading() &&
        !cutscene_sync::InCutsceneOrMovie()) {
      if (g_net.local_join_pulse_frames++ == 0) g_net.local_out_since = std::chrono::steady_clock::now();
      if (JoinPulseDue(g_net.local_out_since) && (g_net.local_join_pulse_frames % 16) < 4) {
        SetBeButtons(gamepad_be12, GetBeButtons(gamepad_be12) | kBtnStart);
        NoteJoinPulse(user);
      }
    } else {
      g_net.local_join_pulse_frames = 0;
    }
    return;
  }

  // Remote player slot:
  RemoteSlot& rs = g_net.slots[user];
  if (!rs.connected) {
    std::memset(gamepad_be12, 0, 12);
    xinput_result = kXErrorNotConnected;
    return;
  }

  xinput_result = kXErrorSuccess;
  std::memset(gamepad_be12, 0, 12);

  // If the remote peer is in-game (mask or on foot) and hasn't joined on this
  // PC yet, pulse START so Radical's co-op system spawns their character.
  const uint32_t local_state = ReadCoOpState(base, int(user));
  // Out since when: from the moment the COPY is out (JOIN PULSES WAIT 1 S is
  // about the copy's own death frame). Until 2026-12-24 the second started
  // when the owner was heard to be in, so at every level start a guest was in
  // the game (as a mask) more than a second before the others saw them.
  if (local_state != 0) {
    rs.copy_out = false;
  } else if (!rs.copy_out) {
    rs.copy_out = true;
    rs.out_since = std::chrono::steady_clock::now();
  }
  if (rs.has_snapshot && !rs.history.empty()) {
    const PlayerSnapshot& latest = rs.history.back();
    // Player 1 too (was `user > 0`): the host's player 1 who died or dropped
    // out and came back (as a mask or on foot) never rejoined on the other PCs
    // (2026-11-27 test: "P1 says co-op state 1" heard, copy stayed not joined).
    // START from a not-joined socket 0 is the game's own rejoin (findings/26 s.31).
    // (Not during a cutscene or movie, as for our own player above.)
    if (local_state == 0 && latest.coop_state >= 1 && !more_players::Loading() &&
        !cutscene_sync::InCutsceneOrMovie()) {
      ++rs.join_pulse_frames;
      if (JoinPulseDue(rs.out_since) && (rs.join_pulse_frames % 16) < 4) {
        SetBeButtons(gamepad_be12, kBtnStart);
        NoteJoinPulse(user);
      }
      return;
    }
    rs.join_pulse_frames = 0;
    // Feed remote player's real controls to drive their Radical Engine fight
    // tree (including real B presses to jack titans and RB presses to pocket/
    // un-pocket titans), masking only START/BACK so remote pauses never pause
    // our local game.
    // Only use a fallback B pulse if mask <-> on-foot state stays mismatched
    // for > 25 frames (~0.4 s) after a dropped packet -- NEVER fake B for
    // titan mounting/un-pocketing (which accidentally triggered nearby Tikis).
    // Authoritative alive confirmation: if the remote player's own PC reports
    // them alive in gameplay (coop_state == 2), keep their alive byte at
    // 0x825B0008 + 36 + user set to 1 so local desyncs never trigger death rules.
    // (A death the level's rule has to see here is shown to it during its own
    // question only, by the owner's word: more_players RemoteAliveForCheck.)
    if (latest.coop_state == 2 && base && guest_memory::Readable(0x825B0008u + 36u + user, 1)) {
      *GuestPtr(base, 0x825B0008u + 36u + user) = 1;
    }
    std::memcpy(gamepad_be12, latest.gamepad, 12);
    // In a cutscene or a level's movie their buttons stay theirs: their skip
    // is a VOTE from their own PC (cutscene_sync.h), and their copy isn't
    // driven there. Else their A was this PC's "A pressed" on the prompt.
    if (cutscene_sync::InCutsceneOrMovie()) {
      std::memset(gamepad_be12, 0, 12);
      return;
    }
    // THEIR STICK AS IT IS, MEANT IN THEIR CAMERA (2026-12-24, findings/72
    // s.27). A stick means "that way in my picture", and every PC has its own
    // picture. Until now the stick was REPLACED here by one that pushed along
    // the copy's speed (or, standing still, its facing) in this PC's camera.
    // That lost what the player really did: hanging on a ledge they face the
    // wall, so it said "up" whichever way they moved (their hands froze on one
    // frame), and an attack to the side went where they were running. Now the
    // game's own readers of "which way is that?" get the owner's camera for
    // the owner's copy (split_screen.cpp PARTNERS' CAMERAS), the same answer
    // as split screen's: every player's stick in their own view.
    uint16_t btns = GetBeButtons(gamepad_be12) & ~uint16_t(kBtnStart | kBtnBack);
    if (mask_sync::On()) {
      // MASKS BY ANNOUNCEMENT (mask_sync.h): no B for other players' copies at
      // all. Its jobs online are all announced or answered elsewhere: the mask
      // round trip (mask_sync), titan get-off / jack-from-a-titan (session_sync's
      // CheckInputEvent answers, kMsgPocket), the on-foot jack (fight-tree
      // states + the mount by net id). A replayed B could only do the copy's
      // OWN thing with it (a mask, a totem, a villager) at the wrong moment.
      SetBeButtons(gamepad_be12, uint16_t(btns & ~kBtnB));
      rs.mask_pulse_frames = 0;
      return;
    }
    const bool remote_wants_mask = (latest.coop_state == 1 || latest.coop_state == 3);
    const bool mask_mismatch =
        (local_state == 2 && remote_wants_mask) ||
        (local_state == 1 && latest.coop_state == 2);
    if (mask_mismatch) {
      ++rs.mask_pulse_frames;
      // Entering mask: our BlockRemoteMaskEntry gate holds off B until the
      // owner's coop_state flips to 3 or 1, so once confirmed, pulse B quickly
      // (~6 frames) to mirror the real mask transition. Leaving mask waits ~12
      // frames in case the real B press is still in flight.
      const int delay = remote_wants_mask ? 6 : 12;
      if (rs.mask_pulse_frames > delay && (rs.mask_pulse_frames % 16) < 3) {
        btns |= kBtnB;
      }
    } else {
      rs.mask_pulse_frames = 0;
    }
    SetBeButtons(gamepad_be12, btns);
  }
}

namespace {
std::mutex g_phys_cache_mutex;
std::unordered_map<uint32_t, uint32_t> g_actor_to_physics;
}  // namespace

void NotePhysicsBehaviour(uint8_t* base, uint32_t physics_behaviour) {
  if (!base || !physics_behaviour) return;
  uint32_t actor = 0;
  if (!ReadGuestU32(base, physics_behaviour + kPhysicsActor, actor) || !actor) return;
  std::lock_guard lock(g_phys_cache_mutex);
  if (g_actor_to_physics.size() > 512) g_actor_to_physics.clear();
  g_actor_to_physics[actor] = physics_behaviour;
}

uint32_t LookupCachedPhysics(uint8_t* base, uint32_t actor) {
  if (!base || !actor) return 0;
  uint32_t phys = 0;
  {
    std::lock_guard lock(g_phys_cache_mutex);
    const auto it = g_actor_to_physics.find(actor);
    if (it == g_actor_to_physics.end()) return 0;
    phys = it->second;
  }
  uint32_t vtbl = 0, owner = 0;
  if (!guest_memory::Readable(phys, 244)) return 0;
  if (!ReadGuestU32(base, phys, vtbl) || vtbl != kPhysicsVtable) return 0;
  if (!ReadGuestU32(base, phys + kPhysicsActor, owner) || owner != actor) return 0;
  return phys;
}

bool IsPlayerInMenu(int player, uint8_t* base) {
  if (!g_net.active.load(std::memory_order_relaxed) || player < 0 || player >= kMaxPlayers) {
    return false;
  }
  const int local = g_net.local_slot.load(std::memory_order_relaxed);
  if (player == local) {
    return base ? session_sync::IsLocalMenuOpen(base) : session_sync::IsLocalMenuOpenCached();
  }
  std::lock_guard lock(g_net.mutex);
  const RemoteSlot& rs = g_net.slots[player];
  if (!rs.connected || !rs.has_snapshot || rs.history.empty()) return false;
  return (rs.history.back().flags & kFlagInMenu) != 0;
}

bool AnyPlayerInMenu(uint8_t* base) {
  if (!g_net.active.load(std::memory_order_relaxed)) return false;
  if (base ? session_sync::IsLocalMenuOpen(base) : session_sync::IsLocalMenuOpenCached()) {
    return true;
  }
  std::lock_guard lock(g_net.mutex);
  const int local = g_net.local_slot.load(std::memory_order_relaxed);
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (p == local || !g_net.slots[p].connected) continue;
    const RemoteSlot& rs = g_net.slots[p];
    if (rs.has_snapshot && !rs.history.empty() && (rs.history.back().flags & kFlagInMenu)) {
      return true;
    }
  }
  return false;
}

// A PC that has been SILENT for over a second (lost, frozen, loading) says
// nothing about where its player is NOW: their body here stays where it is.
// Test 2026-12-24 (findings/72 s.27): a guest's PC lost 0.35 s into a teleport.
// Its last known spot was inside the teleport's trigger, so the body was put
// back there after each trip and sent EVERYBODY off again every 5 s, until
// the connection timed out.
bool SilentLocked(const RemoteSlot& rs) {
  return Clock::now() - rs.history.back().recv_time > std::chrono::seconds(1);
}

void PrepareRemotePhysics(uint8_t* base, uint32_t physics_behaviour, float dt) {
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || g_net.local_slot < 0 || !more_players::InPlay() || more_players::Loading()) {
    return;
  }

  uint32_t actor = 0;
  if (!ReadGuestU32(base, physics_behaviour + kPhysicsActor, actor) || !actor) return;

  // Identify whether `actor` belongs to a connected remote player slot.
  int remote_slot = -1;
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (p == g_net.local_slot || !g_net.slots[p].connected) continue;
    const uint32_t titan = more_players::TitanOfPlayer(p);
    const uint32_t body = titan ? titan : more_players::CharacterOfPlayer(p);
    if (body == actor) {
      remote_slot = p;
      break;
    }
  }
  if (remote_slot < 0) return;

  // Only drive physics on an on-foot (or riding-titan) remote player. If either
  // PC has this player in mask state (coop_state != 2), let Radical's mask
  // attacher position them instead of dragging an on-foot Crash into the sky.
  const uint32_t local_state = ReadCoOpState(base, remote_slot);
  const RemoteSlot& rs = g_net.slots[remote_slot];
  if (local_state != 2 || !rs.has_snapshot || rs.history.empty() ||
      rs.history.back().coop_state != 2) {
    return;
  }
  if (SilentLocked(rs)) {
    WriteGuestF32(base, physics_behaviour + kPhysicsStuckTimer, 0.0f);  // (nor respawned as "stuck in the air")
    return;
  }

  float target_pos[3] = {0, 0, 0};
  float target_vel[3] = {0, 0, 0};
  float target_yaw = 0.0f;
  if (!SampleRemoteStateLocked(remote_slot, Clock::now(), target_pos, target_vel, target_yaw)) {
    return;
  }

  const PlayerSnapshot& latest = rs.history.back();
  const int local_lvl = session_sync::CurrentLevelId(base);
  // Cross-area & transition/cutscene guard: if the remote player is in a
  // different loaded level/area (or a transition/cutscene just ran), NEVER
  // drag their puppet into unloaded void geometry. Mount changes must also
  // be applied on both PCs before one body can follow the new snapshots.
  if (session_sync::InTransitionOrCutsceneGrace() ||
      ((latest.flags & kFlagRidingTitan) != 0) != (more_players::TitanOfPlayer(remote_slot) != 0) ||
      (latest.level_id >= 0 && local_lvl >= 0 && int(latest.level_id) != local_lvl)) {
    WriteGuestF32(base, physics_behaviour + kPhysicsStuckTimer, 0.0f);
    return;
  }

  const bool remote_on_ground = (latest.flags & kFlagOnGround) != 0;

  // Current physics position.
  float cur_pos[3] = {0, 0, 0};
  const bool have_cur = ReadGuestF32(base, physics_behaviour + kPhysicsPosition, cur_pos[0]) &&
                        ReadGuestF32(base, physics_behaviour + kPhysicsPosition + 4, cur_pos[1]) &&
                        ReadGuestF32(base, physics_behaviour + kPhysicsPosition + 8, cur_pos[2]);

  // The horizontal path is sampled on the new timeline. While airborne, keep
  // the latest height and vertical velocity for the game's ground sweep.
  const float desired_y = remote_on_ground ? target_pos[1] : latest.pos[1];
  float new_pos[3] = {target_pos[0], desired_y, target_pos[2]};
  if (have_cur) {
    const float dx = target_pos[0] - cur_pos[0];
    const float dy = desired_y - cur_pos[1];
    const float dz = target_pos[2] - cur_pos[2];
    const float dist_sq = dx * dx + dy * dy + dz * dz;
    // Just dug in / out (NoteCopyDig): any real gap is a jump through the ground.
    // Or still underground HERE while its owner is above: dug out (the copy's
    // tree never passes the dig-out node 832: copies are put straight into
    // their owner's state, 316 here, seconds later).
    const bool dug_out = more_players::Underground(remote_slot) && dy > 1.5f;
    const bool dig_jump = dug_out || (remote_slot >= 0 && remote_slot < 4 &&
                                      std::chrono::steady_clock::now() < g_dig_jump_until[size_t(remote_slot)] &&
                                      dist_sq > 1.5f * 1.5f);
    if (dist_sq < kSnapDistanceSq && !dig_jump) {
      const float clamped_dt = std::clamp(dt, 0.001f, 0.1f);
      // Correct the remaining error without stepping past the target. Larger
      // errors from packet gaps recover faster, under the snap threshold.
      const float dist = std::sqrt(dist_sq);
      const float rate = kBlendRate + std::clamp((dist - 1.5f) * 1.4f, 0.0f, 22.0f);
      const float alpha = 1.0f - std::exp(-rate * clamped_dt);
      new_pos[0] = cur_pos[0] + dx * alpha;
      // Uneven-ground bump handling:
      //   * Stepping UP (dy > 0.01f): lift Y immediately to `desired_y` so a
      //     remote Crash/Titan sweeps cleanly OVER rising bumps and steps instead
      //     of colliding horizontally into the bump face, stopping, and snapping!
      //   * Flat / downhill (dy <= 0.01f): blend gently while grounded so
      //     Radical's ground sweep keeps smooth slope contact without micro-falls.
      if (remote_on_ground && dy > 0.01f && dy < 2.2f) {
        new_pos[1] = (dy > 0.05f) ? desired_y : (cur_pos[1] + dy * std::max(alpha, 0.85f));
      } else if (remote_on_ground && std::fabs(dy) < 1.25f) {
        new_pos[1] = cur_pos[1] + dy * (alpha * 0.45f);
      } else {
        new_pos[1] = cur_pos[1] + dy * alpha;
      }
      new_pos[2] = cur_pos[2] + dz * alpha;
    } else {
      // A REAL JUMP (> 28 units: a respawn, a checkpoint, a teleport): the
      // console's goto way. The physics position alone isn't enough: the
      // collision sweep runs from where the body's MATRIX still is, through
      // the scenery, and stops at the first wall, every frame (2026-12-18
      // test: the guest's copy of P1 stayed 55 units behind for good after a
      // jump across a ridge). So the matrix moves too, and the body joins the
      // new spot's zone (cheats::RequestRezone, as goto does).
      uint32_t mat = 0;
      if (ReadGuestU32(base, actor + kActorMatrix, mat) && mat) {
        for (int i = 0; i < 3; ++i) WriteGuestF32(base, mat + 48 + 4 * i, new_pos[i]);
      }
      cheats::RequestRezone(actor);
      static int told = 0;
      if (told < 20) {
        ++told;
        REXLOG_INFO("Online: P{}'s copy jumped {:.1f} units to its owner's spot ({:.1f}, {:.1f}, {:.1f})",
                    remote_slot + 1, std::sqrt(dist_sq), new_pos[0], new_pos[1], new_pos[2]);
      }
    }
  }

  // Write blended position and owner velocity BEFORE CPhysicsBehaviour::Update
  // so Radical's own ground sweep resolves floor contact cleanly. When
  // grounded, leave vy to Radical's ground physics so downhill slopes never
  // inject a downward falling velocity.
  for (int i = 0; i < 3; ++i) {
    WriteGuestF32(base, physics_behaviour + kPhysicsPosition + 4 * i, new_pos[i]);
  }
  WriteGuestF32(base, physics_behaviour + kPhysicsVelocity, target_vel[0]);
  if (!remote_on_ground) {
    WriteGuestF32(base, physics_behaviour + kPhysicsVelocity + 4, latest.vel[1]);
  }
  WriteGuestF32(base, physics_behaviour + kPhysicsVelocity + 8, target_vel[2]);
  WriteGuestF32(base, physics_behaviour + kPhysicsStuckTimer, 0.0f);
  g_net.remote_physics_applied++;
}

void FinishRemotePhysics(uint8_t* base, uint32_t physics_behaviour) {
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || g_net.local_slot < 0 || !more_players::InPlay() || more_players::Loading()) {
    return;
  }

  uint32_t actor = 0;
  if (!ReadGuestU32(base, physics_behaviour + kPhysicsActor, actor) || !actor) return;

  int remote_slot = -1;
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (p == g_net.local_slot || !g_net.slots[p].connected) continue;
    const uint32_t titan = more_players::TitanOfPlayer(p);
    const uint32_t body = titan ? titan : more_players::CharacterOfPlayer(p);
    if (body == actor) {
      remote_slot = p;
      break;
    }
  }
  if (remote_slot < 0) return;

  // Only drive physics on an on-foot (or riding-titan) remote player. If either
  // PC has this player in mask state (coop_state != 2), let Radical's mask
  // attacher position them instead of dragging an on-foot Crash into the sky.
  const uint32_t local_state = ReadCoOpState(base, remote_slot);
  const RemoteSlot& rs = g_net.slots[remote_slot];
  if (local_state != 2 || !rs.has_snapshot || rs.history.empty() ||
      rs.history.back().coop_state != 2) {
    return;
  }
  if (SilentLocked(rs)) {
    WriteGuestF32(base, physics_behaviour + kPhysicsStuckTimer, 0.0f);  // (nor respawned as "stuck in the air")
    return;
  }

  // Never let the local "floating, stuck" 5 s safety timer respawn a remote
  // puppet; the owner PC is authoritative for their own deaths/respawns.
  WriteGuestF32(base, physics_behaviour + kPhysicsStuckTimer, 0.0f);

  const PlayerSnapshot& latest = rs.history.back();
  const int local_lvl = session_sync::CurrentLevelId(base);
  if (session_sync::InTransitionOrCutsceneGrace() ||
      ((latest.flags & kFlagRidingTitan) != 0) != (more_players::TitanOfPlayer(remote_slot) != 0) ||
      (latest.level_id >= 0 && local_lvl >= 0 && int(latest.level_id) != local_lvl)) {
    return;
  }

  float target_pos[3] = {0, 0, 0};
  float target_vel[3] = {0, 0, 0};
  float target_yaw = 0.0f;
  if (!SampleRemoteStateLocked(remote_slot, Clock::now(), target_pos, target_vel, target_yaw)) {
    return;
  }

  action_sync::HeldFacing(actor, target_yaw);  // a fight state begins: its own facing first

  // Apply owner facing yaw to the actor's 4x4 world matrix (rows 0 & 2).
  if (REXCVAR_GET(debug_online_movement)) {
    TraceMovementBody(base, "copy", remote_slot, latest.seq);
  }
  uint32_t mat = 0;
  if (ReadGuestU32(base, actor + kActorMatrix, mat) && mat) {
    net::WriteCopyFacing(base, actor, mat, target_yaw);
  }
}

void NoteLocalSpin(int player) {
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || player != g_net.local_slot) return;
  // Send ONE immediate 2-byte spin event right now (do NOT also latch into the
  // next 30 Hz snapshot, which caused remote Crash to queue a second spin!).
  if (g_net.transport && g_net.transport->IsOpen()) {
    uint8_t msg[2] = {kMsgSpin, uint8_t(player)};
    if (g_net.is_host) {
      g_net.transport->Broadcast(msg, sizeof(msg), /*reliable=*/false);
    } else {
      g_net.transport->Send(g_net.host_peer, msg, sizeof(msg), /*reliable=*/false);
    }
    g_net.packets_sent++;
    if (REXCVAR_GET(debug_online_trace)) {
      REXLOG_INFO("OnlineTrace: TX kMsgSpin for P{}", player + 1);
    }
  }
}

// A pocket the puppet never got to use (it was mid-animation, a cutscene
// started) must not fire seconds later out of nowhere.
constexpr auto kPocketLifetime = std::chrono::milliseconds(1500);

void GrantRemotePress(int player, uint8_t event) {
  if (player < 0 || player >= kMaxPlayers || PocketKind(event) < 0) return;
  {
    std::lock_guard lock(g_net.mutex);
    if (!g_net.active || player == g_net.local_slot) return;
    RemoteSlot& rs = g_net.slots[player];
    const size_t e = size_t(PocketKind(event));
    rs.pending_pockets[e] = std::min(rs.pending_pockets[e] + 1, 2);
    rs.pocket_at[e] = Clock::now();
  }
  action_sync::AllowOwnDecisions(player, 700);
}

void NoteLocalPocket(int player, uint8_t event) {
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || player != g_net.local_slot) return;
  if (!g_net.transport || !g_net.transport->IsOpen()) return;
  // Reliable: a lost swap would leave the titans different on two screens
  // until session_sync's titan check repairs them (~2 s).
  uint8_t msg[3] = {kMsgPocket, uint8_t(player), event};
  if (g_net.is_host) {
    g_net.transport->Broadcast(msg, sizeof(msg), /*reliable=*/true);
  } else {
    g_net.transport->Send(g_net.host_peer, msg, sizeof(msg), /*reliable=*/true);
  }
  g_net.packets_sent++;
  if (REXCVAR_GET(debug_online_trace)) {
    REXLOG_INFO("OnlineTrace: TX kMsgPocket for P{} (event {})", player + 1, event);
  }
}

Clock::time_point LastRemoteTitanPress(int player) {
  if (player < 0 || player >= kMaxPlayers) return {};
  std::lock_guard lock(g_net.mutex);
  Clock::time_point last{};
  for (const auto& t : g_net.slots[player].pocket_at) last = std::max(last, t);
  return last;
}

int PocketKind(uint8_t event) {
  switch (event) {
    case 37: return 0;  // ENEMY map 6: riding RB = pocket / swap
    case 14: return 1;  // PLAYER map 5: on foot RB = take the pocketed one out
    case 23: return 2;  // ENEMY map 6: riding B = get off, or jack the next titan (pockets the old one)
    case 2: return 3;   // GENERAL map 4: the same B, asked through the titan's controller
    default: return -1;
  }
}

bool TakeRemotePocket(int player, uint8_t event) {
  if (player < 0 || player >= kMaxPlayers) return false;
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || player == g_net.local_slot) return false;
  RemoteSlot& rs = g_net.slots[player];
  if (PocketKind(event) < 0) return false;
  const size_t e = size_t(PocketKind(event));
  if (rs.pending_pockets[e] <= 0) return false;
  if (Clock::now() - rs.pocket_at[e] > kPocketLifetime) {
    rs.pending_pockets[e] = 0;
    return false;
  }
  rs.pending_pockets[e]--;
  if (REXCVAR_GET(debug_online_trace)) {
    REXLOG_INFO("OnlineTrace: P{} puppet used an accepted pocket press (event {})", player + 1, event);
  }
  return true;
}

// ONLINE COMBOS (2026-11-28): every other player's combo meter here follows
// the count their own PC sent (players/more_players.h SetComboFromOwner).
void ApplyRemoteCombos(PPCContext& ctx, uint8_t* base) {
  std::array<int, kMaxPlayers> hits{};
  std::array<bool, kMaxPlayers> have{};
  {
    std::lock_guard lock(g_net.mutex);
    if (!g_net.active || g_net.local_slot < 0) return;
    for (int p = 0; p < kMaxPlayers; ++p) {
      const RemoteSlot& rs = g_net.slots[p];
      if (p == g_net.local_slot || !rs.connected || !rs.has_snapshot || rs.history.empty()) continue;
      const PlayerSnapshot& last = rs.history.back();
      if (!(last.flags2 & kFlag2HasCombo)) continue;
      hits[p] = last.combo_hits;
      have[p] = true;
    }
  }
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (!have[p]) continue;
    int here = 0, level = 0;
    if (DebugTraceOn() && more_players_frontend::ComboOf(p, here, level) && here != hits[p]) {
      REXLOG_INFO("OnlineTrace: P{} combo here {} -> their PC's {}", p + 1, here, hits[p]);
    }
    more_players_frontend::SetComboFromOwner(ctx, base, p, hits[p]);
  }
}

void ApplyRemoteHealth(PPCContext& ctx, uint8_t* base) {
  struct Want {
    int player;
    float hitpoints, max_hitpoints;
  };
  Want wants[kMaxPlayers];
  int count = 0;
  float my_hit = 0.0f;
  int my_slot = -1;
  {
    std::lock_guard lock(g_net.mutex);
    if (!g_net.active || !more_players::InPlay()) return;
    if (g_net.local_slot >= 0 && g_net.local_slot < kMaxPlayers) {
      my_slot = g_net.local_slot;
      my_hit = g_net.slots[my_slot].incoming_hit;
      g_net.slots[my_slot].incoming_hit = 0.0f;
    }
    for (int p = 0; p < kMaxPlayers; ++p) {
      if (p == g_net.local_slot) continue;
      const RemoteSlot& rs = g_net.slots[p];
      if (!rs.connected || !rs.has_snapshot || rs.history.empty()) continue;
      const PlayerSnapshot& last = rs.history.back();
      if (!(last.flags & kFlagHasHealth) || !(last.flags & kFlagHasActor)) continue;
      if (Clock::now() - last.recv_time > std::chrono::milliseconds(500)) continue;
      // Same body on both PCs only: while a titan mount / dismount / pocket
      // is still being matched here, the owner's titan health must not land
      // on our copy of their Crash (or the other way round).
      const bool rides_here = more_players::TitanOfPlayer(p) != 0;
      if (rides_here != ((last.flags & kFlagRidingTitan) != 0)) continue;
      if (ReadCoOpState(base, p) != 2 || last.coop_state != 2) continue;  // on foot / riding only
      wants[count++] = {p, last.hitpoints, last.max_hitpoints};
    }
  }
  if (session_sync::InTransitionOrCutsceneGrace()) return;
  // An enemy's hit the host saw land on us: our own health, through the
  // game's change routine (health bar, death); no hurt animation (the enemy
  // swung on the host's screen only).
  if (my_slot >= 0 && my_hit < 0.0f) {
    float hp = 0.0f, max_hp = 0.0f;
    if (cheats::PlayerHealth(my_slot, hp, max_hp)) {
      cheats::SetPlayerHealthFromNetwork(ctx, base, my_slot, hp + my_hit);
    }
  }
  // Outside the lock: the game's routine runs our hooks (and maybe a death).
  for (int i = 0; i < count; ++i) {
    // Riding on both PCs, but not the same titan: right after a swap their PC
    // already speaks of the one that came out while our copy still sits on the
    // other, which got the new one's health and took it into the pocket (seen:
    // 70 of 70 there, 60 here, for the rest of the session).
    float here = 0.0f, max = 0.0f;
    if (!cheats::PlayerHealth(wants[i].player, here, max) || std::fabs(max - wants[i].max_hitpoints) > 0.5f) continue;
    cheats::SetPlayerHealthFromNetwork(ctx, base, wants[i].player, wants[i].hitpoints);
  }
}

namespace {
thread_local int t_hit_depth = 0;
thread_local bool t_remote_hitter_on_enemy = false;
thread_local int t_remote_victim = -1;
thread_local bool t_forward = false;
thread_local float t_victim_damage = 0.0f;
thread_local int t_by = -1;
}  // namespace

OnlineHitScope::OnlineHitScope(bool remote_hitter_on_enemy, int remote_victim, bool forward, int by) {
  if (t_hit_depth++ > 0) return;  // a message inside a message: the outer one counts
  t_by = by;
  t_remote_hitter_on_enemy = remote_hitter_on_enemy;
  t_remote_victim = remote_victim;
  t_forward = forward;
  t_victim_damage = 0.0f;
}

OnlineHitScope::~OnlineHitScope() {
  if (--t_hit_depth > 0) return;
  const bool send = t_forward && t_remote_victim >= 0 && t_victim_damage < -1e-4f;
  const int victim = t_remote_victim;
  const float damage = t_victim_damage;
  t_remote_hitter_on_enemy = false;
  t_remote_victim = -1;
  t_forward = false;
  t_victim_damage = 0.0f;
  t_by = -1;
  if (!send) return;
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || !g_net.is_host || !g_net.transport || !g_net.transport->IsOpen()) return;
  uint8_t msg[6] = {kMsgPlayerHit, uint8_t(victim)};
  PutF32(msg + 2, damage);
  g_net.transport->Broadcast(msg, sizeof(msg), /*reliable=*/true);
  g_net.packets_sent++;
  if (REXCVAR_GET(debug_online_trace)) {
    REXLOG_INFO("OnlineTrace: TX kMsgPlayerHit for P{} ({:.1f}): an enemy hit them here", victim + 1, damage);
  }
}

namespace {
thread_local int t_shown_hits = 0;
}
ShownHitScope::ShownHitScope() { ++t_shown_hits; }
ShownHitScope::~ShownHitScope() { --t_shown_hits; }
bool HitOnlyShown() { return t_shown_hits > 0; }

bool HitByRemotePlayerOnEnemy() { return t_hit_depth > 0 && t_remote_hitter_on_enemy; }
bool HitByLocalOnThisPc() { return t_hit_depth > 0 && t_by == g_net.local_slot; }
bool HitByNonLocalOnThisPc() { return t_hit_depth > 0 && t_by != g_net.local_slot; }

void NoteRemotePlayerDamage(float delta) {
  if (t_hit_depth > 0 && t_remote_victim >= 0 && delta < 0.0f) t_victim_damage += delta;
}

void SetLocalSpinHolding(int player, bool holding) {
  std::lock_guard lock(g_net.mutex);
  if (g_net.active && player == g_net.local_slot) {
    g_net.local_spin_holding = holding;
  }
}

bool TakeRemoteSpin(int player) {
  if (player < 0 || player >= kMaxPlayers) return false;
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || player == g_net.local_slot) return false;
  RemoteSlot& rs = g_net.slots[player];
  if (!rs.pending_spin) return false;
  rs.pending_spin = false;
  return true;
}

bool RemoteSpinHolding(int player) {
  if (player < 0 || player >= kMaxPlayers) return false;
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || player == g_net.local_slot) return false;
  return g_net.slots[player].spin_holding;
}

void SetLocalReticle(int player, float x, float y) {
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || player != g_net.local_slot) return;
  if (!std::isfinite(x) || !std::isfinite(y)) return;
  g_net.has_local_reticle = true;
  g_net.local_reticle_x = x;
  g_net.local_reticle_y = y;
}

bool GetRemoteOwnerPosition(int player, float out[3]) {
  if (player < 0 || player >= kMaxPlayers) return false;
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || player == g_net.local_slot) return false;
  const RemoteSlot& rs = g_net.slots[player];
  if (!rs.connected || !rs.has_snapshot || rs.history.empty()) return false;
  const PlayerSnapshot& latest = rs.history.back();
  for (int i = 0; i < 3; ++i) out[i] = latest.pos[i];
  return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
}

bool GetRemoteCamera(int player, float eye[3], float forward[3]) {
  if (player < 0 || player >= kMaxPlayers) return false;
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || player == g_net.local_slot) return false;
  const RemoteSlot& rs = g_net.slots[player];
  if (!rs.connected || !rs.has_snapshot || rs.history.empty()) return false;
  const PlayerSnapshot& latest = rs.history.back();
  if (!(latest.flags2 & kFlag2HasCamera)) return false;
  for (int i = 0; i < 3; ++i) {
    eye[i] = latest.pos[i] + float(latest.camera_offset[i]) / 256.0f;
    forward[i] = float(latest.camera_forward[i]) / 32767.0f;
  }
  return std::isfinite(eye[0]) && std::isfinite(eye[1]) && std::isfinite(eye[2]) &&
         forward[0] * forward[0] + forward[1] * forward[1] + forward[2] * forward[2] > 0.5f;
}

bool GetRemoteReticle(int player, float& out_x, float& out_y) {
  if (player < 0 || player >= kMaxPlayers) return false;
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || player == g_net.local_slot) return false;
  const RemoteSlot& rs = g_net.slots[player];
  if (!rs.connected || !rs.has_snapshot || rs.history.empty()) return false;
  const PlayerSnapshot& latest = rs.history.back();
  if (!(latest.flags & kFlagHasReticle)) return false;
  out_x = latest.reticle_x;
  out_y = latest.reticle_y;
  return true;
}

bool BlockRemoteMaskEntry(int player) {
  if (!g_net.active.load(std::memory_order_relaxed)) return false;
  if (player < 0 || player >= kMaxPlayers) return false;
  if (player == g_net.local_slot.load(std::memory_order_relaxed)) return false;
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || player == g_net.local_slot) return false;
  const RemoteSlot& rs = g_net.slots[player];
  if (!rs.connected) return false;
  // Masks by announcement (mask_sync.h): only when the owner's PC said so.
  if (mask_sync::On()) return !mask_sync::WantsMask(player);
  // Block mask entry on other PCs unless the owner's own PC has actually
  // transitioned into state 3 (entering mask) or 1 (mask).
  if (!rs.has_snapshot || rs.history.empty()) return true;
  const uint8_t remote_state = rs.history.back().coop_state;
  return (remote_state != 1 && remote_state != 3);
}

void FinishLocalPhysics(uint8_t* base, uint32_t physics_behaviour, bool on_ground) {
  if (!g_net.active.load(std::memory_order_relaxed)) return;
  const int slot = g_net.local_slot.load(std::memory_order_relaxed);
  if (slot < 0 || !more_players::InPlay() || more_players::Loading()) return;
  uint32_t actor = 0;
  if (!ReadGuestU32(base, physics_behaviour + kPhysicsActor, actor) || !actor) return;
  const uint32_t titan = more_players::TitanOfPlayer(slot);
  const uint32_t body = titan ? titan : more_players::CharacterOfPlayer(slot);
  if (actor != body) return;
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || g_net.local_slot != slot) return;
  g_net.local_on_ground = on_ground;
  if (ReadCoOpState(base, slot) == 2) {
    const auto now = Clock::now();
    g_net.last_local_physics_time = now;
    // In particular at 30 FPS, the poll can read last frame's body just
    // before the new physics step (findings/72 s.14). Send after the step.
    if (REXCVAR_GET(debug_online_movement)) TraceMovementBody(base, "own", slot, 0);
    SendLocalSnapshotLocked(base, now, physics_behaviour);
  }
}

int RemoteOnGroundOverride(uint8_t* base, uint32_t physics_behaviour) {
  if (!g_net.active.load(std::memory_order_relaxed)) return -1;
  const int local = g_net.local_slot.load(std::memory_order_relaxed);
  if (local < 0 || !more_players::InPlay() || more_players::Loading()) return -1;
  uint32_t actor = 0;
  if (!ReadGuestU32(base, physics_behaviour + kPhysicsActor, actor) || !actor) return -1;

  int remote_slot = -1;
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (p == local) continue;
    const uint32_t titan = more_players::TitanOfPlayer(p);
    const uint32_t body = titan ? titan : more_players::CharacterOfPlayer(p);
    if (body == actor) {
      remote_slot = p;
      break;
    }
  }
  if (remote_slot < 0) return -1;

  std::lock_guard lock(g_net.mutex);
  const RemoteSlot& rs = g_net.slots[remote_slot];
  if (!rs.connected || !rs.has_snapshot || rs.history.empty()) return -1;
  if (ReadCoOpState(base, remote_slot) != 2 || rs.history.back().coop_state != 2) return -1;
  return (rs.history.back().flags & kFlagOnGround) ? 1 : 0;
}

void SendToHost(const uint8_t* data, size_t size, bool reliable) {
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || g_net.is_host || !g_net.transport || !g_net.transport->IsOpen()) return;
  g_net.transport->Send(g_net.host_peer, data, size, reliable);
  g_net.packets_sent++;
}

void BroadcastFromHost(const uint8_t* data, size_t size, bool reliable) {
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || !g_net.is_host || !g_net.transport || !g_net.transport->IsOpen()) return;
  g_net.transport->Broadcast(data, size, reliable);
  g_net.packets_sent++;
}

void SendToPeerFromHost(uint32_t peer, const uint8_t* data, size_t size, bool reliable) {
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || !g_net.is_host || !g_net.transport || !g_net.transport->IsOpen()) return;
  g_net.transport->Send(peer, data, size, reliable);
  g_net.packets_sent++;
}

bool DebugTraceOn() { return REXCVAR_GET(debug_online_trace); }

bool PuppetOnFoot(int p) {
  if (p < 0 || p >= kMaxPlayers || !more_players::InPlay() || more_players::Loading()) return false;
  // Their PC said "mask": the copy's own tree must be free to take the forced
  // switch's CoOpBecomeMask (a driven copy decides nothing; mask_sync.h).
  if (mask_sync::WantsMask(p)) return false;
  if (session_sync::InTransitionOrCutsceneGrace()) return false;
  uint8_t* base = rex::system::kernel_memory()->virtual_membase();
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active || p == g_net.local_slot) return false;
  const RemoteSlot& rs = g_net.slots[p];
  if (!rs.connected || !rs.has_snapshot || rs.history.empty()) return false;
  const PlayerSnapshot& latest = rs.history.back();
  if (latest.coop_state != 2 || ReadCoOpState(base, p) != 2) return false;
  const int here = session_sync::CurrentLevelId(base);
  return latest.level_id < 0 || here < 0 || int(latest.level_id) == here;
}

std::string DebugStatus(uint8_t* base) {
  std::lock_guard lock(g_net.mutex);
  if (!g_net.active) return "online: off\n";
  const int ls = g_net.local_slot.load();
  const uint32_t cm = g_net.connected_mask.load();
  std::string out = fmt::format(
      "online: {} | local_slot={} (P{}) | roster=0x{:X} | rtt={:.1f}ms | tx={} rx={} | "
      "puppet_updates={}\n",
      g_net.is_host ? "HOST" : "CLIENT", ls, ls >= 0 ? ls + 1 : 0, cm, g_net.rtt_ms,
      g_net.packets_sent, g_net.packets_recv, g_net.remote_physics_applied);
  for (int p = 0; p < kMaxPlayers; ++p) {
    if (!(g_net.connected_mask & (1u << p)) && p != g_net.local_slot) continue;
    const uint32_t st = base ? ReadCoOpState(base, p) : 0;
    const RemoteSlot& rs = g_net.slots[p];
    if (p == g_net.local_slot) {
      out += fmt::format("  P{} [LOCAL]  coop_state={}\n", p + 1, st);
    } else if (rs.has_snapshot && !rs.history.empty()) {
      const auto& s = rs.history.back();
      out += fmt::format("  P{} [REMOTE] coop_state={} (remote={}) seq={} pos=({:.2f},{:.2f},{:.2f}) "
                         "yaw={:.2f}\n",
                         p + 1, st, s.coop_state, s.seq, s.pos[0], s.pos[1], s.pos[2], s.yaw);
    } else {
      out += fmt::format("  P{} [REMOTE] coop_state={} (no snapshot yet)\n", p + 1, st);
    }
  }
  out += world_sync::DebugStatus();
  out += objective_sync::DebugStatus();
  out += progress_sync::DebugStatus();
  out += loading_sync::DebugStatus();
  out += orb_sync::DebugStatus();
  out += "  " + hit_sync::DebugStatus() + "\n";
  out += "  " + platform_sync::DebugStatus() + "\n";
  out += enemy_input::DebugStatus();
  out += session_sync::DebugStatus() + "\n";
  return out;
}

// THE LOBBY'S KICK (net/lobby.h Kick): the guest is told (a refusal it obeys
// even while in the session) and its slot dropped like a guest who left.
static void HostRemoveSlot(int slot, uint8_t reason) {
  std::lock_guard lock(g_net.mutex);
  if (!g_net.is_host || !g_net.transport || slot < 1 || slot >= kMaxPlayers || !g_net.slots[slot].connected) return;
  const PeerId peer = g_net.slots[slot].peer;
  const uint8_t msg[3] = {kMsgRefuse, reason, 0};
  g_net.transport->Send(peer, msg, sizeof(msg), /*reliable=*/true);
  g_net.transport->Admit(peer, false);
  ClearRemoteSlotLocked(slot);
  lost_controller::NetworkLeft(slot);
  HostBroadcastRosterLocked(slot, kRosterLeft);
  if (reason == kRefuseTooSlow) {
    // TR: Online: a card on the message bar: that player's PC never finished loading, the others play on.
    PlayerCard(slot, u"took too long to load");
  } else {
    // TR: Online: a card on the message bar when the host removed a player.
    PlayerCard(slot, u"was removed from the session");
  }
}
void HostKickSlot(int slot) { HostRemoveSlot(slot, kRefuseKicked); }
void HostKickSlow(int slot) {
  HostRemoveSlot(slot, kRefuseTooSlow);
  lobby::Forget(slot);
}

std::u16string TakeLastRefusal(int* reason) {
  std::lock_guard lock(g_net.mutex);
  std::u16string out;
  out.swap(g_net.last_refusal);
  if (reason) *reason = g_net.last_refusal_code;
  return out;
}

}  // namespace net
