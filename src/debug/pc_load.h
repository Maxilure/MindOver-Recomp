// =============================================================================
// debug/pc_load.h -- how busy this PC is, asked of the system (both systems)
// =============================================================================
//
// WHY: "it runs badly on my PC" has very different causes that look the same
// from the inside. The performance report (performance_report.h) knows how
// long the game's frames take; only the system can say whether the processor
// was busy with something ELSE, whether the PC saves power, whether a short
// sleep is really short, and whose code the game's main thread is in. All
// questions about the system are in this one file.
//
// WHAT IT ANSWERS
//   Facts()      once: does the processor have FMA / AVX2, power plan, battery,
//                how long a "1 ms" sleep really takes
//   Load         every second: share of the processor used by the game, by the
//                whole PC and by the game's main thread, memory, page faults
//   Sampler      where the main thread IS, a few dozen times a second: in a
//                recompiled game function, the port's own code, the graphics
//                driver, Windows itself... No symbols needed: the name comes
//                from the module the instruction address lies in, and inside
//                our program from the recompiler's own function table.
//
// THE SAMPLER'S COST AND SAFETY. Windows: the thread is stopped for a few
// microseconds, its instruction pointer read, and let go. Nothing that could
// need a lock (memory, the log) happens in between: the stopped thread might
// hold it. Linux: a signal whose handler stores the address (as
// slow_load_sampler.h does). On by default on Windows only: that's where the
// open questions are, and Linux has better tools (console `profile`).
// =============================================================================
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace pc_load {

// The game's main thread introduces itself (call ON that thread, once).
void ThisIsTheMainThread();

struct Facts {
  bool fma = false, avx2 = false;
  std::string power;            // "power plan Balanced, plugged in" ("" = unknown)
  std::string sleep_kind;        // how the frame pacer sleeps here (precise_sleep.h)
  double sleep_1ms_average = 0;  // what a 1 ms sleep really took, ms
  double sleep_1ms_worst = 0;
};
// Takes ~50 ms (the sleeps): from a thread of our own, never the game's.
Facts ReadFacts();

struct Load {
  // Shares since the previous call, 0..1 of ONE thread for the main thread,
  // of the WHOLE processor for the other two. Below 0 = not known.
  double main_thread = -1, game = -1, whole_pc = -1;
  double memory_mb = 0;      // the game's memory in RAM
  double free_ram_mb = 0;    // left on the PC
  uint64_t page_faults = 0;  // since the previous call
};
Load ReadLoad();

// The sampler. Take = one look (from the report's own thread).
bool SamplerAvailable();
void Sample();
// Everything collected, as (what, samples), biggest first; `functions` = the
// same per game function / module. Empties the collection.
struct Samples {
  int total = 0;
  std::vector<std::pair<std::string, int>> owners, functions;
};
Samples TakeSamples();

}  // namespace pc_load
