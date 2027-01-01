// =============================================================================
// tools/mod_kit/mod_project.cpp -- see mod_project.h
// =============================================================================
#include "mod_project.h"

#include <algorithm>
#include <array>
#include <ctime>
#include <fstream>
#include <sstream>

#include <toml++/toml.hpp>

#include "mods/zip_reader.h"

namespace mod_kit {
namespace {

std::tm Now() {
  const std::time_t t = std::time(nullptr);
  std::tm tm{};
#ifdef _WIN32
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  return tm;
}

uint32_t Crc32(const Bytes& data) {
  static const std::array<uint32_t, 256> table = [] {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[i] = c;
    }
    return t;
  }();
  uint32_t c = ~0u;
  for (const uint8_t b : data) c = table[(c ^ b) & 0xFF] ^ (c >> 8);
  return ~c;
}

// "Red Crates!" -> "red-crates": a folder name that works on every system.
std::string IdFrom(const std::string& name) {
  std::string id;
  for (const char c : Lower(name)) {
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) id += c;
    else if (!id.empty() && id.back() != '-') id += '-';
  }
  while (!id.empty() && id.back() == '-') id.pop_back();
  if (id.size() > 48) id.resize(48);
  if (id.empty()) return "mod";
  // Names Windows keeps for itself.
  for (const char* taken : {"con", "nul", "aux", "prn", "com1", "lpt1"}) {
    if (id == taken) return id + "-mod";
  }
  return id;
}

}  // namespace

std::string Utf8(const fs::path& path) {
  const std::u8string s = path.generic_u8string();
  return std::string(s.begin(), s.end());
}
fs::path FromUtf8(const std::string& text) { return fs::path(std::u8string(text.begin(), text.end())); }

std::string Lower(std::string text) {
  for (char& c : text) {
    if (c >= 'A' && c <= 'Z') c = char(c + ('a' - 'A'));
  }
  return text;
}

bool ReadFile(const fs::path& path, Bytes* out) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) return false;
  const std::streamoff size = in.tellg();
  if (size < 0) return false;
  out->resize(size_t(size));
  in.seekg(0);
  return out->empty() || bool(in.read(reinterpret_cast<char*>(out->data()), size));
}

bool WriteFile(const fs::path& path, const void* data, size_t size, std::string* error) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  fs::path temporary = path;
  temporary += ".saving";
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    out.write(static_cast<const char*>(data), std::streamsize(size));
    out.close();
    if (!out) {
      *error = "can't write " + Utf8(path);
      return false;
    }
  }
  fs::rename(temporary, path, ec);
  if (ec) *error = "can't write " + Utf8(path) + " (" + ec.message() + ")";
  return !ec;
}

std::string Stamp() {
  const std::tm tm = Now();
  char text[32];
  std::strftime(text, sizeof(text), "%Y-%m-%d_%H%M%S", &tm);
  return text;
}

bool ModProject::Open(const fs::path& game_folder, const std::string& id, std::string* error) {
  game_folder_ = game_folder;
  id_ = id;
  folder_ = game_folder / "user" / "mods" / FromUtf8(id);
  std::error_code ec;
  if (!fs::is_directory(folder_, ec)) {
    *error = "there is no mod folder " + Utf8(folder_);
    return false;
  }
  about = {};
  about.name = id;
  Bytes bytes;
  if (!ReadFile(folder_ / "mod.toml", &bytes)) return true;  // it's optional
  try {
    std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    const toml::table t = toml::parse(text);
    about.name = t["name"].value_or(id);
    about.author = t["author"].value_or(std::string());
    about.version = t["version"].value_or(std::string());
    about.description = t["description"].value_or(std::string());
    about.needs = t["needs"].value_or(std::string());
  } catch (const toml::parse_error& e) {
    std::ostringstream what;
    what << "its mod.toml has a mistake in line " << e.source().begin.line << ": " << e.description();
    *error = what.str();
    return false;
  }
  return true;
}

bool ModProject::SaveAbout(std::string* error) {
  // Fields the kit doesn't know (somebody's own) stay.
  toml::table t;
  Bytes bytes;
  if (ReadFile(folder_ / "mod.toml", &bytes)) {
    try {
      std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
      if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
      t = toml::parse(text);
    } catch (const toml::parse_error&) {
      *error = "mod.toml can't be understood: not overwritten";
      return false;
    }
  }
  const auto set = [&](const char* key, const std::string& value) {
    if (value.empty()) t.erase(key);
    else t.insert_or_assign(key, value);
  };
  set("name", about.name);
  set("author", about.author);
  set("version", about.version);
  set("description", about.description);
  set("needs", about.needs);
  std::ostringstream out;
  out << t << "\n";
  const std::string text = out.str();
  return WriteFile(folder_ / "mod.toml", text.data(), text.size(), error);
}

bool ModProject::Create(const fs::path& game_folder, const std::string& name, std::string* id, std::string* error) {
  const fs::path mods = game_folder / "user" / "mods";
  std::error_code ec;
  const std::string base = IdFrom(name);
  *id = base;
  for (int n = 2; fs::exists(mods / *id, ec) || fs::exists(mods / (*id + ".zip"), ec); ++n) {
    *id = base + "-" + std::to_string(n);
  }
  fs::create_directories(mods / *id, ec);
  if (ec) {
    *error = "can't make " + Utf8(mods / *id) + " (" + ec.message() + ")";
    return false;
  }
  ModProject p;
  if (!p.Open(game_folder, *id, error)) return false;
  p.about = {name, "", "1.0", "", MOR_VERSION_NUMBERS};
  return p.SaveAbout(error);
}

