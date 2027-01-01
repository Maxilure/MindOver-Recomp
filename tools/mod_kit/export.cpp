// =============================================================================
// tools/mod_kit/export.cpp -- see export.h
// =============================================================================
#include "export.h"

#include <algorithm>
#include <cstdlib>

namespace mod_kit {
namespace {

// Looks the same in the game: see-through pixels' colours don't count, nor
// does alpha where the original has none.
bool Same(const game_pictures::Picture& a, const game_pictures::Picture& b, bool alpha) {
  if (a.width != b.width || a.height != b.height) return false;
  for (size_t i = 0; i < a.rgba.size(); i += 4) {
    if (alpha && a.rgba[i + 3] != b.rgba[i + 3]) return false;
    if (alpha && a.rgba[i + 3] == 0) continue;
    if (!std::equal(&a.rgba[i], &a.rgba[i] + 3, &b.rgba[i])) return false;
  }
  return true;
}

// "" = goes in; else why not.
std::string CheckTexture(const std::string& name, const Bytes& bytes, const DiscIndex& disc, ExportReport* report) {
  if (!Lower(name).ends_with(".png")) return "not a .png";
  game_pictures::Picture mine;
  std::string error;
  if (!game_pictures::DecodePng(bytes, &mine, &error)) return error;
  const std::vector<int> matches = disc.Match(name);
  if (matches.empty()) return "the game has no texture of that name";
  bool same = true;
  for (const int i : matches) {
    const DiscTexture& t = disc.textures()[size_t(i)];
    game_pictures::Picture original;
    same = same && disc.Load(t, &original) && Same(mine, original, t.alpha);
    if (std::abs(double(mine.width) / mine.height - double(t.width) / t.height) > 0.02 * double(t.width) / t.height) {
      report->hints.push_back(name + " has other proportions than the original: it will be stretched");
    }
  }
  if (same) return "the same as the original";
  if (matches.size() > 1) {
    report->hints.push_back(name + " replaces " + std::to_string(matches.size()) +
                            " different pictures of that name");
  }
  return "";
}

}  // namespace

bool ExportMod(const ModProject& mod, const DiscIndex& disc, ExportReport* report, std::string* error) {
  *report = {};
  if (!disc.error().empty()) {
    *error = "the disc's files couldn't be read (" + disc.error() + ")";
    return false;
  }
  std::vector<std::pair<std::string, fs::path>> found;  // name in the mod -> file
  std::error_code ec;
  for (fs::recursive_directory_iterator it(mod.folder(), ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code kind;
    if (it->is_regular_file(kind)) found.emplace_back(Utf8(it->path().lexically_relative(mod.folder())), it->path());
  }
  if (ec) {
    *error = "the mod's folder can't be read (" + ec.message() + ")";
    return false;
  }
  std::sort(found.begin(), found.end());
  std::vector<ZipFile> files;
  for (const auto& [name, path] : found) {
    const std::string low = Lower(name);
    const std::string file = low.substr(low.rfind('/') + 1);
    if (file.starts_with(".") || file.ends_with("~") || file.ends_with(".saving") || file == "thumbs.db") continue;
    ZipFile f{name, {}};
    std::string why;
    if (!ReadFile(path, &f.bytes)) {
      *error = "can't read " + name;
      return false;
    }
    int* count = &report->others;
    if (low.starts_with("textures/")) {
      why = CheckTexture(name, f.bytes, disc, report);
      count = &report->textures;
    } else if (low.starts_with("subtitles/")) {
      if (!low.ends_with(".tsv")) why = "not a subtitle file (.tsv)";
      count = &report->subtitles;
    } else if (low.starts_with("text/")) {
      if (!low.ends_with(".po")) why = "not a text file (.po)";
      count = &report->texts;
    } else if (low.find('/') != std::string::npos ||
               !(low == "mod.toml" || low.ends_with(".txt") || low.ends_with(".md"))) {
      why = "the game doesn't use it";
    }
    if (!why.empty()) {
      report->left_out.push_back(name + ": " + why);
      continue;
    }
    if (low != "mod.toml") ++*count;
    files.push_back(std::move(f));
  }
  if (!report->textures && !report->subtitles && !report->texts) {
    *error = "this mod doesn't change anything yet";
    return false;
  }
  if (mod.about.author.empty()) report->hints.push_back("No author yet: players see who made it (the Mod tab)");
  if (mod.about.description.empty()) report->hints.push_back("No description yet: one line about what it changes");
  report->zip = mod.game_folder() / "user" / "mod-kit" / "exports" / (mod.folder().filename().u8string() + u8".zip");
  return WriteZip(report->zip, files, error);
}

}  // namespace mod_kit
