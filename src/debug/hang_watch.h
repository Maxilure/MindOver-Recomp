// =============================================================================
// debug/hang_watch.h -- "the game stopped answering": what was it doing?
// =============================================================================
//
// WHY (2026-12-24, findings/72 s.27): an online host's picture froze while its
// second game was loading. No crash, so no crash report; the log simply ended,
// and nothing said where the game's main thread stood. This says it.
//
// WHAT: the main loop beats once per pass (fixed_step.cpp, CrashMomPassDelta).
// A small thread of its own looks twice a second; no beat for 12 s = the game's
// registers and its own call stack go to the log as a warning, and once more
// after 30 s: the same functions both times = stuck there, different ones =
// something endless but alive. A beat after that is logged too ("moves again
// after N s": a very slow load, not a hang). Nothing is stopped or changed.
//
// Works the same on Linux and Windows: the PowerPC back chain is read from
// guest memory (guest_stack.h), not from the host's stack.
// =============================================================================
#pragma once

struct PPCContext;

namespace hang_watch {

// The main thread's registers (once, when its loop starts); starts the watch.
void MainThread(const PPCContext& ctx);
// One pass of the main loop (main thread).
void Beat();

}  // namespace hang_watch
