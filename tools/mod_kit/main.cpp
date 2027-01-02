// =============================================================================
// tools/mod_kit/main.cpp -- the Mod Kit: making mods without programming
// =============================================================================
//
// One window for a whole mod (docs/07-modding.md is the guide):
//   Mod         its name, author, description; what it holds
//   Textures    texture_page.h
//   Text        text_page.h
//   Subtitles   ../subtitle_editor/subtitle_page.h (the subtitle editor)
// and, always in reach, TRY IN GAME (the game with only this mod, at the last
// save) and EXPORT (one .zip to share: export.h). Mods are worked on in
// <game folder>/user/mods/, where the game reads them (mod_project.h).
//
// The port's own subtitles are edited here too (the mods' menu, top left): the
// kit then is the subtitle editor it grew from.
//
// It reads the player's own disc files, never writes to them, and holds none
// of the game's code.
//
// TEST OPTIONS: --game_folder=<path>, --mod=<id>, --port_subtitles,
//   --tab=mod|textures|text|subtitles, --mute, --screenshot=<file.png>
//   [--screenshot_after=s], --game_args="..." (added to Try in Game),
//   the subtitle page's --voices= --select= --play --music --filter=, and
//   --do=<action>[,<action>...]: see RunActions; what it doesn't know is the
//   subtitle page's (subtitle_page.cpp RunActions).
// =============================================================================

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>  // Windows: SDL provides WinMain and calls main below
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>
#include <imgui_internal.h>
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "export.h"
#include "icons.h"
#include "kit.h"
#include "subtitle_page.h"
#include "text_page.h"
#include "texture_page.h"

using namespace mod_kit;
using subtitle_editor::Icon;
using subtitle_editor::IconButton;

