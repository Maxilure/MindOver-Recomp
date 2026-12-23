// =============================================================================
// ui/crash_window.cpp -- see crash_window.h
// =============================================================================
//
// Three parts:
//   1. THE HAND-OFF (Prepare / Launch): runs in the GAME. At startup the
//      command line of the crash window is built; at a crash it is started.
//   2. WHAT CAN GO IN THE .ZIP (the session's files, the saves): runs in the
//      crash window's own process.
//   3. THE WINDOW (RunIfAsked): SDL window + SDL's GPU API (Vulkan) + ImGui.
// =============================================================================
#include "ui/crash_window.h"
#include "../build_version.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>  // ShellExecuteW (Show in folder)
#else
#include <signal.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <SDL3/SDL.h>

#include <rex/cvar.h>
#include <rex/logging.h>

#include "game_folder.h"
#include "input/bindings.h"
#include "native/ab_capture.h"  // photo_dir
#include "png_writer.h"

// ImGui's SDL3 backends (window/input + SDL's GPU API), compiled from the
// SDK's ImGui source by CMakeLists.txt only when that source is there
// (CRASHMOM_CRASH_WINDOW_UI). Without them the crash window is a plain system
// message box naming the report file.
//   (Not SDL's simpler 2D renderer: the SDK builds SDL with SDL_RENDER OFF.
//   Its GPU API is on, over Vulkan, the API the game itself needs anyway.)
#if defined(CRASHMOM_CRASH_WINDOW_UI)
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlgpu3.h>
#endif

namespace fs = std::filesystem;

REXCVAR_DEFINE_BOOL(crash_window_on_crash, true, "CrashMoM",
                    "When the game crashes, open a window offering to pack a crash report (.zip) for a bug "
                    "report. Off = only the crash-*.txt file in user/logs is written");

// The crash window's own command line (set by the crashing game; by hand to
// try the window: --crash_window=<any crash-*.txt> opens it on that file).
REXCVAR_DEFINE_STRING(crash_window, "", "CrashMoM/Debug",
                      "Internal: start AS the crash window for this crash report file (the game doesn't start)");
REXCVAR_DEFINE_STRING(crash_window_log, "", "CrashMoM/Debug", "Internal: the crashed session's log");
REXCVAR_DEFINE_STRING(crash_window_saves, "", "CrashMoM/Debug", "Internal: the crashed session's saves folder");
REXCVAR_DEFINE_STRING(crash_window_settings, "", "CrashMoM/Debug", "Internal: the crashed session's settings.toml");
REXCVAR_DEFINE_STRING(crash_window_controls, "", "CrashMoM/Debug", "Internal: the crashed session's controls.toml");
REXCVAR_DEFINE_STRING(crash_window_photos, "", "CrashMoM/Debug", "Internal: the crashed session's photos folder");
REXCVAR_DEFINE_STRING(crash_window_since, "", "CrashMoM/Debug",
                      "Internal: when the crashed session started (seconds since 1970)");
REXCVAR_DEFINE_STRING(crash_window_screenshot, "", "CrashMoM/Debug",
                      "Debug: with --crash_window, save a PNG of the window after a few frames and close it");

REXCVAR_DEFINE_STRING(crash_window_test_zip, "", "CrashMoM/Debug",
                      "Debug: with --crash_window, write the .zip here at once (everything ticked, the newest "
                      "save too) instead of asking with the save dialog, then close");

namespace crash_window {

// =============================================================================
// 1. THE HAND-OFF (in the game)
// =============================================================================
namespace {

bool g_ready = false;  // Prepare() ran and the switch is on

#if defined(_WIN32)
std::wstring g_exe_w;     // this exe
std::wstring g_args_w;    // every argument but the report, quoted, with a leading space

// One argument quoted the way CommandLineToArgvW reads it back (backslashes
// before a quote doubled, the quote escaped).
std::wstring Quote(const std::wstring& arg) {
  std::wstring out = L"\"";
  size_t slashes = 0;
  for (wchar_t c : arg) {
    if (c == L'\\') {
      ++slashes;
      continue;
    }
    if (c == L'"') out.append(slashes * 2 + 1, L'\\');
    else out.append(slashes, L'\\');
    slashes = 0;
    out += c;
  }
  out.append(slashes * 2, L'\\');  // before the closing quote
  return out + L"\"";
}
std::wstring Widen(const std::string& utf8) {
  if (utf8.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), int(utf8.size()), nullptr, 0);
  std::wstring out(size_t(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), int(utf8.size()), out.data(), n);
  return out;
}
#else
// Linux: everything execv needs, built BEFORE any crash: a signal handler
// may not allocate. g_argv[1] points at g_report_arg, filled at the crash.
std::string g_exe;
std::vector<std::string> g_args;
std::vector<char*> g_argv;
char g_report_arg[1400];
#endif

std::string PathText(const fs::path& path) {
  std::error_code ec;
  const fs::path absolute = path.empty() ? path : fs::absolute(path, ec);
  const std::u8string u8 = (ec ? path : absolute).u8string();
  return std::string(u8.begin(), u8.end());
}

}  // namespace

