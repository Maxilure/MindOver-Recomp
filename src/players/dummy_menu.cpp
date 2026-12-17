// =============================================================================
// players/dummy_menu.cpp -- see dummy_menu.h
// =============================================================================
#include "dummy_menu.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>

#include <imgui.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>

#include "../app_restart.h"
#include "../options/options_settings.h"
#include "dummy_players.h"

namespace dummy_menu {
namespace {

const ImVec4 kTitleColour(1.0f, 0.85f, 0.25f, 1.0f);   // the Cheats / Controls menus' yellow
const ImVec4 kSectionColour(0.55f, 0.80f, 1.0f, 1.0f);  // light blue section names
const ImVec4 kNoteColour(1.0f, 0.55f, 0.35f, 1.0f);     // "restart needed"

void Section(const char* name) {
  ImGui::Spacing();
  ImGui::Separator();
  ImGui::TextColored(kSectionColour, "%s", name);
}

class DummyDialog : public rex::ui::ImGuiDialog {
 public:
  explicit DummyDialog(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {}

  void Toggle() {
    std::lock_guard<std::mutex> lock(mutex_);
    open_ = !open_;
    is_open_ = open_;
  }
  bool IsOpen() const { return is_open_.load(); }

  // Repainted by the game's frames (see cheat_menu.cpp: continuous repaints
  // were ~1,200 draws a second).
  bool WantsContinuousRepaint() const override { return false; }

 protected:
  void OnDraw(ImGuiIO& io) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!open_) {
      // (a dummy's held stick pad direction must not outlive the window)
      for (int d = 0; d < dummy_players::kMaxDummies; ++d) dummy_players::SetHeldStick(d, 0.0f, 0.0f);
      return;
    }
    // Top left (the Cheats window opens top right: both can be open).
    const ImVec2 size(std::min(440.0f, io.DisplaySize.x - 20.0f), std::min(560.0f, io.DisplaySize.y - 20.0f));
    ImGui::SetNextWindowPos(ImVec2(10.0f, 10.0f), ImGuiCond_Appearing);
    ImGui::SetNextWindowSize(size, ImGuiCond_Appearing);
    ImGui::SetNextWindowBgAlpha(0.90f);
    bool still_open = true;
    if (ImGui::Begin("Dummy players###crashmom_dummies", &still_open,
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) {
      DrawContents();
    }
    ImGui::End();
    if (!still_open) open_ = false;
    is_open_ = open_;
  }

 private:
  // mutex_ held.
  void DrawContents() {
    ImGui::TextColored(kTitleColour, "Dummy players");
    ImGui::SameLine();
    ImGui::TextDisabled("fake controllers, for testing co-op alone");
    DrawCount();
    DrawDummies();
  }

  // HOW MANY (dummy_menu.h): debug_fake_pads is read at start-up only.
  void DrawCount() {
    Section("How many");
    const int running = dummy_players::Count();
    int wanted = std::clamp(int(rex::cvar::Query<int32_t>("debug_fake_pads")), 0, 3);
    static const char* kCounts[] = {"None", "1 (controller 2)", "2 (controllers 2-3)", "3 (controllers 2-4)"};
    ImGui::SetNextItemWidth(190.0f);
    if (ImGui::Combo("Dummy controllers", &wanted, kCounts, IM_ARRAYSIZE(kCounts))) {
      options_settings::SetFlagToSave("debug_fake_pads", std::to_string(wanted));
      options_settings::SaveChanged();
      REXLOG_INFO("Dummy players: {} dummy controllers after a restart (debug_fake_pads saved)", wanted);
    }
    ImGui::SetItemTooltip("Saved in settings.toml (debug_fake_pads). The controllers are made when\n"
                          "the game starts, so a new number needs a restart.");
    if (wanted != running) {
      ImGui::TextColored(kNoteColour, "Running with %d now: restart to get %d.", running, wanted);
      ImGui::SameLine();
      if (ImGui::SmallButton("Restart now")) {
        REXLOG_INFO("Dummy players: restarting for {} dummy controllers", wanted);
        app_restart::RestartNow();  // (doesn't return when it works)
      }
      ImGui::SetItemTooltip("Closes the game and starts it again at the title screen.\n"
                            "Progress since your last save is lost.");
    }
  }

