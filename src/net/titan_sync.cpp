// =============================================================================
// net/titan_sync.cpp -- online titans: the owner says WHAT HAPPENED, every
// other PC replays that one step through the game's own question (see the .h).
// =============================================================================
#include "titan_sync.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../cheats/cheats.h"
#include "../cheats/spawn.h"
#include "../guest_memory.h"
#include "../players/more_players.h"
#include "action_sync.h"
#include "session_sync.h"
#include "state_sync.h"
#include "world_sync.h"

// (2026-12-18, user: online features are not switches: "it's always on, that's the point
// of online". The flag online_titan_events was removed; this is always on online.)

extern "C" REX_FUNC(__imp__sub_8214DD20);  // CJackingBehaviour::EnableJackedEffects (r3 it, r4 link too)

namespace net::titan_sync {
namespace {

void KeepJackedLook(PPCContext& ctx, uint8_t* base, int p);  // THE JACKED LOOK, below

using Clock = std::chrono::steady_clock;
constexpr int kPlayers = 4;
constexpr uint32_t kCoOpState = 0x8259B11C;  // u32 per player (more_players.h): 2 = in the game
// The game object 0x825B0008: +24 / +28 players 1-2's titans (more_players
// TitanOfPlayer), +32 THE POCKET: the pocketed CActor*, one for everyone. The
// game's pocket is really a two-place stack at 0x825A5474 / 0x825A5480 (12 B
// each; pocket = sub_8216D1D0 pushes the old entry down and puts the ridden
// titan on top + sets +32; take out = sub_8216D548 takes the OLDER entry when
// there are two, which is how a swap brings the other titan back).
constexpr uint32_t kPocketSlot = 0x825B0028;
constexpr uint8_t kEventPocket = 37;   // ENEMY map 6: RB riding (pocket, or swap with one pocketed)
constexpr uint8_t kEventTakeOut = 14;  // PLAYER map 5: RB on foot (take the pocketed one out)

// What happened to the owner's titans between two steady states.
enum Kind : uint8_t {
  kSnapshot = 0,  // no step: the state itself (every change + every 2 s), for the late check
  kPocket = 1,    // ridden -> pocket, now on foot
  kTakeOut = 2,   // pocket -> ridden
  kSwap = 3,      // ridden <-> pocketed (RB with one pocketed)
  kGetOff = 4,    // ridden one left in the world, on foot
  kMount = 5,     // mounted titan <target> (a jack, on foot)
};
const char* KindName(uint8_t k) {
  switch (k) {
    case kPocket: return "pocket";
    case kTakeOut: return "take out";
    case kSwap: return "swap";
    case kGetOff: return "get off";
    case kMount: return "mount";
    default: return "state";
  }
}

// The owner's values must hold for this many game frames before they count:
// the original's own swap has ONE frame with nothing ridden between the two
// titans (2026-11-28 single-player watch: (A, B) -> (0, A) -> (B, A) on some
// presses, one atomic (A, B) -> (B, A) frame on others). A 1-frame state is
// never a step.
constexpr int kSteadyFrames = 2;
constexpr auto kSnapshotEvery = std::chrono::seconds(2);
// A step that hasn't shown its result by then is dropped (logged); the
// late check below then compares states.
constexpr auto kStepTimeout = std::chrono::milliseconds(3000);
// The late check: the copy's riding / pocket state differs from the owner's
// for this long with no step under way = one step to fix it.
constexpr auto kLateCheck = std::chrono::seconds(4);
// TWO PLAYERS, ONE TITAN (2026-12-24 playtest: the player who had jacked
// it stood still, frozen, on the other's screen). Both press B at a knocked down titan
// within the network's delay: each gets on it on their own PC, and there the
// other's mount can't be played ("another player rides it here"). Both then
// played on in the same titan, each a statue on the other's screen, for good.
// Rule: the lowest-numbered player keeps it (so the host always does). The
// other PC hears that mount, and its own player gets off the game's way; the
// mount waits meanwhile, and is played as soon as the titan is free. A third
// PC, which may have put the wrong one on first, waits for the get off too.
constexpr auto kTieWait = std::chrono::seconds(8);
constexpr auto kTieAsk = std::chrono::milliseconds(700);  // the titan only asks "get off?" between moves

uint8_t* Guest(uint32_t a) { return rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a); }
uint32_t Read32(uint32_t a) {
  const uint8_t* p = Guest(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
uint32_t IdOf(uint32_t actor) { return actor ? net::world_sync::LastNetIdOf(actor) : 0; }
uint32_t Le32(const uint8_t* d) { return d[0] | d[1] << 8 | d[2] << 16 | uint32_t(d[3]) << 24; }
void PutLe32(std::vector<uint8_t>& m, size_t at, uint32_t v) {
  for (int i = 0; i < 4; ++i) m[at + i] = uint8_t(v >> (8 * i));
}
void PutLe32(uint8_t* at, uint32_t v) {
  for (int i = 0; i < 4; ++i) at[i] = uint8_t(v >> (8 * i));
}
void PutFloat(uint8_t* at, float f) {
  uint32_t w;
  std::memcpy(&w, &f, 4);
  PutLe32(at, w);
}
float LeFloat(const uint8_t* d) {
  const uint32_t w = Le32(d);
  float f;
  std::memcpy(&f, &w, 4);
  return std::isfinite(f) ? f : 0.0f;
}
bool Trace() { return net::DebugTraceOn(); }

struct Health {
  float now = 0.0f, max = 0.0f;  // max 0 = none
};
Health PocketHealth() {
  Health h;
  const uint32_t pocket = Read32(kPocketSlot);
  if (!pocket || !cheats::ActorHealth(pocket, h.now, h.max)) return {};
  return h;
}
// The pocketed titan gets the health another PC says it has. (Another maximum
// = another kind of titan: that word is about one that isn't in our pocket.)
void TakePocketHealth(const Health& want, const char* from) {
  const Health here = PocketHealth();
  if (want.max <= 0.0f || here.max <= 0.0f || std::fabs(want.max - here.max) > 0.5f) return;
  if (std::fabs(want.now - here.now) < 0.5f) return;
  cheats::SetPocketedHealth(Read32(kPocketSlot), want.now);
  REXLOG_INFO("Online: the pocketed titan's health {:.0f} -> {:.0f} of {:.0f} ({})", here.now, want.now, here.max, from);
}

// ---- owner side ------------------------------------------------------------
struct Owner {
  bool init = false;
  uint32_t cur_ridden = 0, cur_pocket = 0;  // this frame's values
  int same_frames = 0;                      // how long they held
  uint32_t ridden = 0, pocket = 0;          // the last STEADY state (what the others know)
  Clock::time_point last_sent{};
  Clock::time_point pocket_changed{};
  uint32_t seq = 0;
};
Owner g_own;
std::mutex g_mutex;

// WHICH TITAN WAS LEFT (.h): the get offs seen here, and the host's numbers for
// them. Either can come first.
struct Left {
  int player = -1;
  uint32_t seq = 0;    // the owner's number of that get off
  uint32_t value = 0;  // the actor here / the host's net id
  Clock::time_point at{};
};
std::deque<Left> g_left_here, g_left_said;  // under g_mutex
constexpr auto kLeftLife = std::chrono::seconds(20);
Health g_pocket_said;  // the host's kMsgPocketHealth, under g_mutex
bool g_pocket_news = false;

// A LEFT TITAN'S COUNTDOWN (.h). By net id, under g_time_mutex (its own: it is
// asked from inside the game's fight trees and jack checks).
struct Jacking {
  int player = -1;
  Clock::time_point at{};
};
std::mutex g_time_mutex;
std::unordered_map<uint32_t, Jacking> g_jacking;            // B pressed at it (host: guests', guest: ours)
std::unordered_map<uint32_t, Clock::time_point> g_time_up;  // host: said so at; guest: heard at
// From B to the saddle: 0.3 to 1.2 s by distance. A jack that ends in nothing
// (hit on the way) lets the time run out after this.
constexpr auto kJackTakes = std::chrono::milliseconds(2500);

void ForgetTime(uint32_t id) {
  if (!id) return;
  std::lock_guard lock(g_time_mutex);
  g_jacking.erase(id);
  g_time_up.erase(id);
}

// Player p got off `titan` here, their get off number seq. `said` = its net id
// if it came with the step (the host's own player). g_mutex held.
void NoteLeft(uint8_t* base, int p, uint32_t seq, uint32_t titan, uint32_t said) {
  if (!titan) return;
  float hp = 0.0f, max = 0.0f;
  if (cheats::ActorHealth(titan, hp, max) && hp <= 0.0f) return;  // it died under them
  const uint32_t id = world_sync::LinkLeftTitan(base, titan, said);
  ForgetTime(id);  // a new count begins
  if (net::IsHost()) {
    if (!id || p == net::LocalSlot()) return;  // (our own: in the step itself)
    std::vector<uint8_t> m(kTitanLeftSize, 0);
    m[0] = kMsgTitanLeft, m[1] = uint8_t(p);
    PutLe32(m, 2, seq);
    PutLe32(m, 6, id);
    action_sync::QueueMessage(std::move(m));  // (from the host: to every guest)
  } else if (!said) {
    g_left_here.push_back({p, seq, titan, Clock::now()});
  }
  if (Trace()) REXLOG_INFO("OnlineTrace: P{} left titan {:08X} here (get off #{}): id {}", p + 1, titan, seq, id);
}

// Guests: the host's numbers meet the get offs seen here.
void MatchLeft(uint8_t* base) {
  std::lock_guard lock(g_mutex);
  const auto now = Clock::now();
  for (auto said = g_left_said.begin(); said != g_left_said.end();) {
    bool done = now - said->at > kLeftLife;
    for (auto here = g_left_here.begin(); here != g_left_here.end() && !done; ++here) {
      if (here->player != said->player || here->seq != said->seq) continue;
      done = true;
      // Somebody sits on it again / it is gone: nothing to link any more, but
      // its number still counts for the next get off.
      if (guest_memory::Readable(here->value, 64) && !(Guest(here->value + 0x34)[0] & 0x40)) {
        const uint32_t was = IdOf(here->value);
        world_sync::LinkLeftTitan(base, here->value, said->value);
        if (Trace() || was != said->value) {
          REXLOG_INFO("Online: the titan P{} got off ({:08X}) is the host's enemy {} (was {} here)", said->player + 1,
                      here->value, said->value, was);
        }
      }
      g_left_here.erase(here);
      break;
    }
    said = done ? g_left_said.erase(said) : std::next(said);
  }
  while (!g_left_here.empty() && now - g_left_here.front().at > kLeftLife) g_left_here.pop_front();
}

// The one pocket's health: the host says it when it changes and every 2 s.
void TickPocketHealth() {
  static Clock::time_point sent{};
  static Health last;
  const auto now = Clock::now();
  if (net::IsHost()) {
    const Health h = PocketHealth();
    if (h.max <= 0.0f) return;
    const bool changed = std::fabs(h.now - last.now) > 0.5f || h.max != last.max;
    if (now - sent < (changed ? std::chrono::milliseconds(250) : std::chrono::milliseconds(2000))) return;
    sent = now;
    last = h;
    std::vector<uint8_t> m(kPocketHealthSize, 0);
    m[0] = kMsgPocketHealth;
    PutFloat(m.data() + 1, h.now);
    PutFloat(m.data() + 5, h.max);
    action_sync::QueueMessage(std::move(m));
    return;
  }
  Health said;
  {
    std::lock_guard lock(g_mutex);
    if (!g_pocket_news) return;
    // What our own player just pocketed isn't in the host's pocket yet: its
    // word is still about the one before.
    if (now - g_own.pocket_changed < std::chrono::seconds(3)) return;
    g_pocket_news = false;
    said = g_pocket_said;
  }
  TakePocketHealth(said, "the host's");
}

uint32_t Send(int local, uint8_t kind, uint32_t target) {
  std::vector<uint8_t> msg(kTitanSize, 0);
  msg[0] = kMsgTitan;
  msg[1] = uint8_t(local);
  PutLe32(msg, 2, IdOf(g_own.ridden));
  PutLe32(msg, 6, IdOf(g_own.pocket));
  msg[10] = uint8_t((g_own.ridden ? 1 : 0) | (g_own.pocket ? 2 : 0));
  uint32_t seq;
  {
    std::lock_guard lock(g_mutex);
    seq = ++g_own.seq;
  }
  PutLe32(msg, 11, seq);
  msg[15] = kind;
  PutLe32(msg, 16, target);
  const Health pocket = PocketHealth();
  PutFloat(msg.data() + 20, pocket.now);
  PutFloat(msg.data() + 24, pocket.max);
  action_sync::QueueMessage(std::move(msg));  // in order with our fight-tree states
  g_own.last_sent = Clock::now();
  if (Trace() && kind != kSnapshot) {
    REXLOG_INFO("OnlineTrace: P{} titan step sent: {}{} (now rides {}, pocket {}) (#{})", local + 1,
                KindName(kind), kind == kMount ? " id " + std::to_string(target) : std::string(),
                g_own.ridden ? "yes" : "no", g_own.pocket ? "yes" : "no", seq);
  }
  return seq;
}

// Our player got off titan r0, which stays in the world.
void SendGetOff(uint8_t* base, int local, uint32_t r0) {
  const uint32_t id = net::IsHost() ? world_sync::LinkLeftTitan(base, r0, 0) : 0;
  const uint32_t seq = Send(local, kGetOff, id);
  std::lock_guard lock(g_mutex);
  NoteLeft(base, local, seq, r0, id);
}

// Steady (R0, P0) -> steady (R1, P1): the steps that lead there. The pocket
// changing alone (another player's copy pocketed here: the slot is shared) is
// not this player's step.
void SendSteps(uint8_t* base, int local, uint32_t r0, uint32_t p0, uint32_t r1, uint32_t p1) {
  if (r0 && !r1) {
    if (p1 == r0) Send(local, kPocket, 0);
    else SendGetOff(base, local, r0);
  } else if (!r0 && r1) {
    if (r1 == p0 && p1 != p0) Send(local, kTakeOut, 0);
    else Send(local, kMount, IdOf(r1));
  } else if (r0 && r1 && r0 != r1) {
    if (r1 == p0 && p1 == r0) {
      Send(local, kSwap, 0);
    } else if (p1 == r0) {  // jacked another while riding: the old one pocketed
      Send(local, kPocket, 0);
      Send(local, kMount, IdOf(r1));
    } else {
      SendGetOff(base, local, r0);
      Send(local, kMount, IdOf(r1));
    }
  }
}

void OwnerTick(uint8_t* base, int local) {
  const uint32_t r = more_players::TitanOfPlayer(local);
  const uint32_t pk = Read32(kPocketSlot);
  if (!g_own.init) {
    g_own = Owner{true, r, pk, kSteadyFrames, r, pk, {}, {}, g_own.seq};
    Send(local, kSnapshot, 0);
    return;
  }
  if (r == g_own.cur_ridden && pk == g_own.cur_pocket) {
    ++g_own.same_frames;
  } else {
    g_own.cur_ridden = r;
    g_own.cur_pocket = pk;
    g_own.same_frames = 1;
  }
  if (g_own.same_frames >= kSteadyFrames && (r != g_own.ridden || pk != g_own.pocket)) {
    const uint32_t r0 = g_own.ridden, p0 = g_own.pocket;
    g_own.ridden = r;
    g_own.pocket = pk;
    if (pk != p0) {
      std::lock_guard lock(g_mutex);
      g_own.pocket_changed = Clock::now();
    }
    SendSteps(base, local, r0, p0, r, pk);
    Send(local, kSnapshot, 0);
    return;
  }
  if (Clock::now() - g_own.last_sent >= kSnapshotEvery) Send(local, kSnapshot, 0);
}

// ---- the other PCs ---------------------------------------------------------
struct Step {
  uint8_t kind = kSnapshot;
  uint32_t target = 0;
  Clock::time_point at{};  // when it arrived
  uint32_t seq = 0;        // the owner's number for it, 0 = our own late check's
  Health pocket;           // the pocketed titan's health there, after it
};
struct Remote {
  bool valid = false;
  uint32_t seq = 0;
  // the owner's newest state
  bool rides = false, has_pocket = false;
  uint32_t ridden_id = 0;
  std::deque<Step> steps;  // steps not started yet, in order
  // the step under way
  bool active = false;
  Step step;
  Clock::time_point started{};
  uint32_t titan_before = 0;
  uint32_t last_titan = 0;  // the last one their copy rode here
  int tries = 0;
  Clock::time_point last_step_at{};  // a step arrived / ended: the late check waits
  Clock::time_point mismatch_since{};
};
std::array<Remote, kPlayers> g_remote{};
Clock::time_point g_tie_asked{};  // our player was asked to get off (TWO PLAYERS, ONE TITAN)

// Must this mount wait for whoever sits on that titan here (TWO PLAYERS, ONE
// TITAN)? Our own player makes room if p is the lower-numbered one.
bool WaitForTitan(int p, const Step& step) {
  if (step.kind != kMount || !step.target || more_players::TitanOfPlayer(p)) return false;
  const auto now = Clock::now();
  if (now - step.at > kTieWait) return false;
  const uint32_t copy = net::world_sync::ActorOfNetId(step.target);
  if (!copy) return false;
  const int local = net::LocalSlot();
  for (int q = 0; q < kPlayers; ++q) {
    if (q == p || more_players::TitanOfPlayer(q) != copy) continue;
    if (q != local) return true;
    if (p > local) return false;  // ours: their PC gives way
    if (now - g_tie_asked > kTieAsk) {
      if (now - g_tie_asked > kTieWait) {
        REXLOG_INFO("Online: P{} and P{} (here) jacked the same titan at once: it is P{}'s, ours gets off", p + 1,
                    local + 1, p + 1);
      }
      g_tie_asked = now;
      session_sync::ForceDismount(local, copy);
    }
    return true;
  }
  return false;
}

// The step's result is there?
bool StepDone(const Remote& r, uint32_t titan) {
  switch (r.step.kind) {
    case kPocket:
    case kGetOff: return titan == 0;
    case kSwap: return titan != 0 && titan != r.titan_before;
    case kTakeOut:
    case kMount: return titan != 0;
    default: return true;
  }
}

// Start one step on player p's copy. False = nothing to do / can't (logged).
bool StartStep(PPCContext& ctx, uint8_t* base, int p, Remote& r) {
  const uint32_t titan = more_players::TitanOfPlayer(p);
  const uint32_t pocket = Read32(kPocketSlot);
  const char* why = nullptr;
  switch (r.step.kind) {
    case kPocket:
      if (!titan) { why = "already on foot"; break; }
      if (pocket) { why = "our pocket is full (RB would swap)"; break; }
      net::GrantRemotePress(p, kEventPocket);
      break;
    case kSwap:
      if (!titan) { why = "on foot here"; break; }
      if (!pocket) { why = "our pocket is empty (RB would only pocket)"; break; }
      net::GrantRemotePress(p, kEventPocket);
      break;
    case kTakeOut:
      if (titan) { why = "riding here"; break; }
      if (!pocket) { why = "our pocket is empty"; break; }
      net::GrantRemotePress(p, kEventTakeOut);
      break;
    case kGetOff:
      if (!titan) { why = "already on foot"; break; }
      // The titan's own dismount question answered yes (lost_controller's
      // CheckInputEvent hook). B riding can also mean "jack the next titan":
      // never for a copy (CheckOpportunity answers nothing for other PCs'
      // players, below), so this is a get off and nothing else.
      session_sync::ForceDismount(p, titan);
      break;
    case kMount: {
      if (titan) { why = "riding here"; break; }
      uint32_t copy = r.step.target ? net::world_sync::ActorOfNetId(r.step.target) : 0;
      // One the end of a scene removed here (see Tick): an actor without health
      // of its own is an empty shell. A new one is made.
      float hp = 0.0f, max_hp = 0.0f;
      if (copy && (!cheats::ActorHealth(copy, hp, max_hp) || max_hp <= 0.0f)) {
        why = session_sync::SpawnTitanFor(base, p, r.step.target) ? "our copy of that titan is gone (one is being made)"
                                                                  : "our copy of that titan is gone";
        break;
      }
      // No number, or one we don't know: a free titan of that kind standing
      // right by them is the one they got on, never a reason to make another.
      if (!copy) copy = session_sync::FreeTitanBy(ctx, base, p, r.step.target);
      if (!copy) {
        why = session_sync::SpawnTitanFor(base, p, r.step.target) ? "no copy of that titan here (one is being made)"
                                                                  : "no copy of that titan here";
        break;
      }
      if (copy == pocket) { why = "that titan is in our pocket"; break; }
      for (int q = 0; q < kPlayers; ++q) {
        if (more_players::TitanOfPlayer(q) == copy) why = "another player rides it here";
      }
      if (why) break;
      session_sync::MountPlayerOnTitan(ctx, base, p, copy);
      break;
    }
    default: return false;
  }
  if (why) {
    REXLOG_INFO("Online: P{}'s titan step '{}' skipped here: {}", p + 1, KindName(r.step.kind), why);
    // (They are off it already: it is still the one they left.)
    if (r.step.kind == kGetOff && r.step.seq && !titan) NoteLeft(base, p, r.step.seq, r.last_titan, r.step.target);
    return false;
  }
  r.active = true;
  r.started = Clock::now();
  r.titan_before = titan;
  r.tries = 1;
  if (Trace()) REXLOG_INFO("OnlineTrace: P{} copy titan step: {}", p + 1, KindName(r.step.kind));
  return true;
}

void Follow(PPCContext& ctx, uint8_t* base, int p, Remote& r) {
  const auto now = Clock::now();
  const uint32_t titan = more_players::TitanOfPlayer(p);
  if (titan) r.last_titan = titan;
  if (r.active) {
    if (StepDone(r, titan)) {
      r.active = false;
      r.last_step_at = now;
      if (r.step.kind == kMount) action_sync::TitanMounted(p);
      if (r.step.kind == kGetOff && r.step.seq) NoteLeft(base, p, r.step.seq, r.titan_before, r.step.target);
      // What they put in the pocket keeps the health it had on their PC. (The
      // host only: it says it to everybody.)
      if (net::IsHost() && (r.step.kind == kPocket || r.step.kind == kSwap)) TakePocketHealth(r.step.pocket, "its rider's");
      if (Trace()) REXLOG_INFO("OnlineTrace: P{} copy titan step '{}' done", p + 1, KindName(r.step.kind));
    } else if (r.step.kind == kGetOff && r.tries == 1 && now - r.started > std::chrono::milliseconds(1200)) {
      r.tries = 2;  // the dismount question may have come mid-animation: ask once more
      session_sync::ForceDismount(p, titan);
    } else if (now - r.started > kStepTimeout) {
      r.active = false;
      r.last_step_at = now;
      REXLOG_WARN("Online: P{}'s titan step '{}' didn't happen here in {} s", p + 1, KindName(r.step.kind),
                  std::chrono::duration_cast<std::chrono::seconds>(kStepTimeout).count());
    }
    return;
  }
  while (!r.steps.empty()) {
    if (WaitForTitan(p, r.steps.front())) {
      r.last_step_at = now;
      return;
    }
    r.step = r.steps.front();
    r.steps.pop_front();
    r.last_step_at = now;
    if (StartStep(ctx, base, p, r)) return;
  }
  // THE LATE CHECK: riding / not riding (and pocket full / empty) compared,
  // never titan ids (a titan ridden since a save load never had one).
  const bool rides_here = titan != 0;
  if (rides_here == r.rides) {
    r.mismatch_since = {};
    return;
  }
  if (r.mismatch_since == Clock::time_point{}) r.mismatch_since = now;
  if (now - r.mismatch_since < kLateCheck || now - r.last_step_at < kLateCheck) return;
  r.mismatch_since = now;  // one try per kLateCheck
  const bool pocket_here = Read32(kPocketSlot) != 0;
  Step fix;
  if (r.rides) {
    if (pocket_here && !r.has_pocket) fix = {kTakeOut, 0, now};
    else if (r.ridden_id) fix = {kMount, r.ridden_id, now};
  } else {
    fix = {(r.has_pocket && !pocket_here) ? kPocket : kGetOff, 0, now};
  }
  if (r.rides && fix.kind != kTakeOut && (!r.ridden_id || !world_sync::ActorOfNetId(r.ridden_id))) {
    // Nothing here to get on: make them one (session_sync.cpp says why).
    if (session_sync::SpawnTitanFor(base, p, r.ridden_id)) r.last_step_at = now;
    return;
  }
  if (fix.kind == kSnapshot) return;
  REXLOG_WARN("Online: P{}'s copy {} a titan here but not on their PC for {} s: '{}'", p + 1,
              rides_here ? "rides" : "doesn't ride", std::chrono::duration_cast<std::chrono::seconds>(kLateCheck).count(),
              KindName(fix.kind));
  r.steps.push_back(fix);  // started at the next look (it may have to wait: TWO PLAYERS, ONE TITAN)
}

}  // namespace

bool On() { return net::Active(); }

void Tick(PPCContext& ctx, uint8_t* base) {
  // A JACK THAT STARTS A SCENE (2026-12-31, the first Ratcicle fight: a guest
  // crash each time). The fight's script sees the titan jacked and fades the
  // picture out in the same moment, for the victory scene. A fade counted as a
  // load here, so the jack was said only after it, 4 s later, in the middle of
  // the scene. On the other PC nobody rode the titan then, and the scene's end
  // removes titans without a rider: mounted afterwards, player 1's copy sat on
  // an actor that was gone. During such a fade our player's steps are said, and
  // a partner's MOUNT is made; everything else waits as before.
  const bool fade = session_sync::OnlyAFade();
  if (!On() || !more_players::InPlay() || (more_players::Loading() && !fade)) return;
  const int local = net::LocalSlot();
  if (local >= 0 && local < kPlayers && Read32(kCoOpState + 4 * uint32_t(local)) == 2) OwnerTick(base, local);
  if (!net::IsHost()) MatchLeft(base);
  const bool grace = session_sync::InTransitionOrCutsceneGrace();
  if (grace && !fade) return;
  if (!grace) TickPocketHealth();
  for (int p = 0; p < kPlayers; ++p) {
    if (p == local || Read32(kCoOpState + 4 * uint32_t(p)) != 2) continue;
    std::lock_guard lock(g_mutex);
    Remote& r = g_remote[p];
    if (!r.valid) continue;
    if (grace && !(r.active ? r.step.kind == kMount : !r.steps.empty() && r.steps.front().kind == kMount)) continue;
    Follow(ctx, base, p, r);
    KeepJackedLook(ctx, base, p);
  }
}

void OnReceive(const uint8_t* data, size_t size) {
  if (size < kTitanSize) return;
  const int p = data[1];
  if (p >= kPlayers) return;
  const uint32_t seq = Le32(data + 11);
  std::lock_guard lock(g_mutex);
  Remote& r = g_remote[p];
  if (r.valid && int32_t(seq - r.seq) <= 0) return;  // old / repeated
  r.valid = true;
  r.seq = seq;
  r.rides = data[10] & 1;
  r.has_pocket = (data[10] & 2) != 0;
  r.ridden_id = Le32(data + 2);
  const uint8_t kind = data[15];
  if (kind != kSnapshot && kind <= kMount) {
    r.steps.push_back({kind, Le32(data + 16), Clock::now(), seq, {LeFloat(data + 20), LeFloat(data + 24)}});
    r.last_step_at = Clock::now();
    if (Trace()) REXLOG_INFO("OnlineTrace: P{} titan step heard: {} (#{})", p + 1, KindName(kind), seq);
  }
}

void OnHostWord(const uint8_t* data, size_t size) {
  std::lock_guard lock(g_mutex);
  if (data[0] == kMsgTitanTimeUp && size >= kTitanTimeUpSize) {
    std::lock_guard time_lock(g_time_mutex);
    g_time_up[Le32(data + 1)] = Clock::now();
  } else if (data[0] == kMsgTitanLeft && size >= kTitanLeftSize && data[1] < kPlayers) {
    g_left_said.push_back({data[1], Le32(data + 2), Le32(data + 6), Clock::now()});
  } else if (data[0] == kMsgPocketHealth && size >= kPocketHealthSize) {
    g_pocket_said = {LeFloat(data + 1), LeFloat(data + 5)};
    g_pocket_news = true;
  }
}

void OnGuestJack(const uint8_t* data, size_t size) {
  if (size < kTitanJackingSize || data[1] >= kPlayers) return;
  std::lock_guard lock(g_time_mutex);
  g_jacking[Le32(data + 2)] = {data[1], Clock::now()};
}

void NoteOurJack(uint32_t titan) {
  if (!On() || net::IsHost()) return;
  const uint32_t id = IdOf(titan);
  if (!id) return;
  {
    std::lock_guard lock(g_time_mutex);
    auto& j = g_jacking[id];
    const auto now = Clock::now();
    if (now - j.at < std::chrono::milliseconds(500)) return;  // the same press, asked again
    j = {net::LocalSlot(), now};
  }
  std::vector<uint8_t> m(kTitanJackingSize, 0);
  m[0] = kMsgTitanJacking, m[1] = uint8_t(net::LocalSlot());
  PutLe32(m, 2, id);
  action_sync::QueueMessage(std::move(m));
}

bool HoldTimeUp(uint32_t titan) {
  if (!On() || !more_players::InPlay()) return false;
  const uint32_t id = IdOf(titan);
  if (!id) return false;
  if (!net::IsHost()) return true;  // the host's titan decides, its death comes as a state
  if (!(net::ConnectedMask() & ~(1u << std::max(0, net::LocalSlot())))) return false;  // nobody else here
  const auto now = Clock::now();
  bool say = false, hold = false;
  int waits_for = -1;
  // One round trip, and room for a lost packet to come again.
  const auto trip = std::chrono::milliseconds(int(std::clamp(2.0 * net::RttMs() + 150.0, 250.0, 900.0)));
  {
    std::lock_guard lock(g_time_mutex);
    const auto [up, first] = g_time_up.try_emplace(id, now);
    say = first;
    const auto j = g_jacking.find(id);
    if (j != g_jacking.end() && now - j->second.at < kJackTakes) waits_for = j->second.player;
    hold = waits_for >= 0 || now - up->second < trip;
  }
  if (say) {
    std::vector<uint8_t> m(kTitanTimeUpSize, 0);
    m[0] = kMsgTitanTimeUp;
    PutLe32(m, 1, id);
    action_sync::QueueMessage(std::move(m));
    if (Trace()) {
      REXLOG_INFO("OnlineTrace: left titan {}'s time is up{}", id,
                  waits_for >= 0 ? ", but P" + std::to_string(waits_for + 1) + " is getting on it" : std::string());
    }
  }
  return hold;
}

bool Busy(int p) {
  if (p < 0 || p >= kPlayers || !On()) return false;
  std::lock_guard lock(g_mutex);
  const Remote& r = g_remote[p];
  return r.valid && (r.active || !r.steps.empty() || Clock::now() - r.last_step_at < kLateCheck);
}

void Forget(int p) {
  if (p < 0 || p >= kPlayers) return;
  std::lock_guard lock(g_mutex);
  g_remote[p] = {};
}

void Reset() {
  std::lock_guard lock(g_mutex);
  g_remote = {};
  g_own.init = false;
  g_left_here.clear(), g_left_said.clear();
  g_pocket_news = false;
  std::lock_guard time_lock(g_time_mutex);
  g_jacking.clear(), g_time_up.clear();
}

bool IsOtherPcsPlayer(uint32_t actor) {
  if (!On() || !actor) return false;
  const int local = net::LocalSlot();
  for (int q = 0; q < kPlayers; ++q) {
    if (q != local && more_players::CharacterOfPlayer(q) == actor) return true;
  }
  return false;
}

}  // namespace net::titan_sync

// CheckOpportunity (sub_82157058; r3 = the asking Crash's COpportunityBehaviour,
// its actor at +0x1C; r4 the name's hash, f1 the range): "is there a titan I
// may jack within range?" -- asked by Crash's own B on foot and, through the
// ridden titan's CheckOpportunitySlave, by B while riding (prompt_icons.cpp
// has the full read). ANOTHER PC'S PLAYER NEVER PICKS A TITAN HERE: their own
// PC jacks and reports "mount titan N" (titan_sync step kMount). Without this,
// the copy's forced get-off (the titan's B question answered yes) turned into
// a JACK of whatever knocked-out titan stood nearby (2026-11-28 two-PC test:
// the guest's copy of player 1 jacked a spawned Ratcicle instead of getting
// off, the repair fought it and the guest crashed).
// BUT an offer made FOR that player alone stays theirs: a titan coming out of
// the pocket (take out, the second half of a swap) offers itself only to its
// taker (COpportunity +0x10 = that Crash) and the swap script jacks it through
// this same check. Hiding everything left the copy on foot after a swap (same
// test). So for other PCs' players only the "anyone" offers (+0x10 = 0: a
// knocked-out enemy) are hidden, for this one call: their +0x10 is set to a
// value no actor has, then put back. Table: 0x825A5418 = a binary tree (root
// word, sentinel = table + 4; node +0 left, +4 right, +0x14 a list: entry +0
// next, +8 the COpportunity).
namespace net::titan_sync {
// THE JACKED LOOK (2026-12-24 playtest: a jacked titan's eyes glow for its
// rider, but didn't on the other players' screens).
//
// The green light in a ridden titan's eyes (cha_fx_global_eye_glow_green on
// its bones, no end frame) is a fight-tree state of its own, "HLJackedEffects",
// that runs next to the normal one. The script starts it with
// CJackingBehaviour's EnableJackedEffects (sub_8214DD20: play HLJackedEffects,
// stop HLDarkMojoEffects = the enemy's angry eyes), called by the states a jack
// goes through. A copy another PC's player gets on by a titan step skips those
// states: no light, or the enemy's one. So: which actors have it playing is
// noted at the tree behaviour's three functions, and a titan another PC's
// player rides without it gets the game's own call. (Getting off stops it by
// the game's own unjack message, copies too.)
namespace {
constexpr uint32_t kJackedEffectsName = 0x825A762C;  // the game's "HLJackedEffects" key (8 bytes)
constexpr uint32_t kActorRuns = 0x34;                // actor: bit 0x80 = running (else the message is ignored)
std::unordered_map<uint32_t, bool> g_glows;          // actor -> playing (game thread only)
std::array<Clock::time_point, kPlayers> g_glow_asked{};
}  // namespace

// r3 = the fight tree behaviour (+0x1C its tree, +0x10 the actor), r4 = the name.
void NoteHighLevelState(uint32_t behaviour, uint32_t name, bool plays) {
  if (!net::Active() || !guest_memory::Readable(behaviour + 0x1C, 4)) return;
  const uint32_t tree = Read32(behaviour + 0x1C);
  if (!guest_memory::Readable(tree + 0x10, 4)) return;
  if (Trace()) {
    const uint32_t of = Read32(tree + 0x10);
    for (int p = 0; p < kPlayers; ++p) {
      if (more_players::CharacterOfPlayer(p) != of) continue;
      REXLOG_INFO("OnlineTrace: P{} high-level state {:08X}{:08X} {}", p + 1, name && guest_memory::Readable(name, 8) ? Read32(name) : 0,
                  name && guest_memory::Readable(name, 8) ? Read32(name + 4) : 0, plays ? "plays" : "stops");
    }
  }
  if (name) {
    if (!guest_memory::Readable(name, 8)) return;
    const uint64_t key = uint64_t(Read32(name)) << 32 | Read32(name + 4);
    const uint64_t jacked = uint64_t(Read32(kJackedEffectsName)) << 32 | Read32(kJackedEffectsName + 4);
    if (key != jacked && !(key == 0 && !plays)) return;  // no name = stop them all
  }
  const uint32_t actor = Read32(tree + 0x10);
  if (plays) {
    g_glows[actor] = true;
  } else {
    g_glows.erase(actor);
  }
}

namespace {
void KeepJackedLook(PPCContext& ctx, uint8_t* base, int p) {
  const uint32_t titan = more_players::TitanOfPlayer(p);
  if (!titan || g_glows.count(titan) || !guest_memory::Readable(titan + kActorRuns, 4)) return;
  if (!(Read32(titan + kActorRuns) & 0x80000000u)) return;
  const auto now = Clock::now();
  if (now - g_glow_asked[p] < std::chrono::milliseconds(400)) return;
  g_glow_asked[p] = now;
  const uint32_t jacking = spawn::JackingBehaviourOf(titan);
  if (!jacking) return;
  const PPCContext saved = ctx;
  ctx.r3.u64 = jacking;
  ctx.r4.u64 = 0;  // 1 would also link rider and titan: they are
  __imp__sub_8214DD20(ctx, base);
  ctx = saved;
  if (Trace()) {
    REXLOG_INFO("OnlineTrace: P{}'s titan {:08X} gets its jacked look here ({})", p + 1, titan,
                g_glows.count(titan) ? "on" : "refused");
  }
}
}  // namespace

namespace {
constexpr uint32_t kOpportunityTable = 0x825A5418;
constexpr uint32_t kNoOne = 0xFFFFFFF0u;
void Write32(uint32_t a, uint32_t v) {
  uint8_t* p = Guest(a);
  p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
}
// A guest: the host said this titan's time is up, and our player wasn't on the
// way to it (A LEFT TITAN'S COUNTDOWN, .h).
bool TimeUpFor(uint32_t opportunity) {
  if (!guest_memory::Readable(opportunity + 0xC, 4)) return false;
  const uint32_t id = IdOf(Read32(opportunity + 0xC));
  if (!id) return false;
  std::lock_guard lock(g_time_mutex);
  const auto up = g_time_up.find(id);
  if (up == g_time_up.end()) return false;
  const auto j = g_jacking.find(id);
  return j == g_jacking.end() || j->second.at > up->second || Clock::now() - j->second.at > kJackTakes;
}
bool AnyTimeUp() {
  std::lock_guard lock(g_time_mutex);
  return !g_time_up.empty();
}

// Every open "anyone" offer -> hidden (their addresses into `out`); `only_late`
// = just those of titans whose time is up.
void HideAnyoneOffers(uint32_t node, int depth, std::vector<uint32_t>& out, bool only_late = false) {
  const uint32_t sentinel = kOpportunityTable + 4;
  if (!node || node == sentinel || depth > 32 || !guest_memory::Readable(node, 0x18)) return;
  int n = 0;
  for (uint32_t e = Read32(node + 0x14); e && n < 64 && guest_memory::Readable(e, 12); e = Read32(e), ++n) {
    const uint32_t opp = Read32(e + 8);
    if (opp && guest_memory::Readable(opp + 0x10, 4) && Read32(opp + 0x10) == 0 && (!only_late || TimeUpFor(opp))) {
      Write32(opp + 0x10, kNoOne);
      out.push_back(opp);
    }
  }
  HideAnyoneOffers(Read32(node), depth + 1, out, only_late);
  HideAnyoneOffers(Read32(node + 4), depth + 1, out, only_late);
}
}  // namespace
}  // namespace net::titan_sync

extern "C" REX_FUNC(__imp__sub_82157058);
extern "C" REX_FUNC(sub_82157058) {
  using namespace net::titan_sync;
  const uint32_t beh = ctx.r3.u32;
  const uint32_t actor = On() && beh && guest_memory::Readable(beh + 0x1C, 4) ? Read32(beh + 0x1C) : 0;
  const bool others = IsOtherPcsPlayer(actor);
  if (!others && (!actor || net::IsHost() || !AnyTimeUp())) {
    __imp__sub_82157058(ctx, base);
    return;
  }
  std::vector<uint32_t> hidden;
  HideAnyoneOffers(Read32(kOpportunityTable), 0, hidden, /*only_late=*/!others);
  __imp__sub_82157058(ctx, base);
  for (const uint32_t opp : hidden) Write32(opp + 0x10, 0);
}

// The high-level states' three functions (THE JACKED LOOK above): play, stop
// one (or all, without a name), stop all.
extern "C" REX_FUNC(__imp__sub_8213E818);
extern "C" REX_FUNC(sub_8213E818) {
  net::titan_sync::NoteHighLevelState(ctx.r3.u32, ctx.r4.u32, true);
  __imp__sub_8213E818(ctx, base);
}
extern "C" REX_FUNC(__imp__sub_8213E930);
extern "C" REX_FUNC(sub_8213E930) {
  net::titan_sync::NoteHighLevelState(ctx.r3.u32, ctx.r4.u32, false);
  __imp__sub_8213E930(ctx, base);
}
extern "C" REX_FUNC(__imp__sub_8213EA40);
extern "C" REX_FUNC(sub_8213EA40) {
  net::titan_sync::NoteHighLevelState(ctx.r3.u32, 0, false);
  __imp__sub_8213EA40(ctx, base);
}

// A LEFT TITAN'S COUNTDOWN (titan_sync.h): the fight trees' own question. In
// each of the four titan trees the states a left titan lies in (GetHitBounce /
// Medium / Default Stunned...) have the exit "ExitWhenTimeUp" -> GetHitToDeath,
// taken by the state's compiled decision once the tree's clock (tree +0x8C)
// passes 7.0 s (0x82046728) and nobody holds the titan. r3 = the tree's owner:
// +0xE8 the fight tree behaviour, its +0x1C the tree, tree +0x10 the actor.
// (Exits by the numbers in Strong / Captain / Bear / Projectile.bfig. An enemy
// that was never jacked gets up again instead: other states, other exits.)
#define TITAN_TIME_UP(function, exit_number)                                              \
  extern "C" REX_FUNC(__imp__##function);                                                 \
  extern "C" REX_FUNC(function) {                                                         \
    const uint32_t owner = ctx.r3.u32;                                                    \
    __imp__##function(ctx, base);                                                         \
    if (ctx.r3.u32 != (exit_number) || !net::Active()) return;                            \
    const uint32_t behaviour = net::titan_sync::Read32(owner + 0xE8);                     \
    const uint32_t tree = behaviour ? net::titan_sync::Read32(behaviour + 0x1C) : 0;      \
    if (tree && net::titan_sync::HoldTimeUp(net::titan_sync::Read32(tree + 0x10))) {      \
      ctx.r3.u64 = ~0ull; /* no exit this frame */                                        \
    }                                                                                     \
  }
TITAN_TIME_UP(sub_821FFE00, 1947)  // Strong: Ratcicle, Spike, Phantom, Yuktopus...
TITAN_TIME_UP(sub_821FFF70, 1977)
TITAN_TIME_UP(sub_82200108, 2007)
TITAN_TIME_UP(sub_821C9D88, 594)  // Captain
TITAN_TIME_UP(sub_821C9F20, 606)
TITAN_TIME_UP(sub_821BFB50, 290)  // Bear
TITAN_TIME_UP(sub_821BFCE8, 299)
TITAN_TIME_UP(sub_821BFE80, 305)
TITAN_TIME_UP(sub_821E24E8, 940)  // Projectile
TITAN_TIME_UP(sub_821E2680, 954)
#undef TITAN_TIME_UP

// =============================================================================
// AN AI WALKING TO A TARGET THAT IS GONE (2026-12-18, 4-PC desert test: the
// HOST crashed). CApproachBehaviour (vtable 0x82032624) slot 4 Update
// sub_82179848: mode +56 == 1 = "walk to an actor": the target object is the
// first entry of the list at +40 (lwz r11,40(r31); lwz r29,0(r11)) and goes
// to sub_8216E7C8 -> sub_8216E828, which reads +96 of it. A guest's player 4
// riding a jacked Spike next to the start's Roller died (fell after a debug
// teleport while riding); ~4 s later the Roller's approach behaviour still
// had mode 1 with that list entry NULL: read of 0x60 = the host died, and
// with it the whole session. Not proven to be online-only (a remote rider's
// death takes other routes than a local one: lost_controller / action_sync),
// so the guard is always on: an empty target = the behaviour's own mode 0
// ("no target": the function returns at once), until the AI picks another.
// =============================================================================
extern "C" REX_FUNC(__imp__sub_82179848);
extern "C" REX_FUNC(sub_82179848) {
  auto Read32 = [base](uint32_t a) {
    const uint8_t* p = GuestPtr(base, a);
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  };
  const uint32_t self = ctx.r3.u32;
  if (self && guest_memory::Readable(self + 40, 20) && Read32(self + 56) == 1) {
    const uint32_t list = Read32(self + 40);
    const uint32_t target = list && guest_memory::Readable(list, 4) ? Read32(list) : 0;
    if (!target) {
      static int told = 0;
      if (told < 10) {
        ++told;
        REXLOG_WARN("Approach: behaviour {:08X} walks to a target that is gone (list {:08X}): skipped, as "
                    "with no target", self, list);
      }
      return;
    }
  }
  __imp__sub_82179848(ctx, base);
}