void Prepare() {
  g_ready = false;
  if (!REXCVAR_GET(crash_window_on_crash)) return;
  // The files of THIS session the window may offer (crash_window.h).
  const fs::path user = game_folder::UserFolder();
  fs::path photos = std::string(REXCVAR_GET(photo_dir));
  if (photos.empty() && !user.empty()) photos = user / "photos";
  std::vector<std::pair<const char*, std::string>> args = {
      {"crash_window_log", PathText(std::string(REXCVAR_GET(log_file)))},
      {"crash_window_saves", PathText(game_folder::SavesFolder())},
      {"crash_window_settings", user.empty() ? std::string() : PathText(user / "settings.toml")},
      {"crash_window_controls", PathText(kbm::ControlsFilePath())},
      {"crash_window_photos", PathText(photos)},
      {"crash_window_since", std::to_string(int64_t(std::time(nullptr)))},
      // (tests: a game started with it passes it on = the window takes its
      // picture and closes by itself)
      {"crash_window_screenshot", PathText(std::string(REXCVAR_GET(crash_window_screenshot)))},
  };
#if defined(_WIN32)
  wchar_t exe[MAX_PATH * 4];
  const DWORD n = GetModuleFileNameW(nullptr, exe, DWORD(std::size(exe)));
  if (n == 0 || n >= std::size(exe)) return;
  g_exe_w.assign(exe, n);
  g_args_w.clear();
  for (const auto& [name, value] : args) {
    if (value.empty()) continue;
    g_args_w += L" " + Quote(Widen(std::string("--") + name + "=" + value));
  }
#else
  char exe[4096];
  const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
  if (n <= 0) return;
  g_exe.assign(exe, size_t(n));
  g_args.clear();
  for (const auto& [name, value] : args) {
    if (!value.empty()) g_args.push_back(std::string("--") + name + "=" + value);
  }
  g_argv.clear();
  g_argv.push_back(g_exe.data());
  g_argv.push_back(g_report_arg);
  for (std::string& a : g_args) g_argv.push_back(a.data());
  g_argv.push_back(nullptr);
#endif
  g_ready = true;
}

bool Launch(const char* report_path) {
  if (!g_ready || !report_path || !report_path[0]) return false;
#if defined(_WIN32)
  // (The unhandled-exception filter: not a signal handler, allocation is
  // allowed, if risky after heap damage; the report file is already written.)
  std::wstring command = Quote(g_exe_w) + L" " +
                         Quote(L"--crash_window=" + Widen(report_path)) + g_args_w;
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION info{};
  // Out of the game's job if it has one (a job that kills its processes
  // when the game ends would take the window with it); retry plainly if the
  // job doesn't allow breaking away.
  BOOL ok = CreateProcessW(g_exe_w.c_str(), command.data(), nullptr, nullptr, FALSE,
                           CREATE_BREAKAWAY_FROM_JOB | CREATE_NEW_PROCESS_GROUP, nullptr, nullptr,
                           &startup, &info);
  if (!ok) {
    ok = CreateProcessW(g_exe_w.c_str(), command.data(), nullptr, nullptr, FALSE,
                        CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &startup, &info);
  }
  if (!ok) return false;
  CloseHandle(info.hThread);
  CloseHandle(info.hProcess);
  return true;
#else
  // Signal-handler safe from here: snprintf into a static buffer, fork, and
  // in the child only async-signal-safe calls until execv.
  std::snprintf(g_report_arg, sizeof(g_report_arg), "--crash_window=%s", report_path);
  const pid_t child = fork();
  if (child < 0) return false;
  if (child == 0) {
    // The crash handler runs with the crash signal BLOCKED, and exec keeps
    // the signal mask: unblock everything, or the window couldn't even be
    // stopped by its own crash.
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, nullptr);
    setsid();                         // its own session: outlives the dying game
    prctl(PR_SET_PDEATHSIG, 0, 0, 0, 0);
    syscall(SYS_close_range, 3u, ~0u, 0u);  // none of the game's files (guest memory, logs)
    execv(g_exe.c_str(), g_argv.data());
    _exit(127);
  }
  return true;
#endif
}

