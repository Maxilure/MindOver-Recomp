// debug/performance_report.cpp -- see performance_report.h
#include "debug/performance_report.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>

#include "build_version.h"
#include "data/fight_tree.h"
#include "debug/name_keys.h"
#include "debug/pc_load.h"
#include "fps_overlay.h"
#include "frame_rate.h"
#include "guest_memory.h"
#include "native/gpu_frame_listing.h"
#include "native/gpu_profiler.h"
#include "pddi/intercept.h"
#include "players/more_players.h"
#include "session_log.h"
#include "version_overlay.h"

REXCVAR_DEFINE_BOOL(debug_performance_report, true, "CrashMoM",
                    "Performance report: a \"Performance:\" log line every 10 s of play and <log name>-performance.txt "
                    "(how fast, what was the limit, the heaviest areas and what was drawn there)");
REXCVAR_DEFINE_BOOL(debug_performance_draws, true, "CrashMoM",
                    "Performance report: time every draw of one frame now and then, to name what costs the most in "
                    "each area");

namespace performance_report {
namespace {

using Clock = std::chrono::steady_clock;

constexpr int32_t kGameRunning = 489;      // the front end's state while playing (debug_console.cpp)
constexpr uint32_t kGame = 0x8259B190;     // -> the game object
constexpr int kLogEverySeconds = 10;
constexpr int kCapturesPerArea = 5;
constexpr size_t kLooks = 3;  // frames watched per capture
constexpr size_t kStuttersKept = 25;

// Is anyone looking? (Both switches work while the game runs: Options ->
// Developer.) The panel measures without the report; only the report writes.
bool Measuring() { return REXCVAR_GET(debug_performance_report) || REXCVAR_GET(performance_panel); }

// --- counters the others feed ---------------------------------------------------
// (Doubles in atomics: one writer at a time in practice, nothing lost that matters.)
std::atomic<double> g_gpu_wait{0}, g_shader_ms{0};
std::atomic<uint32_t> g_shaders{0}, g_files{0};
std::atomic<uint64_t> g_write_faults{0};
std::atomic<bool> g_want_places{false}, g_movie{false};

void Add(std::atomic<double>& sum, double ms) {
  double old = sum.load(std::memory_order_relaxed);
  while (!sum.compare_exchange_weak(old, old + ms, std::memory_order_relaxed)) {}
}

// --- what is kept -----------------------------------------------------------------

// Times of many frames: counts per 0.25 ms (the last bucket = everything
// longer), so the slowest 1 % can be told for any length of play.
struct Times {
  static constexpr double kStep = 0.25;
  std::array<uint32_t, 801> count{};
  uint64_t frames = 0;
  void Add(double ms) {
    ++count[std::min(size_t(ms / kStep), count.size() - 1)];
    ++frames;
  }
  double LowFps() const {  // the frame rate 99 % of the frames reach
    uint64_t seen = 0;
    const uint64_t wanted = uint64_t(std::ceil(double(frames) * 0.99));
    for (size_t i = 0; i < count.size(); ++i) {
      seen += count[i];
      if (seen >= wanted) return 1000.0 / ((double(i) + 0.5) * kStep);
    }
    return 0;
  }
};

// Sums over a stretch of play (a second, ten seconds, an area, the session).
struct Sums {
  uint64_t frames = 0;
  double ms = 0;           // start to start
  double pace = 0;         // of it: waiting for the frame's start time (the cap)
  double gpu_wait = 0;     // the main thread waiting for the graphics card
  double swap = 0;         // showing the picture (V-sync)
  double shaders_ms = 0;
  uint32_t shaders = 0, files = 0;
  uint64_t write_faults = 0;
  // From the system, per second of play.
  double seconds = 0, main_thread = 0, game = 0, whole_pc = 0;
  uint64_t page_faults = 0;
  // From the GPU's own clock.
  double gpu_ms = 0;
  uint64_t gpu_frames = 0;

