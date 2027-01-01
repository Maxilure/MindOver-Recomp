// =============================================================================
// mods/mods.cpp -- see mods.h
// =============================================================================
#include "mods.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <toml++/toml.hpp>

#include "../build_version.h"
#include "../game_folder.h"

REXCVAR_DEFINE_BOOL(mods, true, "CrashMoM",
                    "Use the mods in <game folder>/user/mods (which ones: mods.toml there); false = a "
                    "session without any (src/mods/mods.cpp)");

REXCVAR_DEFINE_STRING(mods_only, "", "CrashMoM",
                      "Only this mod for this session, whatever the list says (its folder's name): the Mod Kit's "
                      "Try in Game (src/mods/mods.cpp)");

namespace mods {
namespace {

namespace fs = std::filesystem;

// Paths <-> UTF-8 (on Windows a path is UTF-16 inside, and path.string() would
// lose letters the system's old code page doesn't have).
std::string Utf8(const fs::path& path) {
  const std::u8string s = path.generic_u8string();
  return std::string(s.begin(), s.end());
}

// "0.3.0-alpha" -> {0, 3, 0}: what comes after the three numbers isn't compared.
std::array<int, 3> Numbers(const std::string& version) {
  std::array<int, 3> n{};
  std::sscanf(version.c_str(), "%d.%d.%d", &n[0], &n[1], &n[2]);
  return n;
}

// The mod's files, by name. A .zip often holds the mod's FOLDER instead of its
// files ("red-crates/mod.toml"): then everything is taken from there.
bool ListFiles(Mod* mod, std::string* error) {
  if (!mod->zip) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(mod->path, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
      std::error_code file_ec;
      if (!it->is_regular_file(file_ec)) continue;
      mod->files.emplace(Lower(Utf8(it->path().lexically_relative(mod->path))), it->path());
    }
    if (ec) *error = "can't be read (" + ec.message() + ")";
    return !ec;
  }
  std::vector<ZipEntry> entries;
  if (!ListZip(mod->path, &entries, error)) return false;
  // The shortest path that ends in mod.toml says where the mod starts;
  // without a mod.toml, a single folder around everything is it.
  std::string root;
  bool found = false;
  for (const ZipEntry& e : entries) {
    const std::string name = Lower(e.name);
    if (name != "mod.toml" && !name.ends_with("/mod.toml")) continue;
    const std::string here = name.substr(0, name.size() - 8);
    if (!found || here.size() < root.size()) root = here;
    found = true;
  }
  if (!found && !entries.empty()) {
    const std::string first = Lower(entries[0].name);
    const std::string folder = first.substr(0, first.find('/') + 1);  // "" if there is none
    const bool kind = folder == "textures/" || folder == "models/" || folder == "subtitles/" || folder == "text/";
    if (!kind && std::all_of(entries.begin(), entries.end(),
                             [&](const ZipEntry& e) { return Lower(e.name).starts_with(folder); })) {
      root = folder;
    }
  }
  for (ZipEntry& e : entries) {
    const std::string name = Lower(e.name);
    if (name.starts_with(root)) mod->packed.emplace(name.substr(root.size()), std::move(e));
  }
  return true;
}

// mod.toml into `mod`; false = leave the mod out.
bool ReadAbout(Mod* mod, std::string* error) {
  mod->name = mod->id;
  const File about{mod, "mod.toml"};
  if (!mod->files.contains(about.name) && !mod->packed.contains(about.name)) return true;  // it's optional
  Bytes bytes;
  if (!Read(about, &bytes)) {
    *error = "its mod.toml can't be read";
    return false;
  }
  try {
    std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);  // Notepad's mark
    const toml::table t = toml::parse(text);
    mod->name = t["name"].value_or(mod->id);
    mod->author = t["author"].value_or(std::string());
    mod->version = t["version"].value_or(std::string());
    mod->description = t["description"].value_or(std::string());
    const std::string needs = t["needs"].value_or(std::string());
    if (!needs.empty() && Numbers(needs) > Numbers(build_version::Version())) {
      *error = "it needs version " + needs + " of the port (this is " + build_version::Version() + ")";
      return false;
    }
  } catch (const toml::parse_error& e) {
    std::ostringstream where;
    where << "mod.toml, line " << e.source().begin.line << ": " << e.description();
    *error = where.str();
    return false;
  }
  return true;
}

