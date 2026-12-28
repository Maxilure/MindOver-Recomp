// =============================================================================
// debug_console.cpp -- the debug console's socket, commands and expressions
// =============================================================================
//
// See debug_console.h for what it is and the command list. Layout:
//   1. guest memory reads/writes, every address checked readable first
//   2. address expressions (Parser)
//   3. the commands (Run), one reply text each
//   4. the socket thread (Linux): one thread per connection, so a long
//      `wait` doesn't block another client
// =============================================================================

#include "debug_console.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__unix__)
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/memory.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/ui_event.h>

#include "cheats/cheats.h"
#include "debug/objective_list.h"
#include "debug/guest_stack.h"
#include "guest_memory.h"
#include "debug/host_symbols.h"
#include "debug/slow_load_sampler.h"
#include "debug/write_watchpoints.h"
#include "debug/xbox_calls.h"
#include "debug/memory_survey.h"
#include "system/game_memory.h"
#include "fixed_step.h"
#include "data/fight_tree.h"
namespace tree_probe { std::string Command(const std::vector<std::string_view>& w); }
#include "pddi/intercept.h"
#include "debug_input_script.h"
#include "input_record.h"
#include "input/prompt_icons.h"
#include "native/ab_capture.h"
#include "native/gpu_frame_listing.h"
#include "debug/performance_report.h"
#include "native/gpu_profiler.h"
#include "players/more_players.h"
#include "net/session_start.h"
#include "saves/save_files.h"
#include "net/state_sync.h"
#include "net/orb_sync.h"
#include "net/world_sync.h"
#include "net/steam_api.h"  // console `steam`

REXCVAR_DEFINE_STRING(debug_console, "", "CrashMoM",
                      "Debug: a Unix socket at this path answers questions about the running game "
                      "(memory, players, front end state, waits; client: tools/mom.py)");

namespace debug_console {
namespace {

using Clock = std::chrono::steady_clock;
const Clock::time_point g_start = Clock::now();

// The front end's state while a level is played with no menu up
// (GameRunning, a child of InGame 486 in Frontend.bfig).
constexpr int32_t kGameRunning = 489;
// uber +52 = the front end; its +144 = the level's fade-in timer (1 -> 0).
constexpr uint32_t kFrontEnd = 52;
constexpr uint32_t kFadeIn = 144;

// From Start(): for `fkey`.
UiPoster g_post;
rex::ui::Window* g_window = nullptr;

// An error inside a command: its text becomes the "@end error <text>" line.
struct Error {
  std::string what;
};

// -----------------------------------------------------------------------------
// 1. Guest memory
// -----------------------------------------------------------------------------

// Is [address, address + size) committed guest memory? The shared check
// (guest_memory.cpp: reserved-only pages crash Windows, GitHub issue #25).
bool Readable(uint32_t address, uint32_t size) { return guest_memory::Readable(address, size); }

uint8_t* Guest(uint32_t address, uint32_t size) {
  if (!Readable(address, size)) {
    throw Error{fmt::format("0x{:08X} isn't readable guest memory", address)};
  }
  return rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(address);
}

// Big-endian, like everything the game stores.
uint32_t ReadBE(uint32_t address, int bytes) {
  const uint8_t* p = Guest(address, bytes);
  uint32_t v = 0;
  for (int i = 0; i < bytes; ++i) v = v << 8 | p[i];
  return v;
}
float ReadF32(uint32_t address) {
  const uint32_t bits = ReadBE(address, 4);
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}
void WriteBE(uint32_t address, int bytes, uint32_t v) {
  uint8_t* p = Guest(address, bytes);
  for (int i = bytes - 1; i >= 0; --i, v >>= 8) p[i] = uint8_t(v);
}

// -----------------------------------------------------------------------------
// 2. Address expressions (grammar in debug_console.h)
// -----------------------------------------------------------------------------

class Parser {
 public:
  explicit Parser(std::string_view text) : s_(text) {}

  uint32_t Parse() {
    const uint32_t v = Sum();
    Skip();
    if (i_ != s_.size()) Fail("unexpected text");
    return v;
  }

 private:
  [[noreturn]] void Fail(const char* why) {
    throw Error{fmt::format("expression \"{}\": {} at column {}", s_, why, i_ + 1)};
  }
  void Skip() {
    while (i_ < s_.size() && s_[i_] == ' ') ++i_;
  }
  bool Eat(char c) {
    Skip();
    if (i_ < s_.size() && s_[i_] == c) {
      ++i_;
      return true;
    }
    return false;
  }
  uint32_t Sum() {
    uint32_t v = Product();
    for (;;) {
      if (Eat('+')) v += Product();
      else if (Eat('-')) v -= Product();
      else return v;
    }
  }
  uint32_t Product() {
    uint32_t v = Atom();
    while (Eat('*')) v *= Atom();
    return v;
  }
  uint32_t Atom() {
    if (Eat('(')) {
      const uint32_t v = Sum();
      if (!Eat(')')) Fail("missing )");
      return v;
    }
    if (Eat('[')) {  // pointer chase: the word at that address
      const uint32_t address = Sum();
      if (!Eat(']')) Fail("missing ]");
      return ReadBE(address, 4);
    }
    Skip();
    const size_t start = i_;
    while (i_ < s_.size() && (std::isalnum(uint8_t(s_[i_])) || s_[i_] == '_')) ++i_;
    const std::string_view word = s_.substr(start, i_ - start);
    if (word.empty()) Fail("expected a number, a name, ( or [");
    if (std::isdigit(uint8_t(word[0]))) {
      uint32_t v = 0;
      const bool hex = word.size() > 2 && word[0] == '0' && (word[1] == 'x' || word[1] == 'X');
      const auto digits = hex ? word.substr(2) : word;
      const auto r = std::from_chars(digits.data(), digits.data() + digits.size(), v, hex ? 16 : 10);
      if (r.ec != std::errc() || r.ptr != digits.data() + digits.size()) Fail("bad number");
      return v;
    }
    if (word == "uber") return ReadBE(0x8259B190, 4);  // the game's central object
    if (word == "game") return 0x825B0008;              // the game object (sub_82270608)
    if (word.size() == 2 && (word[0] == 'p' || word[0] == 't') && word[1] >= '1' && word[1] <= '4') {
      const int p = word[1] - '1';
      return word[0] == 'p' ? more_players::CharacterOfPlayer(p) : more_players::TitanOfPlayer(p);
    }
    Fail("unknown name (uber, game, p1-p4, t1-t4)");
  }

  std::string_view s_;
  size_t i_ = 0;
};

uint32_t Eval(std::string_view text) { return Parser(text).Parse(); }

// -----------------------------------------------------------------------------
// 3. Commands
// -----------------------------------------------------------------------------

std::vector<std::string_view> Words(std::string_view line) {
  std::vector<std::string_view> words;
  while (!line.empty()) {
    const size_t start = line.find_first_not_of(' ');
    if (start == std::string_view::npos) break;
    line.remove_prefix(start);
    const size_t end = std::min(line.find(' '), line.size());
    words.push_back(line.substr(0, end));
    line.remove_prefix(end);
  }
  return words;
}

int64_t Number(std::string_view word, const char* what) {
  int64_t v = 0;
  const auto r = std::from_chars(word.data(), word.data() + word.size(), v);
  if (r.ec != std::errc() || r.ptr != word.data() + word.size()) {
    throw Error{fmt::format("{}: \"{}\" isn't a number", what, word)};
  }
  return v;
}

int64_t UptimeMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - g_start).count();
}

