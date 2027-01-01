// net/villager_marks.cpp -- see villager_marks.h.
#include "villager_marks.h"

#include <chrono>
#include <vector>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "../guest_memory.h"
#include "../players/more_players.h"
#include "state_sync.h"
#include "world_sync.h"

extern "C" REX_FUNC(__imp__sub_8229A6B8);

namespace net::villager_marks {
namespace {
using Clock = std::chrono::steady_clock;
constexpr uint32_t kStepVtable = 0x820401D8;
struct Mark {
  uint32_t step, name[2], epoch;
  int sent;  // times sent again
  Clock::time_point set;
};
std::vector<Mark> g_marks;  // game main thread
}  // namespace

void Tick(PPCContext& ctx, uint8_t* base) {
  if (g_marks.empty() || !more_players::InPlay() || more_players::Loading()) return;
  const auto now = Clock::now();
  std::erase_if(g_marks, [&](Mark& m) {
    if (m.epoch != world_sync::Epoch() || guest_memory::WordOr0(base, m.step) != kStepVtable ||
        guest_memory::WordOr0(base, m.step + 8) != m.name[0]) {
      return true;  // another level: the script is gone
    }
    if (now - m.set < std::chrono::seconds(m.sent ? 4 : 1)) return false;
    const PPCContext saved = ctx;
    ctx.r3.u64 = m.step;
    __imp__sub_8229A6B8(ctx, base);
    ctx = saved;
    if (DebugTraceOn()) REXLOG_INFO("OnlineTrace: villager {:08X}'s mark sent again ({})", m.name[0], m.sent + 1);
    return ++m.sent == 2;
  });
}
}  // namespace net::villager_marks

extern "C" REX_FUNC(sub_8229A6B8) {
  using namespace net::villager_marks;
  const uint32_t step = ctx.r3.u32;
  __imp__sub_8229A6B8(ctx, base);
  if (!net::Active() || !guest_memory::Readable(step, 0x14)) return;
  const uint32_t name[2] = {guest_memory::WordOr0(base, step + 8), guest_memory::WordOr0(base, step + 12)};
  std::erase_if(g_marks, [&](const Mark& m) { return m.name[0] == name[0] && m.name[1] == name[1]; });
  if (guest_memory::WordOr0(base, step + 0x10) == 1) {
    g_marks.push_back({step, {name[0], name[1]}, net::world_sync::Epoch(), 0, Clock::now()});
  }
}