// The list as it is on disk: (id, on), in order.
struct Listed {
  std::string id;
  bool on = true;
};
bool ReadList(const fs::path& file, std::vector<Listed>* out) {
  std::ifstream in(file, std::ios::binary);
  if (!in) return true;  // the first time
  try {
    const toml::table t = toml::parse(in);
    if (const toml::array* all = t["mod"].as_array()) {
      for (const toml::node& node : *all) {
        const toml::table* m = node.as_table();
        if (!m) continue;
        Listed l{(*m)["id"].value_or(std::string()), (*m)["on"].value_or(true)};
        if (!l.id.empty()) out->push_back(std::move(l));
      }
    }
  } catch (const toml::parse_error& e) {
    REXLOG_WARN("Mods: {} can't be understood (line {}: {}): every mod is on, and the file is left alone",
                Utf8(file), e.source().begin.line, e.description());
    out->clear();
    return false;
  }
  return true;
}
void WriteList(const fs::path& file, const std::vector<Listed>& list) {
  fs::path temporary = file;
  temporary += ".tmp";  // written whole first: a crash never leaves half a list
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    out << "# The mods in this folder, in load order: where two change the same thing, the\n"
           "# LATER one wins. on = false leaves a mod out. The game adds new ones at the end.\n";
    for (const Listed& l : list) {
      out << "\n[[mod]]\nid = " << toml::value<std::string>(l.id) << "\non = " << (l.on ? "true" : "false") << "\n";
    }
    if (!out) return;
  }
  std::error_code ec;
  fs::rename(temporary, file, ec);
  if (ec) REXLOG_WARN("Mods: can't write {} ({})", Utf8(file), ec.message());
}

std::vector<Mod> Load() {
  std::vector<Mod> active;
  if (!REXCVAR_GET(mods)) {
    REXLOG_INFO("Mods: off for this session (mods = false)");
    return active;
  }
  const fs::path folder = game_folder::UserFolder() / "mods";
  std::error_code ec;
  // Made at the first start, so there is a place to drop a mod into.
  fs::create_directories(folder, ec);
  // What's there. A folder wins over a .zip of the same name: that's a mod
  // being worked on next to its last export.
  std::map<std::string, Mod> found;
  for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code kind_ec;
    const bool is_folder = it->is_directory(kind_ec);
    const bool is_zip = !is_folder && Lower(Utf8(it->path().extension())) == ".zip";
    if (!is_folder && !is_zip) continue;
    Mod mod;
    mod.id = Utf8(is_zip ? it->path().stem() : it->path().filename());
    if (mod.id.empty() || mod.id[0] == '.') continue;  // hidden
    mod.path = it->path();
    mod.zip = is_zip;
    if (is_zip && found.contains(mod.id)) continue;
    found.insert_or_assign(mod.id, std::move(mod));
  }
  // Their order: the list's, then the new ones by name. A mod that's gone
  // leaves the list.
  std::vector<Listed> before, list;
  const bool list_readable = ReadList(folder / "mods.toml", &before);
  std::set<std::string> listed;
  for (const Listed& l : before) {
    if (found.contains(l.id) && listed.insert(l.id).second) list.push_back(l);
  }
  std::vector<std::string> fresh;
  for (const auto& [id, mod] : found) {
    if (listed.insert(id).second) fresh.push_back(id);
  }
  std::sort(fresh.begin(), fresh.end(),
            [](const std::string& a, const std::string& b) { return Lower(a) < Lower(b); });
  for (const std::string& id : fresh) list.push_back({id, true});
  const bool same = list.size() == before.size() &&
                    std::equal(list.begin(), list.end(), before.begin(),
                               [](const Listed& a, const Listed& b) { return a.id == b.id && a.on == b.on; });
  if (!same && list_readable) WriteList(folder / "mods.toml", list);

  const std::string only = REXCVAR_GET(mods_only);
  if (!only.empty()) {
    if (!found.contains(only)) REXLOG_WARN("Mods: there is no {} (mods_only)", only);
    for (Listed& l : list) l.on = l.id == only;  // (after the list was written: it stays as it is)
  }

  for (const Listed& l : list) {
    Mod mod = std::move(found.at(l.id));
    if (!l.on) {
      REXLOG_INFO("Mods: {} is off", l.id);
      continue;
    }
    std::string error;
    if (!ListFiles(&mod, &error) || !ReadAbout(&mod, &error)) {
      REXLOG_WARN("Mods: {} is left out: {}", l.id, error);
      continue;
    }
    size_t textures = 0, models = 0, subtitles = 0, texts = 0, other = 0;
    const auto count = [&](const std::string& name) {
      if (name == "mod.toml") return;
      if (name.starts_with("textures/")) ++textures;
      else if (name.starts_with("models/")) ++models;
      else if (name.starts_with("subtitles/")) ++subtitles;
      else if (name.starts_with("text/")) ++texts;
      else ++other;
    };
    for (const auto& [name, path] : mod.files) count(name);
    for (const auto& [name, entry] : mod.packed) count(name);
    REXLOG_INFO("Mods: {} = \"{}\"{}{}{}: {} texture file(s), {} model(s), {} subtitle file(s), {} text file(s){}", l.id,
                mod.name, mod.version.empty() ? "" : " " + mod.version,
                mod.author.empty() ? "" : " by " + mod.author, mod.zip ? " (.zip)" : "", textures, models, subtitles, texts,
                other ? fmt::format(", {} other(s) not used", other) : "");
    active.push_back(std::move(mod));
  }
  if (active.empty()) REXLOG_INFO("Mods: none in use ({})", Utf8(folder));
  return active;
}

}  // namespace