// Polls `done` every 20 ms until it returns a text (the reply) or the time
// runs out.
std::string WaitFor(int64_t timeout_ms, const std::function<std::optional<std::string>()>& done) {
  const auto end = Clock::now() + std::chrono::milliseconds(timeout_ms);
  for (;;) {
    if (auto reply = done()) return *reply;
    if (Clock::now() >= end) throw Error{fmt::format("timed out after {} ms", timeout_ms)};
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

std::string FrontEndText() {
  const auto fe = fight_tree::CurrentFrontEnd();
  return fmt::format("front end: state {}, last exit {} -> {}, {} exits so far", fe.state,
                     fe.last_from, fe.last_exit, fe.exits);
}

// One value of `type` at `address`, as text.
std::string Format(std::string_view type, uint32_t address) {
  if (type == "u8") return fmt::format("{}", ReadBE(address, 1));
  if (type == "u16") return fmt::format("{}", ReadBE(address, 2));
  if (type == "u32") {
    const uint32_t v = ReadBE(address, 4);
    return fmt::format("0x{:08X} ({})", v, v);
  }
  if (type == "s32") return fmt::format("{}", int32_t(ReadBE(address, 4)));
  if (type == "f32") return fmt::format("{:g}", ReadF32(address));
  if (type == "vec3") {
    return fmt::format("({:.3f}, {:.3f}, {:.3f})", ReadF32(address), ReadF32(address + 4),
                       ReadF32(address + 8));
  }
  throw Error{fmt::format("unknown type \"{}\"", type)};
}

uint32_t TypeSize(std::string_view type) {
  if (type == "u8") return 1;
  if (type == "u16") return 2;
  if (type == "vec3") return 12;
  return 4;
}

std::string Read(const std::vector<std::string_view>& w) {
  if (w.size() < 2) throw Error{"read <expr> [type] [count]"};
  const uint32_t address = Eval(w[1]);
  const std::string_view type = w.size() > 2 ? w[2] : "u32";
  const int64_t count = w.size() > 3 ? std::clamp<int64_t>(Number(w[3], "count"), 1, 65536) : 1;
  std::string out;
  if (type == "str" || type == "wstr") {  // up to the first 0 (or `count` letters, default 256)
    const int unit = type == "str" ? 1 : 2;
    const int64_t max = w.size() > 3 ? count : 256;
    std::string text;
    for (int64_t i = 0; i < max; ++i) {
      const uint32_t c = ReadBE(address + uint32_t(i * unit), unit);
      if (!c) break;
      text += c < 0x80 && std::isprint(int(c)) ? char(c) : '?';
    }
    return fmt::format("0x{:08X}: \"{}\"\n", address, text);
  }
  if (type == "bytes") {  // a hex dump, 16 per line
    for (int64_t i = 0; i < count; i += 16) {
      out += fmt::format("0x{:08X}:", address + uint32_t(i));
      for (int64_t j = i; j < std::min<int64_t>(count, i + 16); ++j) {
        out += fmt::format(" {:02X}", ReadBE(address + uint32_t(j), 1));
      }
      out += '\n';
    }
    return out;
  }
  const uint32_t size = TypeSize(type);
  for (int64_t i = 0; i < count; ++i) {
    const uint32_t a = address + uint32_t(i) * size;
    out += fmt::format("0x{:08X} (+{}): {}\n", a, uint32_t(i) * size, Format(type, a));
  }
  return out;
}

std::string Write(const std::vector<std::string_view>& w) {
  if (w.size() != 4) throw Error{"write <expr> <type> <value>"};
  const uint32_t address = Eval(w[1]);
  const std::string_view type = w[2];
  const std::string value(w[3]);
  if (type == "f32") {
    const float f = std::strtof(value.c_str(), nullptr);
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    WriteBE(address, 4, bits);
  } else if (type == "u8" || type == "u16" || type == "u32") {
    WriteBE(address, int(TypeSize(type)), Eval(value));
  } else {
    throw Error{"write types: u8 u16 u32 f32"};
  }
  REXLOG_INFO("Debug console: wrote {} {} at 0x{:08X}", type, value, address);
  return fmt::format("0x{:08X} = {}\n", address, Format(type, address));
}

std::string Players() {
  const cheats::Snapshot snap = cheats::GetSnapshot();
  std::string out;
  for (int p = 0; p < cheats::kPlayers; ++p) {
    const uint32_t actor = more_players::CharacterOfPlayer(p);
    const uint32_t titan = more_players::TitanOfPlayer(p);
    if (!actor && !titan && !snap.players[p].present) continue;
    const cheats::PlayerInfo& i = snap.players[p];
    out += fmt::format("p{}: {}, {}{}, level {}/{}, health {:.1f}/{:.1f}, mojo {}, actor 0x{:08X}, titan 0x{:08X}",
                       p + 1, i.present ? "in play" : "not joined", i.name, i.mask ? " (mask)" : "",
                       i.level, i.max_level, i.hitpoints, i.max_hitpoints, i.mojo, actor, titan);
    // Position: the actor's world matrix (actor +44), row 3 (+48).
    const uint32_t body = titan ? titan : actor;
    if (body && Readable(body + 44, 4)) {
      const uint32_t matrix = ReadBE(body + 44, 4);
      if (Readable(matrix + 48, 12)) out += ", at " + Format("vec3", matrix + 48);
    }
    out += '\n';
  }
  return out.empty() ? "no players (not in a level?)\n" : out;
}

std::string State() {
  const cheats::Snapshot snap = cheats::GetSnapshot();
  return fmt::format(
      "uptime: {} ms\nin level: {}{}\n{}\nlocal players (setting): {}\ncheats: speed {:.2f}, frozen {}, god {}, "
      "no AI {}, HUD {}\n",
      UptimeMs(), more_players::InPlay(), more_players::Loading() ? " (loading screen up)" : "",
      FrontEndText(), more_players::LocalPlayerCount(),
      cheats::GameSpeed(), cheats::Frozen(), cheats::GodMode(), cheats::NoAi(),
      cheats::HudHidden() ? "hidden" : "shown");
}

bool Compare(double a, std::string_view op, double b) {
  if (op == "==") return a == b;
  if (op == "!=") return a != b;
  if (op == "<") return a < b;
  if (op == "<=") return a <= b;
  if (op == ">") return a > b;
  if (op == ">=") return a >= b;
  throw Error{fmt::format("unknown comparison \"{}\"", op)};
}

std::string Wait(const std::vector<std::string_view>& w) {
  if (w.size() < 2) throw Error{"wait ms|state|exit|level|<expr> ..."};
  const auto timeout = [&](size_t index) {
    return w.size() > index ? Number(w[index], "timeout") : int64_t(30000);
  };
  if (w[1] == "ms" && w.size() == 3) {
    std::this_thread::sleep_for(std::chrono::milliseconds(Number(w[2], "ms")));
    return "";
  }
  if (w[1] == "state" && w.size() >= 3) {
    const int64_t state = Number(w[2], "state");
    return WaitFor(timeout(3), [&]() -> std::optional<std::string> {
      if (fight_tree::CurrentFrontEnd().state != state) return std::nullopt;
      return FrontEndText() + "\n";
    });
  }
  if (w[1] == "who") {  // until the write watch catches a NEW write
    const uint64_t before = write_watchpoints::TotalHits();
    return WaitFor(timeout(2), [&]() -> std::optional<std::string> {
      const uint64_t now = write_watchpoints::TotalHits();
      if (now == before) return std::nullopt;
      return fmt::format("{} new write(s) (`who` lists them)\n", now - before);
    });
  }
  if (w[1] == "profile") {  // until a `profile` run has written its report
    return WaitFor(w.size() > 2 ? Number(w[2], "timeout") : int64_t(90000),
                   [&]() -> std::optional<std::string> {
                     if (slow_load_sampler::ProfileRunning()) return std::nullopt;
                     return std::string("profile done\n");
                   });
  }
  if (w[1] == "replay") {
    return WaitFor(timeout(2), [&]() -> std::optional<std::string> {
      if (input_record::ReplayRunning()) return std::nullopt;
      return std::string("replay done\n");
    });
  }
  if (w[1] == "exit") {
    const uint32_t before = fight_tree::CurrentFrontEnd().exits;
    return WaitFor(timeout(2), [&]() -> std::optional<std::string> {
      if (fight_tree::CurrentFrontEnd().exits == before) return std::nullopt;
      return FrontEndText() + "\n";
    });
  }
  if (w[1] == "level") {
    return WaitFor(timeout(2), [&]() -> std::optional<std::string> {
      // PLAYABLE: the front end's GameRunning state, faded in. InPlay() is
      // already true under the loading screen, and the picture stays black
      // until the front end takes InGame (486) -> ExitLoadingComplete ->
      // ExitGameRunning -> GameRunning (489); then it fades in over ~1.2 s:
      // front end +144 counts 1 -> 0 (and +148 then counts the time since).
      // Found with this console (2026-10-08): +144 read beside photos
      // (0.98 black, 0.49 dim, 0 = full picture). Pause menus leave 489.
      if (!more_players::InPlay() || fight_tree::CurrentFrontEnd().state != kGameRunning) {
        return std::nullopt;
      }
      try {
        const uint32_t front_end = ReadBE(ReadBE(0x8259B190, 4) + kFrontEnd, 4);
        if (ReadF32(front_end + kFadeIn) > 0.0f) return std::nullopt;
      } catch (const Error&) {
        return std::nullopt;
      }
      return fmt::format("playing (front end GameRunning, faded in) after {} ms uptime\n", UptimeMs());
    });
  }
  // wait <expr> <type> <op> <value> [ms]
  if (w.size() < 5) throw Error{"wait <expr> <type> <op> <value> [ms]"};
  const std::string_view expr = w[1], type = w[2], op = w[3];
  const double want = type == "f32" ? std::strtod(std::string(w[4]).c_str(), nullptr)
                                    : double(Eval(w[4]));
  return WaitFor(timeout(5), [&]() -> std::optional<std::string> {
    uint32_t address;
    double have;
    try {  // an unreadable address can become readable (a level loading)
      address = Eval(expr);
      have = type == "f32" ? ReadF32(address)
             : type == "s32" ? double(int32_t(ReadBE(address, 4)))
                             : double(ReadBE(address, int(TypeSize(type))));
    } catch (const Error&) {
      return std::nullopt;
    }
    if (!Compare(have, op, want)) return std::nullopt;
    return fmt::format("0x{:08X} = {}\n", address, Format(type, address));
  });
}

// snap / diff: "what changed?" Saves a memory range under a name; diff
// lists every 4-byte word that differs now (offset, old -> new, as hex and
// as a float when it looks like one). How the level's fade-in timer (front
// end +144) was found: snap during the fade, diff a moment later.
struct Snap {
  uint32_t address = 0;
  std::vector<uint8_t> bytes;
};
std::mutex g_snaps_mutex;
std::map<std::string, Snap, std::less<>> g_snaps;

std::vector<uint8_t> Copy(uint32_t address, uint32_t size) {
  const uint8_t* p = Guest(address, size);
  return std::vector<uint8_t>(p, p + size);
}

std::string SnapCommand(const std::vector<std::string_view>& w) {
  if (w.size() != 4) throw Error{"snap <name> <expr> <bytes>"};
  Snap snap;
  snap.address = Eval(w[2]);
  const int64_t size = Number(w[3], "bytes");
  if (size < 4 || size > (16 << 20)) throw Error{"bytes: 4 to 16 MiB"};
  snap.bytes = Copy(snap.address, uint32_t(size) & ~3u);
  std::lock_guard lock(g_snaps_mutex);
  g_snaps[std::string(w[1])] = std::move(snap);
  return fmt::format("saved {} bytes at 0x{:08X} as \"{}\"\n", size & ~3, Eval(w[2]), w[1]);
}

std::string FloatText(uint32_t bits) {
  float f;
  std::memcpy(&f, &bits, 4);
  // Only "ordinary" floats (an int or pointer read as a float is usually
  // tiny or huge): 0, or 1e-4 .. 1e7 in size.
  const float a = std::fabs(f);
  return f == 0.0f || (a > 1e-4f && a < 1e7f) ? fmt::format(" ({:g})", f) : "";
}

std::string DiffCommand(const std::vector<std::string_view>& w) {
  if (w.size() < 2) throw Error{"diff <name> [update] [> <file>]"};
  // "> <file>": EVERY changed word goes into that file (one line each, same
  // format), the reply only counts them: for diffs of megabytes of heap.
  std::string file;
  bool update = false;
  for (size_t i = 2; i < w.size(); ++i) {
    if (w[i] == "update") update = true;
    else if (w[i] == ">" && i + 1 < w.size()) file = std::string(w[++i]);
  }
  std::FILE* f = nullptr;
  if (!file.empty() && !(f = std::fopen(file.c_str(), "w"))) {
    throw Error{fmt::format("can't write {}", file)};
  }
  std::lock_guard lock(g_snaps_mutex);
  auto it = g_snaps.find(w[1]);
  if (it == g_snaps.end()) throw Error{fmt::format("no snap \"{}\"", w[1])};
  Snap& snap = it->second;
  const std::vector<uint8_t> now = Copy(snap.address, uint32_t(snap.bytes.size()));
  std::string out;
  int changed = 0;
  for (size_t off = 0; off < now.size(); off += 4) {
    const auto word = [](const uint8_t* p) {
      return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
    };
    const uint32_t a = word(&snap.bytes[off]), b = word(&now[off]);
    if (a == b) continue;
    ++changed;
    if (f) {
      std::fprintf(f, "+%zu (0x%08X): 0x%08X%s -> 0x%08X%s\n", off, uint32_t(snap.address + off), a,
                   FloatText(a).c_str(), b, FloatText(b).c_str());
    } else if (changed <= 400) {
      out += fmt::format("+{} (0x{:08X}): 0x{:08X}{} -> 0x{:08X}{}\n", off, snap.address + off, a,
                         FloatText(a), b, FloatText(b));
    }
  }
  if (f) std::fclose(f);
  out += fmt::format("{} of {} words changed{}\n", changed, now.size() / 4,
                     f ? " (all written to " + file + ")"
                       : changed > 400 ? std::string(" (first 400 listed)") : std::string());
  if (update) snap.bytes = now;  // the next diff compares to now
  return out;
}

// replay <file> [from_ms] [to_ms] / replay stop / replay (input_record.h).
std::string ReplayCommand(const std::vector<std::string_view>& w) {
  if (w.size() == 1) return input_record::ReplayStatus();
  if (w[1] == "stop") return input_record::StopReplay();
  // Trailing words (game-frame replays): "raw" = no reaction alignment above
  // 30 fps, "onlevel" = start on the level's first playable frame, "onspawn"
  // = 1.5 s of game time after player 1's Crash is created (input_record.h).
  std::vector<std::string_view> args(w.begin(), w.end());
  bool raw = false, on_level = false, on_spawn = false;
  while (args.size() > 2 &&
         (args.back() == "raw" || args.back() == "onlevel" || args.back() == "onspawn")) {
    (args.back() == "raw" ? raw : args.back() == "onlevel" ? on_level : on_spawn) = true;
    args.pop_back();
  }
  const int64_t from = args.size() > 2 ? Number(args[2], "from_ms") : -1;
  const int64_t to = args.size() > 3 ? Number(args[3], "to_ms") : -1;
  try {
    return input_record::StartReplay(std::string(w[1]), from, to, raw, on_level, on_spawn);
  } catch (const std::exception& e) {
    throw Error{e.what()};
  }
}

// watch <ms> <expr>:<type> [<expr>:<type> ...]: every value sampled ONCE
// PER GAME FRAME (a frame-end listener on the game's main thread: frames are
// complete there, nothing is mid-update) for <ms>; one line each time any of
// them changed: frame number, ms since the watch began, the values. E.g.
// "watch 3000 [t1+44]+52:f32 [uber+52]+144:f32" = the titan's height and the
// fade timer, frame by frame.
struct Watch {
  std::vector<std::string> exprs, types;
  std::vector<std::string> last;
  std::string out;
  int lines = 0;
  uint32_t frame = 0;
  Clock::time_point start = Clock::now();
  std::mutex mutex;
};

void WatchFrame(void* user) {
  Watch& w = *static_cast<Watch*>(user);
  std::lock_guard lock(w.mutex);
  ++w.frame;
  std::vector<std::string> values;
  for (size_t i = 0; i < w.exprs.size(); ++i) {
    try {
      values.push_back(Format(w.types[i], Eval(w.exprs[i])));
    } catch (const Error&) {
      values.push_back("?");  // unreadable right now
    }
  }
  if (values == w.last) return;
  w.last = values;
  if (++w.lines > 5000) return;  // the reply stays readable
  const auto ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - w.start).count();
  w.out += fmt::format("frame {} +{} ms:", w.frame, ms);
  for (const std::string& v : values) w.out += "  " + v;
  w.out += '\n';
}

std::string WatchCommand(const std::vector<std::string_view>& words) {
  if (words.size() < 3) throw Error{"watch <ms> <expr>:<type> [<expr>:<type> ...]"};
  const int64_t ms = std::clamp<int64_t>(Number(words[1], "ms"), 1, 600000);
  auto watch = std::make_unique<Watch>();
  for (size_t i = 2; i < words.size(); ++i) {
    const size_t colon = words[i].rfind(':');
    if (colon == std::string_view::npos) throw Error{fmt::format("\"{}\": <expr>:<type>", words[i])};
    watch->exprs.emplace_back(words[i].substr(0, colon));
    watch->types.emplace_back(words[i].substr(colon + 1));
    Format(watch->types.back(), 0x82000000);  // an unknown type fails now, not per frame
  }
  pddi::AddFrameEndListener(&WatchFrame, watch.get());
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
  pddi::RemoveFrameEndListener(&WatchFrame, watch.get());  // waits for a call in progress
  std::string out = std::move(watch->out);
  out += fmt::format("{} frames, {} changes{}\n", watch->frame, watch->lines,
                     watch->lines > 5000 ? " (first 5000 listed)" : "");
  return out;
}

// The body player p (1-4) moves around in: their titan if they ride one,
// else their Crash. Its world matrix (actor +44) holds the position in row 3
// (+48: x, y, z).
uint32_t Body(std::string_view player_word) {
  const int64_t p = Number(player_word, "player") - 1;
  if (p < 0 || p > 3) throw Error{"player: 1-4"};
  const uint32_t titan = more_players::TitanOfPlayer(int(p));
  const uint32_t body = titan ? titan : more_players::CharacterOfPlayer(int(p));
  if (!body) throw Error{fmt::format("player {} has no character", p + 1)};
  return body;
}
uint32_t BodyMatrix(std::string_view player_word) { return ReadBE(Body(player_word) + 44, 4); }

// A body's physics (CPhysicsBehaviour, findings/22) at actor +308, or 0. It
// keeps its OWN position (+140) and velocity (+104) and writes the position
// back into the matrix every frame: Crash on foot snapped right back from a
// matrix-only move. Found with this console (2026-10-08): every pointer in
// the actor followed, +308 -> vtable 0x82032FC4, whose +88 points back.
constexpr uint32_t kActorPhysics = 308, kPhysicsVtable = 0x82032FC4;
constexpr uint32_t kPhysicsActor = 88, kPhysicsVelocity = 104, kPhysicsPosition = 140;
// A TITAN keeps it elsewhere (a Ratcicle: actor +900, found 2026-12-23 by
// following every pointer in the actor): when +308 isn't it, the actor's
// first 1 KB is searched for a pointer to a CPhysicsBehaviour pointing back.
uint32_t PhysicsOf(uint32_t body) {
  const auto is_physics = [body](uint32_t physics) {
    try {
      return physics >= 0x40000000u && ReadBE(physics, 4) == kPhysicsVtable &&
             ReadBE(physics + kPhysicsActor, 4) == body;
    } catch (const Error&) {
      return false;
    }
  };
  try {
    const uint32_t at_308 = ReadBE(body + kActorPhysics, 4);
    if (is_physics(at_308)) return at_308;
    for (uint32_t off = 0; off < 1024; off += 4) {
      const uint32_t candidate = ReadBE(body + off, 4);
      if (is_physics(candidate)) return candidate;
    }
  } catch (const Error&) {
  }
  return 0;
}

// pos [p]: where player p (default 1) is. goto <p> <x> <y> <z>: put them
// there: the world matrix's position AND the physics' own (PhysicsOf), its
// velocity zeroed. Tested 2026-10-08: a titan and Crash on foot stay where
// put and settle on the ground. "~" keeps a coordinate, "~<n>" adds n to it (goto 1 ~ ~5 ~ =
// 5 units up).
// who <expr> [bytes] | who | who stop: which code writes a memory range
// (debug/write_watchpoints.h). The listing groups the writes by the host
// instruction that made them, most frequent first, and names each one:
// the original PowerPC instruction (host_symbols::GuestInstructions, one
// llvm-symbolizer run for the whole list), the last write's old -> new value
// and the game's call stack at that write.
std::string GuestCodeName(uint32_t address) {
  const uint32_t fn = guest_stack::FunctionContaining(address);
  return fn ? fmt::format("{:08X} (sub_{:08X}+0x{:X})", address, fn, address - fn)
            : fmt::format("{:08X}", address);
}

std::string WhoCommand(const std::vector<std::string_view>& w) {
  if (w.size() == 2 && w[1] == "stop") {
    write_watchpoints::DisarmAll();
    return "stopped (hits forgotten)\n";
  }
  if (w.size() >= 2) {
    const uint32_t address = Eval(w[1]);
    const uint32_t size = w.size() >= 3 ? uint32_t(Number(w[2], "bytes")) : 4;
    if (std::string why = write_watchpoints::Arm(address, size); !why.empty()) throw Error{why};
    return fmt::format("watching 0x{:08X} ({} bytes)\n", address, size);
  }
  // The listing.
  const auto ranges = write_watchpoints::Ranges();
  std::string out = "watching:";
  for (const auto& r : ranges) out += fmt::format(" 0x{:08X} ({} bytes)", r.address, r.size);
  if (ranges.empty()) out += " nothing (who <expr> [bytes])";
  out += fmt::format("; {} write(s) so far\n", write_watchpoints::TotalHits());

  auto writers = write_watchpoints::Writers();
  std::sort(writers.begin(), writers.end(),
            [](const auto& a, const auto& b) { return a.count > b.count; });
  const auto hits = write_watchpoints::Hits();
  std::vector<uint64_t> pcs;
  for (const auto& wr : writers) pcs.push_back(wr.host_pc);
  const auto instructions = host_symbols::GuestInstructions(pcs);
  for (size_t i = 0; i < writers.size(); ++i) {
    const auto& wr = writers[i];
    char host[512];
    host_symbols::Describe(wr.host_pc, host, sizeof(host));
    out += fmt::format("{:6}x  ", wr.count);
    if (instructions[i].address) {
      out += fmt::format("{}  {}\n", GuestCodeName(instructions[i].address), instructions[i].text);
      out += fmt::format("         host {}\n", host);
    } else {
      out += fmt::format("host {}  (no PowerPC instruction: our code / the SDK / no debug info)\n", host);
    }
    // How often it wrote ZERO (of its writes still in the ring): "who
    // resets this to 0?" is a common question (2026-10-09: Crash's vertical
    // speed snapped to 0.00 on a slope at 180 fps).
    int in_ring = 0, zeros = 0;
    std::map<uint32_t, int> zero_callers;  // the game function that asked for each 0
    for (const auto& h : hits) {
      if (h.host_pc != wr.host_pc || !h.done) continue;
      ++in_ring;
      if (h.new_value == 0) {
        ++zeros;
        ++zero_callers[h.guest_lr];
      }
    }
    if (zeros) {
      out += fmt::format("         wrote 0 {} time(s) (of its {} writes still recorded), asked by:", zeros,
                         in_ring);
      for (const auto& [lr, n] : zero_callers) {
        out += fmt::format(" {}x lr {}", n, lr ? GuestCodeName(lr) : std::string("(not a game thread)"));
      }
      out += '\n';
    }
    // Its newest write still in the ring.
    for (auto it = hits.rbegin(); it != hits.rend(); ++it) {
      if (it->host_pc != wr.host_pc) continue;
      out += fmt::format("         last: write #{} to 0x{:08X} at {:.0f} ms, thread {}: word {:08X} -> {}\n",
                         it->serial, it->address, it->ms, it->thread, it->old_value,
                         it->done ? fmt::format("{:08X}", it->new_value) : std::string("(pending)"));
      if (it->guest_lr) {
        out += "         game stack: lr " + GuestCodeName(it->guest_lr) + "\n";
        for (int c = 0; c < it->caller_count; ++c) {
          out += "                     " + GuestCodeName(it->callers[c]) + "\n";
        }
      } else {
        out += "         (not a game thread)\n";
      }
      break;
    }
  }
  return out;
}

std::string PosCommand(const std::vector<std::string_view>& w) {
  const uint32_t m = BodyMatrix(w.size() > 1 ? w[1] : "1");
  return Format("vec3", m + 48) + "\n";
}

// `interactables`: every thing a player can use that we've seen (a totem,
// the TV...), with its object's position (object +44 = its world matrix,
// position at +48), nearest to player 1 first: where to `goto` to use it.
// inputmaps <socket 1-4 | 0xADDRESS> [all]: the game's INPUT MAPS of one
// controller socket (findings/62): every map (type), every event (id, name,
// enabled, happened this frame) with its inputs (went down / went up / held
// down / held up + the controller value, PlayStation names as in the game's
// script). Without "all", events with no inputs are left out.
// WHERE (read 2026-11-14 with Ghidra, findings/62 s.1-2): the front end's
// IsButtonPressed asks sub_82272338 about *(*(uber+0x38)+8)[socket] = the
// socket's INPUT CONTROLLER; its maps are the list +0x198..+0x19C (a map's
// type at +0x18); a map's event table is a vector *(map+0x1C) = {begin, end}
// of 28-byte entries: +0 event, +4 pointer to the inputs, +0xD high nibble =
// how many, +0x14 bit 0x80 = happened, +0x18 != 0 = removed (the lookup
// sub_82276AF0 treats such an entry as missing). An input = 12 bytes:
// u32 +0 = controller value (top 16 bits, signed) and kind (bits 12-15:
// 0 down, 1 up, 2 held down, 3 held up; sub_822760D0 / sub_822752E0), +4 a
// flag byte (0x80 = a held kind, written by sub_822760D0; 0x40 = a global
// flag at that moment; 0x20 = met so far: the sequence rules of
// sub_82275768). Read from the console thread: a dump taken while the game
// updates may show one frame's bits half-written.
std::string InputMapsCommand(const std::vector<std::string_view>& w) {
  if (w.size() < 2) throw Error{"inputmaps <socket 1-4 | 0xADDRESS> [all]"};
  const bool all = w.size() >= 3 && w[2] == "all";
  static const char* const kTypes[] = {"CAMERA", "MENU",   "MOVIE", "CHEAT",
                                       "GENERAL", "PLAYER", "ENEMY", "PROJECTILE"};
  // In the order of the game's enum strings (0x8203B838.., 0x8203B5D0..).
  static const char* const kEvents[] = {
      "GAME_PAUSE", "ACCEPT", "ACTION", "ATTACK_COMBO1", "ATTACK_COMBO2", "ATTACK_COMBO3",
      "ATTACK_COMBO4", "ATTACK_HEAVY", "ATTACK_LIGHT", "ATTACK_LIGHT_CHARGED", "ATTACK_SPECIAL",
      "ATTACK_SHOVE", "BACK", "BLOCK", "CHEER", "DETACH", "DOWN", "DOWN_HELD", "FINISHMOVE",
      "FIRE_WEAPON_FROM_MASK_BUTTON1", "FIRE_WEAPON_FROM_MASK_BUTTON2", "FIRE_WEAPON_FROM_MASK_BUTTON3",
      "GROUND_SLIDE", "JACK", "JUMP", "JUMP_HOLD", "JUMP_ATTACK", "LEFT", "LEFT_HELD",
      "LIGHT_LIGHT_HEAVY", "LIGHT_HEAVY_LIGHT", "LIGHT_HEAVY_HEAVY", "MAP", "NEXT",
      "OBJECTIVE_TRIGGER_1", "OBJECTIVE_TRIGGER_2", "PAUSE", "POCKET", "PREVIOUS", "PROJECTILE_FIRE",
      "RIGHT", "RIGHT_HELD", "SPECIAL", "SPIN", "STAND", "UP", "UP_HELD", "WII_SPECIAL_PROJECTILE",
      "PROJECTILE_HARPOON", "CO_OP_JOIN", "GOD_MODE"};
  static const char* const kValues[] = {"MOVEX", "MOVEY", "CAMERAX", "CAMERAY", "DPADLEFT", "DPADRIGHT",
                                        "DPADUP", "DPADDOWN", "X", "CIRCLE", "TRIANGLE", "SQUARE",
                                        "R1", "L1", "R2", "L2", "START", "SELECT"};
  static const char* const kKinds[] = {"down", "up", "held-down", "held-up"};
  auto name = [](const char* const* table, size_t n, int i) {
    return i >= 0 && size_t(i) < n ? std::string(table[i]) : fmt::format("#{}", i);
  };
  uint32_t controller = 0;
  const std::string arg(w[1]);
  if (arg.rfind("0x", 0) == 0) {
    controller = uint32_t(std::strtoul(arg.c_str(), nullptr, 16));
  } else {
    const int socket = std::atoi(arg.c_str());
    if (socket < 1 || socket > 4) throw Error{"socket 1-4"};
    const uint32_t uber = ReadBE(0x8259B190, 4);
    const uint32_t table = ReadBE(ReadBE(uber + 0x38, 4) + 8, 4);
    controller = ReadBE(table + 4 * uint32_t(socket - 1), 4);
  }
  if (!controller) throw Error{"no input controller there"};
  std::string out = fmt::format("controller 0x{:08X}, parent 0x{:08X}, lock byte {}\n", controller,
                                ReadBE(controller + 0x24, 4), ReadBE(controller + 0x204, 1));
  const uint32_t maps_begin = ReadBE(controller + 0x198, 4), maps_end = ReadBE(controller + 0x19C, 4);
  if (maps_end < maps_begin || maps_end - maps_begin > 4 * 32) throw Error{"map list looks wrong"};
  for (uint32_t m = maps_begin; m < maps_end; m += 4) {
    const uint32_t map = ReadBE(m, 4);
    const int type = int(int32_t(ReadBE(map + 0x18, 4)));
    const uint32_t vec = ReadBE(map + 0x1C, 4);
    const uint32_t begin = ReadBE(vec, 4), end = ReadBE(vec + 4, 4);
    const uint32_t count = end >= begin ? (end - begin) / 28 : 0;
    out += fmt::format("map 0x{:08X} {} ({}), {} events\n", map, name(kTypes, std::size(kTypes), type), type,
                       count);
    for (uint32_t e = begin; e + 28 <= end && e < begin + 28 * 128; e += 28) {
      const int id = int(int32_t(ReadBE(e, 4)));
      const uint32_t inputs = ReadBE(e + 4, 4);
      const uint32_t n = ReadBE(e + 0xD, 1) >> 4;
      if (!n && !all) continue;
      std::string line = fmt::format("  {:2} {:<28}{}{}", id, name(kEvents, std::size(kEvents), id),
                                     ReadBE(e + 0x18, 1) ? " (removed)" : "",
                                     (ReadBE(e + 0x14, 1) & 0x80) ? " HAPPENED" : "");
      for (uint32_t i = 0; i < n && i < 15 && inputs; ++i) {
        const uint32_t word = ReadBE(inputs + 12 * i, 4);
        const int value = int(int16_t(word >> 16));
        const int kind = int(word >> 12 & 0xF);
        line += fmt::format("{} {} {}", i ? " then" : " :", name(kKinds, std::size(kKinds), kind),
                            name(kValues, std::size(kValues), value));
      }
      out += line + "\n";
    }
  }
  return out;
}

std::string InteractablesCommand() {
  constexpr uint32_t kVtable = 0x8202EA6C;  // CInteractableBehaviour
  std::string out;
  for (const uint32_t it : prompt_icons::KnownInteractables()) {
    if (!Readable(it, 32) || ReadBE(it, 4) != kVtable) continue;
    const uint32_t object = ReadBE(it + 28, 4);
    const uint32_t m = object && Readable(object + 44, 4) ? ReadBE(object + 44, 4) : 0;
    if (!m || !Readable(m + 48, 12)) continue;
    // +0x50 four "switched on" bytes (any = usable, sub_8214A030), +0x20 the
    // bodies in range (8 bytes each, up to 4, end at +0x40).
    const uint32_t on = ReadBE(it + 0x50, 4), end = ReadBE(it + 0x40, 4);
    std::string beside;
    for (uint32_t e = it + 0x20; end <= it + 0x40 && e < end; e += 8) {
      const uint32_t body = ReadBE(e, 4);
      int who = 0;
      for (int p = 0; p < 4; ++p) {
        if (body && (body == more_players::CharacterOfPlayer(p) || body == more_players::TitanOfPlayer(p))) who = p + 1;
      }
      beside += who ? fmt::format(" P{}", who) : fmt::format(" {:08X}", body);
    }
    out += fmt::format("{:08X} object {:08X} at {} on {:08X} name {:08X} near:{}\n", it, object, Format("vec3", m + 48),
                       on, ReadBE(object + 8, 4), beside.empty() ? " nobody" : beside);
  }
  return out.empty() ? "none seen yet\n" : out;
}

std::string GotoCommand(const std::vector<std::string_view>& w) {
  if (w.size() != 5) throw Error{"goto <player> <x> <y> <z> (~ = keep, ~5 = +5)"};
  const uint32_t body = Body(w[1]);
  const uint32_t m = ReadBE(body + 44, 4);
  const uint32_t physics = PhysicsOf(body);
  float xyz[3];
  for (int i = 0; i < 3; ++i) {
    const std::string word(w[2 + i]);
    const float now = ReadF32(m + 48 + 4 * i);
    xyz[i] = word[0] == '~' ? now + (word.size() > 1 ? std::strtof(word.c_str() + 1, nullptr) : 0.0f)
                            : std::strtof(word.c_str(), nullptr);
    if (!std::isfinite(xyz[i])) throw Error{"not a number: " + word};
  }
  for (int i = 0; i < 3; ++i) {
    uint32_t bits;
    std::memcpy(&bits, &xyz[i], 4);
    WriteBE(m + 48 + 4 * i, 4, bits);
    if (physics) {
      WriteBE(physics + kPhysicsPosition + 4 * i, 4, bits);
      WriteBE(physics + kPhysicsVelocity + 4 * i, 4, 0);  // arrive standing still
    }
  }
  cheats::RequestRezone(body);  // join the new spot's zone (a long jump froze Crash in the old one)
  REXLOG_INFO("Debug console: player {} put at ({:.2f}, {:.2f}, {:.2f}){}", w[1], xyz[0], xyz[1],
              xyz[2], physics ? "" : " (no physics behaviour: matrix only)");
  return Format("vec3", m + 48) + "\n";
}

// clock fixed <N> [fast] | clock real | clock: the FIXED STEP (fixed_step.h):
// every game frame exactly 1/N s, for exact, repeatable runs.
std::string ClockCommand(const std::vector<std::string_view>& w) {
  if (w.size() == 1) return fixed_step::Status();
  if (w[1] == "real" && w.size() == 2) return fixed_step::Set(0, false);
  if (w[1] == "fixed" && (w.size() == 3 || (w.size() == 4 && w[3] == "fast"))) {
    const int64_t fps = Number(w[2], "fps");
    if (fps < 1 || fps > 1000) throw Error{"fps: 1-1000"};
    return fixed_step::Set(int32_t(fps), w.size() == 4);
  }
  throw Error{"clock | clock fixed <fps> [fast] | clock real"};
}

// track <file> [frames] | track stop | track: EVERY GAME FRAME, every player
// in game -> one CSV row: where their body is and how it moves, for
// comparing two runs (tools/compare_runs.py). Columns:
//   frame        the fixed step's frame number (fixed_step.h), else a count
//   replay_frame the game-frame replay's own count (-1: none running), so
//                two runs line up on the replay's start
//   t_ms         game time at the END of this frame: fixed step = (replay
//                frame + 1) x 1000 / fps (or frame + 1 without a replay);
//                real time = ms since the track began
//   player body  1-4, the body's actor (titan or Crash: a jack changes it)
//   x y z        the physics' own position (CPhysicsBehaviour +140), else
//                the world matrix's
//   vx vy vz     the physics' velocity (+104), units/s; y = up
//   ground steep the contact objects (findings/22: variables at physics
//                +39 / +40), 0 = none
//   mx my mz     the world matrix's position (actor +44 -> +48): where the
//                body is DRAWN (the physics writes it back each frame, but
//                not in every state: the two can part)
// Written at frame end on the game's main thread (pddi frame-end listener),
// when a frame's physics is complete.
struct Track {
  std::FILE* file = nullptr;
  std::string path;
  int64_t max_frames = 0;  // 0 = until `track stop`
  int64_t frames = 0, rows = 0;
  uint64_t count = 0;      // frames seen (the "frame" column without a fixed step)
  Clock::time_point start = Clock::now();
  std::mutex mutex;
};
std::mutex g_track_mutex;           // guards g_track (the pointer)
std::unique_ptr<Track> g_track;

// The contact object in the physics' variable whose index byte is at
// physics + index_field (ground_physics.cpp Contact, with checked reads).
uint32_t ContactOf(uint32_t physics, uint32_t index_field) {
  try {
    const uint32_t actor = ReadBE(physics + kPhysicsActor, 4);
    if (!actor) return 0;
    const uint32_t table =
        actor == ReadBE(0x8259ACE0, 4) ? 0x82597B30u : ReadBE(actor + 32, 4);
    if (!table) return 0;
    const uint32_t storage = ReadBE(table + 4 * ReadBE(physics + index_field, 1), 4);
    return storage ? ReadBE(storage, 4) : 0;
  } catch (const Error&) {
    return 0;
  }
}

void TrackFrame(void* user) {
  Track& t = *static_cast<Track*>(user);
  std::lock_guard lock(t.mutex);
  if (!t.file || (t.max_frames && t.frames >= t.max_frames)) return;
  if (!more_players::InPlay()) return;  // menus / no level: nobody to track
  ++t.count;
  ++t.frames;
  const int32_t fps = fixed_step::Fps();
  const int64_t frame = fps ? int64_t(fixed_step::Frame()) : int64_t(t.count);
  const int64_t replay_frame = input_record::ReplayFrame();
  double t_ms;
  if (fps) {
    t_ms = double((replay_frame >= 0 ? replay_frame : frame) + 1) * 1000.0 / fps;
  } else {
    t_ms = std::chrono::duration<double, std::milli>(Clock::now() - t.start).count();
  }
  for (int p = 0; p < 4; ++p) {
    const uint32_t titan = more_players::TitanOfPlayer(p);
    const uint32_t body = titan ? titan : more_players::CharacterOfPlayer(p);
    if (!body) continue;
    float pos[3] = {}, vel[3] = {}, drawn[3] = {};
    uint32_t ground = 0, steep = 0;
    try {
      const uint32_t m = ReadBE(body + 44, 4);
      for (int i = 0; i < 3; ++i) drawn[i] = ReadF32(m + 48 + 4 * i);
      const uint32_t physics = PhysicsOf(body);
      if (physics) {
        for (int i = 0; i < 3; ++i) {
          pos[i] = ReadF32(physics + kPhysicsPosition + 4 * i);
          vel[i] = ReadF32(physics + kPhysicsVelocity + 4 * i);
        }
        ground = ContactOf(physics, 39);
        steep = ContactOf(physics, 40);
      } else {
        for (int i = 0; i < 3; ++i) pos[i] = drawn[i];
      }
    } catch (const Error&) {
      continue;  // unreadable this frame (spawning / leaving)
    }
    std::fprintf(t.file,
                 "%lld,%lld,%.3f,%d,%08X,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%08X,%08X,%.5f,%.5f,%.5f\n",
                 (long long)frame, (long long)replay_frame, t_ms, p + 1, body, pos[0], pos[1],
                 pos[2], vel[0], vel[1], vel[2], ground, steep, drawn[0], drawn[1], drawn[2]);
    ++t.rows;
  }
}

std::string StopTrack() {
  std::unique_ptr<Track> track;
  {
    std::lock_guard lock(g_track_mutex);
    track = std::move(g_track);
  }
  if (!track) return "no track running\n";
  pddi::RemoveFrameEndListener(&TrackFrame, track.get());  // waits for a call in progress
  std::fclose(track->file);
  return fmt::format("track stopped: {} frames, {} rows in {}\n", track->frames, track->rows,
                     track->path);
}

std::string TrackCommand(const std::vector<std::string_view>& w) {
  if (w.size() == 1) {
    std::lock_guard lock(g_track_mutex);
    if (!g_track) return "no track running\n";
    std::lock_guard track_lock(g_track->mutex);
    return fmt::format("tracking into {}: {} frames, {} rows{}\n", g_track->path,
                       g_track->frames, g_track->rows,
                       g_track->max_frames && g_track->frames >= g_track->max_frames
                           ? " (done: frame limit reached)"
                           : "");
  }
  if (w[1] == "stop") return StopTrack();
  StopTrack();  // one at a time
  auto track = std::make_unique<Track>();
  track->path = std::string(w[1]);
  track->max_frames = w.size() > 2 ? Number(w[2], "frames") : 0;
  track->file = std::fopen(track->path.c_str(), "w");
  if (!track->file) throw Error{"can't write " + track->path};
  const int32_t fps = fixed_step::Fps();
  std::fprintf(track->file, "# Mind over Recomp track (debug console): fixed_step_fps=%d\n", fps);
  std::fprintf(track->file, "frame,replay_frame,t_ms,player,body,x,y,z,vx,vy,vz,ground,steep,mx,my,mz\n");
  std::string reply = fmt::format("tracking every frame into {}{}{}\n", track->path,
                                  fps ? fmt::format(" (fixed step 1/{} s)", fps)
                                      : std::string(" (REAL TIME: runs won't line up exactly)"),
                                  track->max_frames ? fmt::format(", {} frames", track->max_frames)
                                                    : std::string());
  pddi::AddFrameEndListener(&TrackFrame, track.get());
  std::lock_guard lock(g_track_mutex);
  g_track = std::move(track);
  return reply;
}

// photo: F10, then the saved files (photos/ or --photo_dir) once written.
std::string Photo() {
  const uint32_t before = native::ab_capture::LastPhoto().serial;
  if (!native::ab_capture::RequestPhotoLikeF10()) throw Error{"the renderer isn't up yet"};
  return WaitFor(5000, [&]() -> std::optional<std::string> {
    const auto last = native::ab_capture::LastPhoto();
    if (last.serial == before) return std::nullopt;
    return last.files + "\n";
  });
}

// fkey <Key>: the app's shortcut on that key (rex::ui::RegisterBind), run
// on the UI thread like a real press; replies once it has run.
std::string FKey(const std::vector<std::string_view>& w) {
  if (w.size() != 2) throw Error{"fkey <Key> (F1 Tools, F11 fullscreen, Delete...)"};
  const rex::ui::VirtualKey key = rex::ui::ParseVirtualKey(w[1]);
  if (key == rex::ui::VirtualKey::kNone) throw Error{fmt::format("unknown key \"{}\"", w[1])};
  if (!g_post || !g_window) throw Error{"no window"};
  auto handled = std::make_shared<std::atomic<int>>(0);  // 0 pending, 1 ran, 2 no bind
  g_post([key, handled] {
    rex::ui::KeyEvent event(g_window, key, 0, false, false, false, false, false);
    *handled = rex::ui::ProcessKeyEvent(event) ? 1 : 2;
  });
  WaitFor(15000, [&]() -> std::optional<std::string> {
    return handled->load() ? std::optional<std::string>("") : std::nullopt;
  });
  if (handled->load() == 2) throw Error{fmt::format("no shortcut on {}", w[1])};
  return "";
}

// tool <bind>: a Tools menu button (ui/tools_menu.h) by its bind name
// (bind_cheat_menu, bind_photo, bind_renderer...), on the UI thread like a
// click. Since 2026-10-29 most tools have no key, so `fkey` only reaches
// F1 (the menu) and F11 (fullscreen).
std::string ToolCommand(const std::vector<std::string_view>& w) {
  if (w.size() != 2) throw Error{"tool <bind name> (bind_cheat_menu, bind_photo, bind_renderer...)"};
  if (!g_post) throw Error{"no window"};
  auto handled = std::make_shared<std::atomic<int>>(0);  // 0 pending, 1 ran, 2 no such bind
  const std::string name(w[1]);
  g_post([name, handled] { *handled = rex::ui::InvokeBind(name) ? 1 : 2; });
  // (The UI thread of a test window on a hidden workspace answers slowly.)
  WaitFor(15000, [&]() -> std::optional<std::string> {
    return handled->load() ? std::optional<std::string>("") : std::nullopt;
  });
  if (handled->load() == 2) throw Error{fmt::format("no tool \"{}\"", name)};
  return "";
}

// flag <name> [value]: reads a setting, or sets it live (the same call the
// Options screen makes; nothing is written to settings.toml). For tests of
// the picture settings without driving the menus.
std::string FlagCommand(const std::vector<std::string_view>& w) {
  if (w.size() < 2) throw Error{"flag <name> [value]"};
  const std::string name(w[1]);
  // `flag <name> -` = an EMPTY value (words can't be empty: `flag x ""` set
  // the two quote characters, which once kept a debug file growing).
  const std::string value = w.size() >= 3 ? (w[2] == "-" ? std::string() : std::string(w[2])) : std::string();
  if (w.size() >= 3 && !rex::cvar::SetFlagByName(name, value)) {
    throw Error{fmt::format("can't set {}", name)};
  }
  return fmt::format("{} = {}\n", name, rex::cvar::GetFlagByName(name));
}

const char kHelp[] =
    "state | players | frontend | eval <expr> | read <expr> [type] [count] |\n"
    "write <expr> <type> <value> | wait ms <N> | wait state <N> [ms] | wait exit [ms] |\n"
    "wait level [ms] | wait <expr> <type> <op> <value> [ms] | photo | fkey <Key> | tool <bind> |\n"
    "snap <name> <expr> <bytes> | diff <name> [update] [> file] | replay <file> [from] [to] | replay stop |\n"
    "wait replay [ms] | watch <ms> <expr>:<type> ... | pos [p] | goto <p> <x> <y> <z> | interactables |\n"
    "objectives [name hash] |\n"
    "inputmaps <socket 1-4 | 0xADDR> [all] |\n"
    "who <expr> [bytes] | who | who stop | wait who [ms] | clock [fixed <fps> [fast] | real] |\n"
    "track <file> [frames] | track stop | track | xbox | memory | performance | flag <name> [value | - = empty] |\n"
    "profile <seconds> [file] [thread] | profile long <ms> | heavy <million instructions> <seconds> [file] | wait profile [ms] |\n"
    "<any FIFO input line>\n"
    "types: u8 u16 u32 s32 f32 vec3 str wstr bytes; names: uber game p1-p4 t1-t4; [x] = word at x\n";

// One command line -> its reply (throws Error).
std::string Run(std::string_view line) {
  const auto w = Words(line);
  if (w.empty()) return "";
  const std::string_view verb = w[0];
  if (verb == "help") return kHelp;
  if (verb == "state") return State();
  if (verb == "players") return Players();
  if (verb == "frontend") return FrontEndText() + "\n";
  if (verb == "eval" && w.size() >= 2) {
    const uint32_t v = Eval(line.substr(line.find("eval") + 4));
    return fmt::format("0x{:08X} ({})\n", v, v);
  }
  if (verb == "read") return Read(w);
  if (verb == "write") return Write(w);
  if (verb == "wait") return Wait(w);
  if (verb == "photo") return Photo();
  if (verb == "replay") return ReplayCommand(w);
  if (verb == "mark") {  // mark [note]: a "# mark" line in the input recording (input_record.h)
    const size_t at = line.find("mark");
    std::string note = at == std::string::npos ? "" : std::string(line.substr(at + 4));
    note.erase(0, note.find_first_not_of(' '));
    return input_record::MarkSpot(note);
  }
  if (verb == "watch") return WatchCommand(w);
  if (verb == "pos") return PosCommand(w);
  if (verb == "who") return WhoCommand(w);
  if (verb == "goto") return GotoCommand(w);
  if (verb == "interactables") return InteractablesCommand();
  if (verb == "objectives") return objective_list::Report(w.size() > 1 ? std::string(w[1]) : "");  // level scripts
  if (verb == "inputmaps") return InputMapsCommand(w);
  if (verb == "snap") return SnapCommand(w);
  if (verb == "diff") return DiffCommand(w);
  if (verb == "fkey") return FKey(w);
  if (verb == "tool") return ToolCommand(w);
  if (verb == "flag") return FlagCommand(w);
  if (verb == "clock") return ClockCommand(w);
  if (verb == "track") return TrackCommand(w);
  if (verb == "memory") {
    if (w.size() >= 3 && w[1] == "neighbours-all") return memory_survey::NeighboursAll(uint32_t(Eval(w[2])));
    if (w.size() >= 2 && w[1] == "physical") return game_memory::PhysicalReport();  // --debug_physical_callers
    return memory_survey::Report();
  }  // the game's heaps + guest memory (debug/memory_survey.h)
  if (verb == "tree") return tree_probe::Command(w);  // debug/tree_probe.cpp (research)
  if (verb == "performance") return performance_report::Text();  // the report so far (debug/performance_report.h)
  if (verb == "gpu") {
    // `gpu` = GPU time per kind of draw (native/gpu_profiler.h); `gpu reset`
    // starts the sums again (measure one spot: reset, wait, gpu).
    native::GpuProfiler* gp = native::ActiveGpuProfiler();
    if (!gp) return "GPU profile: not running (emulated renderer, gpu_profile = false, or no timestamps)\n";
    if (w.size() >= 2 && w[1] == "reset") { gp->Reset(); return "GPU profile: sums reset\n"; }
    if (w.size() >= 2 && w[1] == "resolves") return native::ResolveListForConsole();
    // `gpu frame <file> [frames]`: one frame command by command (native/gpu_frame_listing.h).
    if (w.size() >= 3 && w[1] == "frame") {
      native::GpuFrameListing* listing = native::ActiveGpuFrameListing();
      if (!listing) return "gpu frame: not running (emulated renderer)\n";
      return listing->Request(std::string(w[2]), w.size() >= 4 ? std::atoi(std::string(w[3]).c_str()) : 60);
    }
    return gp->Report();
  }
  if (verb == "xbox") return xbox_calls::Report();  // the Xbox calls meter (debug/xbox_calls.h)
  if (verb == "steam") {
    // `steam` = status + friends hosting; `steam selftest` = a packet to our
    // own Steam ID and back (net/steam_api.h).
    if (w.size() >= 2 && w[1] == "selftest") return net::steam::StartSelfTest();
    return net::steam::DebugStatus();
  }
  if (verb == "online") {
    if (w.size() >= 2 && w[1] == "host") {
      const uint16_t port = w.size() >= 3 ? uint16_t(Number(w[2], "port"))
                                          : uint16_t(REXCVAR_GET(online_port));
      return net::StartHost(port) ? fmt::format("hosting on UDP {}\n", port) : "host failed\n";
    }
    if (w.size() >= 3 && w[1] == "join") {
      const uint16_t port = w.size() >= 4 ? uint16_t(Number(w[3], "port"))
                                          : uint16_t(REXCVAR_GET(online_port));
      return net::StartJoin(w[2], port) ? fmt::format("joining {}:{}\n", w[2], port) : "join failed\n";
    }
    if (w.size() >= 3 && w[1] == "start") {
      // `online start <n|last>` (host): start the game in that save; every PC
      // loads it from the main menu (net/session_start.h).
      int number = 0;
      if (w[2] == "last") {
        const auto saves = save_files::ListSaves();
        number = saves.empty() ? 0 : saves.front().number;
      } else {
        number = int(Number(w[2], "save number"));
      }
      std::string why;
      return net::session_start::HostStart(number, &why) ? fmt::format("starting in save {}\n", number)
                                                         : "start refused: " + why + "\n";
    }
    if (w.size() >= 2 && w[1] == "leave") {
      net::Leave();
      return "left online session\n";
    }
    auto* mem = rex::system::kernel_memory();
    if (w.size() >= 2 && w[1] == "props" && mem) return net::world_sync::PropList(mem->virtual_membase());
    if (w.size() >= 2 && w[1] == "orbs") return net::orb_sync::OrbList();
    return net::DebugStatus(mem ? mem->virtual_membase() : nullptr) + net::session_start::DebugStatus();
  }
  if (verb == "profile") {
    // `profile <seconds> [file] [thread name...]`: where the main thread's (or
    // the named thread's, e.g. GPU Commands) time goes (debug/slow_load_sampler.h).
    // `profile long <ms> <seconds> [file]`: only the frames longer than <ms>.
    // `profile heavy <million instructions> <seconds> [file]`: the frames that did more work.
    if (w.size() >= 4 && (w[1] == "long" || w[1] == "heavy")) {
      const double limit = std::strtod(std::string(w[2]).c_str(), nullptr);
      const bool heavy = w[1] == "heavy";
      return slow_load_sampler::StartProfile(std::strtod(std::string(w[3]).c_str(), nullptr),
                                             w.size() >= 5 ? std::string(w[4]) : "profile.txt", "",
                                             heavy ? 0.0 : limit, heavy ? limit : 0.0);
    }
    if (w.size() < 2) throw Error{"profile <seconds> [file] [thread name]"};
    const double seconds = std::strtod(std::string(w[1]).c_str(), nullptr);
    const std::string path = w.size() >= 3 ? std::string(w[2]) : "profile.txt";
    std::string thread;
    for (size_t k = 3; k < w.size(); ++k) thread += (k > 3 ? " " : "") + std::string(w[k]);
    return slow_load_sampler::StartProfile(seconds, path, thread);
  }
  // Everything else: an input line (buttons, keys, cheats).
  ScriptedInputDriver* driver = ScriptedInputDriver::Live();
  if (!driver) throw Error{"no input driver yet"};
  if (!driver->HandleLine(std::string(line))) throw Error{"not understood (see `help`)"};
  return "";
}

// -----------------------------------------------------------------------------
// 4. The socket (Linux)
// -----------------------------------------------------------------------------

#if defined(__unix__)
bool SendAll(int fd, std::string_view text) {
  while (!text.empty()) {
    const ssize_t n = send(fd, text.data(), text.size(), MSG_NOSIGNAL);
    if (n <= 0) return false;
    text.remove_prefix(size_t(n));
  }
  return true;
}

void Serve(int fd) {
  std::string pending;
  char buf[512];
  for (;;) {
    const ssize_t n = recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) break;
    pending.append(buf, size_t(n));
    size_t eol;
    while ((eol = pending.find('\n')) != std::string::npos) {
      std::string line = pending.substr(0, eol);
      pending.erase(0, eol + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      std::string reply;
      try {
        reply = Run(line) + "@end ok\n";
      } catch (const Error& e) {
        reply = "@end error " + e.what + "\n";
      }
      if (!SendAll(fd, reply)) {
        close(fd);
        return;
      }
    }
  }
  close(fd);
}

void Listen(std::string path) {
  const int server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (server < 0 || path.size() >= sizeof(address.sun_path)) {
    REXLOG_ERROR("Debug console: can't use {} (path too long, or no socket)", path);
    return;
  }
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  unlink(path.c_str());  // a stale socket from an earlier run
  if (bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
      listen(server, 8) != 0) {
    REXLOG_ERROR("Debug console: can't listen on {}: {}", path, std::strerror(errno));
    close(server);
    return;
  }
  REXLOG_INFO("Debug console: listening on {} (client: tools/mom.py)", path);
  for (;;) {
    const int client = accept4(server, nullptr, nullptr, SOCK_CLOEXEC);
    if (client < 0) {
      if (errno == EINTR) continue;
      REXLOG_ERROR("Debug console: accept failed: {}", std::strerror(errno));
      break;
    }
    // One thread per connection (a `wait` may take a while). Detached: the
    // process ends with _Exit anyway (ReXApp::OnClosing).
    std::thread(Serve, client).detach();
  }
  close(server);
}
#endif

}  // namespace

bool PutBodyAt(uint32_t body, const float xyz[3]) {
  try {
    const uint32_t m = ReadBE(body + 44, 4);
    if (!m) return false;
    const uint32_t physics = PhysicsOf(body);
    for (int i = 0; i < 3; ++i) {
      uint32_t bits;
      std::memcpy(&bits, &xyz[i], 4);
      WriteBE(m + 48 + 4 * i, 4, bits);
      if (physics) {
        WriteBE(physics + kPhysicsPosition + 4 * i, 4, bits);
        WriteBE(physics + kPhysicsVelocity + 4 * i, 4, 0);
      }
    }
    return true;
  } catch (const Error&) {
    return false;
  }
}

void Start(UiPoster run_on_ui_thread, rex::ui::Window* window) {
  const std::string& path = REXCVAR_GET(debug_console);
  if (path.empty()) return;
  g_post = std::move(run_on_ui_thread);
  g_window = window;
#if defined(__unix__)
  std::thread(Listen, path).detach();
#else
  REXLOG_ERROR("Debug console: only supported on Linux ({} ignored)", path);
#endif
}

}  // namespace debug_console