namespace {

// The game folder: the first one at or above `start` with the disc's files. An
// installed kit sits in <game folder>/source/modkit/, and source/ has a link to
// the disc's files too (for the build): RELEASE.toml tells it apart.
fs::path FindGameFolder(const fs::path& start) {
  std::error_code ec;
  for (fs::path p = fs::absolute(start, ec); !p.empty(); p = p.parent_path()) {
    if (fs::is_regular_file(p / "game" / "default.rcf", ec) && !fs::exists(p / "RELEASE.toml", ec)) return p;
    if (p == p.parent_path()) break;
  }
  return {};
}

fs::path SystemFont() {
#ifdef _WIN32
  const fs::path segoe = "C:\\Windows\\Fonts\\segoeui.ttf";
  std::error_code ec;
  return fs::is_regular_file(segoe, ec) ? segoe : fs::path();
#else
  std::string path;
  if (FILE* pipe = popen("fc-match -f '%{file}' 'sans:style=Regular' 2>/dev/null", "r")) {
    char buffer[512];
    while (fgets(buffer, sizeof(buffer), pipe)) path += buffer;
    pclose(pipe);
  }
  std::error_code ec;
  return !path.empty() && fs::is_regular_file(path, ec) ? fs::path(path) : fs::path();
#endif
}

// FONTS FOR THE LETTERS THE WINDOW'S OWN FONT LACKS: Arabic above all (with its
// joined shapes and vowel marks: U+FE8E, FEF7, 064E...), Cyrillic, Polish. Each
// one is asked only for letters no font before it has.
std::vector<fs::path> ExtraFonts() {
  std::vector<fs::path> out;
#ifdef _WIN32
  // (Segoe UI, the window's font, has all of them; these are for a Windows without it.)
  for (const char* file : {"arial.ttf", "tahoma.ttf"}) out.push_back(fs::path("C:\\Windows\\Fonts") / file);
#else
  // fontconfig's pick for those letters, the plain sans families first.
  const char* const asks[] = {
      "fc-match -f '%{file}\\n' 'Noto Sans Arabic:style=Regular:charset=fe8e fef7 64e 651' 2>/dev/null",
      "fc-match -f '%{file}\\n' 'DejaVu Sans:style=Book:charset=fe8e fef7 64e 651' 2>/dev/null",
      "fc-match -f '%{file}\\n' 'Noto Sans:style=Regular:charset=416 142 17e' 2>/dev/null",
      // Whatever the system has with Arabic's joined shapes.
      "fc-list -f '%{file}\\n' ':charset=fe8e fef7 64e 651' 2>/dev/null | head -n 1",
  };
  for (const char* ask : asks) {
    if (FILE* pipe = popen(ask, "r")) {
      char line[1024];
      if (fgets(line, sizeof(line), pipe)) {
        std::string path = line;
        while (!path.empty() && path.back() == '\n') path.pop_back();
        if (!path.empty() && std::find(out.begin(), out.end(), fs::path(path)) == out.end()) out.push_back(path);
      }
      pclose(pipe);
    }
  }
#endif
  std::error_code ec;
  std::erase_if(out, [&](const fs::path& p) { return !fs::is_regular_file(p, ec); });
  return out;
}

void Style(float scale) {
  ImGui::StyleColorsDark();
  ImGuiStyle& style = ImGui::GetStyle();
  style.FontSizeBase = 17.0f;
  style.FontScaleDpi = scale;
  style.FrameRounding = 6;
  style.FramePadding = {9, 6};
  style.ItemSpacing = {8, 8};
  style.ItemInnerSpacing = {6, 5};
  style.WindowPadding = {14, 12};
  style.CellPadding = {7, 5};
  style.WindowBorderSize = 0;
  style.ChildRounding = 8;
  style.PopupRounding = 8;
  style.GrabRounding = 4;
  style.TabRounding = 6;
  style.ScrollbarSize = 11;
  // THE COLOURS: three greys (window, panels, controls) instead of frames
  // around everything. Crash's orange only marks what is ACTIVE (playing,
  // unsaved changes, a toggle that is on, the selected row), green = checked.
  const auto grey = [](int r, int g, int b) { return ImVec4(float(r) / 255, float(g) / 255, float(b) / 255, 1.0f); };
  const auto orange = [](float alpha) { return ImVec4(0.96f, 0.55f, 0.13f, alpha); };
  ImVec4* colours = style.Colors;
  colours[ImGuiCol_Text] = grey(232, 233, 237);
  colours[ImGuiCol_TextDisabled] = grey(142, 145, 157);
  colours[ImGuiCol_WindowBg] = grey(19, 20, 24);
  colours[ImGuiCol_ChildBg] = grey(29, 31, 37);
  colours[ImGuiCol_PopupBg] = grey(38, 40, 48);
  colours[ImGuiCol_Border] = grey(58, 61, 72);
  colours[ImGuiCol_TitleBg] = colours[ImGuiCol_TitleBgActive] = grey(49, 52, 62);
  colours[ImGuiCol_Separator] = grey(62, 65, 77);
  colours[ImGuiCol_Button] = grey(49, 52, 62);
  colours[ImGuiCol_ButtonHovered] = grey(68, 72, 85);
  colours[ImGuiCol_ButtonActive] = orange(0.85f);
  colours[ImGuiCol_FrameBg] = grey(42, 45, 54);
  colours[ImGuiCol_FrameBgHovered] = grey(54, 57, 68);
  colours[ImGuiCol_FrameBgActive] = grey(60, 64, 76);
  colours[ImGuiCol_Header] = orange(0.38f);
  colours[ImGuiCol_HeaderHovered] = orange(0.22f);
  colours[ImGuiCol_HeaderActive] = orange(0.50f);
  colours[ImGuiCol_SliderGrab] = orange(0.95f);
  colours[ImGuiCol_SliderGrabActive] = ImVec4(1.00f, 0.72f, 0.35f, 1.0f);
  colours[ImGuiCol_CheckMark] = orange(1.0f);
  colours[ImGuiCol_Tab] = grey(29, 31, 37);
  colours[ImGuiCol_TabHovered] = orange(0.35f);
  colours[ImGuiCol_TabSelected] = grey(56, 59, 70);
  colours[ImGuiCol_TabSelectedOverline] = orange(1.0f);
  colours[ImGuiCol_TableHeaderBg] = grey(36, 38, 46);
  colours[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
  colours[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.025f);
  colours[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
  colours[ImGuiCol_ScrollbarGrab] = grey(66, 69, 82);
  colours[ImGuiCol_TextSelectedBg] = orange(0.40f);
}

enum Tab { kTabMod, kTabTextures, kTabText, kTabSubtitles };

class App {
 public:
  App(fs::path root, bool mute, SDL_Window* window, SDL_Renderer* renderer)
      : kit_{std::move(root), window, renderer}, textures_(kit_), text_(kit_), subtitles_(kit_.root, mute, renderer) {
    kit_.disc.Start(kit_.root);
    mods_ = ModProject::List(kit_.root);
  }
  ~App() {
    text_.Flush();
    if (game_) SDL_DestroyProcess(game_);  // (only our handle: the game goes on)
  }

  subtitle_editor::SubtitlePage& subtitles() { return subtitles_; }
  std::string game_args;
  std::vector<std::string> actions;
  bool ShouldQuit() const { return quit_; }
  void RequestQuit() { Leave([this] { quit_ = true; }); }
  void Dropped(const std::string& file) {
    if (Lower(file).ends_with(".zip")) return Install(FromUtf8(file));
    if (kit_.mod) {
      tab_ = kTabTextures;
      textures_.Dropped(file);
    }
  }
  // Something moves or loads: draw again at once.
  bool busy() {
    return !kit_.disc.ready() || textures_.busy() || text_.busy() || subtitles_.busy() || !actions.empty() || settle_-- > 0;
  }
  bool settled() {  // for screenshots
    return kit_.disc.ready() && actions.empty() && !textures_.busy() &&
           (tab_ != kTabSubtitles || !open_ || subtitles_.ready());
  }

  bool OpenMod(const std::string& id) {
    text_.Flush();
    ModProject mod;
    std::string error;
    if (!mod.Open(kit_.root, id, &error)) {
      kit_.Say(id + " can't be opened: " + error, true);
      return false;
    }
    kit_.mod = std::move(mod);
    open_ = true;
    if (tab_ == kTabSubtitles && port_) tab_ = kTabMod;
    port_ = false;
    subtitles_.SetMod(kit_.mod->folder() / "subtitles");
    textures_.ModChanged();
    text_.ModChanged();
    Titled();
    return true;
  }
  void OpenPort() {
    text_.Flush();
    kit_.mod.reset();
    open_ = port_ = true;
    tab_ = kTabSubtitles;
    subtitles_.SetMod({});
    Titled();
  }
  bool NewMod(const std::string& name) {
    std::string id, error;
    if (!ModProject::Create(kit_.root, name, &id, &error)) {
      kit_.Say(error, true);
      return false;
    }
    mods_ = ModProject::List(kit_.root);
    tab_ = kTabMod;
    return OpenMod(id);
  }
  void ShowTab(const std::string& name) {
    if (port_) return;
    tab_ = name == "textures" ? kTabTextures : name == "text" ? kTabText : name == "subtitles" ? kTabSubtitles : kTabMod;
  }

  void Draw() {
    if (kit_.disc.ready() && !actions.empty()) RunActions();
    WatchGame();
    TakePicked();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("Mod Kit", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBringToFrontOnFocus |
                     ImGuiWindowFlags_NoSavedSettings);
    if (open_) DrawBar();
    const float bottom = -(ImGui::GetTextLineHeight() + ImGui::GetStyle().ItemSpacing.y);
    ImGui::BeginChild("page", ImVec2(0, bottom), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (!open_) DrawHome();
    else if (tab_ == kTabMod) DrawAbout();
    else if (tab_ == kTabTextures) textures_.Draw();
    else if (tab_ == kTabText) text_.Draw();
    else subtitles_.Draw();
    ImGui::EndChild();
    if (tab_ != shown_tab_) {
      if (shown_tab_ == kTabSubtitles) subtitles_.Hidden();
      if (shown_tab_ == kTabText) text_.Flush();
      shown_tab_ = tab_;
      settle_ = 3;
    }
    DrawStatus();
    DrawLeaveQuestion();
    DrawExported();
    ImGui::End();
  }

 private:
  void Titled() {
    const std::string what = port_ ? "The port's subtitles" : kit_.mod ? kit_.mod->about.name : "";
    SDL_SetWindowTitle(kit_.window, ((what.empty() ? "" : what + " - ") + std::string("Mod Kit - Mind over Recomp")).c_str());
  }

  // Before something that would lose unsaved subtitles: asked first.
  void Leave(std::function<void()> then) {
    if (subtitles_.Unsaved() == 0) return then();
    leaving_ = std::move(then);
    ask_leave_ = true;
  }
  void DrawLeaveQuestion() {
    if (ask_leave_) ImGui::OpenPopup("Unsaved subtitles");
    ask_leave_ = false;
    if (!ImGui::BeginPopupModal("Unsaved subtitles", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::Text("%d subtitle change(s) aren't saved.", subtitles_.Unsaved());
    const bool save = ImGui::Button("Save");
    ImGui::SameLine();
    const bool drop = ImGui::Button("Don't save");
    ImGui::SameLine();
    const bool cancel = ImGui::Button("Cancel");
    if (save || drop || cancel) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    if ((save && subtitles_.Save()) || drop) std::exchange(leaving_, nullptr)();
    else if (save) tab_ = kTabSubtitles;  // it says there what went wrong
  }

  // ---- the first page ----
  void DrawHome() {
    const float font = ImGui::GetFontSize(), width = std::min(ImGui::GetContentRegionAvail().x, font * 40);
    ImGui::SetCursorPosX((ImGui::GetContentRegionAvail().x - width) / 2);
    ImGui::BeginChild("home", ImVec2(width, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    ImGui::Dummy(ImVec2(0, font * 2));
    Heading("Mod Kit", 1.9f);
    ImGui::TextWrapped("Change the game's textures, texts and subtitles, try it, and export one file to share.");
    ImGui::Dummy(ImVec2(0, font));
    Heading("New mod");
    DrawNewMod(width);
    if (!mods_.empty()) {
      ImGui::Dummy(ImVec2(0, font));
      Heading("Your mods");
      for (const std::string& id : mods_) {
        if (ImGui::Selectable(id.c_str(), false, 0, ImVec2(0, font * 1.5f))) {
          OpenMod(id);
          break;
        }
      }
    }
    ImGui::Dummy(ImVec2(0, font));
    Heading("More");
    if (IconButton("install", Icon::kAdd, "Copies it into user/mods, where the game finds it", "Install a mod (.zip)...")) AskZip();
    ImGui::SameLine();
    if (IconButton("port", Icon::kNote, "For everybody: checked and corrected lines of the port itself",
                   "The port's own subtitles")) {
      OpenPort();
    }
    ImGui::EndChild();
  }
  void DrawNewMod(float width) {
    ImGui::SetNextItemWidth(width * 0.6f);
    const bool enter = ImGui::InputTextWithHint("##new", "its name", &new_name_, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    ImGui::BeginDisabled(new_name_.find_first_not_of(' ') == std::string::npos);
    const bool make = IconButton("make", Icon::kAdd, "Makes its folder in user/mods", "Make it", !new_name_.empty());
    ImGui::EndDisabled();
    if ((enter || make) && new_name_.find_first_not_of(' ') != std::string::npos) {
      const std::string name = std::exchange(new_name_, "");
      ImGui::CloseCurrentPopup();  // (in the menu)
      Leave([this, name] { NewMod(name); });
    }
  }
  static void Heading(const char* text, float size = 1.25f) {
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * size);
    ImGui::TextUnformatted(text);
    ImGui::PopFont();
  }

  // ---- the bar: which mod | its tabs | Try in Game, Export ----
  void DrawBar() {
    const float font = ImGui::GetFontSize();
    const std::string name = port_ ? "The port's own subtitles" : kit_.mod->about.name;
    if (IconButton("mods", Icon::kMenu, "Other mods, a new one, install one", name.c_str())) {
      mods_ = ModProject::List(kit_.root);
      ImGui::OpenPopup("mods_menu");
    }
    if (ImGui::BeginPopup("mods_menu")) {
      for (const std::string& id : mods_) {
        const bool now = kit_.mod && kit_.mod->id() == id;
        if (ImGui::MenuItem(id.c_str(), nullptr, now) && !now) Leave([this, id] { OpenMod(id); });
      }
      ImGui::SeparatorText("New mod");
      DrawNewMod(font * 20);
      ImGui::Separator();
      if (ImGui::MenuItem("Install a mod (.zip)...")) AskZip();
      if (ImGui::MenuItem("The port's own subtitles", nullptr, port_) && !port_) Leave([this] { OpenPort(); });
      ImGui::EndPopup();
    }
    if (!port_) {
      const char* names[] = {"Mod", "Textures", "Text", "Subtitles"};
      ImGui::SameLine(0, font * 1.5f);
      for (int i = 0; i < 4; ++i) {
        if (i) ImGui::SameLine(0, 4);
        const bool now = tab_ == i;
        std::string label = names[i];
        if (i == kTabSubtitles && subtitles_.Unsaved()) label += " *";
        label += "###tab" + std::to_string(i);
        ImGui::PushStyleColor(ImGuiCol_Button, now ? ImGui::GetStyleColorVec4(ImGuiCol_Header) : ImVec4(0, 0, 0, 0));
        if (ImGui::Button(label.c_str())) tab_ = i;
        ImGui::PopStyleColor();
      }
    }
    // The right end, placed by the width it had last frame.
    ImGui::SameLine();
    const float right = ImGui::GetWindowContentRegionMax().x;
    if (bar_width_ > 0) ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), right - bar_width_));
    ImGui::BeginGroup();
    ImGui::BeginDisabled(game_ != nullptr);
    if (IconButton("try", Icon::kPlay, port_ ? "Starts the game at your last save" : "Starts the game with only this mod, at your last save",
                   game_ ? "The game is running" : "Try in Game")) {
      Try(true);
    }
    ImGui::SameLine(0, 2);
    if (ImGui::ArrowButtonEx("##try_how", ImGuiDir_Down, ImVec2(ImGui::GetFrameHeight(), ImGui::GetFrameHeight()))) {
      ImGui::OpenPopup("try_how");
    }
    ImGui::EndDisabled();
    if (ImGui::BeginPopup("try_how")) {
      if (ImGui::MenuItem("At the last save")) Try(true);
      if (ImGui::MenuItem("From the title screen")) Try(false);
      ImGui::EndPopup();
    }
    if (!port_) {
      ImGui::SameLine();
      ImGui::BeginDisabled(!kit_.disc.ready());
      if (IconButton("export", Icon::kSave, "Makes one .zip to share, with only what you changed", "Export", true)) Export();
      ImGui::EndDisabled();
    }
    ImGui::EndGroup();
    if (const float width = ImGui::GetItemRectSize().x; std::abs(width - bar_width_) > 0.5f) {
      bar_width_ = width;
      settle_ = 3;
    }
    ImGui::Spacing();
  }

  // ---- the Mod tab ----
  void DrawAbout() {
    ModProject& mod = *kit_.mod;
    const float font = ImGui::GetFontSize(), width = std::min(ImGui::GetContentRegionAvail().x, font * 46);
    ImGui::BeginChild("about", ImVec2(width, 0), ImGuiChildFlags_AlwaysUseWindowPadding);
    bool done = false;
    const auto field = [&](const char* label, const char* hint, std::string* value, float w) {
      ImGui::AlignTextToFramePadding();
      ImGui::TextUnformatted(label);
      ImGui::SameLine(font * 7);
      ImGui::SetNextItemWidth(w);
      ImGui::InputTextWithHint((std::string("##") + label).c_str(), hint, value);
      done |= ImGui::IsItemDeactivatedAfterEdit();
    };
    field("Name", mod.id().c_str(), &mod.about.name, -1);
    field("Author", "you", &mod.about.author, -1);
    field("Version", "1.0", &mod.about.version, font * 8);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Description");
    ImGui::SameLine(font * 7);
    ImGui::InputTextMultiline("##description", &mod.about.description, ImVec2(-1, font * 5), ImGuiInputTextFlags_WordWrap);
    done |= ImGui::IsItemDeactivatedAfterEdit();
    field("Needs", "0.3.0", &mod.about.needs, font * 8);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("The oldest version of the port it works with");
    if (done) {
      if (mod.about.name.empty()) mod.about.name = mod.id();
      std::string error;
      if (mod.SaveAbout(&error)) kit_.Say("Saved.");
      else kit_.Say("NOT saved: " + error, true);
      Titled();
    }
    ImGui::Dummy(ImVec2(0, font * 0.5f));
    if (kit_.disc.ready()) {
      if (SDL_GetTicks() - counted_at_ > 1000) {
        counted_at_ = SDL_GetTicks();
        textures_.Rescan();
      }
      ImGui::Text("%zu texture(s) replaced", textures_.changed());
      if (!textures_.unknown().empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
        ImGui::TextWrapped("%zu file(s) in textures match nothing in the game (%s)", textures_.unknown().size(),
                           textures_.unknown()[0].c_str());
        ImGui::PopStyleColor();
      }
    }
    if (IconButton("folder", Icon::kNote, Utf8(mod.folder()).c_str(), "Open its folder")) OpenFolder(mod.folder());
    ImGui::EndChild();
  }

  void DrawStatus() {
    bool bad = false;
    std::string line = tab_ == kTabSubtitles && open_ ? subtitles_.status(&bad) : std::string();
    if (line.empty() && !kit_.status.empty() && SDL_GetTicks() - kit_.status_at < 10000) {
      line = kit_.status;
      bad = kit_.status_bad;
    }
    const bool fresh = !line.empty();
    if (!fresh) line = "Game folder: " + Utf8(kit_.root);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    ImGui::Dummy(ImVec2(width, ImGui::GetTextLineHeight()));
    const ImVec2 end(p.x + width, p.y + ImGui::GetTextLineHeight());
    ImGui::PushStyleColor(ImGuiCol_Text, !fresh ? ImGui::GetColorU32(ImGuiCol_TextDisabled) : bad ? kWarn : kGood);
    ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), p, end, end.x, line.c_str(), nullptr, nullptr);
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered() && ImGui::CalcTextSize(line.c_str()).x > width) ImGui::SetTooltip("%s", line.c_str());
  }

  // ---- installing ----
  void AskZip() {
    static const SDL_DialogFileFilter kZip[] = {{"Mods", "zip"}};
    SDL_ShowOpenFileDialog(
        [](void* self, const char* const* files, int) {
          if (!files || !files[0]) return;
          auto* app = static_cast<App*>(self);
          std::lock_guard lock(app->picked_mutex_);
          app->picked_ = files[0];
        },
        this, kit_.window, kZip, 1, nullptr, false);
  }
  void TakePicked() {
    std::string file;
    {
      std::lock_guard lock(picked_mutex_);
      file.swap(picked_);
    }
    if (!file.empty()) Install(FromUtf8(file));
  }
  void Install(const fs::path& zip) {
    std::string id, error;
    if (ModProject::Install(kit_.root, zip, &id, &error)) kit_.Say(id + " is installed: it's on from the game's next start.");
    else kit_.Say("Not installed: " + error, true);
  }

  // ---- Try in Game ----
  bool SaveAll() {
    text_.Flush();
    if (subtitles_.Unsaved() && !subtitles_.Save()) {
      tab_ = kTabSubtitles;
      return false;
    }
    return true;
  }
  fs::path GameProgram() const {
#ifdef _WIN32
    const char* names[] = {"program/Crash Mind over Mutant.exe", "program/crash_mom.exe",
                           "out/build/win-amd64-relwithdebinfo/crash_mom.exe"};
#else
    const char* names[] = {"program/crash_mom", "out/build/linux-amd64-relwithdebinfo/crash_mom"};
#endif
    std::error_code ec;
    for (const char* name : names) {
      if (fs::is_regular_file(kit_.root / name, ec)) return kit_.root / name;
    }
    return {};
  }
  void Try(bool last_save) {
    if (game_ || !SaveAll()) return;
    const fs::path program = GameProgram();
    if (program.empty()) {
      kit_.Say("The game isn't built yet in " + Utf8(kit_.root), true);
      return;
    }
    std::vector<std::string> args = {Utf8(program), "--game_data_root=" + Utf8(kit_.root / "game")};
    if (kit_.mod) args.push_back("--mods_only=" + kit_.mod->id());
    if (last_save) args.push_back("--load_save=last");
    std::istringstream more(game_args);
    for (std::string one; more >> one;) args.push_back(one);
    std::vector<const char*> argv;
    for (const std::string& a : args) argv.push_back(a.c_str());
    argv.push_back(nullptr);
    const std::string folder = Utf8(program.parent_path());
    const SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, argv.data());
    SDL_SetStringProperty(props, SDL_PROP_PROCESS_CREATE_WORKING_DIRECTORY_STRING, folder.c_str());
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_NULL);
    SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_NUMBER, SDL_PROCESS_STDIO_NULL);
    game_ = SDL_CreateProcessWithProperties(props);
    SDL_DestroyProperties(props);
    if (!game_) kit_.Say(std::string("The game didn't start: ") + SDL_GetError(), true);
    else kit_.Say("The game is starting" + (kit_.mod ? " with only " + kit_.mod->about.name : std::string()) + ".");
  }
  void WatchGame() {
    int code = 0;
    if (!game_ || !SDL_WaitProcess(game_, false, &code)) return;
    SDL_DestroyProcess(game_);
    game_ = nullptr;
    if (code) kit_.Say("The game closed with an error. Its log is in user/logs.", true);
    else kit_.Say("The game has closed.");
  }

  // ---- Export ----
  bool Export() {
    if (!kit_.mod || !SaveAll()) return false;
    std::string error;
    if (!ExportMod(*kit_.mod, kit_.disc, &report_, &error)) {
      std::string line = "Not exported: " + error;
      if (!report_.left_out.empty()) line += " (left out: " + report_.left_out[0] + (report_.left_out.size() > 1 ? ", ..." : "") + ")";
      kit_.Say(line, true);
      return false;
    }
    ask_exported_ = true;
    return true;
  }
  void DrawExported() {
    if (ask_exported_) ImGui::OpenPopup("Exported");
    ask_exported_ = false;
    ImGui::SetNextWindowSizeConstraints(ImVec2(ImGui::GetFontSize() * 30, 0), ImVec2(ImGui::GetFontSize() * 44, ImGui::GetFontSize() * 34));
    if (!ImGui::BeginPopupModal("Exported", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    Heading(Utf8(report_.zip.filename()).c_str());
    ImGui::Text("%d texture(s), %d subtitle file(s), %d text file(s)", report_.textures, report_.subtitles, report_.texts);
    ImGui::TextDisabled("In user/mod-kit/exports. Players put it in user/mods.");
    const auto list = [](const char* heading, const std::vector<std::string>& lines, ImU32 colour) {
      if (lines.empty()) return;
      ImGui::SeparatorText(heading);
      ImGui::PushStyleColor(ImGuiCol_Text, colour);
      for (size_t i = 0; i < lines.size() && i < 12; ++i) ImGui::TextWrapped("%s", lines[i].c_str());
      if (lines.size() > 12) ImGui::Text("... and %zu more", lines.size() - 12);
      ImGui::PopStyleColor();
    };
    list("Left out", report_.left_out, kWarn);
    list("Worth a look", report_.hints, ImGui::GetColorU32(ImGuiCol_Text));
    ImGui::Spacing();
    if (ImGui::Button("Show the file")) OpenFolder(report_.zip.parent_path());
    ImGui::SameLine();
    if (ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
  }

  void OpenFolder(const fs::path& folder) {
    std::string url = Utf8(folder);
    if (url.empty() || url[0] != '/') url = "/" + url;
    std::string escaped = "file://";
    for (const char c : url) escaped += c == ' ' ? std::string("%20") : c == '#' ? "%23" : c == '%' ? "%25" : std::string(1, c);
    if (!SDL_OpenURL(escaped.c_str())) kit_.Say("The folder is " + Utf8(folder), true);
  }

  // --do=: what the buttons do, without a mouse. newmod:<name> mod:<id> tab:<name>
  // author:<a> description:<d> texture:<name> find:<words> replace:<name>=<png>
  // copy_original:<name> takeout:<name> settext:<where>=<words> selecttext:<where>
  // findtext:<words> exportmod try install:<zip>. The rest = the subtitle page's.
  void RunActions() {
    std::vector<std::string> todo = std::move(actions), others;
    actions.clear();
    for (const std::string& a : todo) {
      const size_t colon = a.find(':');
      const std::string verb = a.substr(0, colon), arg = colon == std::string::npos ? "" : a.substr(colon + 1);
      const size_t equals = arg.find('=');
      const std::string left = arg.substr(0, equals), value = equals == std::string::npos ? "" : arg.substr(equals + 1);
      bool good = true;
      if (kit_.mod) textures_.Rescan();
      if (verb == "newmod") good = NewMod(arg);
      else if (verb == "mod") good = OpenMod(arg);
      else if (verb == "tab") ShowTab(arg);
      else if (verb == "author" || verb == "description") {
        std::string error;
        (verb == "author" ? kit_.mod->about.author : kit_.mod->about.description) = arg;
        good = kit_.mod->SaveAbout(&error);
      }
      else if (verb == "texture") good = textures_.IndexOf(arg) >= 0, textures_.Select(textures_.IndexOf(arg));
      else if (verb == "find") textures_.SetSearch(arg);
      else if (verb == "replace") good = textures_.Replace(textures_.IndexOf(left), FromUtf8(value));
      else if (verb == "copy_original") good = textures_.EditCopy(textures_.IndexOf(arg), false);
      else if (verb == "takeout") textures_.TakeOut(textures_.IndexOf(arg));
      else if (verb == "settext") good = text_.Set(left, value);
      else if (verb == "selecttext") text_.SelectWhere(arg);
      else if (verb == "findtext") text_.SetSearch(arg);
      else if (verb == "exportmod") good = Export();
      else if (verb == "try") Try(true);
      else if (verb == "drop") Dropped(arg);
      else if (verb == "install") Install(FromUtf8(arg));
      else {
        others.push_back(a);
        continue;
      }
      std::printf("do %s -> %s%s\n", a.c_str(), good ? "" : "FAILED ", kit_.status.c_str());
      if (verb == "exportmod" && good) {
        std::printf("exported %s: %d textures, %d subtitles, %d texts\n", Utf8(report_.zip).c_str(), report_.textures,
                    report_.subtitles, report_.texts);
        for (const auto& l : report_.left_out) std::printf("  left out: %s\n", l.c_str());
        for (const auto& l : report_.hints) std::printf("  hint: %s\n", l.c_str());
      }
    }
    std::fflush(stdout);
    if (!others.empty()) std::fprintf(stderr, "mod kit: not known: %s\n", others[0].c_str());
  }

  Kit kit_;
  TexturePage textures_;
  TextPage text_;
  subtitle_editor::SubtitlePage subtitles_;
  std::vector<std::string> mods_;
  std::string new_name_;
  bool open_ = false, port_ = false, quit_ = false;
  int tab_ = kTabMod, shown_tab_ = kTabMod;
  int settle_ = 3;
  float bar_width_ = 0;
  uint64_t counted_at_ = 0;
  std::function<void()> leaving_;
  bool ask_leave_ = false, ask_exported_ = false;
  ExportReport report_;
  SDL_Process* game_ = nullptr;
  std::mutex picked_mutex_;
  std::string picked_;
};

}  // namespace

int main(int argc, char** argv) {
  fs::path root;
  std::string screenshot, mod, tab, game_args;
  double screenshot_after = 0;
  bool mute = false, port = false;
  std::vector<std::string> actions;
  subtitle_editor::SubtitlePage::StartWith start;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto value = [&](const char* name) -> const char* {
      const size_t n = std::strlen(name);
      return arg.compare(0, n, name) == 0 ? argv[i] + n : nullptr;
    };
    if (const char* v = value("--game_folder=")) root = FromUtf8(v);
    else if (const char* v = value("--screenshot_after=")) screenshot_after = std::atof(v);
    else if (const char* v = value("--screenshot=")) screenshot = v;
    else if (const char* v = value("--mod=")) mod = v;
    else if (const char* v = value("--tab=")) tab = v;
    else if (const char* v = value("--game_args=")) game_args = v;
    else if (const char* v = value("--voices=")) start.voices = v;
    else if (const char* v = value("--filter=")) start.filter = v;
    else if (const char* v = value("--select=")) {
      // A sound ID (16 hex digits) or a cartoon's name (Crash_02_51).
      const std::string what = v;
      if (what.size() == 16 && what.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) {
        start.sound = std::strtoull(v, nullptr, 16);
      } else {
        start.movie = what;
      }
    }
    else if (const char* v = value("--do=")) {
      // Comma-separated (a text may not hold a comma here: tests only).
      std::istringstream list(v);
      for (std::string one; std::getline(list, one, ',');) {
        const std::string verb = one.substr(0, one.find(':'));
        static const char* const kKit[] = {"newmod", "mod", "tab", "author", "description", "texture", "find", "replace",
                                           "copy_original", "takeout", "settext", "selecttext", "findtext", "exportmod",
                                           "try", "drop", "install"};
        const bool ours = std::any_of(std::begin(kKit), std::end(kKit), [&](const char* k) { return verb == k; });
        if (!one.empty()) (ours ? actions : start.actions).push_back(one);
      }
    }
    else if (arg == "--port_subtitles") port = true;
    else if (arg == "--mute") mute = true;
    else if (arg == "--play") start.play = true;
    else if (arg == "--music") start.music = true;
    else if (arg == "-h" || arg == "--help") {
      std::printf("mod_kit [--game_folder=<path>] [--mod=<id>] [--port_subtitles]\n"
                  "Makes mods for the game: textures, texts, subtitles.\n");
      return 0;
    }
  }
  if (root.empty()) {
    if (const char* base = SDL_GetBasePath()) root = FindGameFolder(FromUtf8(base));
    if (root.empty()) root = FindGameFolder(fs::current_path());
  }
  std::error_code ec;
  root = fs::absolute(root, ec);

  SDL_SetAppMetadata("Mod Kit", MOR_VERSION_NUMBERS, "mind_over_recomp_mod_kit");
  if (!SDL_Init(SDL_INIT_VIDEO | (mute ? 0 : SDL_INIT_AUDIO))) {
    std::fprintf(stderr, "mod kit: SDL_Init failed: %s\n", SDL_GetError());
    return 1;
  }
  if (!fs::is_regular_file(root / "game" / "default.rcf", ec)) {
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Mod Kit",
                             "The game's files weren't found (game/default.rcf).\n"
                             "Set the game up first, and keep the Mod Kit in its folder.",
                             nullptr);
    return 1;
  }
  const float scale = std::max(1.0f, SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay()));
  SDL_Window* window = SDL_CreateWindow("Mod Kit - Mind over Recomp", int(1400 * scale), int(860 * scale),
                                        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
  SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, nullptr) : nullptr;
  if (!renderer) {
    std::fprintf(stderr, "mod kit: no window: %s\n", SDL_GetError());
    return 1;
  }
  SDL_SetRenderVSync(renderer, 1);
  // Below this the subtitle tab's toolbar would run out of room.
  SDL_SetWindowMinimumSize(window, int(1080 * scale), int(660 * scale));

  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  Style(scale);
  if (const fs::path font = SystemFont(); !font.empty()) {
    io.Fonts->AddFontFromFileTTF(font.string().c_str(), 17.0f);
  } else {
    io.Fonts->AddFontDefault();
  }
  for (const fs::path& font : ExtraFonts()) {
    ImFontConfig more;
    more.MergeMode = true;
    // (Noto's Arabic leaves much room above and below its letters: at the same
    // size they come out tiny beside Latin ones.)
    const std::string name = font.filename().string();
    const bool small = name.starts_with("Noto") && name.find("Arabic") != std::string::npos;
    if (small) more.GlyphOffset.y = -1.0f;
    io.Fonts->AddFontFromFileTTF(font.string().c_str(), small ? 25.0f : 17.0f, &more);
  }
  ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
  ImGui_ImplSDLRenderer3_Init(renderer);

  {
    App app(root, mute, window, renderer);
    app.game_args = game_args;
    app.actions = actions;
    if (port || (mod.empty() && actions.empty() && (start.sound || !start.movie.empty()))) app.OpenPort();
    else if (!mod.empty()) app.OpenMod(mod);
    if (!tab.empty()) app.ShowTab(tab);
    app.subtitles().Start(start);

    const uint64_t launched = SDL_GetTicks();
    int frames = 0;
    uint64_t last_event = launched;
    bool running = true;
    const auto take = [&](const SDL_Event& event) {
      ImGui_ImplSDL3_ProcessEvent(&event);
      if (event.type == SDL_EVENT_QUIT) app.RequestQuit();
      if (event.type == SDL_EVENT_DROP_FILE && event.drop.data) app.Dropped(event.drop.data);
    };
    while (running) {
      SDL_Event event;
      // Idle: wait for input; while something loads or plays, draw at the screen's pace.
      // (Not right after an event: a click the pointer has just arrived for is
      // taken a frame after the move, so the next frame must come at once. It
      // used to wait for another event, up to half a second: "clicking lags".)
      if (!app.busy() && screenshot.empty() && SDL_GetTicks() - last_event > 250 && SDL_WaitEventTimeout(&event, 500)) {
        take(event);
        last_event = SDL_GetTicks();
      }
      while (SDL_PollEvent(&event)) {
        take(event);
        last_event = SDL_GetTicks();
      }
      if (app.ShouldQuit()) running = false;
      if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) {
        SDL_Delay(50);
        continue;
      }
      ImGui_ImplSDLRenderer3_NewFrame();
      ImGui_ImplSDL3_NewFrame();
      ImGui::NewFrame();
      app.Draw();
      ImGui::Render();
      SDL_SetRenderScale(renderer, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
      SDL_SetRenderDrawColor(renderer, 19, 20, 24, 255);
      SDL_RenderClear(renderer);
      ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
      // A test's picture, once everything in view is there.
      frames = app.settled() ? frames + 1 : 0;
      if (!screenshot.empty() && frames >= 12 && double(SDL_GetTicks() - launched) >= screenshot_after * 1000) {
        if (SDL_Surface* shot = SDL_RenderReadPixels(renderer, nullptr)) {
          if (!SDL_SavePNG(shot, screenshot.c_str())) std::fprintf(stderr, "mod kit: screenshot: %s\n", SDL_GetError());
          SDL_DestroySurface(shot);
        }
        running = false;
      }
      SDL_RenderPresent(renderer);
    }
  }
  ImGui_ImplSDLRenderer3_Shutdown();
  ImGui_ImplSDL3_Shutdown();
  ImGui::DestroyContext();
  SDL_DestroyRenderer(renderer);
  SDL_DestroyWindow(window);
  SDL_Quit();
  return 0;
}