// =============================================================================
// 2. WHAT CAN GO IN THE .ZIP (in the crash window's process)
// =============================================================================
namespace {

std::string Utf8(const fs::path& path) {
  const std::u8string s = path.u8string();
  return std::string(s.begin(), s.end());
}
fs::path FromUtf8(const std::string& text) {
  return fs::path(std::u8string(text.begin(), text.end()));
}

bool ReadFile(const fs::path& path, std::string* out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return true;
}

uint64_t SizeOf(const fs::path& path) {
  std::error_code ec;
  const auto size = fs::file_size(path, ec);
  return ec ? 0 : uint64_t(size);
}

std::string Megabytes(uint64_t bytes) {
  char text[32];
  if (bytes < 1024 * 1024) std::snprintf(text, sizeof(text), "%llu KB", (unsigned long long)((bytes + 1023) / 1024));
  else std::snprintf(text, sizeof(text), "%.1f MB", double(bytes) / (1024.0 * 1024.0));
  return text;
}

// The home folder holds the account name (/home/<name>, C:\Users\<name>):
// in text files it becomes "~".
std::string Scrub(std::string text) {
  std::vector<std::string> homes;
#if defined(_WIN32)
  if (const char* p = std::getenv("USERPROFILE")) {
    std::string h = p;
    homes.push_back(h);
    std::replace(h.begin(), h.end(), '\\', '/');
    homes.push_back(h);
  }
#else
  if (const char* p = std::getenv("HOME")) homes.push_back(p);
#endif
  for (const std::string& home : homes) {
    if (home.size() < 3) continue;  // "/" or "C:" would scrub everything
    for (size_t at = text.find(home); at != std::string::npos; at = text.find(home, at + 1)) {
      text.replace(at, home.size(), "~");
    }
  }
  return text;
}

// A log the size of a runaway (one fault repeated for an hour) keeps its
// start and its end: the end is where the crash is.
std::string Shorten(std::string text) {
  constexpr size_t kMax = 8u << 20, kHead = 2u << 20, kTail = 6u << 20;
  if (text.size() <= kMax) return text;
  const size_t cut = text.size() - kHead - kTail;
  return text.substr(0, kHead) + "\n\n[... " + std::to_string(cut) +
         " bytes cut from the middle of this log by the crash window ...]\n\n" +
         text.substr(text.size() - kTail);
}

// -- one save file ------------------------------------------------------------
// (layout: launcher/saves.h, docs/findings/24 s.1)
struct SaveChoice {
  fs::path file;
  std::string label;   // "12   Desert   21%   3 h 05 min"
  int64_t played = 0;  // file-clock ticks: last saved or loaded
};

uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

std::string NameOf(const uint8_t* utf16be, int chars) {
  std::string out;
  for (int i = 0; i < chars; ++i) {
    const uint32_t c = uint32_t(utf16be[2 * i]) << 8 | utf16be[2 * i + 1];
    if (c == 0) break;
    if (c < 0x80) {
      out += char(c);
    } else if (c < 0x800) {
      out += char(0xC0 | (c >> 6));
      out += char(0x80 | (c & 0x3F));
    } else if (c < 0xD800 || c > 0xDFFF) {
      out += char(0xE0 | (c >> 12));
      out += char(0x80 | ((c >> 6) & 0x3F));
      out += char(0x80 | (c & 0x3F));
    }  // (surrogates: the game's own keyboard never types them)
  }
  return out;
}

std::vector<SaveChoice> ListSaves(const fs::path& folder) {
  std::vector<SaveChoice> out;
  std::error_code ec;
  if (folder.empty() || !fs::is_directory(folder, ec)) return out;
  // "N <ticks>" lines: when each save was last LOADED (save_files.h).
  std::map<int, int64_t> loaded;
  {
    std::ifstream in(folder / "save_library_played.txt");
    int number = 0;
    long long ticks = 0;
    while (in >> number >> ticks) loaded[number] = ticks;
  }
  for (const auto& entry : fs::directory_iterator(folder, ec)) {
    const std::string name = Utf8(entry.path().filename());
    int number = 0;
    if (std::sscanf(name.c_str(), "CrashMOM GameSlot %d.sav", &number) != 1 ||
        entry.path().extension() != ".sav") {
      continue;
    }
    std::ifstream in(entry.path(), std::ios::binary);
    std::array<uint8_t, 100> head{};
    if (!in.read(reinterpret_cast<char*>(head.data()), head.size())) continue;
    // file +4 = the save block: +20 name (32 UTF-16), +88 play time (float s), +92 percent
    const std::string game_name = NameOf(head.data() + 24, 32);
    uint32_t bits = Be32(head.data() + 92);
    float seconds = 0;
    std::memcpy(&seconds, &bits, 4);
    const uint32_t percent = Be32(head.data() + 96);
    const int minutes = seconds > 0 && seconds < 1e8f ? int(seconds / 60) : 0;
    char label[200];
    std::snprintf(label, sizeof(label), "Save %d:  %s   (%u%%, played %d h %02d min)", number,
                  game_name.empty() ? "(no name)" : game_name.c_str(), percent > 100 ? 0 : percent,
                  minutes / 60, minutes % 60);
    SaveChoice save;
    save.file = entry.path();
    save.label = label;
    save.played = entry.last_write_time(ec).time_since_epoch().count();
    if (auto it = loaded.find(number); it != loaded.end()) save.played = std::max(save.played, it->second);
    out.push_back(std::move(save));
  }
  std::sort(out.begin(), out.end(), [](const SaveChoice& a, const SaveChoice& b) { return a.played > b.played; });
  return out;
}

// -- everything the window can offer -------------------------------------------
struct Offer {
  fs::path report;                    // crash-<stamp>.txt
  fs::path log;                       // play-<stamp>.log
  std::vector<fs::path> recordings;   // play-<stamp>-inputs.txt etc.
  fs::path settings, controls;
  std::vector<fs::path> photos;       // taken during the session
  std::vector<SaveChoice> saves;
};

Offer Gather() {
  Offer offer;
  offer.report = FromUtf8(std::string(REXCVAR_GET(crash_window)));
  std::error_code ec;
  // The session's log; when it isn't known (the window opened by hand on an
  // old report), the newest play-*.log next to the report.
  offer.log = FromUtf8(std::string(REXCVAR_GET(crash_window_log)));
  if (offer.log.empty() || !fs::exists(offer.log, ec)) {
    offer.log.clear();
    fs::file_time_type newest{};
    for (const auto& entry : fs::directory_iterator(offer.report.parent_path(), ec)) {
      const std::string name = Utf8(entry.path().filename());
      if (name.rfind("play-", 0) == 0 && entry.path().extension() == ".log" &&
          entry.last_write_time(ec) > newest) {
        newest = entry.last_write_time(ec);
        offer.log = entry.path();
      }
    }
  }
  // The event logs written beside it: <log name>-inputs.txt (the button
  // presses: input_record.h), -xbox-calls.txt, -native-gaps.txt ...
  if (!offer.log.empty()) {
    const std::string stem = Utf8(offer.log.stem()) + "-";
    for (const auto& entry : fs::directory_iterator(offer.log.parent_path(), ec)) {
      if (Utf8(entry.path().filename()).rfind(stem, 0) == 0) offer.recordings.push_back(entry.path());
    }
    std::sort(offer.recordings.begin(), offer.recordings.end());
  }
  offer.settings = FromUtf8(std::string(REXCVAR_GET(crash_window_settings)));
  offer.controls = FromUtf8(std::string(REXCVAR_GET(crash_window_controls)));
  if (!fs::exists(offer.settings, ec)) offer.settings.clear();
  if (!fs::exists(offer.controls, ec)) offer.controls.clear();
  // Photos taken since the session started.
  const fs::path photos = FromUtf8(std::string(REXCVAR_GET(crash_window_photos)));
  const int64_t since = std::atoll(std::string(REXCVAR_GET(crash_window_since)).c_str());
  if (since > 0 && !photos.empty()) {
    for (const auto& entry : fs::directory_iterator(photos, ec)) {
      if (entry.path().extension() != ".png") continue;
      const auto when = std::chrono::clock_cast<std::chrono::system_clock>(entry.last_write_time(ec));
      if (std::chrono::system_clock::to_time_t(when) >= since) offer.photos.push_back(entry.path());
    }
    std::sort(offer.photos.begin(), offer.photos.end());
  }
  offer.saves = ListSaves(FromUtf8(std::string(REXCVAR_GET(crash_window_saves))));
  return offer;
}

// -- the .zip -------------------------------------------------------------------
// "Stored" entries (no compression), CRC-32, one central directory: every
// unzip program and file manager opens it (same as the launcher's report).
uint32_t Crc32(const std::string& data) {
  static uint32_t table[256];
  static bool made = false;
  if (!made) {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      table[i] = c;
    }
    made = true;
  }
  uint32_t crc = 0xFFFFFFFFu;
  for (unsigned char b : data) crc = table[(crc ^ b) & 0xFF] ^ (crc >> 8);
  return crc ^ 0xFFFFFFFFu;
}

