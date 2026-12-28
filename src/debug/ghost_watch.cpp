// =============================================================================
// debug/ghost_watch.cpp -- who makes a not-joined player's hidden Crash visible?
// (--debug_ghost_watch, on by default: it logs only when it happens)
// =============================================================================
//
// WHY: GitHub issue #2 and later reports: players 3-4's Crashes, which nobody
// plays, showed up on a player's shoulders or standing nearby. A player who
// isn't in the game still has a Crash (players 1-2 always; players 3-4 since
// findings/26 s.70 only with a controller), parked as an invisible mask on a
// player in game. Something sometimes makes it visible. This file names who.
//
// HOW HIDING WORKS (Crash's message handler sub_821ACAD8, r3 = its controller
// = actor +0x1C, r4 = the actor, r5 = the message; read 2026-12-15): message
// type 48 (built by sub_820B4450(msg, kind)):
//   kind 0 HIDE  (controller +0x141 bit 0x40 clear): sub_82103770, physics off
//                (sub_8217FE60(+0xF4, 0)), behaviours off, sets bit 0x40;
//   kind 3 SHOW  (bit 0x40 set): sub_82103718, physics on, behaviours on,
//                clears bit 0x40.
// So controller +0x141 bit 0x40 = "hidden".
//
// WHAT IT LOGS:
//   * every SHOW (and HIDE) message that reaches the Crash of a player not in
//     the game (co-op state 0), with that player, its host, and the game's call
//     stack of the sender: "Ghost watch: SHOW to player 3's Crash (not in game)
//     ... from sub_X+off sub_Y+off ...";
//   * every frame (from the HUD update): a not-joined player's Crash whose
//     hidden bit is clear for 0.3 s = one WARN "VISIBLE while not in game",
//     with position, host and zone (and an info line when hidden again).
// =============================================================================

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>

#include "debug/ghost_watch.h"
#include "debug/guest_stack.h"
#include "guest_memory.h"
#include "players/more_players.h"

REXCVAR_DECLARE(bool, debug_coop_trace);

REXCVAR_DEFINE_BOOL(debug_ghost_watch, true, "CrashMoM",
                    "Developer: log who makes the hidden Crash of a player not in the game visible (the "
                    "'players 3-4 on someone's shoulders' bug); logs only when it happens");

extern "C" REX_FUNC(__imp__sub_821ACAD8);  // Crash controller: a message (r3 controller, r4 actor, r5 message)

namespace {

constexpr uint32_t kCoOpState = 0x8259B11C;  // u32 per player (4 in place); 0 = not in game
constexpr uint32_t kControllerFlags = 0x141;  // byte: bit 0x40 = hidden
constexpr uint32_t kMsgType = 0x04, kMsgKind = 0x10;
constexpr int kMsgVisibility = 48, kHide = 0, kShow = 3;

uint32_t Word(uint32_t address) {
  return guest_memory::WordOr0(rex::system::kernel_memory()->virtual_membase(), address);
}
uint8_t Byte(uint32_t address) {
  uint8_t v = 0;
  guest_stack::SafeRead(address, &v, 1);
  return v;
}
float Float(uint32_t address) {
  const uint32_t w = Word(address);
  float f;
  std::memcpy(&f, &w, 4);
  return f;
}

// Which player's Crash is this actor (-1 = none).
int PlayerOfCrash(uint32_t actor) {
  for (int p = 0; p < 4; ++p) {
    if (actor && more_players::CharacterOfPlayer(p) == actor) return p;
  }
  return -1;
}

std::string Where(uint32_t actor) {
  const uint32_t m = actor ? Word(actor + 44) : 0;
  if (!m) return "(no matrix)";
  return fmt::format("({:.1f} {:.1f} {:.1f}) zone {:08X}", Float(m + 48), Float(m + 52), Float(m + 56),
                     Word(actor + 40));
}

std::string Stack(uint32_t lr, uint32_t r1) {
  uint32_t callers[12] = {};
  callers[0] = lr;
  const int n = 1 + guest_stack::Callers(r1, callers + 1, 11);
  std::string text;
  for (int i = 0; i < n; ++i) {
    const uint32_t fn = guest_stack::FunctionContaining(callers[i]);
    text += fmt::format(" sub_{:08X}+{:X}", fn, callers[i] - fn);
  }
  return text;
}

}  // namespace

