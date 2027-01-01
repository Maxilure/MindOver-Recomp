// =============================================================================
// tools/mod_kit/disc_index.h -- every texture and text on the player's disc
// =============================================================================
//
// Reads all of default.rcf's packages once (~600 MB, a second or two from a
// fast drive; on a thread), then keeps what it found in <game folder>/cache/
// mod_kit/disc.txt, made again when the archive changes. Nothing of it is ever
// put into a mod.
//
// TEXTURES: one entry per different picture: the disc has 13,035 picture files
// but the same crate is in many levels' packages. "Different" = another name,
// kind or picture id (src/mods/game_pictures.h). A name with several entries
// needs the id in the mod's file name (`shared_name`).
//
// TEXTS: the text banks' strings (src/language/game_text_banks.cpp has the
// format), per language letter. A bank is in many packages, some with other
// consoles' words: the one without "Wii" / "Nunchuk" wins.
// =============================================================================
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "mods/game_pictures.h"

namespace mod_kit {

struct DiscTexture {
  std::string name;  // "sp_crateBounce.tga"
  std::string stem;  // "sp_cratebounce": what a mod's file is called, in small letters
  std::string id;
  bool sprite = false, alpha = false, few_colours = false;
  bool shared_name = false;  // other pictures have this name too
  uint32_t width = 0, height = 0;
  uint32_t at = 0, size = 0;  // its chunk, in default.rcf
  std::vector<std::string> packages;  // "package/L1/1bbb1437.p3d"
  // The file a mod replaces it with: "sp_crateBounce.png" / "...@<id>.png".
  std::string FileName() const;
};

struct DiscTexts {
  // (bank, key) -> language letter -> the text (UTF-8, as on the disc)
  std::map<std::pair<std::string, uint32_t>, std::map<char, std::string>> strings;
};

class DiscIndex {
 public:
  ~DiscIndex();
  void Start(const std::filesystem::path& game_folder);
  bool ready() const { return ready_; }
  float progress() const { return progress_; }  // 0..1
  const std::string& error() const { return error_; }  // once ready

  // Once ready:
  const std::vector<DiscTexture>& textures() const { return textures_; }
  const DiscTexts& texts() const { return texts_; }
  // The textures a mod's file name stands for.
  std::vector<int> Match(const std::string& file_name) const;
  // Its picture (reads the archive: any thread).
  bool Load(const DiscTexture& t, game_pictures::Picture* out) const;

 private:
  void Run();
  bool ReadCache();
  void WriteCache() const;
  void Finish();

  std::filesystem::path archive_, cache_;
  std::string stamp_;  // the archive's size and date
  std::thread thread_;
  std::atomic<bool> ready_{false}, stop_{false};
  std::atomic<float> progress_{0};
  std::string error_;
  std::vector<DiscTexture> textures_;
  std::multimap<std::string, int> by_name_;  // stem and whole name, small letters
  DiscTexts texts_;
};

// UTF-16 <-> UTF-8 (the banks, the button tags).
std::string ToUtf8(std::u16string_view text);
std::u16string ToUtf16(std::string_view text);

}  // namespace mod_kit
