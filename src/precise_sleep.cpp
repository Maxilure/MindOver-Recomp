// precise_sleep.cpp -- see precise_sleep.h
#include "precise_sleep.h"

#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// (after windows.h; left out by WIN32_LEAN_AND_MEAN)
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")

// (In the Windows 10 1803 headers and later.)
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace precise_sleep {
namespace {

// One timer per thread that sleeps this way (two threads can't share one:
// the second would set the first one's alarm again).
struct Timer {
  HANDLE handle = nullptr;
  bool precise = false;
  Timer() {
    handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    precise = handle != nullptr;
    if (!precise) {
      // Before Windows 10 1803: the ordinary timer, on the finest tick there
      // is. Asked for once and kept: the game sleeps until it ends.
      static const bool asked = timeBeginPeriod(1) == TIMERR_NOERROR;
      (void)asked;
      handle = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
  }
  ~Timer() {
    if (handle) CloseHandle(handle);
  }
};

Timer& ThisThreads() {
  thread_local Timer timer;
  return timer;
}

}  // namespace

void Until(std::chrono::steady_clock::time_point when) {
  using Ticks = std::chrono::duration<long long, std::ratio<1, 10'000'000>>;  // Windows counts in 100 ns
  const auto left = std::chrono::duration_cast<Ticks>(when - std::chrono::steady_clock::now()).count();
  if (left <= 0) return;
  Timer& timer = ThisThreads();
  LARGE_INTEGER due;
  due.QuadPart = -left;  // negative = from now on
  if (timer.handle && SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE) &&
      WaitForSingleObject(timer.handle, INFINITE) == WAIT_OBJECT_0) {
    return;
  }
  std::this_thread::sleep_until(when);  // (no timer to be had: the plain way)
}

const char* Kind() { return ThisThreads().precise ? "high-resolution timer" : "ordinary timer, 1 ms tick"; }

}  // namespace precise_sleep

#else

namespace precise_sleep {

void Until(std::chrono::steady_clock::time_point when) { std::this_thread::sleep_until(when); }

const char* Kind() { return "the system's sleep"; }

}  // namespace precise_sleep

#endif