  void operator+=(const Sums& o) {
    frames += o.frames; ms += o.ms; pace += o.pace; gpu_wait += o.gpu_wait; swap += o.swap;
    shaders_ms += o.shaders_ms; shaders += o.shaders; files += o.files; write_faults += o.write_faults;
    seconds += o.seconds; main_thread += o.main_thread; game += o.game; whole_pc += o.whole_pc;
    page_faults += o.page_faults; gpu_ms += o.gpu_ms; gpu_frames += o.gpu_frames;
  }
  double Frame() const { return frames ? ms / double(frames) : 0; }
  double Fps() const { return ms > 0 ? double(frames) * 1000.0 / ms : 0; }
  // The processor's part of a frame: what is left without the waits.
  double Work() const { return frames ? std::max(0.0, ms - pace - gpu_wait - swap) / double(frames) : 0; }
  double Gpu() const { return gpu_frames ? gpu_ms / double(gpu_frames) : 0; }
  double MainThread() const { return seconds > 0 ? main_thread / seconds : -1; }
};

struct Costly {  // one kind of thing drawn in a watched frame
  std::string kind, picture, object;
  int draws = 0;
  double ms = 0, cover = 0;
  bool has_place = false;
  float place[3] = {};
};

struct Area {
  Sums sums;
  Times times;
  std::map<std::string, double> effects;  // GPU ms per kind of draw
  // The slowest second and where player 1 stood.
  double worst_fps = 1e9;
  float worst_place[3] = {};
  // The heaviest watched frame.
  int captures = 0;
  double captured_gpu = 0;
  float captured_place[3] = {};
  std::vector<Costly> costly;
};

struct Stutter {
  double at_s = 0, ms = 0;
  std::string area, cause;
  float place[3] = {};
};

// One second, handed from the game's main thread to ours.
struct Second {
  Sums sums;
  std::vector<float> frame_ms;
  bool playing = false;
  std::string area;
  float place[3] = {};
};

// Everything below g_mutex: the main thread adds, our thread and the screen read.
std::mutex g_mutex;
std::deque<Second> g_seconds;  // finished, not yet looked at
std::map<std::string, Area> g_areas;
std::vector<Stutter> g_stutters;
uint64_t g_stutter_count = 0;
Sums g_session, g_window;
Times g_session_times, g_window_times;
std::map<std::string, double> g_effects;
std::map<std::string, int> g_owners, g_functions;
int g_samples = 0;
pc_load::Facts g_facts;
bool g_have_facts = false;
double g_video_used = 0, g_video_budget = 0, g_video_card = 0, g_video_worst = 0;
pc_load::Load g_load;
Live g_live;
std::deque<float> g_recent_ms;  // the screen's graph
std::atomic<double> g_latest_gpu{0};
Clock::time_point g_started;

// --- the main thread's side ---------------------------------------------------------

uint32_t Word(uint32_t address) {
  uint32_t v;
  std::memcpy(&v, GuestPtr(rex::system::kernel_memory()->virtual_membase(), address), 4);
  return std::byteswap(v);
}

// Player 1's place (or the first player's who has a character), the area it is
// in: "L1 <the zone's name>". Main thread, in play.
bool WhereIsThePlayer(std::string& area, float place[3]) {
  uint32_t actor = 0;
  for (int p = 0; p < 4 && !actor; ++p) {
    actor = more_players::TitanOfPlayer(p);  // (riding: the titan is the body that moves)
    if (!actor) actor = more_players::CharacterOfPlayer(p);
  }
  if (!actor || !guest_memory::Readable(actor, 48)) return false;
  const uint32_t zone = Word(actor + 40), matrix = Word(actor + 44);
  if (!matrix || !guest_memory::Readable(matrix + 48, 12)) return false;
  for (uint32_t i = 0; i < 3; ++i) place[i] = std::bit_cast<float>(Word(matrix + 48 + 4 * i));
  // The level: the game's number for it (+18, a byte) into its list (+0xAC);
  // a level's name is the text at its +0x20.
  static uint32_t last_zone = 0, last_level = ~0u;
  static uint64_t last_key = 0;
  static std::string last_area;
  const uint32_t game = Word(kGame);
  const uint32_t level = Word(game + 16) >> 8 & 0xFF;
  const uint64_t key = zone && guest_memory::Readable(zone, 16) ? uint64_t(Word(zone + 8)) << 32 | Word(zone + 12) : 0;
  if (zone != last_zone || level != last_level || key != last_key) {
    last_zone = zone;
    last_level = level;
    last_key = key;
    std::string name = "level ?";
    if (level < 32) {
      const uint32_t entry = Word(game + 0xAC + 4 * level);
      const uint32_t text = entry && guest_memory::Readable(entry, 0x24) ? Word(entry + 0x20) : 0;
      if (text && guest_memory::Readable(text, 16)) {
        const char* t = reinterpret_cast<const char*>(
            GuestPtr(rex::system::kernel_memory()->virtual_membase(), text));
        name.assign(t, strnlen(t, 15));
      }
    }
    last_area = name + " " + (key ? name_keys::NameOf(key) : std::string("(no area)"));
  }
  area = last_area;
  return true;
}

// What made one long frame long, from what is known about it.
std::string CauseOf(double excess, const Sums& f) {
  if (f.shaders_ms > excess * 0.4) return fmt::format("built {} new shader(s), {:.0f} ms", f.shaders, f.shaders_ms);
  if (f.gpu_wait > excess * 0.4) return fmt::format("waited {:.0f} ms for the graphics card", f.gpu_wait);
  if (f.swap > excess * 0.4) return fmt::format("{:.0f} ms showing the picture (screen / driver)", f.swap);
  if (f.pace > excess * 0.4) return fmt::format("the wait for the frame's start took too long ({:.0f} ms)", f.pace);
  if (f.files) return fmt::format("loading: {} file(s) of the game opened", f.files);
  return "the game's own work, or the PC was busy with something else";
}

// A watched frame's draws, added up (game thread, inside the renderer's
// Collect; the area is the one the player is in now).
std::string g_capture_area;
double g_capture_gpu = 0;
float g_capture_place[3] = {};
std::atomic<int> g_capture{0};  // 0 idle, 1 places wanted, 2 asked, 3 = done, let a few frames pass
Clock::time_point g_captured_at;

void OnCosts(const std::vector<native::GpuFrameListing::Cost>& costs) {
  std::vector<Costly> all;
  for (const auto& c : costs) {
    const size_t a = c.label.find('\t'), b = a == std::string::npos ? a : c.label.find('\t', a + 1);
    if (b == std::string::npos) continue;
    Costly one;
    one.kind = c.label.substr(0, a);
    one.picture = c.label.substr(a + 1, b - a - 1);
    one.has_place = std::sscanf(c.label.c_str() + b + 1, "%f %f %f", &one.place[0], &one.place[1], &one.place[2]) == 3;
    // The same kind and picture within 15 units = one thing on screen.
    auto same = std::find_if(all.begin(), all.end(), [&](const Costly& o) {
      if (o.kind != one.kind || o.picture != one.picture || o.has_place != one.has_place) return false;
      double d = 0;
      for (int i = 0; i < 3; ++i) d += (o.place[i] - one.place[i]) * (o.place[i] - one.place[i]);
      return d < 15.0 * 15.0;
    });
    if (same == all.end()) {
      all.push_back(one);
      same = all.end() - 1;
    }
    ++same->draws;
    same->ms += c.us * 1e-3;
    same->cover += c.cover;
  }
  // THREE FRAMES, THE MIDDLE VALUE (one frame alone may catch another program
  // on the graphics card: a pass measured 0.97 ms once and 0.17 on average).
  static std::vector<std::vector<Costly>> looks;
  looks.push_back(std::move(all));
  if (looks.size() < kLooks) {
    g_capture = 1;  // the next frame's listener asks again
    return;
  }
  all = looks.back();
  for (Costly& c : all) {
    std::vector<double> times;
    for (const auto& look : looks) {
      // (Things move a little between two frames: the nearest one of its kind.)
      const Costly* same = nullptr;
      double best = 15.0 * 15.0;
      for (const Costly& o : look) {
        if (o.kind != c.kind || o.picture != c.picture || o.has_place != c.has_place) continue;
        double d = 0;
        for (int i = 0; i < 3; ++i) d += (o.place[i] - c.place[i]) * (o.place[i] - c.place[i]);
        if (d < best) {
          best = d;
          same = &o;
        }
      }
      times.push_back(same ? same->ms : 0.0);
    }
    std::sort(times.begin(), times.end());
    c.ms = times[times.size() / 2];
  }
  looks.clear();
  std::sort(all.begin(), all.end(), [](const Costly& a, const Costly& b) { return a.ms > b.ms; });
  if (all.size() > 8) all.resize(8);
  for (Costly& c : all) {
    if (c.has_place) c.object = name_keys::ObjectNear(c.place, 6.0f);
  }
  {
    std::lock_guard lock(g_mutex);
    Area& area = g_areas[g_capture_area];
    ++area.captures;
    if (g_capture_gpu >= area.captured_gpu) {
      area.captured_gpu = g_capture_gpu;
      std::copy_n(g_capture_place, 3, area.captured_place);
      area.costly = std::move(all);
    }
  }
  g_want_places = false;
  g_captured_at = Clock::now();
  g_capture = 3;
}

// Once in every area, and again where it is clearly heavier than last time.
void MaybeCapture(bool playing, const std::string& area, const float place[3], double seconds_here) {
  switch (g_capture.load()) {
    case 0: {
      if (!playing || seconds_here < 3 || !REXCVAR_GET(debug_performance_draws)) return;
      if (std::chrono::duration<double>(Clock::now() - g_captured_at).count() < 5) return;
      const double gpu = g_latest_gpu.load();
      if (gpu <= 0) return;
      {
        std::lock_guard lock(g_mutex);
        const Area& a = g_areas[area];
        if (a.captures >= kCapturesPerArea || (a.captures && gpu < a.captured_gpu * 1.2 + 0.1)) return;
      }
      g_capture_area = area;
      g_capture_gpu = gpu;
      std::copy_n(place, 3, g_capture_place);
      g_want_places = true;  // from the next frame on, draws note where they stand
      g_capture = 1;
      return;
    }
    case 1: {
      native::GpuFrameListing* listing = native::ActiveGpuFrameListing();
      if (listing && listing->RequestOne(&OnCosts)) {
        g_capture = 2;
      } else {
        g_want_places = false;
        g_captured_at = Clock::now();  // (try again in 5 s)
        g_capture = 0;
      }
      return;
    }
    case 3:
      if (std::chrono::duration<double>(Clock::now() - g_captured_at).count() > 0.5) g_capture = 0;
      return;
    default: return;  // asked: OnCosts ends it
  }
}

void OnFrameEnd(void*) {
  static Clock::time_point previous;
  static Second second;
  static std::string area;
  static float place[3] = {};
  static double usual_ms = 0;      // the usual frame time lately (for "long" frames)
  static double seconds_here = 0;  // in play without a break
  static uint64_t faults_seen = 0;

  const Clock::time_point now = Clock::now();
  if (previous == Clock::time_point{}) {
    pc_load::ThisIsTheMainThread();
    previous = now;
    return;
  }
  const double ms = std::chrono::duration<double, std::milli>(now - previous).count();
  previous = now;
  if (!Measuring()) {
    if (second.sums.frames) second = Second{};
    usual_ms = seconds_here = 0;
    return;
  }
  const pddi::FrameTiming& timing = pddi::LastFrameTiming();
  Sums f;
  f.frames = 1;
  f.ms = ms;
  f.pace = std::min(frame_rate::TakePaceWaitMsForReport(), ms);
  f.gpu_wait = std::min(g_gpu_wait.exchange(0.0, std::memory_order_relaxed), ms);
  f.swap = timing.swap_ms;
  f.shaders_ms = g_shader_ms.exchange(0.0, std::memory_order_relaxed);
  f.shaders = g_shaders.exchange(0, std::memory_order_relaxed);
  f.files = g_files.exchange(0, std::memory_order_relaxed);
  const uint64_t faults = g_write_faults.load(std::memory_order_relaxed);
  f.write_faults = faults - faults_seen;
  faults_seen = faults;

  // (A movie over the level has its own pace: twelve "long frames" once.)
  const bool movie = g_movie.exchange(false, std::memory_order_relaxed);
  const bool playing = !movie && more_players::InPlay() && !more_players::Loading() &&
                       fight_tree::CurrentFrontEnd().state == kGameRunning && WhereIsThePlayer(area, place);
  if (playing != second.playing) {  // a new stretch: the started second is dropped
    second = Second{};
    second.playing = playing;
    usual_ms = 0;
    seconds_here = 0;
  }
  second.sums += f;
  second.frame_ms.push_back(float(ms));

  if (playing) {
    // LONG FRAMES. The first seconds after a loading screen don't count (the
    // game's fade-in), nor the frames around a watched one (our own doing).
    if (seconds_here >= 2 && usual_ms > 0 && ms > 25 && ms > usual_ms * 3 && g_capture.load() == 0) {
      Stutter s;
      s.at_s = std::chrono::duration<double>(now - g_started).count();
      s.ms = ms;
      s.area = area;
      s.cause = CauseOf(ms - usual_ms, f);
      std::copy_n(place, 3, s.place);
      std::lock_guard lock(g_mutex);
      ++g_stutter_count;
      g_stutters.push_back(std::move(s));
      if (g_stutters.size() > kStuttersKept) {  // the longest ones stay
        g_stutters.erase(std::min_element(g_stutters.begin(), g_stutters.end(),
                                          [](const Stutter& a, const Stutter& b) { return a.ms < b.ms; }));
      }
    }
    usual_ms = usual_ms > 0 ? usual_ms * 0.95 + std::min(ms, usual_ms * 3) * 0.05 : ms;
  }
  MaybeCapture(playing, area, place, seconds_here);

  if (second.sums.ms >= 1000.0) {
    second.area = playing ? area : std::string();
    std::copy_n(place, 3, second.place);
    seconds_here += second.sums.ms / 1000.0;
    {
      std::lock_guard lock(g_mutex);
      if (g_seconds.size() < 30) g_seconds.push_back(std::move(second));
    }
    second = Second{};
    second.playing = playing;
  }
}

// --- the verdict --------------------------------------------------------------------------

// What kept the frame rate from being higher, in words.
std::string LimitOf(const Sums& s) {
  if (!s.frames) return "nothing measured";
  const double frame = s.Frame(), n = double(s.frames);
  if (s.pace / n > frame * 0.08) return "the frame-rate cap (this PC could do more)";
  if (s.gpu_wait / n > frame * 0.15) return "the graphics card";
  if (s.swap / n > frame * 0.3) return "the screen (V-sync or the driver)";
  // The rest is the main thread's. Was it really running all that time? The
  // system's clock for it says: far less = something kept it from running.
  const double share = s.MainThread(), expected = s.Work() / frame;
  if (share >= 0 && share < expected * 0.7) {
    return fmt::format("the game's main thread, held up {:.0f}% of the time (another program, the disk or a driver)",
                       100.0 * (1.0 - share / expected));
  }
  return "the processor (the game's main thread)";
}

std::string Place(const float p[3]) { return fmt::format("{:.1f} {:.1f} {:.1f}", p[0], p[1], p[2]); }

std::string DescribeCostly(const Costly& c) {
  std::string out = fmt::format("{:6.2f} ms  {}", c.ms, c.kind);
  if (c.draws > 1) out += fmt::format(" x{}", c.draws);
  if (c.cover > 0.005) out += fmt::format(", {:.1f} screens' worth of pixels", c.cover);
  if (c.has_place) out += ", at " + Place(c.place);
  if (!c.object.empty()) out += ", by \"" + c.object + "\"";
  if (!c.picture.empty()) out += " (" + c.picture + ")";
  return out;
}

// The page of text. g_mutex held.
std::string Write() {
  std::string out = "MIND OVER RECOMP: PERFORMANCE REPORT\n====================================\n";
  static const session_log::Pc pc = session_log::ThisPc();  // (files / the registry: read once)
  out += fmt::format("Version        {} ({})\n", build_version::Label(), *build_version::Commit() ? build_version::Commit() : "?");
  out += fmt::format("System         {}\n", pc.system);
  out += fmt::format("Processor      {}, {} threads{}\n", pc.cpu, std::thread::hardware_concurrency(),
                     !g_have_facts ? "" : g_facts.fma ? (g_facts.avx2 ? "" : ", no AVX2") : ", NO FMA");
  out += fmt::format("Graphics card  {}{}\n", version_overlay::GraphicsCard(),
                     g_video_card > 0 ? fmt::format(", {:.1f} GB", g_video_card / 1024) : "");
  out += fmt::format("Memory         {:.1f} GB, {:.1f} GB free while playing\n", pc.ram_gb, g_load.free_ram_mb / 1024);
  if (g_have_facts && !g_facts.power.empty()) out += fmt::format("Power          {}\n", g_facts.power);
  if (g_have_facts) {
    out += fmt::format("Short sleeps   1 ms takes {:.2f} ms on average, {:.2f} at worst ({}){}\n", g_facts.sleep_1ms_average,
                       g_facts.sleep_1ms_worst, g_facts.sleep_kind, g_facts.sleep_1ms_average > 2.5 ? "  <- COARSE: uneven frames" : "");
  }
  out += "Settings       ";
  for (const char* name : {"renderer", "fps_cap", "present_vsync", "render_resolution", "render_scale", "anti_aliasing",
                           "particle_resolution", "motion_blur", "depth_of_field", "split_screen", "fullscreen"}) {
    out += fmt::format("{} {}, ", name, rex::cvar::GetFlagByName(name));
  }
  out.resize(out.size() - 2);
  out += "\n\n";

  const Sums& s = g_session;
  if (!s.frames) return out + "Nothing played yet (menus and loading screens don't count).\n";
  out += fmt::format("PLAYED {:.0f} s: {:.1f} fps on average, slowest 1% {:.1f} fps\n", s.ms / 1000, s.Fps(),
                     g_session_times.LowFps());
  out += "HELD BACK BY   " + LimitOf(s) + "\n";
  const double n = double(s.frames);
  out += fmt::format("One frame      {:.2f} ms = processor {:.2f}, waiting for the graphics card {:.2f}, showing the "
                     "picture {:.2f}, spare (the cap) {:.2f}\n",
                     s.Frame(), s.Work(), s.gpu_wait / n, s.swap / n, s.pace / n);
  if (s.gpu_frames) out += fmt::format("Graphics card  {:.2f} ms of work per frame\n", s.Gpu());
  if (s.seconds > 0) {
    out += fmt::format("Processor use  main thread {:.0f}% of one core, the game {:.0f}% of the PC, everything together "
                       "{:.0f}%\n",
                       100 * s.main_thread / s.seconds, 100 * s.game / s.seconds, 100 * s.whole_pc / s.seconds);
    out += fmt::format("Memory use     {:.0f} MB; {:.0f} page faults and {:.0f} watched writes a second\n", g_load.memory_mb,
                       double(s.page_faults) / s.seconds, double(s.write_faults) / s.seconds);
  }
  if (g_video_card > 0) {
    out += fmt::format("Video memory   {:.0f} MB used (at most {:.0f}) of {:.0f} MB allowed{}\n", g_video_used, g_video_worst,
                       g_video_budget, g_video_worst > g_video_budget * 0.95 ? "  <- FULL: slow" : "");
  }
  out += fmt::format("Shaders built  {} while playing, {:.0f} ms\n", s.shaders, s.shaders_ms);

  // The areas, heaviest first. By the work they need, not by the frame rate:
  // under a cap every area runs at the same speed, yet some are close to the edge.
  std::vector<std::pair<double, const std::string*>> order;
  for (const auto& [name, a] : g_areas) {
    if (a.sums.seconds >= 2 || a.captures) order.push_back({std::max(a.sums.Work(), a.sums.Gpu()), &name});
  }
  std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  out += "\nTHE HEAVIEST AREAS (coordinates: debug console `goto 1 <x> <y> <z>`)\n";
  for (size_t i = 0; i < order.size() && i < 10; ++i) {
    const Area& a = g_areas[*order[i].second];
    out += fmt::format("{}. {}: {:.1f} fps (slowest 1% {:.1f}), processor {:.2f} ms, graphics card {:.2f} ms, {:.0f} s\n",
                       i + 1, *order[i].second, a.sums.Fps(), a.times.LowFps(), a.sums.Work(), a.sums.Gpu(),
                       a.sums.ms / 1000);
    out += "     limit: " + LimitOf(a.sums) + "\n";
    if (a.worst_fps < 1e9) out += fmt::format("     slowest second: {:.1f} fps, player at {}\n", a.worst_fps, Place(a.worst_place));
    if (!a.costly.empty()) {
      out += fmt::format("     what the graphics card spent the most on, player at {}:\n", Place(a.captured_place));
      for (const Costly& c : a.costly) out += "     " + DescribeCostly(c) + "\n";
    }
  }

  auto effects = std::vector<std::pair<std::string, double>>(g_effects.begin(), g_effects.end());
  std::sort(effects.begin(), effects.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
  if (!effects.empty() && s.gpu_ms > 0) {
    out += "\nGRAPHICS CARD, BY KIND OF WORK (all of the play time)\n";
    for (const auto& [kind, ms] : effects) {
      if (ms / s.gpu_ms < 0.01) break;
      out += fmt::format("  {:3.0f}%  {:.2f} ms  {}\n", 100 * ms / s.gpu_ms, ms / double(s.gpu_frames), kind);
    }
  }

  const auto top = [&](const std::map<std::string, int>& counts, size_t rows) {
    auto v = std::vector<std::pair<std::string, int>>(counts.begin(), counts.end());
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    for (size_t i = 0; i < v.size() && i < rows; ++i) {
      out += fmt::format("  {:4.1f}%  {}\n", 100.0 * v[i].second / g_samples, v[i].first);
    }
  };
  if (g_samples > 0) {
    out += fmt::format("\nPROCESSOR: WHERE THE GAME'S MAIN THREAD WAS ({} looks; waiting shows as the system)\n", g_samples);
    top(g_owners, 10);
    out += "  the single places:\n";
    top(g_functions, 20);
  }

  out += fmt::format("\nLONG FRAMES: {} in all; the longest:\n", g_stutter_count);
  auto stutters = g_stutters;
  std::sort(stutters.begin(), stutters.end(), [](const Stutter& a, const Stutter& b) { return a.ms > b.ms; });
  for (const Stutter& t : stutters) {
    out += fmt::format("  {:4.0f} ms  {:02d}:{:02d} after the start, {} at {}: {}\n", t.ms, int(t.at_s) / 60, int(t.at_s) % 60,
                       t.area, Place(t.place), t.cause);
  }
  return out;
}

// --- our thread --------------------------------------------------------------------------------

// (Written beside the old one, then put in its place: a player who copies the
// file while the game runs never gets half a page.)
void Save(const std::string& text) {
  const std::string log = rex::cvar::GetFlagByName("log_file");
  if (log.empty()) return;
  std::filesystem::path path(log);
  path.replace_filename(path.stem().string() + "-performance.txt");
  std::filesystem::path part = path;
  part += ".part";
  std::FILE* f = std::fopen(part.string().c_str(), "w");
  static bool warned = false;
  if (!f) {
    if (!warned) REXLOG_WARN("Performance: can't write {}", part.string());
    warned = true;
    return;
  }
  const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
  std::fclose(f);
  std::error_code ec;
  if (ok) std::filesystem::rename(part, path, ec);
  static bool told = false;
  if (ok && !ec && !told) REXLOG_INFO("Performance: the report is in {}", path.string());
  told = true;
}

void UpdateLive(const Second& s, const Sums& now, double low) {
  Live live;
  live.valid = true;
  live.lines.push_back(fmt::format("{:.0f} FPS   1% LOW {:.0f}   {:.1f} MS", now.Fps(), low, now.Frame()));
  live.lines.push_back("LIMIT: " + LimitOf(now));
  std::string gpu = fmt::format("GRAPHICS CARD {:.1f} MS", now.Gpu());
  if (g_video_card > 0) gpu += fmt::format("   MEMORY {:.1f} OF {:.1f} GB", g_video_used / 1024, g_video_card / 1024);
  live.lines.push_back(gpu);
  live.lines.push_back(fmt::format("PROCESSOR {:.1f} MS   MAIN THREAD {:.0f}%   GAME {:.0f}%   WHOLE PC {:.0f}%", now.Work(),
                                   100 * std::max(0.0, g_load.main_thread), 100 * std::max(0.0, g_load.game),
                                   100 * std::max(0.0, g_load.whole_pc)));
  if (s.playing) {
    live.lines.push_back("AREA " + s.area + "   AT " + Place(s.place));
    if (const auto it = g_areas.find(s.area); it != g_areas.end() && !it->second.costly.empty()) {
      const Costly& c = it->second.costly.front();
      live.lines.push_back(fmt::format("HEAVIEST HERE: {} {:.1f} MS{}", c.kind, c.ms,
                                       c.object.empty() ? "" : " (" + c.object + ")"));
    }
  }
  live.frame_ms.assign(g_recent_ms.begin(), g_recent_ms.end());
  g_live = std::move(live);
}

void Watch() {
  const pc_load::Facts facts = pc_load::ReadFacts();
  {
    std::lock_guard lock(g_mutex);
    g_facts = facts;
    g_have_facts = true;
  }
  REXLOG_INFO("Performance: this PC: FMA {}, AVX2 {}, {}; a 1 ms sleep takes {:.2f} ms ({:.2f} at worst)",
              facts.fma ? "yes" : "NO", facts.avx2 ? "yes" : "no", facts.power.empty() ? "power unknown" : facts.power,
              facts.sleep_1ms_average, facts.sleep_1ms_worst);
  std::map<std::string, double> gpu_seen;
  double gpu_seen_ms = 0;
  uint64_t gpu_seen_frames = 0;
  int since_log = 0;
  for (;;) {
    // ~40 looks a second; an odd step, so as not to run in step with the frames.
    std::this_thread::sleep_for(std::chrono::milliseconds(23));
    if (!Measuring()) continue;
    pc_load::Sample();
    Second second;
    {
      std::lock_guard lock(g_mutex);
      if (g_seconds.empty()) continue;
      second = std::move(g_seconds.front());
      g_seconds.pop_front();
    }
    // A second is over: what the system and the GPU say about it.
    const pc_load::Load load = pc_load::ReadLoad();
    const pc_load::Samples samples = pc_load::TakeSamples();
    Sums& now = second.sums;
    if (load.main_thread >= 0) {
      now.seconds = now.ms / 1000;
      now.main_thread = load.main_thread * now.seconds;
      now.game = std::max(0.0, load.game) * now.seconds;
      now.whole_pc = std::max(0.0, load.whole_pc) * now.seconds;
      now.page_faults = load.page_faults;
    }
    std::map<std::string, double> effects;
    double used = 0, budget = 0, card = 0;
    if (native::GpuProfiler* gpu = native::ActiveGpuProfiler()) {
      std::map<std::string, double> all;
      double ms = 0;
      uint64_t frames = 0;
      gpu->Totals(&all, &ms, &frames);
      if (frames >= gpu_seen_frames) {  // (else console `gpu reset` started them again)
        now.gpu_ms = ms - gpu_seen_ms;
        now.gpu_frames = frames - gpu_seen_frames;
        for (const auto& [kind, sum] : all) effects[kind] = sum - gpu_seen[kind];
      }
      gpu_seen = std::move(all);
      gpu_seen_ms = ms;
      gpu_seen_frames = frames;
      gpu->VideoMemory(&used, &budget, &card);
    }
    g_latest_gpu = second.playing ? now.Gpu() : 0;

    std::string line, page;
    {
      std::lock_guard lock(g_mutex);
      g_load = load;
      g_video_used = used;
      g_video_budget = budget;
      g_video_card = card;
      Times times;
      for (float ms : second.frame_ms) {
        times.Add(ms);
        g_recent_ms.push_back(ms);
      }
      while (g_recent_ms.size() > 240) g_recent_ms.pop_front();
      UpdateLive(second, now, times.LowFps());
      if (!second.playing) continue;

      g_session += now;
      g_window += now;
      Area& area = g_areas[second.area];
      area.sums += now;
      for (float ms : second.frame_ms) {
        g_session_times.Add(ms);
        g_window_times.Add(ms);
        area.times.Add(ms);
      }
      for (const auto& [kind, ms] : effects) {
        g_effects[kind] += ms;
        area.effects[kind] += ms;
      }
      if (now.Fps() < area.worst_fps) {
        area.worst_fps = now.Fps();
        std::copy_n(second.place, 3, area.worst_place);
      }
      g_video_worst = std::max(g_video_worst, used);
      g_samples += samples.total;
      for (const auto& [name, count] : samples.owners) g_owners[name] += count;
      for (const auto& [name, count] : samples.functions) g_functions[name] += count;

      if (++since_log >= kLogEverySeconds) {
        since_log = 0;
        const Sums& w = g_window;
        line = fmt::format("last {:.0f} s in {}: {:.1f} fps (1% low {:.1f}); limit: {}; per frame: processor {:.2f} ms, "
                           "GPU wait {:.2f}, GPU work {:.2f}, spare {:.2f}; main thread {:.0f}%, whole PC {:.0f}%, "
                           "video memory {:.0f} of {:.0f} MB, {} watched writes, {} page faults, {} shaders built",
                           w.ms / 1000, second.area, w.Fps(), g_window_times.LowFps(), LimitOf(w), w.Work(),
                           w.gpu_wait / double(w.frames), w.Gpu(), w.pace / double(w.frames),
                           100 * std::max(0.0, w.MainThread()), w.seconds > 0 ? 100 * w.whole_pc / w.seconds : 0, used,
                           budget, w.write_faults, w.page_faults, w.shaders);
        g_window = Sums{};
        g_window_times = Times{};
        page = Write();
      }
    }
    if (!line.empty() && REXCVAR_GET(debug_performance_report)) {
      REXLOG_INFO("Performance: {}", line);
      Save(page);
    }
  }
}

}  // namespace

void Install() {
  g_started = Clock::now();
  g_captured_at = g_started;
  pddi::AddFrameEndListener(&OnFrameEnd, nullptr);
  std::thread(Watch).detach();
}

void NoteGpuWait(double ms) { Add(g_gpu_wait, ms); }
void NoteShaderBuilt(double ms) {
  Add(g_shader_ms, ms);
  g_shaders.fetch_add(1, std::memory_order_relaxed);
}
void NoteWriteFault() { g_write_faults.fetch_add(1, std::memory_order_relaxed); }
void NoteMovieDrawn() { g_movie.store(true, std::memory_order_relaxed); }
void NoteFileOpened() { g_files.fetch_add(1, std::memory_order_relaxed); }
bool WantPlaces() { return g_want_places.load(std::memory_order_relaxed); }

Live Now() {
  std::lock_guard lock(g_mutex);
  return g_live;
}

std::string Text() {
  std::lock_guard lock(g_mutex);
  return Write();
}

}  // namespace performance_report
