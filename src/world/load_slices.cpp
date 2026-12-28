// load_slices.cpp -- see load_slices.h for what the game does and why this exists.
#include "load_slices.h"

#include <algorithm>
#include <chrono>
#include <cstdint>

#include <rex/cvar.h>
#include <rex/ppc/context.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../data/fight_tree.h"
#include "../guest_memory.h"
#include "../pddi/intercept.h"
#include "../players/more_players.h"

REXCVAR_DEFINE_BOOL(load_slices_by_frame_rate, true, "CrashMoM",
                    "While playing, the next area is loaded in slices that fit the frame rate (15 % of each "
                    "frame, the original's share at 30 fps) instead of 5 ms in every frame, however short");

namespace load_slices {
namespace {

constexpr uint32_t kSliceInPlay = 5000;       // microseconds, set by sub_8227CDD0 (20000 = loading screen)
constexpr double kOriginalFrameUs = 1e6 / 30;  // the frame those 5000 were meant for
constexpr uint32_t kSmallest = 200;           // a switch to the loader and back must stay worth it
constexpr int32_t kGameRunning = 489;         // the front end's state while playing

// The slice for the coming frame. Written at a frame's end and read by the
// loader's fiber: both run on the game's main thread.
uint32_t g_slice = kSliceInPlay;

// Does a player stand in an area that isn't loaded (moved there in one jump)?
// Then somebody IS waiting. Actor +0x28 = its zone, zone +0x254 = 2 once loaded.
bool PlayerWaits() {
  auto* memory = rex::system::kernel_memory();
  if (!memory) return false;
  uint8_t* base = memory->virtual_membase();
  for (int p = 0; p < 4; ++p) {
    // (Players who haven't joined have a hidden Crash, left in some old area.)
    if (!menu_input::PlayerPlays(p)) continue;
    uint32_t body = more_players::TitanOfPlayer(p);  // (riding: the titan is the body that moves)
    if (!body) body = more_players::CharacterOfPlayer(p);
    const uint32_t zone = body ? guest_memory::WordOr0(base, body + 0x28) : 0;
    if (zone && guest_memory::WordOr0(base, zone + 0x254) != 2) return true;
  }
  return false;
}

void OnFrameEnd(void*) {
  static std::chrono::steady_clock::time_point previous{};
  const auto now = std::chrono::steady_clock::now();
  const double us = std::chrono::duration<double, std::micro>(now - previous).count();
  const bool first = previous == std::chrono::steady_clock::time_point{};
  previous = now;
  g_slice = kSliceInPlay;
  if (first || !REXCVAR_GET(load_slices_by_frame_rate)) return;
  // Only in play: nobody is waiting for the loading there. (InPlay is already
  // true under the loading screen, so that is asked too.)
  if (fight_tree::CurrentFrontEnd().state != kGameRunning || !more_players::InPlay() || more_players::Loading()) return;
  if (PlayerWaits()) return;
  // The last frame, its own slice included: the share settles at the same 15 %.
  g_slice = uint32_t(std::clamp(kSliceInPlay * us / kOriginalFrameUs, double(kSmallest), double(kSliceInPlay)));
}

}  // namespace

void Install() { pddi::AddFrameEndListener(&OnFrameEnd, nullptr); }

}  // namespace load_slices

// Midasm hook, 0x82354D44 in the loader's read function sub_82354C88: r10 = the
// slice this file was opened with, about to be compared with the time since the
// slice began. Only the in-play number is replaced.
void CrashMomLoadSlice(PPCRegister& r10) {
  if (r10.u32 == load_slices::kSliceInPlay) r10.u64 = load_slices::g_slice;
}
