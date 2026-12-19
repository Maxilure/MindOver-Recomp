// =============================================================================
// ui/wii_cursor.h -- the Wii version's gameplay cursor, for the mouse
// =============================================================================
//
// WHAT THE PLAYER GETS: while a keyboard plays, the pointer IS the Wii
// version's cursor: a hollow "guitar pick" (a rounded triangle, point down)
// drawn as a white line with a cyan glow, in every MENU, whatever the Mouse
// Aiming setting, and in PLAY too with mouse_reticle = 2 ("crosshair"). In
// play it is an OBJECT IN THE WORLD standing where the pointer's ray lands,
// drawn in perspective (small on far terrain, big on the ground in front of
// the camera), as on the Wii; in menus it has one size. Every game frame it
// leaves a copy of itself that shrinks and fades (a trail when it moves, a
// cyan fill when it holds still). It steps aside while the keyboard's
// player aims as a mask (the aiming reticle follows the mouse then,
// input/mouse_reticle.h) and over the port's own ImGui windows (F6, F5),
// where the system pointer comes back.
//
// THE PICTURE: the Wii version's cursor code is still in the 360 build
// (CGameplayCursorBehaviour, findings/47 s.3), but not its look. The pick is
// the PORT'S OWN DRAWING, computed at start-up (no file): its shape, sizes,
// glow and trail were measured frame by frame in Wii gameplay footage
// (findings/47 s.10 and s.13).
//
// HOW (round 4, 2026-12-19): IN THE GAME'S PICTURE while the native
// renderer's picture is in the main window (not split screen): a few quads
// with the game's simple material added to the frame right before it is
// copied out (native/recorder.h SetBeforeFrontbuffer), its picture an
// ordinary texture in guest memory, placed with the frame's own camera
// (native/camera_motion.h CurrentCamera); it is in F10 photos. Otherwise
// (the emulated picture, split screen, dual mode) drawn by us over the
// finished picture (an ImGui dialog's foreground draw list), sized from the
// ray's distance. When to show it is decided once per game frame (a
// frame-end listener, game thread); waking, fading and sleeping by the
// overlay (UI thread), which hands the in-game cursor its strength.
//
// THE GAME'S OWN CURSOR TOO: every Crash on the 360 still carries the Wii
// version's CGameplayCursorBehaviour, never switched on. In crosshair mode the
// port switches it on for the keyboard player's Crash on foot: its Update
// casts a ray through the reticle's spot (= the mouse, input/mouse_reticle.h)
// and puts its mojo collector ("MOJO_VAC") where it lands, like the Wii
// pointer. That ray's distance sizes the cursor. findings/47 s.5 + s.10.
// =============================================================================
#pragma once

#include <cstdint>

struct PPCContext;

namespace rex::ui {
class ImGuiDrawer;
class ImmediateDrawer;
}  // namespace rex::ui

namespace wii_cursor {

// Registers the frame-end listener (CrashMomApp, with the other installs).
void Install();
// Switches the game's own cursor behaviour (findings/47 s.5) on for the
// keyboard player's Crash on foot in crosshair mode, off again otherwise.
// Needs a game context: called once per frame from the reticle's Update
// wrapper (input/mouse_reticle.cpp, player 1's reticle). Game thread.
void SwitchGameCursors(PPCContext& ctx, uint8_t* base);

// Is this Crash's own cursor behaviour (CGameplayCursorBehaviour) active? Its
// activation turns the player's reticle ON and keeps it on: in crosshair mode
// the keyboard player's reticle is on while they walk (game thread).
bool GameCursorActive(uint32_t crash);
// Makes the overlay (CrashMomApp::OnCreateDialogs).
void Create(rex::ui::ImGuiDrawer* drawer, rex::ui::ImmediateDrawer* immediate);

}  // namespace wii_cursor
