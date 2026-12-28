// =============================================================================
// data/data_patcher.cpp -- see data_patcher.h
// =============================================================================
#include <cstdio>
#include <cstdlib>
#include "data_patcher.h"
#include <rex/cvar.h>
#include "../guest_memory.h"
#include "../debug/performance_report.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <tuple>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include <rex/filesystem/devices/host_path_device.h>
#include <rex/filesystem/vfs.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/runtime.h>

extern "C" REX_FUNC(__imp__sub_822E3828);  // file path: (category, name, out[512])

namespace data_patcher {
namespace {

// Where the game finds the changed files (data_patcher.h): the relative
// path it opens as D:\crashmom\<file>, and the device mounted there.
constexpr char kGamePathPrefix[] = "crashmom/";
constexpr char kDeviceMount[] = "\\Device\\Harddisk0\\Partition1\\crashmom";
// The archive every patched file so far comes from.
constexpr char kArchive[] = "default.rcf";

uint32_t Be32(const uint8_t* p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
uint32_t Le32(const uint8_t* p) {
  return uint32_t(p[3]) << 24 | uint32_t(p[2]) << 16 | uint32_t(p[1]) << 8 | p[0];
}

// Reads one file out of an RCF 2.1 archive ("ATG CORE CEMENT LIBRARY",
// big-endian; format in audio_trace.cpp): the directory (hash, offset, size;
// sorted by hash) gives each offset its size, the names table lists the
// files in data order.
// `visit(name, offset, size)` for every file, in data order; it returns true
// to stop. (ReadFromArchive below and ReadArchiveFiles use it.)
bool WalkArchive(std::ifstream& in, const std::filesystem::path& archive, std::string* error,
                 const std::function<bool(std::string_view, uint32_t, uint32_t)>& visit) {
  uint8_t header[0x3C];
  if (!in.read(reinterpret_cast<char*>(header), sizeof(header)) ||
      std::memcmp(header, "ATG CORE CEMENT LIBRARY", 23) != 0) {
    *error = archive.string() + " isn't a readable RCF archive";
    return false;
  }
  const uint32_t directory_offset = Be32(header + 0x24);
  const uint32_t names_offset = Be32(header + 0x2C);
  const uint32_t names_size = Be32(header + 0x30);
  const uint32_t count = Be32(header + 0x38);
  Bytes directory(size_t(count) * 12);
  in.seekg(directory_offset);
  if (!in.read(reinterpret_cast<char*>(directory.data()), directory.size())) {
    *error = "can't read the archive's directory";
    return false;
  }
  std::vector<std::pair<uint32_t, uint32_t>> files(count);  // (offset, size)
  for (uint32_t i = 0; i < count; ++i) {
    files[i] = {Be32(&directory[size_t(i) * 12 + 4]), Be32(&directory[size_t(i) * 12 + 8])};
  }
  std::sort(files.begin(), files.end());
  Bytes names(names_size);
  in.seekg(names_offset);
  if (!in.read(reinterpret_cast<char*>(names.data()), names.size())) {
    *error = "can't read the archive's names";
    return false;
  }
  size_t p = 8;
  for (uint32_t i = 0; i < count && p + 16 <= names.size(); ++i) {
    p += 12;
    const uint32_t length = Le32(&names[p]);
    p += 4;
    if (length == 0 || p + length > names.size()) {
      break;
    }
    const std::string_view name(reinterpret_cast<const char*>(&names[p]), length - 1);
    p += length + 3;
    if (visit(name, files[i].first, files[i].second)) return true;
  }
  return true;
}

bool ReadFromArchive(const std::filesystem::path& archive, std::string_view wanted, Bytes* out,
                     std::string* error) {
  std::ifstream in(archive, std::ios::binary);
  bool found = false, failed = false;
  if (!WalkArchive(in, archive, error, [&](std::string_view name, uint32_t offset, uint32_t size) {
        if (name != wanted) return false;
        found = true;
        out->resize(size);
        in.seekg(offset);
        if (!in.read(reinterpret_cast<char*>(out->data()), out->size())) {
          *error = "can't read " + std::string(wanted);
          failed = true;
        }
        return true;
      })) {
    return false;
  }
  if (failed) return false;
  if (!found) *error = std::string(wanted) + " isn't in " + archive.filename().string();
  return found;
}

struct Registered {
  std::string label;
  uint32_t category;
  std::string name;
  Patch patch;
};

std::vector<Registered> g_patches;  // registered before Install, read-only after
std::atomic<bool> g_installed{false};
std::filesystem::path g_folder;  // <cache root>/patched_data (game_folder.h)
std::mutex g_mutex;
// (category, name) -> the path to give the game ("crashmom/<file>"), or
// empty = its own file. Decided once per run.
std::map<std::pair<uint32_t, std::string>, std::string> g_redirects;
// "crashmom/<file>" -> the game's own path of that file.
std::map<std::string, std::string, std::less<>> g_originals;

bool AnyPatchFor(uint32_t category, const std::string& name) {
  return std::any_of(g_patches.begin(), g_patches.end(), [&](const Registered& r) {
    return r.category == category && (r.name.empty() || r.name == name);
  });
}

// A file changed and written: what the patches made of it.
struct Made {
  bool written = false;
  std::string labels;     // the patches that changed it
  std::string file_name;  // in g_folder
  size_t original_size = 0, size = 0;
};

// Reads the file, runs its patches, writes the result. Touches nothing shared
// (g_patches is read-only by then), so it can run on any thread.
Made Make(uint32_t category, const std::string& name, const std::string& game_path) {
  Made made;
  // The archive lists names with backslashes.
  std::string archive_name = game_path;
  std::replace(archive_name.begin(), archive_name.end(), '/', '\\');
  Bytes data;
  std::string error;
  if (!ReadArchiveFile(archive_name, &data, &error)) {
    REXLOG_WARN("Data patch: {}: {}", game_path, error);
    return made;
  }
  made.original_size = data.size();
  for (const Registered& r : g_patches) {
    if (r.category != category || (!r.name.empty() && r.name != name)) continue;
    Bytes patched;
    if (r.patch(data, &patched)) {
      data = std::move(patched);
      made.labels += (made.labels.empty() ? "" : ", ") + r.label;
    }
  }
  if (made.labels.empty()) return made;  // no patch wanted this one: the game's own file
  made.file_name = std::filesystem::path(game_path).filename().string();
  made.size = data.size();
  const std::filesystem::path file = g_folder / made.file_name;
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
  out.close();
  made.written = bool(out);
  if (!out) REXLOG_WARN("Data patch: can't write {}", file.string());
  return made;
}

// FILES MADE AHEAD (2026-12-25, playtest of the outfit chest: a quarter of a
// second's stop, swallowing quick presses, the first time an outfit was looked
// at). A patch runs when the game first asks for the file, on the game's own
// thread; recolouring one outfit's textures seven times takes 0.23 s. Files
// named with MakeAhead are made on a thread of their own from the start of the
// session; the game's thread takes the finished one, or makes it itself if
// the thread hasn't come to it yet (call_once: whoever is first).
struct Ahead {
  uint32_t category;
  std::string name, game_path;
  std::once_flag once;
  Made made;
};
std::vector<std::unique_ptr<Ahead>> g_ahead;  // filled before Install, then only the entries change
void MakeOnce(Ahead& a) {
  std::call_once(a.once, [&a] { a.made = Make(a.category, a.name, a.game_path); });
}

// The path the game should use for file `name` of `category`, whose own
// path is `game_path` ("package/7a8185b0.p3d"); empty = its own. The first
// time: the file is made (Make), or was made ahead.
std::string RedirectFor(uint32_t category, const std::string& name, const std::string& game_path) {
  std::lock_guard lock(g_mutex);
  const auto key = std::make_pair(category, name);
  if (const auto it = g_redirects.find(key); it != g_redirects.end()) {
    return it->second;
  }
  std::string& redirect = g_redirects[key];
  Made made;
  bool ahead = false;
  for (const auto& a : g_ahead) {
    if (a->category != category || a->name != name || a->game_path != game_path) continue;
    MakeOnce(*a);
    made = a->made;
    ahead = true;
  }
  if (!ahead) made = Make(category, name, game_path);
  if (!made.written) return redirect;
  // The file system read the folder's file list when it was mounted, and
  // the game's open only looks names up in that list; a lookup of the full
  // path is what adds a new host file.
  if (!rex::Runtime::instance()->file_system()->ResolvePath(std::string(kDeviceMount) + "\\" +
                                                             made.file_name)) {
    REXLOG_WARN("Data patch: the game can't see {}", (g_folder / made.file_name).string());
    return redirect;
  }
  redirect = kGamePathPrefix + made.file_name;
  g_originals[redirect] = game_path;
  REXLOG_INFO("Data patch: {} ({} bytes) + {} = {} ({} bytes){}", game_path, made.original_size, made.labels,
              redirect, made.size, ahead ? ", made ahead" : "");
  return redirect;
}

}  // namespace

void Register(std::string label, uint32_t category, std::string name, Patch patch) {
  g_patches.push_back({std::move(label), category, std::move(name), std::move(patch)});
}

void MakeAhead(uint32_t category, std::string name, std::string game_path) {
  auto a = std::make_unique<Ahead>();
  a->category = category;
  a->name = std::move(name);
  a->game_path = std::move(game_path);
  g_ahead.push_back(std::move(a));
}

std::string OriginalPath(std::string_view path) {
  std::lock_guard lock(g_mutex);
  const auto it = g_originals.find(path);
  return it != g_originals.end() ? it->second : std::string();
}

bool ReadArchiveFile(std::string_view name, Bytes* out, std::string* error) {
  auto* runtime = rex::Runtime::instance();
  return ReadFromArchive(std::filesystem::path(runtime->game_data_root()) / kArchive, name, out,
                         error);
}

int ReadArchiveFiles(const std::function<bool(std::string_view)>& wanted,
                     const std::function<void(std::string_view, const Bytes&)>& use) {
  const std::filesystem::path archive =
      std::filesystem::path(rex::Runtime::instance()->game_data_root()) / kArchive;
  std::ifstream in(archive, std::ios::binary);
  std::vector<std::tuple<std::string, uint32_t, uint32_t>> chosen;  // (name, offset, size)
  std::string error;
  if (!WalkArchive(in, archive, &error, [&](std::string_view name, uint32_t offset, uint32_t size) {
        if (wanted(name)) chosen.emplace_back(std::string(name), offset, size);
        return false;
      })) {
    REXLOG_WARN("Data: {}", error);
    return 0;
  }
  // (In data order: one pass forward through the file.)
  Bytes bytes;
  for (const auto& [name, offset, size] : chosen) {
    bytes.resize(size);
    in.seekg(offset);
    if (!in.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) return 0;
    use(name, bytes);
  }
  return int(chosen.size());
}

}  // namespace data_patcher

// DEV: a whole data file replaced by a prepared one (2026-11-19, findings/69: the test course was first made by
// notes/scratch-tools/maps/p3d_patch.py before it became C++). "<category>:<name>=<file>", several separated by
// ';', e.g. "15:L1/9db06066=/tmp/course.p3d" (category + name as --debug_data_paths logs them). The file must be
// made from the player's own disc data (never shipped). Off = empty.
REXCVAR_DEFINE_STRING(debug_data_file, "", "CrashMoM",
                      "Debug: serve prepared files in place of game data files: "
                      "\"<category>:<name>=<file>[;...]\" (src/data/data_patcher.cpp)");

namespace data_patcher {

// Registers one "replace with this file" patch per --debug_data_file entry.
static void RegisterFileReplacements() {
  std::string spec = REXCVAR_GET(debug_data_file);
  size_t start = 0;
  while (start < spec.size()) {
    size_t end = spec.find(';', start);
    if (end == std::string::npos) end = spec.size();
    const std::string entry = spec.substr(start, end - start);
    start = end + 1;
    const size_t colon = entry.find(':'), equals = entry.find('=');
    if (colon == std::string::npos || equals == std::string::npos || equals < colon) {
      REXLOG_WARN("Data patch: --debug_data_file entry '{}' isn't <category>:<name>=<file>", entry);
      continue;
    }
    const uint32_t category = uint32_t(std::strtoul(entry.substr(0, colon).c_str(), nullptr, 10));
    const std::string name = entry.substr(colon + 1, equals - colon - 1);
    const std::string file = entry.substr(equals + 1);
    Register("file " + file, category, name, [file](const Bytes&, Bytes* patched) {
      std::ifstream in(file, std::ios::binary);
      if (!in) {
        REXLOG_WARN("Data patch: can't read {}", file);
        return false;
      }
      patched->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
      return !patched->empty();
    });
    REXLOG_INFO("Data patch: {} {} will be {}", category, name, file);
  }
}

void Install() {
  RegisterFileReplacements();
  auto* runtime = rex::Runtime::instance();
  auto* vfs = runtime ? runtime->file_system() : nullptr;
  if (!vfs || runtime->cache_root().empty() || g_patches.empty()) {
    return;
  }
  // A folder of its own inside the cache folder (<game folder>/cache,
  // game_folder.h: rebuilt when missing); the SDK's shader cache sits next to
  // it, which the game shouldn't see as D:\crashmom.
  const std::filesystem::path folder =
      std::filesystem::absolute(runtime->cache_root()) / "patched_data";
  std::error_code ec;
  std::filesystem::create_directories(folder, ec);
  auto device = std::make_unique<rex::filesystem::HostPathDevice>(kDeviceMount, folder, true);
  if (!device->Initialize() || !vfs->RegisterDevice(std::move(device))) {
    REXLOG_WARN("Data patch: can't mount {}: the game gets its own files", folder.string());
    return;
  }
  g_folder = folder;
  g_installed = true;
  if (!g_ahead.empty()) {
    // (Detached: it ends by itself after a second or two; quitting the game
    // ends the process.)
    std::thread([] {
      for (const auto& a : g_ahead) MakeOnce(*a);
      REXLOG_INFO("Data patch: {} files made ahead", g_ahead.size());
    }).detach();
  }
  REXLOG_INFO("Data patch: {} patches, changed files in {}", g_patches.size(), folder.string());
}

bool Served(uint32_t category, std::string_view name) {
  std::lock_guard lock(g_mutex);
  const auto it = g_redirects.find(std::make_pair(category, std::string(name)));
  return it != g_redirects.end() && !it->second.empty();
}

}  // namespace data_patcher

// The file path (r3 = category, r4 = name, r5 = 512-byte buffer, built
// "<folder>/<name>.<extension>"): a file with a patch -> its changed copy.
REXCVAR_DEFINE_BOOL(debug_data_paths, false, "CrashMoM",
                    "Debug: log every data file path the game builds (category, name, path), once "
                    "each: which category a package loads through (src/data/data_patcher.cpp)");

extern "C" REX_FUNC(sub_822E3828) {
  using namespace data_patcher;
  const uint32_t category = ctx.r3.u32;
  const uint32_t name = ctx.r4.u32;
  const uint32_t out = ctx.r5.u32;
  __imp__sub_822E3828(ctx, base);
  performance_report::NoteFileOpened();
  if (!g_installed || !name || !out) {
    return;
  }
  const std::string name_text(reinterpret_cast<const char*>(GuestPtr(base, name)));
  if (REXCVAR_GET(debug_data_paths)) {  // once per category + name
    static std::set<std::string> seen;
    if (seen.insert(std::to_string(category) + "/" + name_text).second) {
      REXLOG_INFO("Data paths: category {} name {} -> {}", category, name_text,
                  reinterpret_cast<const char*>(GuestPtr(base, out)));
    }
  }
  if (!AnyPatchFor(category, name_text)) {
    return;
  }
  const std::string game_path(reinterpret_cast<const char*>(GuestPtr(base, out)));
  const std::string redirect = RedirectFor(category, name_text, game_path);
  if (!redirect.empty() && redirect.size() < 512) {
    std::memcpy(GuestPtr(base, out), redirect.c_str(), redirect.size() + 1);
  }
}
