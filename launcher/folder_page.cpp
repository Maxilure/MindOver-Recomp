// =============================================================================
// folder_page.cpp -- see folder_page.h
// =============================================================================
#include "folder_page.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <vector>

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

#if !defined(_WIN32)
#include <sys/statvfs.h>
#include <unistd.h>
#endif

#include "platform.h"
#include "texts.h"
#include "ui_look.h"

namespace fs = std::filesystem;

namespace folder_page {
namespace {

constexpr double kNeededGb = 15;  // the disc's files (6), the build, room for updates

// The folder picker answers on another thread: the answer waits here.
std::mutex g_mutex;
std::string g_picked;
bool g_no_picker = false;

void OnPicked(void*, const char* const* files, int) {
  {
    std::lock_guard lock(g_mutex);
    if (!files) {
      g_no_picker = true;  // no file dialog on this desktop: the path can be typed
    } else if (files[0]) {
      g_picked = files[0];
    }
  }
  SDL_Event wake{};
  wake.type = SDL_EVENT_USER;
  SDL_PushEvent(&wake);
}

bool HasGame(const fs::path& folder) {
  std::error_code ec;
  return fs::is_regular_file(folder / "source" / "RELEASE.toml", ec);
}

}  // namespace

Choice Look(const std::string& picked, const std::string& name) {
  Choice choice;
  std::string text = picked;
  if (text == "~" || text.starts_with("~/")) text = platform::HomeDir().string() + text.substr(1);
  while (text.size() > 1 && text.back() == '/') text.pop_back();
  if (text.empty() || text[0] != '/') {
    choice.problem = trs("Pick a folder, or type its full path (it starts with /).");
    return choice;
  }
  // The game gets a folder of its own inside the picked one, unless that IS
  // the game's folder already.
  choice.folder = fs::path(text).lexically_normal();
  if (HasGame(choice.folder)) {
    choice.installed = true;
    return choice;
  }
  if (choice.folder.filename() != name) choice.folder /= name;
  if (HasGame(choice.folder)) {
    choice.installed = true;
    return choice;
  }
#if !defined(_WIN32)
  // The nearest folder that exists: everything below it will be made.
  std::error_code ec;
  fs::path there = choice.folder;
  while (!fs::exists(there, ec) && there.has_parent_path() && there != there.parent_path()) there = there.parent_path();
  if (!fs::is_directory(there, ec)) {
    choice.problem = trf(trs("{0} is a file, not a folder."), {there.string()});
    return choice;
  }
  if (access(there.c_str(), W_OK | X_OK) != 0) {
    choice.problem = trf(trs("You can't write in {0}. Pick another folder."), {there.string()});
    return choice;
  }
  struct statvfs disk {};
  if (statvfs(there.c_str(), &disk) == 0) {
    choice.free_gb = double(disk.f_bavail) * double(disk.f_frsize) / 1e9;
    if (disk.f_flag & ST_NOEXEC) {
      choice.problem = trs("Programs aren't allowed to run on this drive. Pick a folder on another one.");
      return choice;
    }
  }
  const fs::path probe = there / (".mind-over-recomp-test-" + std::to_string(getpid()));
  fs::create_symlink("nowhere", probe, ec);
  const bool links = !ec;
  fs::remove(probe, ec);
  if (!links) {
    choice.problem = trs("This drive's format (exFAT, FAT) can't hold the game. Pick a folder on a drive "
                         "formatted for Linux, such as ext4 or btrfs.");
    return choice;
  }
  if (choice.free_gb >= 0 && choice.free_gb < kNeededGb) {
    char gb[32];
    std::snprintf(gb, sizeof(gb), "%.1f", choice.free_gb);
    choice.problem = trf(trs("Not enough free space: about 15 GB are needed, {0} GB are free."), {gb});
  }
#endif
  return choice;
}

int Run(const fs::path& suggested, const fs::path& result_file, const std::string& was,
        const std::string& screenshot) {
  SDL_SetAppMetadata("Mind over Recomp", "0.1.0-alpha", "crash_mom_launcher");
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    std::fprintf(stderr, "launcher: SDL_Init failed: %s\n", SDL_GetError());
    return 2;
  }
  const float scale = std::max(1.0f, SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay()));
  SDL_Window* window = SDL_CreateWindow("Mind over Recomp", int(720 * scale), int(400 * scale),
                                        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
  SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, nullptr) : nullptr;
  if (!renderer) {
    std::fprintf(stderr, "launcher: no window: %s\n", SDL_GetError());
    return 2;
  }
  SDL_SetRenderVSync(renderer, 1);
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
  ui::ApplyStyle(scale);
  const ui::Fonts fonts = ui::LoadFonts();
  // (Nothing is installed yet: the translations next to this launcher, in the
  // AppImage, and the system's language.)
  texts::Init({}, {}, platform::SelfPath().parent_path() / "source");
  ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
  ImGui_ImplSDLRenderer3_Init(renderer);

  const std::string name = suggested.filename().string();
  char typed[4096];
  std::snprintf(typed, sizeof(typed), "%s", suggested.parent_path().c_str());
  Choice choice = Look(typed, name);
  int result = 1, frames = 0, redraws = 3;
  bool running = true;
  while (running) {
    SDL_Event event;
    auto take = [&] {
      ImGui_ImplSDL3_ProcessEvent(&event);
      if (event.type == SDL_EVENT_QUIT) running = false;
      redraws = 3;
    };
    // (Every 2 s anyway: a card that was just plugged in, space made free.)
    if (redraws <= 0 && screenshot.empty()) {
      if (SDL_WaitEventTimeout(&event, 2000)) {
        take();
      } else {
        choice = Look(typed, name);
        redraws = 1;
      }
    }
    while (SDL_PollEvent(&event)) take();
    {
      std::lock_guard lock(g_mutex);
      if (!g_picked.empty()) {
        std::snprintf(typed, sizeof(typed), "%s", g_picked.c_str());
        g_picked.clear();
        choice = Look(typed, name);
      }
    }

    ImGui_ImplSDLRenderer3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    const ImGuiViewport* view = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(view->WorkPos);
    ImGui::SetNextWindowSize(view->WorkSize);
    ImGui::Begin("folder", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove);
    if (fonts.bold) ImGui::PushFont(fonts.bold);
    ImGui::TextWrapped("%s", trs("Where should the game go?"));
    if (fonts.bold) ImGui::PopFont();
    ui::MutedText(trs("The game is built on your PC. Everything goes into this one folder: the disc's files, your "
                      "saves and later updates. It needs about 15 GB."));
    if (!was.empty()) {
      ImGui::Spacing();
      ImGui::PushStyleColor(ImGuiCol_Text, ui::kWarn);
      ImGui::TextWrapped("%s", trf(trs("Last time the game was in {0}, but it isn't there now. If that is on a drive "
                                       "or memory card, connect it and open this again."), {was}).c_str());
      ImGui::PopStyleColor();
    }
    ImGui::Dummy({0, 6 * scale});
    const float browse = ImGui::CalcTextSize(trs("Browse...")).x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SetNextItemWidth(-browse - ImGui::GetStyle().ItemSpacing.x);
    if (ImGui::InputText("##folder", typed, sizeof(typed))) choice = Look(typed, name);
    ImGui::SameLine();
    if (ImGui::Button(trs("Browse..."))) {
      // Opened at the nearest folder that exists (the suggested one may not yet).
      std::error_code ec;
      fs::path start = typed;
      while (!fs::is_directory(start, ec) && start.has_parent_path() && start != start.parent_path())
        start = start.parent_path();
      static std::string start_text;  // must outlive the call (the dialog opens later)
      start_text = start.string();
      SDL_ShowOpenFolderDialog(OnPicked, nullptr, window, start_text.c_str(), false);
    }
    {
      std::lock_guard lock(g_mutex);
      if (g_no_picker) ui::MutedText(trs("The desktop's folder window didn't open: type the path here instead."));
    }
    ImGui::Spacing();
    if (!choice.folder.empty()) {
      ImGui::TextWrapped("%s", trf(choice.installed ? trs("The game is already in {0}.") : trs("The game goes into {0}"),
                                   {choice.folder.string()}).c_str());
    }
    if (!choice.problem.empty()) {
      ImGui::PushStyleColor(ImGuiCol_Text, ui::kBad);
      ImGui::TextWrapped("%s", choice.problem.c_str());
      ImGui::PopStyleColor();
    } else if (choice.free_gb >= 0) {
      char gb[32];
      std::snprintf(gb, sizeof(gb), "%.0f", choice.free_gb);
      ui::MutedText(trf(trs("{0} GB free there."), {gb}).c_str());
    }
    ImGui::Dummy({0, 8 * scale});
    ImGui::BeginDisabled(!choice.problem.empty());
    if (ui::AccentButton(choice.installed ? trs("Open it") : trs("Use this folder"))) {
      choice = Look(typed, name);  // once more: the drive may have changed since
      if (choice.problem.empty()) {
        std::ofstream out(result_file, std::ios::binary);
        out << choice.folder.string();
        out.close();
        result = out ? 0 : 2;
        running = false;
      }
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button(trs("Cancel"))) running = false;
    ImGui::End();
    ImGui::Render();
    SDL_SetRenderScale(renderer, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
    SDL_SetRenderDrawColor(renderer, 23, 23, 28, 255);
    SDL_RenderClear(renderer);
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
    if (!screenshot.empty() && ++frames >= 6) {
      if (SDL_Surface* shot = SDL_RenderReadPixels(renderer, nullptr)) {
        SDL_SavePNG(shot, screenshot.c_str());
        SDL_DestroySurface(shot);
      }
      running = false;
    }
    SDL_RenderPresent(renderer);
    --redraws;
  }
  ImGui_ImplSDLRenderer3_Shutdown();
  ImGui_ImplSDL3_Shutdown();
  ImGui::DestroyContext();
  SDL_DestroyRenderer(renderer);
  SDL_DestroyWindow(window);
  SDL_Quit();
  return result;
}

}  // namespace folder_page
