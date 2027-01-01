// =============================================================================
// mods/mods.h -- the player's mods: finding them, their order, their files
// =============================================================================
//
// A MOD is a folder in <game folder>/user/mods/ (updates never touch user/), or
// a .zip of such a folder. No programming, nothing to unpack over the game:
//
//   user/mods/red-crates/          (or user/mods/red-crates.zip)
//     mod.toml                     what it is (all optional but useful):
//                                    name = "Red Crates"
//                                    author = "..."  version = "1.0"
//                                    description = "..."
//                                    needs = "0.3.0"   the port's lowest version
//     textures/<name>.png          a picture instead of the game's texture of
//                                  that name (texture_mods.h)
//     models/<mesh>.glb            a 3D model instead of the game's of that name
//                                  (model_mods.h)
//     subtitles/<code>.tsv ...     subtitle lines, only the changed ones
//                                  (subtitles/subtitles.h)
//     text/<code>.po               the game's and the port's own texts, only the
//                                  changed ones (language/texts.h)
//
// The player's guide with examples: docs/07-modding.md.
//
// THE LIST: user/mods/mods.toml, written by the game: every mod found, on or
// off, in LOAD ORDER. Where two mods change the same thing, the LATER one wins.
// A mod just dropped in is added at the end, on. --mods=false = a session
// without any (the list is kept).
//
// A mod's files are found by name whatever the capitals (made on Windows, used
// on Linux). They're only ever read. A mod whose mod.toml can't be understood,
// that needs a newer port, or whose .zip is damaged is left out, with a line
// in the log; the game itself always starts.
//
// Everything is decided ONCE, at the first question (the text catalogues ask
// before the data patches do), and never changes during the session.
// =============================================================================
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "zip_reader.h"

namespace mods {

using Bytes = std::vector<uint8_t>;

struct Mod {
  std::string id;  // the folder's / .zip's name
  std::string name, author, version, description;
  std::filesystem::path path;  // the folder, or the .zip
  bool zip = false;
  // Its files: the name in small letters ("textures/crate.png") -> ...
  std::map<std::string, std::filesystem::path> files;  // folder: where it is
  std::map<std::string, ZipEntry> packed;              // .zip: its entry
};

// The mods in use, in load order (a later one wins).
const std::vector<Mod>& Active();

// One file of one mod.
struct File {
  const Mod* mod = nullptr;
  std::string name;  // in small letters, from the mod's folder on
};
// The file `name` ("subtitles/en.tsv") of every mod in use that has it, in load order.
std::vector<File> Find(std::string_view name);
// Every file whose name starts with `folder` ("textures/"), in load order.
std::vector<File> FindIn(std::string_view folder);
// Its bytes; false (with a line in the log) if it can't be read.
bool Read(const File& file, Bytes* out);
// "red-crates: textures/crate.png", for the log.
std::string Describe(const File& file);

// Where `name` is or would be in each mod FOLDER in use (not the .zips): for
// noticing edits while the game runs (subtitles).
std::vector<std::filesystem::path> PathsToWatch(std::string_view name);

// Small letters (A-Z only: the names on the disc are plain ASCII).
std::string Lower(std::string_view text);

}  // namespace mods
