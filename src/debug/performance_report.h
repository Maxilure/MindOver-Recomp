// =============================================================================
// debug/performance_report.h -- how fast it ran, what held it back, and where
// =============================================================================
//
// WHY (2026-12-28): players on Windows report low frame rates on PCs that
// should manage, and "it runs badly" can't be fixed. This turns a play
// session into an answer: the frame rate in play, WHAT was the limit (the
// graphics card, the processor, something else on the PC, the cap), WHERE it
// was worst (area and coordinates: the debug console's `goto` leads there),
// and WHAT was on screen there that cost the most.
//
// WHAT A PLAYER SENDS: <log name>-performance.txt next to the session's log
// (user/logs), a page of plain text, written again every 10 s while playing.
// It goes into the launcher's problem report by itself; pasted into a comment
// it is enough on its own. The log gets one "Performance:" line every 10 s.
//
// WHERE THE NUMBERS COME FROM
//   per frame (the game's main thread)   pddi::FrameTiming, the frame pacer's
//        wait, the renderer's wait for the GPU, shaders built, files opened
//   every second (a thread of ours)      pc_load.h: processor shares, memory,
//        page faults; gpu_profiler.h: GPU time per kind of draw
//   ~40 times a second                   pc_load.h's sampler (Windows)
//   once in each area, and again where it gets heavier: three frames
//        with every draw timed on its own (gpu_frame_listing.h). Draws with the same
//        kind and picture at the same place are added up: "the waterfall",
//        with its place and the nearest object's name (name_keys.h).
//
// Only frames IN PLAY count (a level, no loading screen, no pause, no movie):
// loading and menus have their own pace. Everything about the PC that is
// written down is also what the corner overlay shows (version_overlay.h) plus
// the settings; no names, no paths.
//
// ON SCREEN: Options -> Developer -> Performance Panel (fps_overlay.h) shows Live().
// One of the session's event logs: --event_logs=false turns it off
// (session_log.h), --debug_performance_report=false on its own.
// =============================================================================
#pragma once

#include <string>
#include <vector>

namespace performance_report {

// After setup (CrashMomApp::OnPostSetup): the frame listener + our thread.
void Install();

// --- told by others, any thread, a few ns each ---
void NoteGpuWait(double ms);      // the main thread waited for the graphics card
void NoteShaderBuilt(double ms);  // the renderer built a new pipeline
void NoteWriteFault();            // a watched page was written (write_watch.h)
void NoteMovieDrawn();            // this frame shows a movie (30 frames a second of its own)
void NoteFileOpened();            // the game asked for a file of its own data

// Should the recorder work out where each draw stands (DrawCommand::place)?
// True only around a watched frame.
bool WantPlaces();

// --- for the screen ---
struct Live {
  bool valid = false;
  std::vector<std::string> lines;   // ready to draw, in English like the logs
  std::vector<float> frame_ms;      // the latest frames, oldest first
};
Live Now();

// The whole report as text (console `performance`).
std::string Text();

}  // namespace performance_report