std::string Lower(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = char(c + ('a' - 'A'));
  }
  return out;
}

const std::vector<Mod>& Active() {
  static const std::vector<Mod> active = Load();  // (thread-safe: the first caller loads, others wait)
  return active;
}

std::vector<File> Find(std::string_view name) {
  const std::string wanted = Lower(name);
  std::vector<File> out;
  for (const Mod& mod : Active()) {
    if (mod.files.contains(wanted) || mod.packed.contains(wanted)) {
      out.push_back({&mod, wanted});
      continue;
    }
    // A file made since the start (subtitles are read again while playing).
    std::error_code ec;
    if (!mod.zip && fs::is_regular_file(mod.path / fs::path(name), ec)) out.push_back({&mod, std::string(name)});
  }
  return out;
}

std::vector<File> FindIn(std::string_view folder) {
  std::vector<File> out;
  for (const Mod& mod : Active()) {
    for (const auto& [name, path] : mod.files) {
      if (name.starts_with(folder)) out.push_back({&mod, name});
    }
    for (const auto& [name, entry] : mod.packed) {
      if (name.starts_with(folder)) out.push_back({&mod, name});
    }
  }
  return out;
}

bool Read(const File& file, Bytes* out) {
  std::string error;
  if (file.mod->zip) {
    const auto it = file.mod->packed.find(file.name);
    if (it != file.mod->packed.end() && ReadZipEntry(file.mod->path, it->second, out, &error)) return true;
  } else {
    const auto it = file.mod->files.find(file.name);
    const fs::path path = it != file.mod->files.end() ? it->second : file.mod->path / fs::path(file.name);
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (in) {
      out->resize(size_t(in.tellg()));
      in.seekg(0);
      if (out->empty() || in.read(reinterpret_cast<char*>(out->data()), std::streamsize(out->size()))) return true;
    }
    error = "can't be read";
  }
  REXLOG_WARN("Mods: {} {}", Describe(file), error.empty() ? "isn't there" : error);
  return false;
}

std::string Describe(const File& file) { return file.mod->id + ": " + file.name; }

std::vector<fs::path> PathsToWatch(std::string_view name) {
  std::vector<fs::path> out;
  for (const Mod& mod : Active()) {
    if (mod.zip) continue;
    const auto it = mod.files.find(Lower(name));
    out.push_back(it != mod.files.end() ? it->second : mod.path / fs::path(name));
  }
  return out;
}

}  // namespace mods