class Zip {
 public:
  explicit Zip(const fs::path& path) : out_(path, std::ios::binary | std::ios::trunc) {
    const std::time_t now = std::time(nullptr);
    std::tm t{};
#if defined(_WIN32)
    localtime_s(&t, &now);
#else
    localtime_r(&now, &t);
#endif
    dos_time_ = uint16_t(t.tm_hour << 11 | t.tm_min << 5 | t.tm_sec / 2);
    dos_date_ = uint16_t((t.tm_year - 80) << 9 | (t.tm_mon + 1) << 5 | t.tm_mday);
  }
  bool ok() const { return bool(out_); }

  void Add(const std::string& name, const std::string& data) {
    Entry e{name, Crc32(data), uint32_t(data.size()), uint32_t(out_.tellp())};
    Header(0x04034b50, e, false);
    out_.write(data.data(), std::streamsize(data.size()));
    entries_.push_back(std::move(e));
  }

  bool Finish() {
    const uint32_t start = uint32_t(out_.tellp());
    for (const Entry& e : entries_) Header(0x02014b50, e, true);
    const uint32_t size = uint32_t(out_.tellp()) - start;
    U32(0x06054b50);
    U16(0), U16(0), U16(uint16_t(entries_.size())), U16(uint16_t(entries_.size()));
    U32(size), U32(start), U16(0);
    out_.flush();
    return bool(out_);
  }

 private:
  struct Entry {
    std::string name;
    uint32_t crc, size, offset;
  };
  void U16(uint16_t v) { char b[2] = {char(v), char(v >> 8)}; out_.write(b, 2); }
  void U32(uint32_t v) { U16(uint16_t(v)), U16(uint16_t(v >> 16)); }
  void Header(uint32_t magic, const Entry& e, bool central) {
    U32(magic);
    if (central) U16(20);           // made by
    U16(20), U16(0x0800), U16(0);   // version needed, flags (bit 11 = UTF-8 names), stored
    U16(dos_time_), U16(dos_date_);
    U32(e.crc), U32(e.size), U32(e.size);
    U16(uint16_t(e.name.size())), U16(0);  // name length, extra
    if (central) {
      U16(0), U16(0), U16(0), U32(0), U32(e.offset);  // comment, disk, attributes, offset
    }
    out_.write(e.name.data(), std::streamsize(e.name.size()));
  }
  std::ofstream out_;
  std::vector<Entry> entries_;
  uint16_t dos_time_ = 0, dos_date_ = 0;
};

// What the player ticked.
struct Choices {
  bool log = true;
  bool recordings = true;
  bool settings = true;
  bool save = false;
  int save_index = 0;
  bool photos = false;
  char words[2048] = {};  // "What were you doing?"
};

