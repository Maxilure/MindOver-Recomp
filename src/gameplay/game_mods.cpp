// =============================================================================
// gameplay/game_mods.cpp -- game modifications: friendly fire, combos kept on a
// partner's hit, simple spinning (what each does and why: game_mods.h)
// =============================================================================
#include "game_mods.h"
#include "../cheats/cheats.h"
#include "../net/session_sync.h"
#include "../net/state_sync.h"
#include "../net/hit_sync.h"
#include "../net/world_sync.h"
#include "game_bugs/breakable_protection.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <optional>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "../guest_memory.h"
#include "../input/keyboard_mouse.h"
#include "../input/players.h"
#include "../players/more_players.h"

REXCVAR_DEFINE_BOOL(friendly_fire, true, "CrashMoM",
                    "Co-op: players' attacks hurt each other, as in the original game. false = a "
                    "partner's hit passes harmlessly (no damage, no stagger, combos untouched)");
// Default false (the port's choice, 2026-10-15): partners may hit each other
// (friendly fire stays on, as in the original), but a partner's hit no longer
// costs your combo. true = the original game.
REXCVAR_DEFINE_BOOL(friendly_hits_break_combo, false, "CrashMoM",
                    "Co-op: a partner's hit ends your hit combo, as in the original game. false "
                    "(the default) = it doesn't");
REXCVAR_DEFINE_BOOL(toggle_block, false, "CrashMoM",
                    "Blocking: press once to block, again to stop (off = block while the button is held). Keyboard and "
                    "controllers");
REXCVAR_DEFINE_BOOL(swap_bumpers_triggers, false, "CrashMoM",
                    "Controllers: LB and LT change places, and RB and RT, in play (menus keep theirs)");
REXCVAR_DEFINE_BOOL(simple_spinning, false, "CrashMoM",
                    "Spin with one button: LB on a controller (no use in play otherwise), the Spin "
                    "key on the keyboard, each doing what a full circle of the left stick does; "
                    "held = a spin after each one. false = the original (circle the stick; the "
                    "Spin key does nothing)");
REXCVAR_DEFINE_BOOL(keep_spinning, false, "CrashMoM",
                    "With simple_spinning: hold the spin (LB, the Spin key, or a stick kept circling) "
                    "to keep spinning: the game's Old Skool spin (spin, then Light attack again and "
                    "again), its \"spin again\" decisions answered yes while held (no button is "
                    "pressed for you). false = the original");
REXCVAR_DECLARE(bool, debug_coop_trace);

