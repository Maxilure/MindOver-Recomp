// =============================================================================
// debug/use_trace.cpp -- why a press of B did nothing (use_trace.h)
//
// CInteractableBehaviour (vtable 0x8202EA6C), as `interactables` shows it:
//   +0x1C the object, its actor +0x2C -> world matrix (row 3 = the place)
//   +0x20 the bodies in range (8 bytes each), +0x40 the list's end
//   +0x50 four "switched on" bytes: any = usable (sub_8214A030)
// =============================================================================
#include "use_trace.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <string>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../gameplay/talk_skip.h"
#include "../guest_memory.h"
#include "../input/keyboard_mouse.h"
#include "../input/players.h"
#include "../input/prompt_icons.h"
#include "../input_record.h"
#include "../net/state_sync.h"
#include "../pddi/intercept.h"
#include "../players/more_players.h"

namespace use_trace {
namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t kInteractableVtable = 0x8202EA6C;
constexpr uint32_t kCoOpState = 0x8259B11C, kSubState = 0x824F3C38;  // u32[4] each (more_players.h)
constexpr uint32_t kActorFlags = 0x34, kActorZone = 0x28, kActorMatrix = 0x2C;
constexpr uint16_t kButtonB = 0x2000;
constexpr float kNear = 4.0f;  // a player this close expected the button

uint32_t Read32(uint32_t a) {
  if (a < 0x40000000u || !guest_memory::Readable(a, 4)) return 0;
  const uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
bool PlaceOf(uint32_t actor, float out[3]) {
  const uint32_t matrix = actor ? Read32(actor + kActorMatrix) : 0;
  if (!matrix) return false;
  for (uint32_t i = 0; i < 3; ++i) {
    const uint32_t bits = Read32(matrix + 48 + 4 * i);
    std::memcpy(&out[i], &bits, 4);
  }
  return true;
}

// B as this PC's devices have it for player p (the keyboard's keys go to the
// game as events, so its own picture of the pad is asked).
bool PressesB(int p) {
  uint8_t pad[12];
  uint16_t buttons = input_record::LastRead(uint32_t(p), pad) ? uint16_t(pad[0] << 8 | pad[1]) : 0;
  const auto* assignment = kbm::PlayerAssignment::Get();
  auto* driver = kbm::KeyboardMouseDriver::Get();
  if (driver && assignment && assignment->KeyboardAnswersFor(uint32_t(p))) {
    buttons |= uint16_t(driver->last_pad().buttons) | driver->LastEventImage().play;  // (online | offline: input/key_events.h)
  }
  return buttons & kButtonB;
}

void Tell(int p) {
  const uint32_t titan = more_players::TitanOfPlayer(p), crash = more_players::CharacterOfPlayer(p);
  const uint32_t body = titan ? titan : crash;
  float me[3];
  if (!PlaceOf(body, me)) return;
  uint32_t best = 0;
  float best_distance = kNear;
  for (const uint32_t it : prompt_icons::KnownInteractables()) {
    float at[3];
    if (Read32(it) != kInteractableVtable || !PlaceOf(Read32(it + 0x1C), at)) continue;
    const float d = std::sqrt((at[0] - me[0]) * (at[0] - me[0]) + (at[1] - me[1]) * (at[1] - me[1]) +
                              (at[2] - me[2]) * (at[2] - me[2]));
    if (d < best_distance) best = it, best_distance = d;
  }
  if (!best) return;
  const uint32_t end = Read32(best + 0x40);
  std::string in_range;
  for (uint32_t e = best + 0x20; end <= best + 0x40 && e < end; e += 8) {
    const uint32_t who = Read32(e);
    if (who == body || who == crash) return;  // in range: the press reached it
    in_range += fmt::format(" {:08X}", who);
  }
  const uint32_t object = Read32(best + 0x1C);
  const uint32_t state = Read32(kCoOpState + 4 * uint32_t(p)), sub = Read32(kSubState + 4 * uint32_t(p));
  REXLOG_INFO(
      "Use: P{} pressed B {:.1f} from {:08X} (name {:08X}, zone {:08X}) and isn't in its range: switched on {:08X}, in "
      "range{}, body {:08X} (flags {:08X}, zone {:08X}, co-op state {}/{}), a talk holds {}, online {}",
      p + 1, best_distance, object, Read32(object + 8), Read32(object + kActorZone), Read32(best + 0x50),
      in_range.empty() ? " nobody" : in_range, body, Read32(body + kActorFlags), Read32(body + kActorZone), state, sub,
      talk_skip::StoryTalker() + 1, net::Active());
}

void OnFrameEnd(void*) {
  static bool was[4] = {};
  static Clock::time_point told[4] = {};
  const bool play = more_players::InPlay() && !more_players::Loading() && !menu_input::MenuOnScreen();
  const int local = net::Active() ? net::LocalSlot() : -1;
  for (int p = 0; p < 4; ++p) {
    const bool down = play && (local < 0 || p == local) && PressesB(p);
    const bool pressed = down && !was[p];
    was[p] = down;
    if (!pressed || Clock::now() - told[p] < std::chrono::seconds(1)) continue;
    told[p] = Clock::now();
    Tell(p);
  }
}

}  // namespace

void Install() { pddi::AddFrameEndListener(&OnFrameEnd, nullptr); }

}  // namespace use_trace
