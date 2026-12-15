// =============================================================================
// game_bugs/game_bugs.h -- fixes for bugs of the ORIGINAL game (not the port's)
// =============================================================================
//
// WHAT: bugs that the Xbox 360 release has too: mistakes in Radical's own
// data or code, found by players, not caused by the recompilation. Each fix
// is small, keeps the game's look and feel otherwise untouched, and has its
// own switch (default on) so the original behaviour can be compared:
//
//   fix_spike_jack_sound   Spike (and Spike in the Hero levels) played the
//                          jacking sound twice; every other titan plays it
//                          once (spike_jack_sound.cpp, findings/61).
//   fix_speech_cut_off     a new Aku Aku hint line stopped the one still
//                          being spoken; now it waits for it to end
//                          (speech_waits.cpp, findings/61 s.2).
//   fix_held_props         a prop a character holds (Coco's wrench) swung out
//                          of the hand in animations made without it; now it
//                          stays (held_props.cpp, findings/61 s.3).
//   fix_breakable_protection  "super Crash": a player reset (death,
//                          checkpoint) switched on the breakables of areas
//                          away from the player without their protection;
//                          back there, Crash could break titan-only objects.
//                          Now the protection is applied again before their
//                          next hit (breakable_protection.cpp, findings/61 s.6).
//   fix_titan_only_strength  "super Crash", second way: Crash's counter
//                          attack hits with 17, above the titan class (15) of
//                          ice formations, slabs and depleted plants; a
//                          player's own character now hits breakables with
//                          at most 14.99 (same file).
//   fix_state_prop_bounds  a prop that changed shape while off camera (an
//                          ice pool frozen by the Ratcicle) kept its small
//                          visibility bounds and stayed invisible though solid;
//                          now it is held visible to the culling until it has
//                          been drawn once in its new shape
//                          (state_prop_bounds.cpp, findings/70 s.16).
//   fix_buried_fade        at a dig spot, every buried mojo orb went pale for
//                          a moment when another one started fading in (they
//                          share one material, whose set-up the game skips for
//                          a repeat); now each gets its own set-up
//                          (mojo_glow.cpp, findings/61 s.4).
//
// debug_sound_track_trace (off by default): one log line per sound a fight
// tree starts ("Sound track: <cue> ..."), the tool that showed the double.
//
// Findings: docs/findings/61-original-game-bugs.md.
// =============================================================================
#pragma once

namespace game_bugs {

// Registers the data patches (call before data_patcher::Install()).
void Register();

}  // namespace game_bugs
