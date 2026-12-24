// =============================================================================
// debug/use_trace.h -- "I PRESSED B AND NOTHING HAPPENED" (2026-12-24)
//
// A playtest report said that a player could use nothing in the level, and
// saw no symbol over anything. Three causes were found and fixed (findings/72 s.24), but
// a log couldn't tell them apart from a fourth: a press that does nothing
// leaves no line. Now it does: when a player of this PC presses B on foot, on a
// titan or as a mask while a usable thing stands within a few steps, and that
// thing doesn't have them in range, the log says what each side thinks. One
// line per second at most, nothing is changed.
// =============================================================================
#pragma once

namespace use_trace {
void Install();  // once, at startup (a frame-end listener)
}
