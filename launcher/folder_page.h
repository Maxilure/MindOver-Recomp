// =============================================================================
// folder_page.h -- "Where should the game go?": the AppImage's first window
// =============================================================================
//
// An AppImage can't hold the game (read-only; the game is built on this PC and
// updates itself), so the first time it asks for a folder. tools/release/AppRun
// starts the launcher inside the AppImage for that, with:
//   --choose_folder=<suggested>  the window, with this folder filled in
//   --folder_result=<file>       where the answer goes (the final folder)
//   --folder_was=<path>          the folder used last time isn't there any more
//                                (a card that's out?): said in the window
// Exit code: 0 = chosen, 1 = closed without choosing, 2 = no window possible
// (AppRun then takes the suggested folder).
//   --check_folder=<path> --choose_folder=<suggested>
//                                tests: what the window would say, printed
//
// What is checked BEFORE anything is copied, because each would only show up
// as a strange error much later: room (15 GB), whether we may write there, and
// whether programs and symbolic links work there (not on exFAT / FAT cards).
// =============================================================================
#pragma once

#include <filesystem>
#include <string>

namespace folder_page {

struct Choice {
  std::filesystem::path folder;  // where the game goes: the picked folder + the game's name
  bool installed = false;        // it's there already: just open it
  double free_gb = -1;           // -1 = unknown
  std::string problem;           // why it can't go there ("" = fine)
};

// `name` = the game's folder name ("Crash Mind over Mutant (Experimental)").
Choice Look(const std::string& picked, const std::string& name);

int Run(const std::filesystem::path& suggested, const std::filesystem::path& result_file, const std::string& was,
        const std::string& screenshot);

}  // namespace folder_page
