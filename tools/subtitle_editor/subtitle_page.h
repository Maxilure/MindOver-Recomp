// =============================================================================
// tools/subtitle_editor/subtitle_page.h -- the subtitle editor, a tab of the Mod Kit
// =============================================================================
//
// What it does and how: the top of subtitle_page.cpp. It works on one of two
// things (SetMod):
//   a MOD's subtitles   <mod>/subtitles/<code>.tsv over the port's: only the
//                       lines the mod changes are written, and a line made
//                       equal to the port's again leaves the mod
//   the PORT'S OWN      subtitles/ of the source tree (to share) or the
//                       player's own copy, with checks, flags and notes
// =============================================================================
#pragma once

#include <SDL3/SDL.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace subtitle_editor {

class Editor;

class SubtitlePage {
 public:
  // `root` = the game folder. Nothing is read before the first Draw.
  SubtitlePage(std::filesystem::path root, bool mute, SDL_Renderer* renderer);
  ~SubtitlePage();

  // <mod folder>/subtitles, or empty = the port's own. Unsaved changes are
  // dropped: ask before.
  void SetMod(const std::filesystem::path& mod_subtitles);
  void Draw();      // in the current window, all the room that's left
  void Hidden();    // another tab is shown: the sound stops
  int Unsaved() const;
  bool Save();      // false = something couldn't be written (said in the status line)
  bool busy() const;   // draw again at once
  bool ready() const;  // the voices are read
  std::string status(bool* bad) const;  // the last thing done, "" = nothing recent

  // Starting on something (--select=, --voices=, --filter=, --do= ...).
  struct StartWith {
    std::string voices, movie;
    uint64_t sound = 0;
    bool play = false, music = false;
    std::string filter;                // no_character, names_button, too_long
    std::vector<std::string> actions;  // done once the voices are read
  };
  void Start(const StartWith& what);

 private:
  std::unique_ptr<Editor> editor_;
  StartWith start_;
  bool started_ = false;
};

// Does the folder have the disc's voices (game/english.rcf ...)?
bool HasVoices(const std::filesystem::path& game_folder);

}  // namespace subtitle_editor