std::vector<std::string> ModProject::List(const fs::path& game_folder) {
  std::vector<std::string> out;
  std::error_code ec;
  for (fs::directory_iterator it(game_folder / "user" / "mods", ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code kind;
    const std::string id = Utf8(it->path().filename());
    if (it->is_directory(kind) && id[0] != '.') out.push_back(id);
  }
  std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return Lower(a) < Lower(b); });
  return out;
}

bool ModProject::Install(const fs::path& game_folder, const fs::path& zip, std::string* id, std::string* error) {
  std::vector<mods::ZipEntry> entries;
  if (!mods::ListZip(zip, &entries, error)) {
    *error = Utf8(zip.filename()) + " " + *error;
    return false;
  }
  const bool mod = std::any_of(entries.begin(), entries.end(), [](const mods::ZipEntry& e) {
    const std::string name = "/" + Lower(e.name);
    return name.ends_with("/mod.toml") || name.find("/textures/") != std::string::npos ||
           name.find("/subtitles/") != std::string::npos || name.find("/text/") != std::string::npos;
  });
  if (!mod) {
    *error = Utf8(zip.filename()) + " isn't a mod for this game (no mod.toml, textures, subtitles or text in it)";
    return false;
  }
  *id = Utf8(zip.stem());
  const fs::path target = game_folder / "user" / "mods" / zip.filename();
  std::error_code ec;
  if (fs::is_directory(game_folder / "user" / "mods" / zip.stem(), ec)) {
    *error = "there is a mod folder called " + *id + " already: the game uses that one";
    return false;
  }
  fs::create_directories(target.parent_path(), ec);
  if (fs::equivalent(zip, target, ec)) return true;  // it's there already
  fs::copy_file(zip, target, fs::copy_options::overwrite_existing, ec);  // (a newer version of it)
  if (ec) *error = "can't copy it to " + Utf8(target) + " (" + ec.message() + ")";
  return !ec;
}

bool ModProject::Keep(const fs::path& file, std::string* error) {
  std::error_code ec;
  fs::create_directories(kept_folder(), ec);
  fs::path target;
  for (int n = 1; n == 1 || fs::exists(target, ec); ++n) {
    target = kept_folder() / file.stem();
    target += "-" + Stamp() + (n > 1 ? "-" + std::to_string(n) : "");
    target += file.extension();
  }
  fs::rename(file, target, ec);
  if (ec) *error = "can't move " + Utf8(file) + " (" + ec.message() + ")";
  return !ec;
}

bool WriteZip(const fs::path& target, const std::vector<ZipFile>& files, std::string* error) {
  Bytes out, list;
  const auto put = [](Bytes& b, uint32_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) b.push_back(uint8_t(v >> (8 * i)));
  };
  const std::tm tm = Now();
  const uint32_t time = uint32_t(tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2);
  const uint32_t date = uint32_t((tm.tm_year - 80) << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday);
  for (const ZipFile& f : files) {
    const uint32_t at = uint32_t(out.size()), crc = Crc32(f.bytes), size = uint32_t(f.bytes.size());
    const auto common = [&](Bytes& b) {
      put(b, 20, 2);     // read by version 2.0
      put(b, 0x800, 2);  // the name is UTF-8
      put(b, 0, 2);      // stored
      put(b, time, 2);
      put(b, date, 2);
      put(b, crc, 4);
      put(b, size, 4);
      put(b, size, 4);
      put(b, uint32_t(f.name.size()), 2);
      put(b, 0, 2);
    };
    put(out, 0x04034B50, 4);
    common(out);
    out.insert(out.end(), f.name.begin(), f.name.end());
    out.insert(out.end(), f.bytes.begin(), f.bytes.end());
    put(list, 0x02014B50, 4);
    put(list, 20, 2);
    common(list);
    put(list, 0, 2);  // comment, disk, attributes
    put(list, 0, 2);
    put(list, 0, 2);
    put(list, 0, 4);
    put(list, at, 4);
    list.insert(list.end(), f.name.begin(), f.name.end());
    if (out.size() > 0xF0000000u || files.size() > 65000) {
      *error = "the mod is too big for a .zip (4 GB)";
      return false;
    }
  }
  const uint32_t list_at = uint32_t(out.size());
  out.insert(out.end(), list.begin(), list.end());
  put(out, 0x06054B50, 4);
  put(out, 0, 4);
  put(out, uint32_t(files.size()), 2);
  put(out, uint32_t(files.size()), 2);
  put(out, uint32_t(list.size()), 4);
  put(out, list_at, 4);
  put(out, 0, 2);
  if (!WriteFile(target, out.data(), out.size(), error)) return false;
  // Read back the way the game will.
  std::vector<mods::ZipEntry> entries;
  bool good = mods::ListZip(target, &entries, error) && entries.size() == files.size();
  for (size_t i = 0; good && i < entries.size(); ++i) {
    Bytes back;
    good = mods::ReadZipEntry(target, entries[i], &back, error) && back == files[i].bytes;
  }
  if (!good) *error = "the .zip came out damaged (" + *error + "): is the disk full?";
  return good;
}

}  // namespace mod_kit
