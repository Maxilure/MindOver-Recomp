// debug/pc_load.cpp -- see pc_load.h
#include "debug/pc_load.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <string_view>
#include <thread>
#include <unordered_map>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "decomp/cpu_features.h"
#include "precise_sleep.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// (after windows.h)
#include <psapi.h>
#include <powersetting.h>  // PowerGetActiveScheme
#include <powrprof.h>
#pragma comment(lib, "powrprof.lib")
#pragma comment(lib, "advapi32.lib")
#else
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <cstdio>
#include <fstream>
#endif

REXCVAR_DEFINE_BOOL(performance_sampler,
#if defined(_WIN32)
                    true,
#else
                    false,
#endif
                    "CrashMoM",
                    "Performance report: look a few dozen times a second whose code the game's main thread is in "
                    "(the game, the port, the graphics driver, Windows)");

namespace pc_load {
namespace {

// --- whose code an address is -------------------------------------------------

// The recompiled functions by their address in OUR program, sorted: the table
// the recompiler made (guest address -> our function). An address between two
// of them belongs to the one before it. A function we replaced points into
// the port's code instead, far from the others; kLongest keeps an address in
// the port's code from being given to whichever game function lies before it.
constexpr uint64_t kLongest = 256 * 1024;

const std::vector<std::pair<uint64_t, uint32_t>>& GameFunctions() {
  static const auto table = [] {
    std::vector<std::pair<uint64_t, uint32_t>> t;
    for (const PPCFuncMapping* m = PPCFuncMappings; m->host; ++m) {
      t.emplace_back(reinterpret_cast<uint64_t>(m->host), uint32_t(m->guest));
    }
    std::sort(t.begin(), t.end());
    return t;
  }();
  return table;
}

std::string Lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
  }
  return s;
}

// The graphics driver's own files, by the makers' names for them.
bool IsGraphicsDriver(const std::string& file) {
  for (const char* part : {"nvoglv", "nvidia", "nvgpucomp", "nvwgf", "amdvlk", "amdxc", "atio6axx", "igvk", "igc64",
                           "vulkan-1", "libvulkan", "radeon", "libllvm"}) {
    if (file.find(part) != std::string::npos) return true;
  }
  return false;
}

struct Place {
  std::string owner, function;
};

// (File name of the module, does it belong to the system?)
Place InModule(const std::string& path, bool system, bool our_program, uint64_t address, uint64_t offset) {
  const size_t slash = path.find_last_of("/\\");
  const std::string file = slash == std::string::npos ? path : path.substr(slash + 1);
  const std::string low = Lower(file);
  if (our_program) {
    const auto& table = GameFunctions();
    auto it = std::upper_bound(table.begin(), table.end(), std::pair<uint64_t, uint32_t>(address, UINT32_MAX));
    if (it != table.begin()) {
      --it;
      // Inside the block of recompiled code: another one follows close by.
      const bool in_block = it + 1 != table.end() && (it + 1)->first - it->first < kLongest;
      if (in_block && address - it->first < kLongest) {
        return {"the game's own code", fmt::format("game sub_{:08X}", it->second)};
      }
    }
    return {"the port's code", fmt::format("port +0x{:X}", offset & ~uint64_t(0xFF))};
  }
  if (IsGraphicsDriver(low)) return {"the graphics driver", file};
  if (low.find("rexruntime") != std::string::npos || low.find("rexgpu") != std::string::npos) {
    return {"the SDK (runtime)", file};
  }
  if (system) return {"the system (" + file + ")", file};
  // Anything else in our process came from outside: overlays, recorders,
  // antivirus hooks. Worth its own line.
  return {"another program's file (" + file + ")", file};
}

// Collected addresses. Written by Sample (Windows) or the signal handler
// (Linux), read by TakeSamples on the same thread that calls Sample.
constexpr size_t kMaxSamples = 4096;
std::array<uint64_t, kMaxSamples> g_addresses{};
std::atomic<uint32_t> g_count{0};
std::atomic<bool> g_have_main{false};

}  // namespace

