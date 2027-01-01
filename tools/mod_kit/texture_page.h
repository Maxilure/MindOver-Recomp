// =============================================================================
// tools/mod_kit/texture_page.h -- the Textures tab
// =============================================================================
//
// Left: every texture of the game as a small picture, with search and filters.
// Right: the picked one, the original over the mod's, and what to do with it:
//   Use a picture...   a PNG becomes the replacement (or drop it on the window;
//                      several at once are matched by their file names)
//   Edit a copy        the original as a PNG in the mod, opened in the system's
//                      picture program; saving there is all it takes
//   Save the original  a PNG anywhere, to work from
//   Take out           back to the original
// The mod's folder is looked at every second, so pictures saved by other
// programs show by themselves.
// =============================================================================
#pragma once

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "kit.h"
#include "picture_loader.h"

namespace mod_kit {

class TexturePage {
 public:
  explicit TexturePage(Kit& kit);

  void Draw();
  void ModChanged();  // another mod was opened
  void Dropped(const std::string& file);
  bool busy() { return loader_.busy(); }

  // By code (tests: main.cpp --do=).
  int IndexOf(const std::string& name) const;  // "sp_crate.bmp", "...@<id>.png"; -1 = none
  void Select(int index) { selected_ = index; scroll_ = true; }
  void SetSearch(const std::string& text);
  bool Replace(int index, const std::filesystem::path& png);
  bool EditCopy(int index, bool open);
  void TakeOut(int index);

  // How many textures the mod replaces, and its files that match nothing.
  size_t changed() const { return files_.size(); }
  const std::vector<std::string>& unknown() const { return unknown_; }
  void Rescan();

 private:
  struct ModFile {
    std::filesystem::path path;
    std::string stamp;  // changes when the file does
  };
  void Refilter();
  void DrawList();
  void DrawDetails();
  void DrawPicture(const PictureLoader::Shown* shown, float width, float height);
  const PictureLoader::Shown* Original(int index, uint32_t side);
  const PictureLoader::Shown* Mine(int index, uint32_t side);
  static void SDLCALL OnPicked(void* self, const char* const* files, int filter);
  void TakePicked();

  Kit& kit_;
  PictureLoader loader_;
  std::map<int, ModFile> files_;  // texture -> the mod's file for it
  std::vector<std::string> unknown_;
  uint64_t scanned_at_ = 0;

  std::string search_;
  int kind_ = 0;  // 0 all, 1 world and characters, 2 menus and HUD
  bool only_mine_ = false;
  std::vector<int> shown_;
  bool filter_dirty_ = true;
  int selected_ = -1;
  bool scroll_ = false;

  // A file dialog's answer (SDL calls back on any thread).
  std::mutex picked_mutex_;
  std::string picked_;
  int picked_for_ = -1;
  enum { kUse, kSaveOriginal } picked_what_ = kUse;
};

}  // namespace mod_kit