bool BuildZip(const Offer& offer, const Choices& c, const fs::path& path, std::string* error,
              uint64_t* bytes) {
  Zip zip(path);
  if (!zip.ok()) {
    *error = "Couldn't write " + Utf8(path) + " (is the folder writable?)";
    return false;
  }
  std::string text;
  std::string readme =
      "Crash report from Mind over Recomp (an unofficial PC port of Crash: Mind over Mutant).\n"
      "Attach this file to a bug report: "
      "https://github.com/Maxilure/MindOver-Recomp/issues/new?template=bug_report.yml\n\n"
      "Inside:\n";
  auto add_text = [&](const std::string& name, const fs::path& file) {
    if (!file.empty() && ReadFile(file, &text)) {
      zip.Add(name, Scrub(Shorten(std::move(text))));
      readme += "  " + name + "\n";
    }
  };
  auto add_raw = [&](const std::string& name, const fs::path& file) {
    if (!file.empty() && ReadFile(file, &text)) {
      zip.Add(name, text);
      readme += "  " + name + "\n";
    }
  };
  add_text(Utf8(offer.report.filename()), offer.report);
  if (c.log) add_text("logs/" + Utf8(offer.log.filename()), offer.log);
  if (c.recordings) {
    for (const fs::path& f : offer.recordings) add_text("logs/" + Utf8(f.filename()), f);
  }
  if (c.settings) {
    add_text("settings/settings.toml", offer.settings);
    add_text("settings/controls.toml", offer.controls);
  }
  if (c.save && c.save_index >= 0 && c.save_index < int(offer.saves.size())) {
    const SaveChoice& s = offer.saves[size_t(c.save_index)];
    add_raw("saves/" + Utf8(s.file.filename()), s.file);
    readme += "    (" + s.label + ")\n";
  }
  if (c.photos) {
    for (const fs::path& f : offer.photos) add_raw("photos/" + Utf8(f.filename()), f);
  }
  if (c.words[0]) {
    zip.Add("what-happened.txt", std::string(c.words) + "\n");
    readme += "  what-happened.txt\n";
  }
  zip.Add("README.txt", readme);
  if (!zip.Finish()) {
    *error = "Couldn't finish writing " + Utf8(path) + " (disk full?)";
    return false;
  }
  *bytes = SizeOf(path);
  return true;
}

// The default name + folder in the save dialog: Downloads (where a browser
// looks first when attaching a file), else the home folder.
fs::path SuggestedZip() {
  const std::time_t now = std::time(nullptr);
  std::tm t{};
#if defined(_WIN32)
  localtime_s(&t, &now);
#else
  localtime_r(&now, &t);
#endif
  char name[64];
  std::strftime(name, sizeof(name), "crash-report-%Y-%m-%d_%H%M.zip", &t);
  fs::path folder;
  if (const char* d = SDL_GetUserFolder(SDL_FOLDER_DOWNLOADS)) folder = FromUtf8(d);
  else if (const char* h = SDL_GetUserFolder(SDL_FOLDER_HOME)) folder = FromUtf8(h);
  return folder / name;
}

// The system's file manager on a folder.
void ShowInFolder(const fs::path& file) {
#if defined(_WIN32)
  const std::wstring args = L"/select,\"" + file.wstring() + L"\"";
  ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
#else
  SDL_OpenURL(("file://" + Utf8(file.parent_path())).c_str());
#endif
}

// =============================================================================
// 3. THE WINDOW
// =============================================================================

// The answer of the save dialog, which SDL may hand over on another thread.
std::mutex g_dialog_lock;
std::optional<std::string> g_dialog_answer;  // set = answered; "" = cancelled
bool g_dialog_open = false;

void SDLCALL OnDialog(void*, const char* const* files, int) {
  std::lock_guard lock(g_dialog_lock);
  if (!files) {
    // An error (no portal, no zenity): say so in the window.
    g_dialog_answer = std::string("\x01") + SDL_GetError();
  } else {
    g_dialog_answer = files[0] ? std::string(files[0]) : std::string();
  }
}

#if defined(CRASHMOM_CRASH_WINDOW_UI)

const ImVec4 kOrange{0.96f, 0.55f, 0.13f, 1.00f};
const ImVec4 kMuted{0.62f, 0.64f, 0.70f, 1.00f};
const ImVec4 kGood{0.45f, 0.82f, 0.45f, 1.00f};
const ImVec4 kBad{1.00f, 0.42f, 0.38f, 1.00f};

// The launcher's look (launcher/ui_look.cpp): dark, Crash's orange.
void ApplyStyle(float scale) {
  ImGui::StyleColorsDark();
  ImGuiStyle& style = ImGui::GetStyle();
  style.FontSizeBase = 17.0f;
  style.WindowPadding = {28, 24};
  style.FramePadding = {12, 7};
  style.ItemSpacing = {10, 9};
  style.FrameRounding = 6;
  style.PopupRounding = 8;
  style.GrabRounding = 6;
  style.WindowBorderSize = 0;
  ImVec4* c = style.Colors;
  c[ImGuiCol_WindowBg] = {0.09f, 0.09f, 0.11f, 1.0f};
  c[ImGuiCol_PopupBg] = {0.13f, 0.13f, 0.16f, 1.0f};
  c[ImGuiCol_FrameBg] = {0.17f, 0.17f, 0.21f, 1.0f};
  c[ImGuiCol_FrameBgHovered] = {0.22f, 0.22f, 0.27f, 1.0f};
  c[ImGuiCol_FrameBgActive] = {0.25f, 0.25f, 0.31f, 1.0f};
  c[ImGuiCol_Button] = {0.20f, 0.20f, 0.25f, 1.0f};
  c[ImGuiCol_ButtonHovered] = {0.27f, 0.27f, 0.33f, 1.0f};
  c[ImGuiCol_ButtonActive] = {0.32f, 0.32f, 0.39f, 1.0f};
  c[ImGuiCol_Header] = {0.96f, 0.55f, 0.13f, 0.22f};
  c[ImGuiCol_HeaderHovered] = {0.96f, 0.55f, 0.13f, 0.32f};
  c[ImGuiCol_HeaderActive] = {0.96f, 0.55f, 0.13f, 0.45f};
  c[ImGuiCol_CheckMark] = kOrange;
  c[ImGuiCol_NavCursor] = kOrange;
  c[ImGuiCol_TextSelectedBg] = {0.96f, 0.55f, 0.13f, 0.35f};
  style.ScaleAllSizes(scale);
  style.FontScaleDpi = scale;
}