// =============================================================================
#if defined(_WIN32)
// =============================================================================
namespace {

HANDLE g_main = nullptr;

uint64_t Ticks(const FILETIME& t) { return uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime; }

std::string Utf8(const wchar_t* text) {
  const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
  if (size <= 1) return {};
  std::string out(size_t(size - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
  return out;
}

std::string Power() {
  std::string out;
  GUID* plan = nullptr;
  if (PowerGetActiveScheme(nullptr, &plan) == ERROR_SUCCESS && plan) {
    wchar_t name[256] = {};
    DWORD size = sizeof(name) - sizeof(wchar_t);
    if (PowerReadFriendlyName(nullptr, plan, nullptr, nullptr, reinterpret_cast<UCHAR*>(name), &size) == ERROR_SUCCESS) {
      out = "power plan " + Utf8(name);
    }
    LocalFree(plan);
  }
  SYSTEM_POWER_STATUS status{};
  if (GetSystemPowerStatus(&status)) {
    if (!out.empty()) out += ", ";
    out += status.ACLineStatus == 0 ? "ON BATTERY" : "plugged in";
    if (status.SystemStatusFlag == 1) out += ", BATTERY SAVER ON";
  }
  return out;
}

Place Where(uint64_t address) {
  HMODULE module = nullptr;
  if (!GetModuleHandleExW(
          GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
          reinterpret_cast<LPCWSTR>(address), &module) ||
      !module) {
    return {"unknown code", "unknown code"};
  }
  wchar_t path[1024] = {};
  GetModuleFileNameW(module, path, 1023);
  const std::string file = Utf8(path);
  // (Drivers live under Windows' folder too: InModule asks for them first.)
  wchar_t windows[MAX_PATH] = {};
  GetSystemWindowsDirectoryW(windows, MAX_PATH - 1);
  const std::string folder = Lower(Utf8(windows)) + "\\";
  const bool system = Lower(file).rfind(folder, 0) == 0;
  return InModule(file, system, module == GetModuleHandleW(nullptr), address,
                  address - reinterpret_cast<uint64_t>(module));
}

}  // namespace

void ThisIsTheMainThread() {
  if (g_have_main.load()) return;
  // A real handle (GetCurrentThread's means "whoever asks").
  if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main,
                      THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0)) {
    g_have_main = true;
  }
}

Load ReadLoad() {
  Load out;
  static uint64_t last_main = 0, last_game = 0, last_idle = 0, last_all = 0, last_faults = 0;
  static std::chrono::steady_clock::time_point last_time;
  const auto now = std::chrono::steady_clock::now();
  // (FILETIMEs count 100 ns.)
  const double elapsed = std::chrono::duration<double>(now - last_time).count() * 1e7;
  const bool first = last_time == std::chrono::steady_clock::time_point{};
  last_time = now;
  FILETIME made, ended, kernel, user, idle;
  if (g_have_main.load() && GetThreadTimes(g_main, &made, &ended, &kernel, &user)) {
    const uint64_t t = Ticks(kernel) + Ticks(user);
    if (!first && last_main) out.main_thread = double(t - last_main) / elapsed;
    last_main = t;
  }
  const double threads = std::max(1u, std::thread::hardware_concurrency());
  if (GetProcessTimes(GetCurrentProcess(), &made, &ended, &kernel, &user)) {
    const uint64_t t = Ticks(kernel) + Ticks(user);
    if (!first) out.game = double(t - last_game) / elapsed / threads;
    last_game = t;
  }
  if (GetSystemTimes(&idle, &kernel, &user)) {  // (kernel includes idle)
    const uint64_t all = Ticks(kernel) + Ticks(user), unused = Ticks(idle);
    if (!first && all > last_all) out.whole_pc = 1.0 - double(unused - last_idle) / double(all - last_all);
    last_all = all;
    last_idle = unused;
  }
  PROCESS_MEMORY_COUNTERS memory{};
  memory.cb = sizeof(memory);
  if (K32GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory))) {
    out.memory_mb = memory.WorkingSetSize / 1048576.0;
    out.page_faults = uint32_t(memory.PageFaultCount - uint32_t(last_faults));  // (a 32-bit counter: may wrap)
    if (first) out.page_faults = 0;
    last_faults = memory.PageFaultCount;
  }
  MEMORYSTATUSEX ram{};
  ram.dwLength = sizeof(ram);
  if (GlobalMemoryStatusEx(&ram)) out.free_ram_mb = ram.ullAvailPhys / 1048576.0;
  return out;
}

