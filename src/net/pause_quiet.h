// =============================================================================
// net/pause_quiet.h -- online: a player who pauses hears a paused game
// (2026-12-29; docs/findings/72-online-synchronization.md s.31)
// =============================================================================
//
// Offline a pause fades every sound out, the music too, within a second (the
// game's output recorded: silence but for the menu's own sounds). Online the
// world goes on under one player's pause menu, so the game's way (each sound
// HELD where it is, sub_822D7330) can't be used: what the others do meanwhile
// piled up and came out at once on closing (2026-12-23), and the level's
// scripts wait for spoken lines to end, so a held line on the host's PC would
// hold up everybody. Since then nothing was done about it: fights and music
// played on under the menu.
//
// NOW the sounds go on unheard: while this PC's player is paused, the volume of
// every playing sound (its voice +0x58, 1.0 as a rule) goes to 0 in 0.3 s and
// back afterwards. The menu's own (sub_82261768 = "play a front-end sound")
// are left alone.
//
// The game's list of playing sounds: 0x825A75A4, first node; a node: +0 the
// next, +0x24 its voice (0 = none yet).
// =============================================================================
#pragma once

#include <cstdint>

namespace net::pause_quiet {

// Is this PC's pause menu open, online? (session_sync.cpp, once a frame.)
void SetPaused(bool paused);
// Once a frame, game main thread, online or not (a session can end meanwhile).
void Tick(uint8_t* base);

}  // namespace net::pause_quiet
