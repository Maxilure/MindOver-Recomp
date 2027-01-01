// =============================================================================
// tools/mod_kit/mod_project.h -- a mod being made: its folder, mod.toml, export
// =============================================================================
//
// A mod is worked on where the game reads it: <game folder>/user/mods/<id>/
// (src/mods/mods.h says what is in it), so Try in Game needs no copying.
// Textures, texts and mod.toml are written as soon as something changes; a
// picture that is replaced or taken out goes to user/mod-kit/replaced/ first.
//
// EXPORT makes user/mod-kit/exports/<id>.zip: only what the mod changes. Left
// out, with the reason: pictures the same as the original, names the game
// doesn't have, files that aren't a mod's.
// =============================================================================
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace mod_kit {

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

std::string Utf8(const fs::path& path);
fs::path FromUtf8(const std::string& text);
std::string Lower(std::string text);
bool ReadFile(const fs::path& path, Bytes* out);
// Written beside it first, then renamed over it: never half a file.
bool WriteFile(const fs::path& path, const void* data, size_t size, std::string* error);
std::string Stamp();  // "2026-12-27_153012", for the kept copies

struct About {
  std::string name, author, version, description, needs;
  bool operator==(const About&) const = default;
};

class ModProject {
 public:
  // <game folder>/user/mods/<id>, existing.
  bool Open(const fs::path& game_folder, const std::string& id, std::string* error);

  // Makes the folder and its mod.toml; `id` = the folder's name, from the name.
  static bool Create(const fs::path& game_folder, const std::string& name, std::string* id, std::string* error);
  // The mod folders there, by name.
  static std::vector<std::string> List(const fs::path& game_folder);
  // A .zip somebody shared, into user/mods. `id` = what it's called there.
  static bool Install(const fs::path& game_folder, const fs::path& zip, std::string* id, std::string* error);

  const std::string& id() const { return id_; }
  const fs::path& folder() const { return folder_; }
  const fs::path& game_folder() const { return game_folder_; }
  fs::path kept_folder() const { return game_folder_ / "user" / "mod-kit" / "replaced" / FromUtf8(id_); }

  About about;
  bool SaveAbout(std::string* error);

  // Moves a file of the mod into kept_folder() (a name with the time in it).
  bool Keep(const fs::path& file, std::string* error);

 private:
  std::string id_;
  fs::path folder_, game_folder_;
};

// A .zip of files as they are (pictures are compressed already; "stored" is
// what every unzip program reads). Dates = now.
struct ZipFile {
  std::string name;  // "textures/crate.png"
  Bytes bytes;
};
bool WriteZip(const fs::path& target, const std::vector<ZipFile>& files, std::string* error);

}  // namespace mod_kit