bool SamplerAvailable() { return REXCVAR_GET(performance_sampler) && g_have_main.load(); }

void Sample() {
  if (!SamplerAvailable()) return;
  const uint32_t n = g_count.load(std::memory_order_relaxed);
  if (n >= kMaxSamples) return;
  // Between Suspend and Resume: NOTHING that could wait for a lock the
  // stopped thread may hold. Two system calls on a stack buffer, no more.
  CONTEXT context;
  std::memset(&context, 0, sizeof(context));
  context.ContextFlags = CONTEXT_CONTROL;
  if (SuspendThread(g_main) == DWORD(-1)) return;
  const BOOL ok = GetThreadContext(g_main, &context);
  ResumeThread(g_main);
  if (!ok) return;
#if defined(_M_X64) || defined(__x86_64__)
  g_addresses[n] = context.Rip;
#else
  g_addresses[n] = context.Pc;
#endif
  g_count.store(n + 1, std::memory_order_relaxed);
}

// =============================================================================
#else  // Linux
// =============================================================================
namespace {

pid_t g_main_tid = 0;
clockid_t g_main_clock{};
// (slow_load_sampler.cpp uses SIGRTMIN + 12, the runtime SIGRTMIN + 1.)
const int kSignal = SIGRTMIN + 13;

void OnSignal(int, siginfo_t*, void* context) {
  const uint32_t n = g_count.load(std::memory_order_relaxed);
  if (n >= kMaxSamples) return;
#if defined(__x86_64__)
  g_addresses[n] = uint64_t(static_cast<ucontext_t*>(context)->uc_mcontext.gregs[REG_RIP]);
#elif defined(__aarch64__)
  g_addresses[n] = uint64_t(static_cast<ucontext_t*>(context)->uc_mcontext.pc);
#endif
  g_count.store(n + 1, std::memory_order_release);
}

double Seconds(clockid_t clock) {
  timespec t{};
  return clock_gettime(clock, &t) == 0 ? double(t.tv_sec) + t.tv_nsec * 1e-9 : -1;
}

std::string FirstLine(const char* file) {
  std::ifstream in(file);
  std::string line;
  std::getline(in, line);
  return line;
}

std::string Power() {
  const std::string governor = FirstLine("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor");
  return governor.empty() ? "" : "processor governor " + governor;
}

Place Where(uint64_t address) {
  Dl_info info{}, own{};
  if (!dladdr(reinterpret_cast<void*>(address), &info) || !info.dli_fname) return {"unknown code", "unknown code"};
  dladdr(reinterpret_cast<void*>(&GameFunctions), &own);
  const std::string path = info.dli_fname;
  const bool system = path.rfind("/usr/", 0) == 0 || path.rfind("/lib", 0) == 0 || path.rfind("linux-vdso", 0) == 0;
  return InModule(path, system, info.dli_fbase == own.dli_fbase, address,
                  address - reinterpret_cast<uint64_t>(info.dli_fbase));
}

}  // namespace

void ThisIsTheMainThread() {
  if (g_have_main.load()) return;
  g_main_tid = pid_t(syscall(SYS_gettid));
  pthread_getcpuclockid(pthread_self(), &g_main_clock);
  // Always, not only when the sampler starts on: it can be switched on while
  // the game runs, and a signal nobody handles ends the program.
  struct sigaction action{};
  action.sa_sigaction = &OnSignal;
  action.sa_flags = SA_SIGINFO | SA_RESTART;
  sigemptyset(&action.sa_mask);
  sigaction(kSignal, &action, nullptr);
  g_have_main = true;
}