// Crash's message handler: SHOW / HIDE to a player not in the game -> logged.
extern "C" REX_FUNC(sub_821ACAD8) {
  const uint32_t actor = ctx.r4.u32, message = ctx.r5.u32;
  if (REXCVAR_GET(debug_ghost_watch) && message && int32_t(Word(message + kMsgType)) == kMsgVisibility) {
    const int kind = int32_t(Word(message + kMsgKind));
    const int p = (kind == kShow || kind == kHide) ? PlayerOfCrash(actor) : -1;
    // Level start: every Crash is switched on, then hidden and attached by the
    // game (sub_82235160); hide lines and spawn-time lines only with
    // --debug_coop_trace (zone 0 = still being spawned).
    const bool quiet = kind == kHide || !Word(actor + 40);
    if (p >= 0 && Word(kCoOpState + 4 * uint32_t(p)) == 0 && (!quiet || REXCVAR_GET(debug_coop_trace))) {
      const std::string line = fmt::format(
          "Ghost watch: {} to player {}'s Crash {:08X} (not in game; was {}), host player {}, at {}, from{}",
          kind == kShow ? "SHOW" : "hide", p + 1, actor,
          (Byte(ctx.r3.u32 + kControllerFlags) & 0x40) ? "hidden" : "visible", more_players::HostPlayerOf(p) + 1,
          Where(actor), Stack(uint32_t(ctx.lr), ctx.r1.u32));
      if (kind == kShow) {
        REXLOG_WARN("{}", line);
      } else {
        REXLOG_INFO("{}", line);
      }
    }
  }
  // "Your zone stopped" (message 30 kind 3, sub_822F02E0): a hidden rider that
  // gets it was left in a zone that went to sleep (its host moved on); the
  // co-op catch-up that follows shows the Crash (findings/26 s.42).
  if (REXCVAR_GET(debug_ghost_watch) && message && Word(message + kMsgType) == 30 && Word(message + kMsgKind) == 3) {
    const int p = PlayerOfCrash(actor);
    if (p >= 0 && Word(kCoOpState + 4 * uint32_t(p)) == 0 && REXCVAR_GET(debug_coop_trace)) {
      REXLOG_INFO("Ghost watch: player {}'s hidden Crash {:08X} got 'zone stopped' (left in zone {:08X}), host "
                  "player {}, at {}",
                  p + 1, actor, Word(actor + 40), more_players::HostPlayerOf(p) + 1, Where(actor));
    }
  }
  __imp__sub_821ACAD8(ctx, base);
}

// Every frame: a not-joined player's Crash whose hidden bit is clear.
void ghost_watch::Tick() {
  if (!REXCVAR_GET(debug_ghost_watch) || !more_players::InPlay() || more_players::Loading()) return;
  using Clock = std::chrono::steady_clock;
  static Clock::time_point since[4];
  static bool reported[4];
  const auto now = Clock::now();
  for (int p = 0; p < 4; ++p) {
    const uint32_t crash = more_players::CharacterOfPlayer(p);
    const uint32_t controller = crash ? Word(crash + 0x1C) : 0;
    const bool visible = controller && Word(kCoOpState + 4 * uint32_t(p)) == 0 &&
                         !(Byte(controller + kControllerFlags) & 0x40);
    if (!visible) {
      if (reported[p]) REXLOG_INFO("Ghost watch: player {}'s Crash (not in game) hidden again", p + 1);
      since[p] = {};
      reported[p] = false;
      continue;
    }
    if (since[p] == Clock::time_point{}) since[p] = now;
    if (!reported[p] && now - since[p] > std::chrono::milliseconds(300)) {
      reported[p] = true;
      REXLOG_WARN("Ghost watch: player {}'s Crash {:08X} is VISIBLE while not in game: at {}, host player {}",
                  p + 1, crash, Where(crash), more_players::HostPlayerOf(p) + 1);
    }
  }
}

// The SHOW work itself (sub_82103718, r3 = Crash's controller, r4 = the actor:
// its behaviours back on). The message above calls it; anything calling it
// directly for a not-joined player's Crash makes a ghost the hidden bit can't
// see, so it is logged too.
extern "C" REX_FUNC(__imp__sub_82103718);
extern "C" REX_FUNC(sub_82103718) {
  if (REXCVAR_GET(debug_ghost_watch)) {
    const uint32_t actor = ctx.r4.u32;
    const int p = PlayerOfCrash(actor);
    if (p >= 0 && Word(kCoOpState + 4 * uint32_t(p)) == 0 && Word(actor + 40)) {  // (zone 0 = its spawn)
      REXLOG_WARN("Ghost watch: player {}'s Crash {:08X} (not in game) switched on (sub_82103718), host player {}, "
                  "at {}, from{}",
                  p + 1, actor, more_players::HostPlayerOf(p) + 1, Where(actor), Stack(uint32_t(ctx.lr), ctx.r1.u32));
    }
  }
  __imp__sub_82103718(ctx, base);
}
