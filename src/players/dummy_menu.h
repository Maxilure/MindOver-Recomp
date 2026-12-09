// =============================================================================
// players/dummy_menu.h -- the Dummy Players window (Tools menu, F1)
// =============================================================================
//
// WHAT (2026-12-09; until then a section of the Cheats window): the dummy
// controllers (setting debug_fake_pads = 1-3: fake controllers 2-4,
// players/dummy_players.h), steered from a window over the game for testing
// co-op alone:
//   HOW MANY: 0-3 dummies. The controllers are made at start-up, so a new
//     number is saved to settings.toml and waits for a restart ("Restart
//     now" here, app_restart.h).
//   PER DUMMY: which player it plays as, a mode (idle / follow player N /
//     copy player N), which controller it pretends to be (its button
//     pictures), buttons (START, A, B, X, Y, LB, RB, LT, RT, BACK) and a
//     hold-to-walk stick pad.
// NOT A CHEAT: opening it leaves achievements alone (the Cheats window turns
// them off when opened, cheats.h; steering a dummy flagged the save as
// made with cheats while the dummies lived there).
//
// HOW: an ImGui dialog like cheats/cheat_menu.*; the controls only queue
// requests to dummy_players, carried out by the game's thread. Repaints with
// the game's frames, not continuously.
// =============================================================================
#pragma once

namespace rex::ui {
class ImGuiDrawer;
}

namespace dummy_menu {

// Creates the dialog, closed (CrashMomApp::OnCreateDialogs).
void Create(rex::ui::ImGuiDrawer* drawer);
// The Tools menu's "Dummy players..." (UI thread): opens / closes it.
void Toggle();
// Whether the window is open now (any thread).
bool IsOpen();

}  // namespace dummy_menu