namespace game_mods {
namespace {

using Clock = std::chrono::steady_clock;

// --- Guest memory (big-endian) ------------------------------------------------
uint32_t Read32(uint8_t* base, uint32_t address) {
  const uint8_t* p = GuestPtr(base, address);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

uint32_t CallGame(void (*function)(PPCContext&, uint8_t*), PPCContext& ctx, uint8_t* base,
                  uint32_t r3, uint32_t r4 = 0) {
  const PPCContext saved = ctx;
  ctx.r3.u64 = r3;
  ctx.r4.u64 = r4;
  function(ctx, base);
  const uint32_t result = ctx.r3.u32;
  ctx = saved;
  return result;
}

}  // namespace
}  // namespace game_mods

extern "C" REX_FUNC(__imp__sub_8226FCD8);  // player number of an actor (r3 = game object, r4 = actor)
extern "C" REX_FUNC(__imp__sub_82132FF8);  // CDamageableBehaviour slot 5: a message

namespace game_mods {
namespace {

constexpr uint32_t kGameObject = 0x825B0008;  // sub_82270608's answer: the players' lists

// Which player (0-3) is this actor: their Crash, the titan they ride or the
// mask (the game's own sub_8226FCD8, 4 players with more_players' hooks);
// -1 = not a player's.
int PlayerOf(PPCContext& ctx, uint8_t* base, uint32_t actor) {
  return actor ? int(int32_t(CallGame(__imp__sub_8226FCD8, ctx, base, kGameObject, actor))) : -1;
}

// --- Messages (findings/40 s.1) -------------------------------------------------
constexpr uint32_t kMsgType = 4;      // s32
constexpr uint32_t kMsgSubtype = 16;  // s32
constexpr uint32_t kMsgData = 20;     // -> +4 = the hit's record
constexpr int kMsgDamage = 12;        // subtypes 0 = a hit, 3 = a hitpoint change
constexpr int kMsgScore = 31;         // subtypes 0 = "you landed one", 1 = "you were hit"
constexpr int kDamageHit = 0, kDamageChange = 3;
constexpr int kDamageBreakCombo = 1;  // 12 / 1: the scoring behaviour breaks the combo too
constexpr uint32_t kHitFrom = 20;     // the actor that hit
constexpr uint32_t kHitScorer = 40;   // the actor that gets the combo point

// COMBOS KEPT (friendly_hits_break_combo = false), BY PLAYER. Until 2027-01-01
// the "you were hit" message of the body that was hit was dropped; now the
// break itself is refused for that PLAYER, whichever body or script it comes
// through (sub_8225D948, players/more_players_frontend.cpp):
//   hit: a partner's hit just landed (the break comes with it, or right after);
//   dead: a partner's hit killed them, or the titan they ride: kept until they
//   are back, so the combo and its mojo multiplier survive the respawn.
struct Kept {
  Clock::time_point hit{};
  bool dead = false;
  Clock::time_point died{};        // never waits longer than kWaitAtMost (they may have dropped out)
  Clock::time_point dead_until{};  // at least this long (a titan's rider is never "dead" themself)
};
Kept g_kept[4];
constexpr auto kHitWindow = std::chrono::milliseconds(250);
constexpr auto kBackFor = std::chrono::milliseconds(1500);
constexpr auto kWaitAtMost = std::chrono::seconds(20);
std::mutex g_mutex;

// Around the game's own handling of a partner's hit on player p's body.
void NotePartnerHit(int p) {
  std::lock_guard lock(g_mutex);
  g_kept[p].hit = Clock::now();
}
void NoteIfKilled(int p, uint32_t victim) {
  float hp = 1.0f, max_hp = 0.0f;
  if (!cheats::ActorHealth(victim, hp, max_hp) || max_hp <= 0.0f || hp > 0.0f) return;
  std::lock_guard lock(g_mutex);
  if (!g_kept[p].dead) REXLOG_INFO("Gameplay: a partner took player {} out: their combo waits for them", p + 1);
  if (!g_kept[p].dead) g_kept[p].died = Clock::now();
  g_kept[p].dead = true;
  g_kept[p].dead_until = Clock::now() + kBackFor;
}

// --- Simple spinning --------------------------------------------------------------
// Per player (0-3).
struct Spin {
  Clock::time_point started{};     // the last spin that began (SpinStarted)
  bool holding = false;            // keep spinning holds this spin (Holding)
  // The left stick's turning (controllers): its angle at the last poll and
  // a smoothed turning speed in turns per second (signed).
  bool have_angle = false;
  float angle = 0.0f;
  float turns_per_second = 0.0f;
  Clock::time_point last_poll{};
  Clock::time_point last_turning{};  // the last poll that saw a fast enough turn
  // Simple spinning's button (LB): held at the last poll, a circle waiting
  // for the fight tree's question (and when the next one comes while held).
  bool button_held = false;
  Clock::time_point last_wanted{};  // the last poll with LB or the Spin key held (SpinWanted)
  Clock::time_point button_circle{};
  Clock::time_point next_button_circle{};
};
Spin g_spin[4];

// A spin that began this recently can be taken over (the player must keep
// spinning right after it starts: a held Spin key or a stick still circling).
constexpr auto kTakeOverWithin = std::chrono::milliseconds(500);
// A controller "keeps spinning" while its stick is pushed at least this far
// and turns at least this fast (one circle a second; a spin needs ~1.5).
constexpr float kStickPushed = 0.6f;
constexpr float kStickTurning = 1.0f;
constexpr auto kStillCircling = std::chrono::milliseconds(300);

constexpr uint16_t kButtonLB = 0x0100;  // X_INPUT_GAMEPAD_LEFT_SHOULDER (simple spinning's Spin)
// The spin button, like the keyboard's Spin key: a press = one circle, kept
// for kCircleLife (a stale one would start a spin long after the press, e.g.
// on landing); held = one more every kCircleEvery (3 a second, the keyboard's
// default) while not holding.
constexpr auto kCircleLife = std::chrono::milliseconds(400);
constexpr auto kCircleEvery = std::chrono::milliseconds(333);

int16_t ReadS16(const uint8_t* p) { return int16_t(uint16_t(p[0]) << 8 | p[1]); }

// Follows the left stick's angle (controllers: rotating it = the spin). A
// thumb's circle isn't perfect (it can cut the corner through the middle, or
// pause): the speed only fades while the stick rests, and "still circling"
// lasts kStillCircling after the last fast turn.
void TrackStick(Spin& s, const uint8_t* gamepad, Clock::time_point now) {
  const float x = ReadS16(gamepad + 4) / 32767.0f, y = ReadS16(gamepad + 6) / 32767.0f;
  const float dt = std::chrono::duration<float>(now - s.last_poll).count();
  s.last_poll = now;
  if (dt <= 0.0f || dt > 0.2f) {  // the first poll, or a long gap: start over
    s.have_angle = false;
    s.turns_per_second = 0.0f;
  }
  if (std::sqrt(x * x + y * y) < kStickPushed) {
    s.have_angle = false;
    s.turns_per_second *= std::max(0.0f, 1.0f - dt / 0.3f);
  } else {
    const float angle = std::atan2(y, x);
    if (s.have_angle) {
      float d = angle - s.angle;
      const float kPi = 3.14159265f;
      while (d > kPi) d -= 2 * kPi;
      while (d < -kPi) d += 2 * kPi;
      const float rate = d / (2 * kPi) / dt;
      // Smoothed over ~0.15 s: a stick polled at 30-180 Hz.
      const float k = std::min(1.0f, dt / 0.15f);
      s.turns_per_second += (rate - s.turns_per_second) * k;
    }
    s.angle = angle;
    s.have_angle = true;
  }
  if (std::fabs(s.turns_per_second) >= kStickTurning) s.last_turning = now;
}

}  // namespace

void SpinStarted(int p) {
  if (p < 0 || p >= 4) return;
  net::NoteLocalSpin(p);
  std::lock_guard<std::mutex> lock(g_mutex);
  g_spin[p].started = Clock::now();
}

bool TakeButtonSpin(int p) {
  if (p < 0 || p >= 4) return false;
  if (net::TakeRemoteSpin(p)) return true;
  std::lock_guard<std::mutex> lock(g_mutex);
  Spin& s = g_spin[p];
  if (s.button_circle == Clock::time_point{} || Clock::now() - s.button_circle > kCircleLife) return false;
  s.button_circle = {};
  return true;
}

bool Holding(int p) {
  if (p < 0 || p >= 4) return false;
  if (net::RemoteSpinHolding(p)) return true;
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_spin[p].holding;
}

bool SpinWanted(int p) {
  if (p < 0 || p >= 4) return false;
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_spin[p].last_wanted != Clock::time_point{} && Clock::now() - g_spin[p].last_wanted <= kCircleLife;
}

bool KeepsCombo(int p, bool* dead) {
  *dead = false;
  if (p < 0 || p >= 4 || REXCVAR_GET(friendly_hits_break_combo)) return false;
  const auto now = Clock::now();
  float hp = 0.0f, max_hp = 0.0f;
  const bool alive = cheats::PlayerHealth(p, hp, max_hp) && hp > 0.0f;
  std::lock_guard<std::mutex> lock(g_mutex);
  Kept& k = g_kept[p];
  if (k.dead) {
    if (!alive) k.dead_until = now + kBackFor;  // and a moment after they are back
    if (now > k.dead_until || now - k.died > kWaitAtMost) k.dead = false;
  }
  *dead = k.dead;
  return k.dead || (k.hit != Clock::time_point{} && now - k.hit <= kHitWindow);
}

// BUMPERS AND TRIGGERS SWAPPED (2027-01-01, a playtest: inverted bumper /
// trigger, like PS2): each shoulder's two buttons change places, for the game
// and everything of the port's that reads the pad after this (simple spinning's
// LB, toggle block's RT). In play only: menus turn pages with the bumpers,
// whose pictures there stay (input/prompt_icons.cpp ShownButton).
bool ShouldersSwapped() { return REXCVAR_GET(swap_bumpers_triggers); }
void SwapShoulders(uint32_t user, uint8_t* gamepad) {
  if (user >= 4 || !gamepad || !ShouldersSwapped()) return;
  if (!more_players::InPlay() || more_players::Loading() || menu_input::MenuOnScreen()) return;
  constexpr uint8_t kLB = 0x01, kRB = 0x02;  // high byte of the buttons
  constexpr uint8_t kPressed = 30;           // (XInput's own threshold)
  const uint8_t buttons = gamepad[0], lt = gamepad[2], rt = gamepad[3];
  gamepad[0] = uint8_t((buttons & ~(kLB | kRB)) | (lt > kPressed ? kLB : 0) | (rt > kPressed ? kRB : 0));
  gamepad[2] = (buttons & kLB) ? 0xFF : 0;
  gamepad[3] = (buttons & kRB) ? 0xFF : 0;
}

// TOGGLE BLOCK on a controller (the keys: input/keyboard_mouse.cpp UpdateLatches).
// Before the keys are merged into the state: a block held by them isn't a press
// of this one. In play only; a menu, a lost character or a loading screen ends it.
void ToggleBlock(uint32_t user, uint8_t* gamepad) {
  if (user >= 4 || !gamepad) return;
  static std::array<bool, 4> on{}, down{};
  constexpr uint32_t kRightTrigger = 3;
  constexpr uint8_t kPressed = 30;  // (XInput's own threshold)
  const bool pressed = gamepad[kRightTrigger] > kPressed;
  const bool fresh = pressed && !down[user];
  down[user] = pressed;
  // (Online this PC's devices arrive on socket 0, whoever its player is.)
  const int p = net::Active() && user == 0 ? net::LocalSlot() : int(user);
  const bool playing = REXCVAR_GET(toggle_block) && p >= 0 && p < 4 && more_players::InPlay() &&
                       !more_players::Loading() && !menu_input::MenuOnScreen() &&
                       (more_players::CharacterOfPlayer(p) != 0 || more_players::TitanOfPlayer(p) != 0);
  if (!playing) {
    on[user] = false;
    return;
  }
  if (fresh) on[user] = !on[user];
  gamepad[kRightTrigger] = on[user] ? 0xFF : 0;
}

void FilterPad(uint32_t user, uint8_t* gamepad, bool connected) {
  if (user >= 4 || !gamepad) return;
  const int p = int(user);
  // Online state-sync co-op: never interpret a remote player's raw LB button
  // using THIS PC's simple_spinning setting! Only the owner PC decides whether
  // they spun, and replicates it explicitly via kFlagSpinPulse / kFlagSpinHold.
  if (net::Active() && p != net::LocalSlot()) return;
  const auto now = Clock::now();
  // Outside the lock: the keyboard driver and the menu check take their own.
  kbm::KeyboardMouseDriver* driver = kbm::KeyboardMouseDriver::Get();
  kbm::PlayerAssignment* assignment = kbm::PlayerAssignment::Get();
  const bool key_held = driver && assignment && assignment->KeyboardAnswersFor(user) && driver->SpinHeld();
  // In a level, no menu: LB is Spin (on foot or riding a titan: titans have
  // spin moves too, e.g. the Spin Dismount). Keep spinning: on foot only.
  const bool playing = more_players::InPlay() && !more_players::Loading() && !menu_input::MenuOnScreen() &&
                       !(net::Active() && net::session_sync::IsLocalMenuOpenCached()) &&
                       (more_players::CharacterOfPlayer(p) != 0 || more_players::TitanOfPlayer(p) != 0);
  const bool on_foot = playing && more_players::TitanOfPlayer(p) == 0;

  std::lock_guard<std::mutex> lock(g_mutex);
  Spin& s = g_spin[p];
  if (connected) TrackStick(s, gamepad, now);
  const bool simple = REXCVAR_GET(simple_spinning);
  const uint16_t buttons = uint16_t(gamepad[0] << 8 | gamepad[1]);
  // SIMPLE SPINNING: LB = Spin in play. The game hears no LB there (its LB is
  // a debug button in play: nothing to lose); menus keep theirs (Options tabs).
  const bool button = simple && playing && (buttons & kButtonLB);
  if (simple && playing) {
    const uint16_t without = buttons & ~kButtonLB;
    gamepad[0] = uint8_t(without >> 8);
    gamepad[1] = uint8_t(without);
  }
  if (button && !s.button_held) {
    s.button_circle = now;
    s.next_button_circle = now + kCircleEvery;
  } else if (button && now >= s.next_button_circle && !s.holding) {
    s.button_circle = now;
    s.next_button_circle = now + kCircleEvery;
  }
  s.button_held = button;
  if (simple && playing && (button || key_held)) s.last_wanted = now;
  const bool was_holding = s.holding;
  // KEEP SPINNING needs simple spinning (the Options row is greyed without it).
  if (!simple || !REXCVAR_GET(keep_spinning) || !on_foot) {
    s.holding = false;
  } else {
    const bool keeps_spinning = key_held || button || now - s.last_turning <= kStillCircling;
    if (!keeps_spinning) {
      s.holding = false;
    } else if (!s.holding && s.started != Clock::time_point{} && now - s.started <= kTakeOverWithin) {
      s.holding = true;
    }
  }
  if (s.holding != was_holding && REXCVAR_GET(debug_coop_trace)) {
    REXLOG_INFO("Gameplay: keep spinning {} for player {}", s.holding ? "holds the spin" : "let go", p + 1);
  }
  net::SetLocalSpinHolding(p, s.holding);
  // Nothing is pressed for the player: the spin state's own question is
  // answered instead (input/keyboard_mouse.cpp, sub_8221E1C8).
}

}  // namespace game_mods

// -----------------------------------------------------------------------------
// A character's damageable gets a message (findings/40 s.1). A partner's hit:
// dropped (friendly fire off), or let through with its combo messages marked
// to be dropped (combos kept). Everything else: the original, untouched.
// -----------------------------------------------------------------------------
extern "C" REX_FUNC(sub_82132FF8) {
  using namespace game_mods;
  // "Super Crash" (game_bugs/breakable_protection.cpp): a player on foot hits
  // a breakable prop with at most 14.99 for the length of this message.
  const breakable_protection::HitCap titan_only(ctx, base);
  const bool friendly_fire = REXCVAR_GET(friendly_fire);
  const bool keep_combo = !REXCVAR_GET(friendly_hits_break_combo);
  const uint32_t victim = ctx.r4.u32, message = ctx.r5.u32;
  if (!message) {
    __imp__sub_82132FF8(ctx, base);
    return;
  }
  const int type = int32_t(Read32(base, message + kMsgType));
  const int subtype = int32_t(Read32(base, message + kMsgSubtype));
  // Enemy damage still uses the existing host/guest hit scope below. A
  // partner's contact has one authority, the player whose body was hit.
  std::optional<net::OnlineHitScope> online_hit;
  std::optional<net::hit_sync::WholeHitScope> whole_hit;
  if (net::Active() && type == kMsgDamage &&
      (subtype == kDamageHit || subtype == kDamageChange || subtype == kDamageBreakCombo)) {
    // A breakable's native hit includes the strength and collision needed
    // to select its stage. The host evaluates it for every player (findings/72 s.15).
    const bool breakable = net::world_sync::IsBreakable(base, ctx.r3.u32);
    const int hurt_online = PlayerOf(ctx, base, victim);
    const uint32_t record = Read32(base, message + kMsgData);
    const uint32_t hit_rec = record && guest_memory::Readable(record + 4, 4) ? Read32(base, record + 4) : 0;
    const bool rec_ok = hit_rec && guest_memory::Readable(hit_rec + kHitScorer, 4);
    const uint32_t from_actor = rec_ok ? Read32(base, hit_rec + kHitFrom) : 0;
    int by = PlayerOf(ctx, base, from_actor);
    if (by < 0 && rec_ok) by = PlayerOf(ctx, base, Read32(base, hit_rec + kHitScorer));
    if (breakable) {
      if (subtype == kDamageHit && by >= 0 && rec_ok && !net::hit_sync::OnPropContact(from_actor, victim, hit_rec, by)) {
        return;  // made already from the report of the PC whose player it is
      }
      if (!net::IsHost()) {
        // A guest: the hit's flash and sound only. The game's routine runs
        // (it judges the strength: the flash of a hit or of a "clonk"), its
        // health change is refused (world_sync), and the prop itself hears
        // nothing of it: messages to an actor marked "gone" (+0x34 bit 0x40)
        // are dropped by the game, so it is marked for the length of this.
        if (subtype != kDamageHit || !guest_memory::Readable(victim + 0x34, 1)) return;
        uint8_t* const flags = GuestPtr(base, victim + 0x34);
        const bool gone = *flags & 0x40;
        *flags |= 0x40;
        __imp__sub_82132FF8(ctx, base);
        if (!gone) *flags &= uint8_t(~0x40);
        return;
      }
    }
    const int local = net::LocalSlot();
    const bool pvp = hurt_online >= 0 && by >= 0 && by != hurt_online;
    if (pvp && local >= 0) {
      const bool trace = net::DebugTraceOn() && subtype != kDamageBreakCombo;
      // Even with the same attack state, the two simulations can produce
      // different contacts (findings/72 s.12). Do not run a second reaction or
      // HP write on a copy. Its owner's fight-tree states and snapshots will
      // play the reaction and update the displayed health, respectively.
      const char* ignored = hurt_online != local ? "copy" :
                            !friendly_fire ? "friendly fire off" :
                            net::IsPlayerInMenu(local, base) ? "menu" : nullptr;
      // A real punch between two players (friendly fire on, nobody in a menu).
      const bool lands = friendly_fire && !net::IsPlayerInMenu(hurt_online, base);
      // Made here already from another PC's report (net/hit_sync.h)?
      if (lands && subtype == kDamageHit && rec_ok &&
          !net::hit_sync::OnContact(from_actor, victim, hit_rec, by, hurt_online)) {
        return;
      }
      if (lands && hurt_online != local && subtype == kDamageHit) {
        // Another PC's player: what the hit LOOKS and SOUNDS like happens here
        // too; what it DOES (health, hurt move, combo) is theirs alone.
        const net::ShownHitScope only_shown;
        __imp__sub_82132FF8(ctx, base);
        if (trace) {
          REXLOG_INFO("OnlineTrace: partner contact P{} -> P{} subtype {} shown (copy)", by + 1, hurt_online + 1, subtype);
        }
        return;
      }
      if (ignored) {
        if (trace) {
          REXLOG_INFO("OnlineTrace: partner contact P{} -> P{} subtype {} ignored ({})",
                      by + 1, hurt_online + 1, subtype, ignored);
        }
        return;
      }
      // Run the original once on the defender. Its own guard, damage, combo
      // and reaction rules are evaluated against the defender's real body.
      online_hit.emplace(false, -1, false, by);
      if (keep_combo) NotePartnerHit(hurt_online);
      float before = 0.0f, after = 0.0f, max_hp = 0.0f;
      const bool trace_hp = trace && cheats::PlayerHealth(local, before, max_hp);
      __imp__sub_82132FF8(ctx, base);
      if (keep_combo) NoteIfKilled(hurt_online, victim);
      if (trace_hp && cheats::PlayerHealth(local, after, max_hp)) {
        REXLOG_INFO("OnlineTrace: partner contact P{} -> P{} subtype {} owner HP {:.1f} -> {:.1f}",
                    by + 1, hurt_online + 1, subtype, before, after);
      }
      return;
    }
    // A guest's hit on an enemy is one whole hit, counted on the host
    // (net/hit_sync.h).
    bool whole = false;
    if (subtype == kDamageHit && hurt_online < 0 && !breakable && by >= 0 && rec_ok) {
      const auto hit = net::hit_sync::OnEnemyContact(from_actor, victim, hit_rec, by);
      if (hit == net::hit_sync::EnemyHit::kDrop) return;
      whole = hit == net::hit_sync::EnemyHit::kWhole;
      if (whole) whole_hit.emplace();
    }
    const bool remote_hitter_on_enemy = !whole && net::IsHost() && !breakable && hurt_online < 0 && by >= 0 && by != local;
    const int remote_victim = hurt_online >= 0 && hurt_online != local ? hurt_online : -1;
    // With online_guest_enemy_ai every PC's enemies attack that PC's own
    // player there (a real hit), so the host forwards nothing (double).
    const bool forward = net::IsHost() && remote_victim >= 0 && by < 0 &&
                         !net::world_sync::GuestEnemiesAttack() &&
                         net::world_sync::IsSyncedEnemy(from_actor);
    // Every damage message online gets a scope (guests: who hit an enemy
    // decides whether that hit goes to the host, world_sync).
    online_hit.emplace(remote_hitter_on_enemy, remote_victim, forward, by);
    // Test trace: when an enemy hits a player, on every PC (the puppets'
    // attacks should land at about the same moment on every screen).
    if (net::DebugTraceOn() && hurt_online >= 0 && by < 0 && subtype == kDamageHit) {
      REXLOG_INFO("OnlineTrace: enemy {:08X} hit P{}", from_actor, hurt_online + 1);
    }
  }
  if (friendly_fire && !keep_combo) {
    __imp__sub_82132FF8(ctx, base);
    return;
  }
  if (type != kMsgDamage || (subtype != kDamageHit && subtype != kDamageChange)) {
    __imp__sub_82132FF8(ctx, base);
    return;
  }
  // The original reads this record for every damage message (0x82133104).
  const uint32_t hit = Read32(base, Read32(base, message + kMsgData) + 4);
  const uint32_t from = Read32(base, hit + kHitFrom), scorer = Read32(base, hit + kHitScorer);
  const int hurt = PlayerOf(ctx, base, victim);
  int hitter = hurt >= 0 ? PlayerOf(ctx, base, from) : -1;
  if (hurt >= 0 && hitter < 0) hitter = PlayerOf(ctx, base, scorer);  // a projectile: its owner
  if (hurt < 0 || hitter < 0 || hitter == hurt) {
    __imp__sub_82132FF8(ctx, base);
    return;
  }
  if (!friendly_fire) {
    // One line a second per pair: a punch arrives as several hit messages.
    static Clock::time_point last_logged[4][4];
    const auto now = Clock::now();
    if (REXCVAR_GET(debug_coop_trace) && now - last_logged[hitter][hurt] > std::chrono::seconds(1)) {
      last_logged[hitter][hurt] = now;
      REXLOG_INFO("Gameplay: player {} hit player {}: no friendly fire, the hit is dropped", hitter + 1, hurt + 1);
    }
    return;
  }
  // Friendly fire on, combos kept: the hit lands; its combo messages don't.
  NotePartnerHit(hurt);
  if (REXCVAR_GET(debug_coop_trace)) {
    REXLOG_INFO("Gameplay: player {} hit player {}: combos kept", hitter + 1, hurt + 1);
  }
  __imp__sub_82132FF8(ctx, base);
  NoteIfKilled(hurt, victim);
}


