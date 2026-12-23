// =============================================================================
// ui/crash_window.h -- "The game has crashed": a window that packs a report
// =============================================================================
//
// WHY: when the game crashes, crash_report.h writes WHERE into
// user/logs/crash-<date>_<time>.txt. A player never sees that file: the
// window just vanishes. Then a bug report says "it crashed" and nothing else,
// and the files that would explain it (the crash report, the session's log,
// the button presses that led there, the save, the settings) sit in folders
// the player has never opened.
//
// WHAT: right after a crash (and ONLY a crash: quitting, closing the window
// or Quit Game never get here), a small window opens:
//
//     The game has crashed
//     We're sorry. ...
//     [x] Crash details            (always: the reason the window is there)
//     [x] This session's game log
//     [x] Button presses of this session (the input recording)
//     [x] Your settings            (settings.toml + controls.toml)
//     [ ] A save: [ 12  Desert  21%  ... v ]
//     [ ] Photos taken this session (N)
//     What were you doing? [............]
//     [ Save as .zip... ]  [ Close ]
//
// "Save as .zip..." opens the SYSTEM's own save dialog (Windows Explorer's
// "Save As"; on Linux the desktop's own dialog through xdg-desktop-portal,
// or zenity: SDL_ShowSaveFileDialog picks), then writes ONE .zip there and
// offers "Show in folder" and "Report on GitHub" (the bug form).
//
// HOW (why a SECOND PROCESS): a crashed process can't safely draw a window:
// the crash may have hit inside the heap, the graphics driver or a lock the
// UI thread holds, and on Linux the report is written from inside a signal
// handler. So the crash handlers only START A NEW COPY OF THE GAME'S OWN EXE
// with --crash_window=<the crash report file> (plus the paths of this
// session's files, worked out at startup by Prepare()). The new copy notices
// the flag at the very start (RunIfAsked, from CrashMomApp::Create: command
// line read, nothing of the game set up yet), shows the window and ends. No
// extra file to ship: the same exe, a different job.
//
//   Linux: Launch() runs in the signal handler: fork() + execv() of strings
//   built at startup (both allowed there), the child in its own session
//   (setsid) so it outlives the dying game, signal mask cleared (the crash
//   handler had blocked the crash signal: exec keeps the mask).
//   Windows: CreateProcessW from the unhandled-exception filter, then the
//   game ends itself (TerminateProcess) so Windows' own "stopped working"
//   box doesn't pile on top.
//
// The window is ImGui on SDL's 2D renderer, in the launcher's look (dark,
// Crash's orange): the game's own menu system is gone by then (it lived in
// the process that crashed). English for now.
//
// PRIVACY: nothing is sent anywhere. Text files have the home folder's path
// replaced by "~" (it holds the account name). A save goes in only when
// ticked (off by default).
//
// SWITCH: crash_window_on_crash (default true). Off = the report file is still
// written, no window. Never under a debugger (tools/play.sh --catch).
// Test it without crashing anything: --crash_window=<any crash-*.txt> opens
// the window on that file (the game itself doesn't start).
// =============================================================================
#pragma once

namespace crash_window {

// From CrashMomApp::Create, first thing: when this process was started AS the
// crash window (--crash_window=<file>), shows it and ends the process
// (never returns then). Otherwise returns at once.
void RunIfAsked();

// From crash_report::Install (logging ready, game folder known): builds the
// command line the crash handlers will start (exe path, this session's log,
// saves, settings, photos folder, the session's start time). Nothing is
// started now.
void Prepare();

// From the crash handlers, after the report file is written: starts the
// crash window as a new process. Linux: safe inside a signal handler (no
// allocation: fork + execv of the prepared strings). Does nothing if the
// switch is off, Prepare() never ran, or a debugger is attached (the caller
// checks that). True = a window was started.
bool Launch(const char* report_path);

}  // namespace crash_window