// A sans font of the system (the same list as ui/imgui_fonts.cpp), regular +
// bold; ImGui's pixel font if none.
void LoadFonts(ImFont** regular, ImFont** bold) {
  ImGuiIO& io = ImGui::GetIO();
  std::vector<std::pair<fs::path, fs::path>> candidates;
#if defined(_WIN32)
  const char* windir = std::getenv("WINDIR");
  const fs::path f = fs::path(windir ? windir : "C:\\Windows") / "Fonts";
  candidates = {{f / "segoeui.ttf", f / "segoeuib.ttf"}, {f / "arial.ttf", f / "arialbd.ttf"}};
#else
  candidates = {
      {"/usr/share/fonts/noto/NotoSans-Regular.ttf", "/usr/share/fonts/noto/NotoSans-Bold.ttf"},
      {"/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf", "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf"},
      {"/usr/share/fonts/google-noto/NotoSans-Regular.ttf", "/usr/share/fonts/google-noto/NotoSans-Bold.ttf"},
      {"/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf"},
      {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"},
      {"/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf"},
  };
#endif
  std::error_code ec;
  *regular = *bold = nullptr;
  for (const auto& [r, b] : candidates) {
    if (!fs::exists(r, ec)) continue;
    *regular = io.Fonts->AddFontFromFileTTF(Utf8(r).c_str(), 17.0f);
    if (fs::exists(b, ec)) *bold = io.Fonts->AddFontFromFileTTF(Utf8(b).c_str(), 17.0f);
    break;
  }
  if (!*regular) *regular = io.Fonts->AddFontDefault();
  if (!*bold) *bold = *regular;
}

bool AccentButton(const char* label, ImVec2 size = {0, 0}) {
  ImGui::PushStyleColor(ImGuiCol_Button, kOrange);
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4{1.00f, 0.65f, 0.25f, 1.00f});
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4{0.85f, 0.45f, 0.08f, 1.00f});
  ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{0.08f, 0.06f, 0.04f, 1.00f});
  const bool pressed = ImGui::Button(label, size);
  ImGui::PopStyleColor(4);
  return pressed;
}

// A checkbox + a grey note on the same line.
void Tick(const char* label, bool* value, const std::string& note) {
  ImGui::Checkbox(label, value);
  if (!note.empty()) {
    ImGui::SameLine();
    ImGui::TextColored(kMuted, "%s", note.c_str());
  }
}