  // PER DUMMY (players/dummy_players.h): the fake controllers, half-steered.
  void DrawDummies() {
    const int count = dummy_players::Count();
    if (count <= 0) return;
    Section("Controllers");
    ImGui::TextDisabled("START joins, B leaves a mask. Hold a direction on the pad to walk.");
    static const char* kModes[] = {"Idle (buttons only)", "Follow player 1", "Follow player 2", "Follow player 3",
                                   "Follow player 4",     "Copy player 1",   "Copy player 2",   "Copy player 3",
                                   "Copy player 4"};
    for (int d = 0; d < count; ++d) {
      ImGui::PushID(d);
      const int player = dummy_players::PlayerOf(d);
      if (player >= 0) {
        ImGui::Text("Dummy controller %d: player %d", d + 2, player + 1);
      } else {
        ImGui::Text("Dummy controller %d: plays as nobody (Controls -> Players)", d + 2);
      }
      // Mode: 0 idle, 1-4 follow player 1-4, 5-8 copy player 1-4.
      const dummy_players::Mode mode = dummy_players::GetMode(d);
      int item = mode == dummy_players::Mode::kIdle ? 0
                 : mode == dummy_players::Mode::kFollow ? 1 + dummy_players::GetTarget(d)
                                                        : 5 + dummy_players::GetTarget(d);
      ImGui::SetNextItemWidth(170.0f);
      if (ImGui::Combo("##mode", &item, kModes, IM_ARRAYSIZE(kModes))) {
        if (item == 0) dummy_players::SetMode(d, dummy_players::Mode::kIdle, 0);
        else if (item <= 4) dummy_players::SetMode(d, dummy_players::Mode::kFollow, item - 1);
        else dummy_players::SetMode(d, dummy_players::Mode::kCopy, item - 5);
      }
      ImGui::SetItemTooltip(
          "Follow: walks after that player, stops ~3 units away, jumps when stuck\n"
          "below them. Copy: repeats that player's controller (not START / BACK).\n"
          "The buttons and the stick pad work in every mode.");
      // Which controller it pretends to be (the Automatic button pictures).
      ImGui::SameLine();
      int model = dummy_players::GetModel(d);
      ImGui::SetNextItemWidth(190.0f);
      if (ImGui::BeginCombo("##model", dummy_players::ModelName(model))) {
        for (int m = 0; m < dummy_players::ModelCount(); ++m) {
          if (ImGui::Selectable(dummy_players::ModelName(m), m == model)) dummy_players::SetModel(d, m);
        }
        ImGui::EndCombo();
      }
      ImGui::SetItemTooltip(
          "Which controller this dummy pretends to be. With Controller Icons on\n"
          "Automatic, the game detects it from its maker and model like a real pad\n"
          "and shows that player's prompts in its button pictures.");
      // Buttons: a tap each (150 ms; START a little longer).
      static const char* kButtons[][2] = {{"START", "start"}, {"A", "a"}, {"B", "b"}, {"X", "x"},
                                          {"Y", "y"},         {"LB", "lb"}, {"RB", "rb"}, {"LT", "lt"},
                                          {"RT", "rt"},       {"BACK", "back"}};
      for (size_t i = 0; i < IM_ARRAYSIZE(kButtons); ++i) {
        if (i) ImGui::SameLine();
        if (ImGui::SmallButton(kButtons[i][0])) {
          dummy_players::Tap(d, kButtons[i][1], i == 0 ? 300 : 150);
        }
      }
      // The stick pad: 3 x 3, held = walk that way (up = away from the camera).
      float hx = 0.0f, hy = 0.0f;
      for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
          if (col) ImGui::SameLine();
          ImGui::PushID(row * 3 + col);
          const bool centre = row == 1 && col == 1;
          static const char* kArrows[3][3] = {{"\\", "^", "/"}, {"<", " ", ">"}, {"/", "v", "\\"}};
          ImGui::BeginDisabled(centre);
          ImGui::Button(kArrows[row][col], ImVec2(26.0f, 22.0f));
          ImGui::EndDisabled();
          if (!centre && ImGui::IsItemActive()) {
            hx = float(col - 1);
            hy = float(1 - row);
          }
          ImGui::PopID();
        }
      }
      if (hx != 0.0f && hy != 0.0f) {  // diagonals: full tilt, not more
        hx *= 0.7071f;
        hy *= 0.7071f;
      }
      dummy_players::SetHeldStick(d, hx, hy);
      ImGui::PopID();
      ImGui::Spacing();
    }
  }


  mutable std::mutex mutex_;  // UI thread
  bool open_ = false;
  std::atomic<bool> is_open_{false};  // open_ for other threads
};

// Kept for the whole session (the SDK's drawer doesn't own its dialogs).
DummyDialog* g_dialog = nullptr;

}  // namespace

void Create(rex::ui::ImGuiDrawer* drawer) {
  if (drawer && !g_dialog) g_dialog = new DummyDialog(drawer);  // registers itself with the drawer
}

void Toggle() {
  if (g_dialog) g_dialog->Toggle();
}

bool IsOpen() { return g_dialog && g_dialog->IsOpen(); }

}  // namespace dummy_menu
