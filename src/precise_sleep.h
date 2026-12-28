// =============================================================================
// precise_sleep.h -- sleep until a moment, and wake up close to it
// =============================================================================
//
// WHY: the frame pacer (frame_rate.cpp) sleeps until 1 ms before a frame's
// start and then watches the clock. On Linux a sleep ends a few hundredths of
// a millisecond late. On Windows an ordinary Sleep only wakes on the system
// timer's tick: every 15.6 ms normally, every 1 ms at best while a program
// asks for it (and Windows 11 may ignore that wish for a window that isn't in
// front). A frame that should start now then starts late, and the picture
// stutters although nothing is slow.
//
// HOW (Windows): a "high resolution" waitable timer (Windows 10 version 1803
// and later), which wakes within about half a millisecond whatever the system
// tick is. Older systems: the ordinary timer with the 1 ms tick asked for.
// Linux: std::this_thread::sleep_until, which is exact already.
// =============================================================================
#pragma once

#include <chrono>

namespace precise_sleep {

void Until(std::chrono::steady_clock::time_point when);

// Which way this PC sleeps, for the log ("high-resolution timer", ...).
const char* Kind();

}  // namespace precise_sleep