int RunWindow() {
  const Offer offer = Gather();
  Choices choices;

  // Test: the .zip with everything in it, no window (tests can't click).
  if (const std::string test = REXCVAR_GET(crash_window_test_zip); !test.empty()) {
    choices.save = choices.photos = true;
    std::snprintf(choices.words, sizeof(choices.words), "test: written by --crash_window_test_zip");
    std::string error;
    uint64_t bytes = 0;
    const bool ok = BuildZip(offer, choices, FromUtf8(test), &error, &bytes);
    std::fprintf(stderr, "crash window: test zip %s (%llu bytes) %s\n", ok ? "written" : "FAILED",
                 (unsigned long long)bytes, error.c_str());
    return ok ? 0 : 1;
  }

  if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
    std::fprintf(stderr, "crash window: SDL video: %s\n", SDL_GetError());
    return 1;
  }
  const float scale = std::max(1.0f, SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay()));
  SDL_Window* window = SDL_CreateWindow("Mind over Recomp: the game has crashed", int(640 * scale),
                                        int(600 * scale),
                                        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
  SDL_GPUDevice* gpu = window ? SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL |
                                                         SDL_GPU_SHADERFORMAT_METALLIB,
                                                     false, nullptr)
                               : nullptr;
  if (!gpu || !SDL_ClaimWindowForGPUDevice(gpu, window)) {
    // No window at all: at least the system's message box with the file's name.
    std::fprintf(stderr, "crash window: no window (%s): message box instead\n", SDL_GetError());
    if (gpu) SDL_DestroyGPUDevice(gpu);
    if (window) SDL_DestroyWindow(window);
    const std::string text = "Crash: Mind over Mutant (Mind over Recomp) has crashed. We're sorry.\n\n"
                             "A crash report was written to:\n" + Utf8(offer.report) +
                             "\n\nAttach it to a bug report on GitHub.";
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "The game has crashed", text.c_str(), nullptr);
    return 0;
  }
  SDL_SetWindowMinimumSize(window, int(520 * scale), int(460 * scale));
  // Present without waiting for vsync when the system can (mailbox, else
  // immediate): the window only redraws on input, and on Wayland a window that
  // isn't on screen (another workspace) never gets its "draw now" signal, so
  // a vsync'ed present could wait forever. Frames are taken with the
  // NON-waiting SDL_AcquireGPUSwapchainTexture below for the same reason.
  for (SDL_GPUPresentMode mode : {SDL_GPU_PRESENTMODE_MAILBOX, SDL_GPU_PRESENTMODE_IMMEDIATE}) {
    if (SDL_WindowSupportsGPUPresentMode(gpu, window, mode) &&
        SDL_SetGPUSwapchainParameters(gpu, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, mode)) {
      break;
    }
  }

  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
  ApplyStyle(scale);
  ImFont* regular = nullptr;
  ImFont* bold = nullptr;
  LoadFonts(&regular, &bold);
  const std::string screenshot = REXCVAR_GET(crash_window_screenshot);
  // A test picture (--crash_window_screenshot) is drawn into a texture of our
  // own (a swapchain picture can't be read back), so ImGui draws in that
  // texture's format then.
  constexpr SDL_GPUTextureFormat kShotFormat = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
  ImGui_ImplSDL3_InitForSDLGPU(window);
  ImGui_ImplSDLGPU3_InitInfo init{};
  init.Device = gpu;
  init.ColorTargetFormat = screenshot.empty() ? SDL_GetGPUSwapchainTextureFormat(gpu, window) : kShotFormat;
  init.MSAASamples = SDL_GPU_SAMPLECOUNT_1;
  ImGui_ImplSDLGPU3_Init(&init);

  // State after "Save as .zip...".
  fs::path saved;           // the .zip written
  uint64_t saved_bytes = 0;
  std::string problem;      // red line: why nothing was written

  int frames = 0;
  bool running = true;
  while (running) {
    SDL_Event event;
    // Idle: wait for input instead of drawing 60 frames a second.
    const bool waiting = g_dialog_open;
    if (screenshot.empty() && SDL_WaitEventTimeout(&event, waiting ? 100 : 500)) {
      do {
        ImGui_ImplSDL3_ProcessEvent(&event);
        if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) running = false;
      } while (SDL_PollEvent(&event));
    } else {
      while (SDL_PollEvent(&event)) {
        ImGui_ImplSDL3_ProcessEvent(&event);
        if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) running = false;
      }
    }

    // The save dialog answered: write the .zip there.
    {
      std::lock_guard lock(g_dialog_lock);
      if (g_dialog_answer) {
        g_dialog_open = false;
        std::string answer = *g_dialog_answer;
        g_dialog_answer.reset();
        if (!answer.empty() && answer[0] == '\x01') {
          problem = "The system's save dialog didn't open (" + answer.substr(1) + ").";
        } else if (!answer.empty()) {
          fs::path path = FromUtf8(answer);
          if (path.extension() != ".zip") path += ".zip";
          problem.clear();
          if (BuildZip(offer, choices, path, &problem, &saved_bytes)) saved = path;
          else saved.clear();
        }
      }
    }

    ImGui_ImplSDLGPU3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("crash", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);

    ImGui::PushFont(bold, 26.0f);
    ImGui::TextColored(kOrange, "The game has crashed");
    ImGui::PopFont();
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted("We're sorry. Crash: Mind over Mutant stopped unexpectedly.");
    ImGui::TextColored(kMuted,
                       "If you'd like to help fix it, pack what happened into a .zip file and attach it to a bug "
                       "report. Pick what goes in; nothing is sent anywhere by itself.");
    ImGui::PopTextWrapPos();
    ImGui::Spacing();

    ImGui::BeginDisabled(true);
    bool always = true;
    Tick("Crash details", &always, offer.report.empty() ? std::string() : Utf8(offer.report.filename()));
    ImGui::EndDisabled();
    if (!offer.log.empty()) {
      Tick("This session's game log", &choices.log, Megabytes(SizeOf(offer.log)));
    }
    if (!offer.recordings.empty()) {
      uint64_t size = 0;
      for (const fs::path& f : offer.recordings) size += SizeOf(f);
      Tick("Button presses of this session", &choices.recordings, "(lets us replay it) " + Megabytes(size));
    }
    if (!offer.settings.empty() || !offer.controls.empty()) {
      Tick("Your settings", &choices.settings, "settings.toml, controls.toml");
    }
    if (!offer.saves.empty()) {
      Tick("A save", &choices.save, "(the spot where it happened helps most)");
      ImGui::BeginDisabled(!choices.save);
      ImGui::Indent(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x);
      ImGui::SetNextItemWidth(-1);
      const SaveChoice& current = offer.saves[size_t(std::clamp(choices.save_index, 0, int(offer.saves.size()) - 1))];
      if (ImGui::BeginCombo("##save", current.label.c_str())) {
        for (int i = 0; i < int(offer.saves.size()); ++i) {
          if (ImGui::Selectable(offer.saves[size_t(i)].label.c_str(), i == choices.save_index)) {
            choices.save_index = i;
          }
        }
        ImGui::EndCombo();
      }
      ImGui::TextColored(kMuted, "Most recently played first.");
      ImGui::Unindent(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x);
      ImGui::EndDisabled();
    }
    if (!offer.photos.empty()) {
      uint64_t size = 0;
      for (const fs::path& f : offer.photos) size += SizeOf(f);
      Tick("Photos taken this session", &choices.photos,
           std::to_string(offer.photos.size()) + " (" + Megabytes(size) + ")");
    }
    ImGui::Spacing();
    ImGui::TextUnformatted("What were you doing when it crashed? (optional)");
    ImGui::InputTextMultiline("##words", choices.words, sizeof(choices.words),
                              {-1, ImGui::GetTextLineHeight() * 3.5f});
    ImGui::Spacing();

    ImGui::BeginDisabled(g_dialog_open);
    if (AccentButton("Save as .zip...")) {
      problem.clear();
      static const SDL_DialogFileFilter kZip[] = {{"Zip file", "zip"}};
      static std::string suggested;
      suggested = Utf8(SuggestedZip());
      g_dialog_open = true;
      SDL_ShowSaveFileDialog(OnDialog, nullptr, window, kZip, 1, suggested.c_str());
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Close")) running = false;
    if (g_dialog_open) {
      ImGui::SameLine();
      ImGui::TextColored(kMuted, "Choosing where to save...");
    }

    if (!problem.empty()) {
      ImGui::PushTextWrapPos(0);
      ImGui::TextColored(kBad, "%s", problem.c_str());
      ImGui::PopTextWrapPos();
    }
    if (!saved.empty()) {
      ImGui::Spacing();
      ImGui::PushTextWrapPos(0);
      ImGui::TextColored(kGood, "Saved: %s (%s)", Utf8(saved).c_str(), Megabytes(saved_bytes).c_str());
      if (saved_bytes > (25ull << 20)) {
        ImGui::TextColored(kBad, "That's over GitHub's 25 MB limit for attachments: leave the photos out.");
      }
      ImGui::PopTextWrapPos();
      if (ImGui::Button("Show in folder")) ShowInFolder(saved);
      ImGui::SameLine();
      if (ImGui::Button("Report on GitHub")) {
        SDL_OpenURL((std::string("https://github.com/Maxilure/MindOver-Recomp/issues/new?template=bug_report.yml"
                                 "&version=") + build_version::Version()).c_str());
      }
      ImGui::SameLine();
      ImGui::TextColored(kMuted, "then drag the .zip into the form");
    }
    ImGui::End();

    ImGui::Render();
    ImDrawData* draw = ImGui::GetDrawData();
    if (draw->DisplaySize.x > 0 && draw->DisplaySize.y > 0) {
      SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(gpu);
      SDL_GPUTexture* target = nullptr;
      Uint32 width = 0, height = 0;
      SDL_GPUTexture* shot = nullptr;
      if (screenshot.empty()) {
        SDL_AcquireGPUSwapchainTexture(commands, window, &target, &width, &height);  // null = not now
      } else {
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(window, &w, &h);
        width = Uint32(w), height = Uint32(h);
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = kShotFormat;
        info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        info.width = width, info.height = height;
        info.layer_count_or_depth = 1, info.num_levels = 1;
        target = shot = SDL_CreateGPUTexture(gpu, &info);
      }
      if (target) {
        ImGui_ImplSDLGPU3_PrepareDrawData(draw, commands);  // uploads the vertices
        SDL_GPUColorTargetInfo color{};
        color.texture = target;
        color.clear_color = SDL_FColor{0.09f, 0.09f, 0.11f, 1.0f};
        color.load_op = SDL_GPU_LOADOP_CLEAR;
        color.store_op = SDL_GPU_STOREOP_STORE;
        SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(commands, &color, 1, nullptr);
        ImGui_ImplSDLGPU3_RenderDrawData(draw, commands, pass);
        SDL_EndGPURenderPass(pass);
      }
      // Test picture: a few frames in (fonts uploaded), read it back, close.
      SDL_GPUTransferBuffer* readback = nullptr;
      if (shot && ++frames == 6) {
        SDL_GPUTransferBufferCreateInfo tb{};
        tb.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        tb.size = width * height * 4;
        readback = SDL_CreateGPUTransferBuffer(gpu, &tb);
        SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands);
        SDL_GPUTextureRegion from{};
        from.texture = shot, from.w = width, from.h = height, from.d = 1;
        SDL_GPUTextureTransferInfo to{};
        to.transfer_buffer = readback;
        SDL_DownloadFromGPUTexture(copy, &from, &to);
        SDL_EndGPUCopyPass(copy);
      }
      SDL_SubmitGPUCommandBuffer(commands);
      if (readback) {
        SDL_WaitForGPUIdle(gpu);
        if (const auto* pixels = static_cast<const uint8_t*>(SDL_MapGPUTransferBuffer(gpu, readback, false))) {
          WritePng(FromUtf8(screenshot), pixels, width, height, size_t(width) * 4);
          SDL_UnmapGPUTransferBuffer(gpu, readback);
        }
        SDL_ReleaseGPUTransferBuffer(gpu, readback);
        running = false;
      }
      if (shot) SDL_ReleaseGPUTexture(gpu, shot);
    }
  }

  SDL_WaitForGPUIdle(gpu);
  ImGui_ImplSDL3_Shutdown();
  ImGui_ImplSDLGPU3_Shutdown();
  ImGui::DestroyContext();
  SDL_ReleaseWindowFromGPUDevice(gpu, window);
  SDL_DestroyGPUDevice(gpu);
  SDL_DestroyWindow(window);
  return 0;
}

#else  // no ImGui backends in this build: the system message box only

int RunWindow() {
  const Offer offer = Gather();
  const std::string text = "Crash: Mind over Mutant (Mind over Recomp) has crashed. We're sorry.\n\n"
                           "A crash report was written to:\n" + Utf8(offer.report) +
                           "\n\nAttach it (and the game log next to it) to a bug report on GitHub.";
  SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "The game has crashed", text.c_str(), nullptr);
  return 0;
}

#endif

}  // namespace

void RunIfAsked() {
  if (std::string(REXCVAR_GET(crash_window)).empty()) return;
  const int code = RunWindow();
  std::fflush(nullptr);
  std::_Exit(code);  // the game itself was never set up: nothing to shut down
}

}  // namespace crash_window