Load ReadLoad() {
  Load out;
  static double last_main = 0, last_game = 0;
  static uint64_t last_idle = 0, last_all = 0, last_faults = 0;
  static std::chrono::steady_clock::time_point last_time;
  const auto now = std::chrono::steady_clock::now();
  const double elapsed = std::chrono::duration<double>(now - last_time).count();
  const bool first = last_time == std::chrono::steady_clock::time_point{};
  last_time = now;
  if (g_have_main.load()) {
    const double t = Seconds(g_main_clock);
    if (!first && last_main > 0 && t >= 0) out.main_thread = (t - last_main) / elapsed;
    last_main = t;
  }
  const double threads = std::max(1u, std::thread::hardware_concurrency());
  const double game = Seconds(CLOCK_PROCESS_CPUTIME_ID);
  if (!first) out.game = (game - last_game) / elapsed / threads;
  last_game = game;
  // /proc/stat: "cpu  user nice system idle iowait irq softirq steal ..."
  if (std::FILE* f = std::fopen("/proc/stat", "r")) {
    unsigned long long v[8] = {};
    if (std::fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6],
                    &v[7]) == 8) {
      uint64_t all = 0;
      for (unsigned long long x : v) all += x;
      const uint64_t idle = v[3] + v[4];
      if (!first && all > last_all) out.whole_pc = 1.0 - double(idle - last_idle) / double(all - last_all);
      last_all = all;
      last_idle = idle;
    }
    std::fclose(f);
  }
  if (std::FILE* f = std::fopen("/proc/self/statm", "r")) {
    unsigned long long size = 0, resident = 0;
    if (std::fscanf(f, "%llu %llu", &size, &resident) == 2) out.memory_mb = resident * double(sysconf(_SC_PAGESIZE)) / 1048576.0;
    std::fclose(f);
  }
  if (std::FILE* f = std::fopen("/proc/meminfo", "r")) {
    char line[128];
    unsigned long long kb = 0;
    while (std::fgets(line, sizeof(line), f)) {
      if (std::sscanf(line, "MemAvailable: %llu kB", &kb) == 1) break;
    }
    out.free_ram_mb = kb / 1024.0;
    std::fclose(f);
  }
  rusage usage{};
  getrusage(RUSAGE_SELF, &usage);
  const uint64_t faults = uint64_t(usage.ru_minflt) + uint64_t(usage.ru_majflt);
  if (!first) out.page_faults = faults - last_faults;
  last_faults = faults;
  return out;
}

bool SamplerAvailable() { return REXCVAR_GET(performance_sampler) && g_have_main.load(); }

void Sample() {
  if (SamplerAvailable()) syscall(SYS_tgkill, getpid(), g_main_tid, kSignal);
}

#endif

// =============================================================================
// Both systems
// =============================================================================

Facts ReadFacts() {
  Facts facts;
  facts.fma = decomp::CpuHasFma();
#if defined(__x86_64__) || defined(_M_X64)
#if DECOMP_GNU_CPUID
  unsigned a = 0, b = 0, c = 0, d = 0;
  facts.avx2 = __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & (1u << 5));
#endif
#endif
  facts.power = Power();
  // The same call the frame pacer sleeps with (frame_rate.cpp).
  facts.sleep_kind = precise_sleep::Kind();
  using Clock = std::chrono::steady_clock;
  constexpr int kSleeps = 20;
  for (int i = 0; i < kSleeps; ++i) {
    const auto start = Clock::now();
    precise_sleep::Until(start + std::chrono::milliseconds(1));
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    facts.sleep_1ms_average += ms / kSleeps;
    facts.sleep_1ms_worst = std::max(facts.sleep_1ms_worst, ms);
  }
  return facts;
}

Samples TakeSamples() {
  Samples out;
  const uint32_t n = std::min<uint32_t>(g_count.load(std::memory_order_acquire), kMaxSamples);
  // An address seen before is known (the loader is asked once per address).
  static std::unordered_map<uint64_t, Place> known;
  if (known.size() > 50000) known.clear();
  std::map<std::string, int> owners, functions;
  for (uint32_t i = 0; i < n; ++i) {
    auto it = known.find(g_addresses[i]);
    if (it == known.end()) it = known.emplace(g_addresses[i], Where(g_addresses[i])).first;
    ++owners[it->second.owner];
    ++functions[it->second.function];
  }
  g_count.store(0, std::memory_order_release);
  out.total = int(n);
  out.owners.assign(owners.begin(), owners.end());
  out.functions.assign(functions.begin(), functions.end());
  const auto more = [](const auto& a, const auto& b) { return a.second > b.second; };
  std::sort(out.owners.begin(), out.owners.end(), more);
  std::sort(out.functions.begin(), out.functions.end(), more);
  return out;
}

}  // namespace pc_load
