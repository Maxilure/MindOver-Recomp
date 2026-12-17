// =============================================================================
// ui/wii_cursor.h -- the Wii version's gameplay cursor, for the mouse
// =============================================================================
//
// WHAT THE PLAYER GETS: while a keyboard plays, the pointer IS the Wii
// version's cursor: a hollow, glowing cyan "guitar pick" (a rounded
// triangle, point down) in every MENU, whatever the Mouse Aiming setting,
// and in PLAY too with mouse_reticle = 2 ("crosshair"). In play its SIZE
// follows how far away the pointed spot is (small on a far wall, big on the
// ground in front of the camera), as on the Wii, where it was an object in
// the world; in menus it has one size. Moving fast it leaves a trail of
// smaller, fading copies. It steps aside while the keyboard's player aims as
// a mask (the aiming reticle follows the mouse then, input/mouse_reticle.h)
// and over the port's own ImGui windows (F6, F5), where the system pointer
// comes back. (Until 2026-12-09: a round bubble that stretched with motion
// and grew over targets; players asked for the Wii cursor itself.)
//
// THE PICTURE: the Wii version's cursor code is still in the 360 build
// (CGameplayCursorBehaviour, findings/47 s.3), but not its look. The pick is
// the PORT'S OWN DRAWING, computed at start-up (no file): its shape and
// sizes were measured frame by frame in Wii gameplay footage (findings/47
// s.10).
//
// HOW: drawn by us over the finished picture (an ImGui dialog's foreground
// draw list, like the frame-rate counter, fps_overlay.h): it follows the
// pointer with no frame of delay and doesn't depend on the game's pages. When
// to show it is decided once per game frame (a frame-end listener, game
// thread).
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
