// debug/hang_watch.cpp -- see hang_watch.h.
#include "debug/hang_watch.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "debug/guest_stack.h"

REXCVAR_DEFINE_INT32(debug_hang_report_s, 12, "CrashMoM",
                     "Write the game's call stack to the log when its main loop stands still this many seconds "
                     "(0 = never)")
    .range(0, 600);
REXCVAR_DEFINE_INT32(debug_hang_test_ms, 0, "CrashMoM",
                     "Test of the report above: the main loop stands still this long, once (console: "
                     "flag debug_hang_test_ms 20000)")
    .range(0, 120000);

namespace hang_watch {
namespace {
using Clock = std::chrono::steady_clock;

std::atomic<const PPCContext*> g_main{nullptr};  // lives as long as the game's main thread
std::atomic<int64_t> g_beat{0};                  // steady_clock ticks of the last pass (0 = none yet)
std::atomic<bool> g_started{false};

double SecondsSince(int64_t ticks) {
  return std::chrono::duration<double>(Clock::now().time_since_epoch() - Clock::duration(ticks)).count();
}

void Watch() {
  int reports = 0;        // written about the standstill going on now
  int64_t stood_at = 0;   // ... which began at this beat
  for (;;) {
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const int limit = REXCVAR_GET(debug_hang_report_s);
    const int64_t beat = g_beat.load();
    const PPCContext* ctx = g_main.load();
    if (limit <= 0 || beat == 0 || !ctx) continue;
    if (reports && beat != stood_at) {
      REXLOG_WARN("Hang watch: the game moves again after {:.0f} s",
                  std::chrono::duration<double>(Clock::duration(beat - stood_at)).count());
      reports = 0;
    }
    const double still = SecondsSince(beat);
    if (still < (reports == 0 ? limit : limit * 2.5) || reports >= 2) continue;
    stood_at = beat;
    ++reports;
    REXLOG_WARN("Hang watch: the game's main loop hasn't moved for {:.0f} s ({}); it is here:", still,
                reports == 1 ? "first look" : "second look: the same place = stuck there");
    // (The registers are the running thread's own: read while it may still
    // change them. A torn value shows as nonsense in one line, nothing else.)
    guest_stack::Report(*ctx, [](const char* text) { REXLOG_WARN("Hang watch: {}", text); });
  }
}
}  // namespace

void MainThread(const PPCContext& ctx) {
  g_main = &ctx;
  if (!g_started.exchange(true)) std::thread(Watch).detach();
}

void Beat() {
  g_beat = Clock::now().time_since_epoch().count();
  if (const int ms = REXCVAR_GET(debug_hang_test_ms); ms > 0) [[unlikely]] {
    REXCVAR_SET(debug_hang_test_ms, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
  }
}

}  // namespace hang_watch

// The game's main function around its loop (sub_8227AEE0 = one pass): its
// registers are the main thread's.
extern "C" REX_FUNC(__imp__sub_8227A3C0);
extern "C" REX_FUNC(sub_8227A3C0) {
  hang_watch::MainThread(ctx);
  __imp__sub_8227A3C0(ctx, base);
}
