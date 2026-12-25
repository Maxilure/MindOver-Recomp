// =============================================================================
// net/mask_sync.cpp -- online masks by announcement, not by B (see the .h).
//
// Tables read here (more_players.h, findings/26 s.2):
//   0x8259B11C u32[4] co-op state (ECoOpPlayerState: 0 not joined, 1 MASK,
//              2 IN_GAME, 3 ENTERING_MASK)
//   0x824F3C38 u32[4] co-op sub-state (4 forced out of the mask, 5 BEING_FORCED_
//              INTO_MASK, 6 dropped out, 7 DYING, 9 nothing going on)
// =============================================================================
#include "mask_sync.h"

#include <array>
#include <chrono>
#include <mutex>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../players/lost_controller.h"
#include "../players/more_players.h"
#include "action_sync.h"
#include "session_sync.h"
#include "state_sync.h"

// (2026-12-18, user: online features are not switches: "it's always on, that's the point
// of online". The flag online_mask_events was removed; this is always on online.)

namespace net::mask_sync {
namespace {

using Clock = std::chrono::steady_clock;
constexpr int kPlayers = 4;
constexpr uint32_t kCoOpState = 0x8259B11C, kSubState = 0x824F3C38;
constexpr uint32_t kSubForcedOutOfMask = 4, kSubForcedIntoMask = 5, kSubDroppedOut = 6, kSubDying = 7,
                   kSubNothing = 9;
constexpr uint8_t kNoHost = 0xFF;
// Crash.bfig states of a mask round trip (traced 2026-11-27, both PCs):
// on foot -> 995 (exit 994, entering) -> 999 (exit 998, the mask);
// a mask -> 1037 (exit 1036, leaving) -> 28 -> 587 -> 316 (ordinary ground states).
// Joining as a mask enters 999 too (exit 1054).
constexpr int kNodeEnterMask = 995, kNodeMask = 999, kNodeLeaveMask = 1037;
// A copy that hasn't followed after this long: said once in the log (the
// forced switch keeps being asked; the next announcement restarts it).
constexpr auto kSlow = std::chrono::seconds(4);

uint8_t* Guest(uint32_t a) { return rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a); }
uint32_t Read32(uint32_t a) {
  const uint8_t* p = Guest(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Write32(uint32_t a, uint32_t v) {
  uint8_t* p = Guest(a);
  p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}
uint32_t CoOp(int p) { return Read32(kCoOpState + 4 * uint32_t(p)); }
uint32_t Sub(int p) { return Read32(kSubState + 4 * uint32_t(p)); }

struct Wanted {           // the newest co-op state an owner announced
  bool valid = false;
  uint32_t seq = 0;
  uint8_t state = 0;      // 1 mask, 2 on foot, 3 entering a mask
  uint8_t host = kNoHost;
  Clock::time_point since;  // when it arrived (for the "slow" note)
  bool slow_noted = false;
  // The copy got there once: this announcement is DONE. Not enforced after
  // that: the game may move the copy itself (a disconnected carrier's rider
  // stepping in, lost_controller ONLINE), and the owner's PC, doing the same,
  // announces the result. Enforcing forever fought those.
  bool done = false;
  bool drop_asked = false;  // state 0: the copy's drop out was asked and taken (Follow)
  Clock::time_point drop_retry{};  // refused: not asked again before this
  bool dying = false;              // their own PC: sub-state DYING right now
  bool dead = false;               // their own PC: the alive byte is 0 right now
  Clock::time_point died_at{};     // when it began to say so; {} = taken / none (OwnerDied)
  Clock::time_point death_taken{};  // when the level's rule here first read it
  Clock::time_point dying_since{};  // the copy is DYING here though they aren't (ClearStaleDying)
  // Out of step AFTER done (OUT OF STEP FOR GOOD, Follow): since when.
  Clock::time_point off_since{};
};
// OUT OF STEP FOR GOOD (2026-12-23 playtest, 200+ ms): the host's copy of the
// guest became a mask on the host's back (a false local death: the copy was
// trapped under the ground after a dig) while the guest ran around on foot,
// for up to 2 minutes: the owner had nothing new to announce, and a DONE
// announcement was never looked at again. Now a done one is checked every
// frame; out of step for kRepairAfter (longer than a real change takes to be
// announced: the owner's PC sees the same game move and says so) it is
// followed again.
constexpr auto kRepairAfter = std::chrono::seconds(3);
constexpr auto kDropRetry = std::chrono::seconds(1);
// The announced state byte: the co-op state, plus this bit while DYING.
constexpr uint8_t kDyingBit = 0x80;
constexpr uint8_t kDeadBit = 0x40;  // ... and this one while dead (the alive byte)
constexpr uint32_t kAliveBytes = 0x825B002C;  // game object +36: a byte per player, 0 = dead
constexpr auto kDeathNews = std::chrono::seconds(3);           // a death no rule took is old news
constexpr auto kDeathTaken = std::chrono::milliseconds(500);  // read once: true this much longer
constexpr auto kStaleDying = std::chrono::seconds(1);  // longer than the two PCs' deaths are apart

std::mutex g_mutex;
std::array<Wanted, kPlayers> g_wanted{};
// Owner side: what we last announced (state + host), and the counter.
uint32_t g_sent_state = ~0u;
int g_sent_host = -2;
bool g_sent_dying = false;
bool g_sent_dead = false;
uint32_t g_seq = 0;
// Said again every kRepeat even without a change: a PC that connected later
// (or reset) learns where we stand; repeats are harmless (newest wins).
Clock::time_point g_sent_at{};
constexpr auto kRepeat = std::chrono::seconds(2);

bool Trace() { return net::DebugTraceOn(); }
bool IsMaskState(uint8_t s) { return s == 1 || s == 3; }

// OWNER: our player's co-op state (and host) changed -> announce it.
void SendOurChanges(int local) {
  const uint32_t state = CoOp(local);
  const int host = state == 1 ? more_players::MaskHostOf(local) : -1;
  const bool dying = Sub(local) == kSubDying;
  const bool dead = state == 2 && *Guest(kAliveBytes + uint32_t(local)) == 0;
  const auto now = Clock::now();
  if (state == g_sent_state && host == g_sent_host && dying == g_sent_dying && dead == g_sent_dead &&
      now - g_sent_at < kRepeat) {
    return;
  }
  const bool changed = state != g_sent_state || host != g_sent_host;
  g_sent_at = now;
  g_sent_state = state;
  g_sent_host = host;
  g_sent_dying = dying;
  if (dead && !g_sent_dead) REXLOG_INFO("Online: we died here: the others' level rules are told");
  g_sent_dead = dead;
  // State 0 too (2026-12-18): a player who DIED (the scripts' death rule drops
  // them out) or dropped out is "not joined" on their own PC at once, but their
  // copies stayed standing on every other PC until they came back as a mask
  // ~5 s later (4-PC desert test). Joining again is still the join path's
  // (state_sync's START pulse).
  std::vector<uint8_t> msg(kMaskSize, 0);
  msg[0] = kMsgMask;
  msg[1] = uint8_t(local);
  msg[2] = uint8_t(state) | (dying ? kDyingBit : 0) | (dead ? kDeadBit : 0);
  msg[3] = host >= 0 ? uint8_t(host) : kNoHost;
  uint32_t seq;
  {
    std::lock_guard lock(g_mutex);
    seq = ++g_seq;
  }
  for (int i = 0; i < 4; ++i) msg[4 + i] = uint8_t(seq >> (8 * i));
  action_sync::QueueMessage(std::move(msg));  // same queue as our fight-tree states: order kept
  if (Trace() && changed) {
    REXLOG_INFO("OnlineTrace: P{} co-op state {} (host P{}) announced (#{})", local + 1, state,
                host >= 0 ? host + 1 : 0, seq);
  }
}

// A COPY LEFT "DYING" (2026-12-23, findings/72 s.21.3). A player whose death
// ends in the checkpoint restart leaves sub-state DYING (7) on their own PC
// through the restart. Their copy got the death (the replayed state 880 sets 7)
// but not the restart, and stayed DYING for good while running around in full
// health. A join asks its partner's sub-state (sub_822355B0, 0x822355FC) and is
// refused while that is 7: whoever had to rejoin next to such a copy pressed
// START for nothing, for ever. The owner now says whether they are dying.
void ClearStaleDying(int p, Wanted& w) {
  if (Sub(p) != kSubDying || w.dying || w.state == 0) {
    w.dying_since = {};
    return;
  }
  const auto now = Clock::now();
  if (w.dying_since == Clock::time_point{}) w.dying_since = now;
  if (now - w.dying_since < kStaleDying) return;
  w.dying_since = {};
  Write32(kSubState + 4 * uint32_t(p), kSubNothing);
  REXLOG_INFO("Online: P{}'s copy was still marked as dying, their PC says they aren't: cleared", p + 1);
}

// COPY: make player p's copy follow its owner's announced state.
void Follow(PPCContext& ctx, uint8_t* base, int p, Wanted& w) {
  const uint32_t here = CoOp(p), sub = Sub(p);
  if (w.done) {
    // OUT OF STEP FOR GOOD (above): masks and on foot only (an owner who is
    // out decides their own rejoin).
    const bool in_step = w.state == 0 || here == 0 ||
                         (IsMaskState(w.state) ? (here == 1 || here == 3) : here == 2);
    if (in_step) {
      w.off_since = {};
      return;
    }
    const auto now = Clock::now();
    if (w.off_since == Clock::time_point{}) w.off_since = now;
    if (now - w.off_since < kRepairAfter) return;
    REXLOG_WARN("Online: P{}'s copy is {} here but {} on their PC for {} s: made to follow again", p + 1,
                here == 1 ? "a mask" : here == 3 ? "entering a mask" : "on foot",
                IsMaskState(w.state) ? "a mask" : "on foot",
                std::chrono::duration_cast<std::chrono::seconds>(kRepairAfter).count());
    w.done = false;
    w.since = now;
    w.slow_noted = false;
    w.off_since = {};
  }
  // OUT ON THEIR PC (died or dropped out): the copy drops out the game's own
  // way (lost_controller::DropOut = the pause menu's Drop Out, what the death
  // rule does too). Refused (the last Crash on foot can't leave) = asked again
  // every kDropRetry, so the copy goes once somebody else is on foot
  // (SOMEONE ON FOOT below); the owner's next state is followed as usual.
  if (w.state == 0) {
    if (here == 0) {
      w.done = true;
    } else if (!w.drop_asked && sub != kSubDroppedOut && sub != kSubDying && Clock::now() >= w.drop_retry) {
      const bool again = w.drop_retry != Clock::time_point{};
      // After a refusal, masks have gathered on the copy (rejoins, there was
      // nobody else): they go to whoever is on foot now, or the game's Drop Out
      // would throw them all off. The first time it's the ordinary Drop Out.
      for (int q = 0; again && q < kPlayers; ++q) {
        if (q == p || CoOp(q) != 2) continue;
        more_players::MoveMasks(ctx, base, p, q);
        break;
      }
      const bool ok = lost_controller::DropOut(ctx, base, p, "their PC says they are out (death / drop out)");
      w.drop_asked = ok;
      w.drop_retry = Clock::now() + kDropRetry;
      if (Trace() && (ok || !again)) REXLOG_INFO("OnlineTrace: P{} copy drops out like its owner (#{}): {}", p + 1, w.seq,
                                ok ? "asked" : "refused");
    }
    return;
  }
  if (here == 0) {  // not joined here yet: the join comes first (state_sync)
    w.since = Clock::now();  // (the "slow" clock starts once the copy can follow)
    return;
  }
  const bool want_mask = IsMaskState(w.state);
  bool matched = false;
  if (want_mask) {
    if (here == 2) {
      // The game's forced switch: the copy's tree takes CoOpBecomeMask itself.
      // Not over a drop out / a death already under way (6 / 7).
      // And not with nobody to ride (TWO MASKS OF EACH OTHER below): it waits.
      if (sub != kSubForcedIntoMask && sub != kSubDroppedOut && sub != kSubDying && more_players::SomeoneCanCarry(p)) {
        Write32(kSubState + 4 * uint32_t(p), kSubForcedIntoMask);
        if (Trace()) REXLOG_INFO("OnlineTrace: P{} copy forced into a mask (owner's #{})", p + 1, w.seq);
      }
    } else if (here == 1 && w.host != kNoHost) {
      matched = true;
      // Same mask, other host (3-4 players: the game picks the nearest Crash on
      // foot here, the owner's picked theirs): moved onto the owner's host.
      const int host_here = more_players::MaskHostOf(p);
      if (host_here >= 0 && host_here != int(w.host) && CoOp(int(w.host)) == 2) {
        const bool moved = more_players::MoveMaskTo(ctx, base, p, int(w.host));
        REXLOG_INFO("Online: P{}'s mask rode P{} here, P{} on their PC: {}", p + 1, host_here + 1, w.host + 1,
                    moved ? "moved" : "NOT moved");
      }
    } else {
      matched = here == 1 || here == 3;
    }
  } else if (w.state == 2) {
    if (here == 1) {
      // First the owner's own leave state (1037, the backflip) gets its chance:
      // action_sync replays it on the copy (CopyIsMask). The forced switch below
      // is the fallback, after 0.6 s (it plays a plain pop-out, not the flip).
      if (Clock::now() - w.since < std::chrono::milliseconds(600)) return;
      if (sub != kSubForcedOutOfMask) {
        Write32(kSubState + 4 * uint32_t(p), kSubForcedOutOfMask);
        if (Trace()) REXLOG_INFO("OnlineTrace: P{} copy forced out of its mask (owner's #{})", p + 1, w.seq);
      }
    } else {
      matched = here == 2;  // (3: still entering; it leaves once it is a mask)
    }
  }
  if (matched) {
    w.slow_noted = false;
    w.done = true;
  } else if (!w.slow_noted && Clock::now() - w.since > kSlow) {
    w.slow_noted = true;
    REXLOG_WARN("Online: P{}'s copy still isn't {} (state {}, sub-state {}) {} s after their PC said so", p + 1,
                want_mask ? "a mask" : "on foot", here, Read32(kSubState + 4 * uint32_t(p)),
                std::chrono::duration_cast<std::chrono::seconds>(kSlow).count());
  }
}

// SOMEONE ON FOOT (2026-12-23, findings/72 s.21.2). The game never lets the last
// Crash on foot leave: their death is a restart at the checkpoint instead. But
// online each PC only knows its own player's death at once: three players who
// die in the same moment each still see the others standing, so each one "just"
// drops out, and comes back as a mask on a Crash whose owner is a mask too.
// Nobody controls anyone on foot. (Two players turning into each other's masks
// in the same moment end the same way.)
// So: when no connected player's OWN PC has them on foot for kNobodyOnFoot, the
// lowest-numbered one who is a mask comes out of it. Every PC picks the same
// player from the announcements, and only that player's PC acts; the others
// follow its announcement. Players still out rejoin as masks on them.
// (A lone player's death isn't this: their PC knows they are the last one and
// restarts at the checkpoint, never announcing "out".)
constexpr auto kNobodyOnFoot = std::chrono::milliseconds(1500);  // well over the announcements' delay
// TWO MASKS OF EACH OTHER (2026-12-24): B pressed by both players within the
// network's delay. On each PC the other was still on foot, so both went, and
// each copy was then forced into a mask of a mask: the pair carried each other
// off into the sky, one died, the other hung in the air on nobody and could do
// nothing. Now a copy only becomes a mask where somebody can carry it (Follow),
// and everybody being a mask is settled sooner than a death: it is never on
// the way to something else.
constexpr auto kEverybodyAMask = std::chrono::milliseconds(300);
Clock::time_point g_nobody_since{};

void KeepSomeoneOnFoot(int local, const std::array<Wanted, kPlayers>& wanted) {
  const uint32_t connected = net::ConnectedMask() | (1u << local);
  int pick = -1;
  bool on_foot = false, all_masks = true;
  for (int p = 0; p < kPlayers; ++p) {
    if (!((connected >> p) & 1)) continue;
    if (p != local && !wanted[p].valid) return;  // not heard from yet: can't tell
    const uint32_t state = p == local ? CoOp(p) : wanted[p].state;
    on_foot |= state == 2;
    all_masks &= state == 1 || state == 3;
    if ((state == 1 || state == 3) && pick < 0) pick = p;
  }
  const auto now = Clock::now();
  if (on_foot || pick < 0) {
    g_nobody_since = {};
    return;
  }
  if (g_nobody_since == Clock::time_point{}) g_nobody_since = now;
  if (now - g_nobody_since < (all_masks ? kEverybodyAMask : kNobodyOnFoot)) return;
  if (pick == local && CoOp(local) == 3) return;  // still turning into one: right after that
  g_nobody_since = now;  // (asked again after the same wait, should it not work)
  if (pick != local || Sub(local) == kSubForcedOutOfMask) return;
  REXLOG_INFO("Online: nobody is on foot on their own PC: player {} (here) comes out of the mask", local + 1);
  Write32(kSubState + 4 * uint32_t(local), kSubForcedOutOfMask);
}

}  // namespace

bool On() { return net::Active(); }

// While copies can't follow (loading, cutscene), the "slow" clocks wait too:
// an announcement that arrived under a loading screen isn't late.
static void HoldClocks() {
  std::lock_guard lock(g_mutex);
  for (Wanted& w : g_wanted) w.since = Clock::now();
  g_nobody_since = {};
}

void Tick(PPCContext& ctx, uint8_t* base) {
  if (!On()) return;
  if (!more_players::InPlay() || more_players::Loading()) {
    HoldClocks();
    return;
  }
  const int local = net::LocalSlot();
  if (local >= 0 && local < kPlayers) SendOurChanges(local);
  // Copies follow outside cutscenes / area changes only (the game moves
  // everyone itself then; the newest announcement waits).
  if (session_sync::InTransitionOrCutsceneGrace()) {
    HoldClocks();
    return;
  }
  std::array<Wanted, kPlayers> wanted;
  {
    std::lock_guard lock(g_mutex);
    wanted = g_wanted;
  }
  if (local >= 0 && local < kPlayers) KeepSomeoneOnFoot(local, wanted);
  for (int p = 0; p < kPlayers; ++p) {
    if (p == local || !wanted[p].valid) continue;
    ClearStaleDying(p, wanted[p]);
    Follow(ctx, base, p, wanted[p]);
    std::lock_guard lock(g_mutex);
    if (g_wanted[p].seq == wanted[p].seq) {
      g_wanted[p].slow_noted = wanted[p].slow_noted;
      g_wanted[p].since = wanted[p].since;
      g_wanted[p].done = wanted[p].done;
      g_wanted[p].off_since = wanted[p].off_since;
      g_wanted[p].drop_asked = wanted[p].drop_asked;
      g_wanted[p].drop_retry = wanted[p].drop_retry;
      g_wanted[p].dying_since = wanted[p].dying_since;
    }
  }
}

void OnReceive(const uint8_t* data, size_t size) {
  if (size < kMaskSize) return;
  const int p = data[1];
  if (p >= kPlayers) return;
  uint32_t seq = 0;
  for (int i = 0; i < 4; ++i) seq |= uint32_t(data[4 + i]) << (8 * i);
  std::lock_guard lock(g_mutex);
  Wanted& w = g_wanted[p];
  if (w.valid && int32_t(seq - w.seq) <= 0) return;  // older than what we have
  const uint8_t host = data[3] < kPlayers ? data[3] : kNoHost;
  const uint8_t state = data[2] & uint8_t(~(kDyingBit | kDeadBit));
  w.dying = (data[2] & kDyingBit) != 0;  // (no change of state: only noted)
  const bool dead = (data[2] & kDeadBit) != 0;
  if (dead && !w.dead) w.died_at = Clock::now(), w.death_taken = {};
  w.dead = dead;
  const bool changed = !w.valid || w.state != state || w.host != host;
  w.valid = true;
  w.seq = seq;
  if (!changed) return;  // a repeat: keeps `since` (the "slow" note counts from the change)
  w.state = state;
  w.host = host;
  w.since = Clock::now();
  w.slow_noted = false;
  w.done = false;
  w.drop_asked = false;
  w.drop_retry = {};
  w.off_since = {};
  if (Trace()) {
    REXLOG_INFO("OnlineTrace: P{} says co-op state {} (host {}) (#{})", p + 1, w.state,
                w.host != kNoHost ? int(w.host) + 1 : 0, seq);
  }
}

bool WantsMask(int p) {
  if (p < 0 || p >= kPlayers || !On()) return false;
  std::lock_guard lock(g_mutex);
  return g_wanted[p].valid && IsMaskState(g_wanted[p].state);
}

int WantedHost(int p) {
  if (p < 0 || p >= kPlayers || !On()) return -1;
  std::lock_guard lock(g_mutex);
  const Wanted& w = g_wanted[p];
  return w.valid && IsMaskState(w.state) && w.host != kNoHost ? int(w.host) : -1;
}

bool OwnerSaysOnFoot(int p) {
  if (p < 0 || p >= kPlayers || !On()) return false;
  std::lock_guard lock(g_mutex);
  return g_wanted[p].valid && g_wanted[p].state == 2;
}

bool OwnerDied(int p, bool take) {
  if (p < 0 || p >= kPlayers || !On()) return false;
  std::lock_guard lock(g_mutex);
  Wanted& w = g_wanted[p];
  if (!w.valid || w.died_at == Clock::time_point{}) return false;
  const auto now = Clock::now();
  const bool taken = w.death_taken != Clock::time_point{};
  if (taken ? now - w.death_taken > kDeathTaken : now - w.died_at > kDeathNews) {
    w.died_at = {};
    return false;
  }
  if (take && !taken) {
    w.death_taken = now;
    REXLOG_INFO("Online: P{} died on their PC and nobody else is on foot: the level starts over here too", p + 1);
  }
  return true;
}

bool OwnerSaysDying(int p) {
  if (p < 0 || p >= kPlayers || !On()) return false;
  std::lock_guard lock(g_mutex);
  return g_wanted[p].valid && (g_wanted[p].dying || g_wanted[p].dead);
}

bool CopyIsMask(int p) {
  return p >= 0 && p < kPlayers && On() && CoOp(p) == 1;
}

bool IsMaskTransitionNode(int node) {
  // OUT OF THE GAME (Crash.bfig 1051 CoOpNotJoinedGame, 1053 CanJoinGame, 1055
  // CoOpPlayerDead) too, 2026-12-25: the copy goes there by itself with its
  // drop-out (Follow, state 0). The owner's 1055 often gets here a moment
  // earlier (at high frame rates it always did), and put on a copy that is
  // still in the game it hides + attaches a player who counts as playing: the
  // drop-out right after it found him "hidden already" and left his body's
  // parts switched on. Seen as the dead partner lying on your shoulder.
  constexpr int kNodeOut = 1051, kNodeCanJoin = 1053, kNodeDeadOut = 1055;
  return node == kNodeEnterMask || node == kNodeMask || node == kNodeLeaveMask || node == kNodeOut ||
         node == kNodeCanJoin || node == kNodeDeadOut;
}

void Forget(int p) {
  if (p < 0 || p >= kPlayers) return;
  std::lock_guard lock(g_mutex);
  g_wanted[p] = {};
}

void Reset() {
  std::lock_guard lock(g_mutex);
  g_wanted = {};
  g_sent_state = ~0u;
  g_sent_host = -2;
  g_sent_dying = false;
  g_sent_dead = false;
  g_sent_at = {};
}

}  // namespace net::mask_sync
