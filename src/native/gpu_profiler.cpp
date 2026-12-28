// =============================================================================
// native/gpu_profiler.cpp -- GPU time per kind of draw (see gpu_profiler.h)
// =============================================================================
#include "gpu_profiler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <utility>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/instance.h>

REXCVAR_DEFINE_BOOL(gpu_profile, true, "CrashMoM",
                    "Time the native renderer's GPU work per kind of draw (Vulkan timestamps; a log line every "
                    "debug_gpu_profile_log_s seconds, console `gpu`)");
REXCVAR_DEFINE_INT32(debug_gpu_profile_log_s, 30, "CrashMoM",
                     "Seconds between the \"GPU per frame\" log lines (0 = never; console `gpu` still works)");

namespace native {
namespace {

std::atomic<GpuProfiler*> g_active{nullptr};

uint64_t NowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

}  // namespace

std::mutex g_resolve_mutex;
std::string g_resolve_list = "no frame recorded yet\n";
void SetResolveListForConsole(std::string list) {
  std::lock_guard<std::mutex> lock(g_resolve_mutex);
  g_resolve_list = std::move(list);
}
std::string ResolveListForConsole() {
  std::lock_guard<std::mutex> lock(g_resolve_mutex);
  return g_resolve_list;
}

GpuProfiler* ActiveGpuProfiler() { return g_active.load(std::memory_order_acquire); }
void SetActiveGpuProfiler(GpuProfiler* profiler) { g_active.store(profiler, std::memory_order_release); }

bool GpuProfiler::Initialize(const rex::ui::vulkan::VulkanDevice* device, size_t slots) {
  device_ = device;
  if (!REXCVAR_GET(gpu_profile)) {
    REXLOG_INFO("GPU profile: off (gpu_profile = false)");
    return false;
  }
  const auto& ifn = device->vulkan_instance()->functions();
  // How long one tick is, and how many bits of a stamp are real: both from
  // the GPU (timestampPeriod) and the queue family we submit on.
  VkPhysicalDeviceProperties props{};
  ifn.vkGetPhysicalDeviceProperties(device->physical_device(), &props);
  uint32_t family_count = 0;
  ifn.vkGetPhysicalDeviceQueueFamilyProperties(device->physical_device(), &family_count, nullptr);
  std::vector<VkQueueFamilyProperties> families(family_count);
  ifn.vkGetPhysicalDeviceQueueFamilyProperties(device->physical_device(), &family_count, families.data());
  const uint32_t family = device->queue_family_graphics_compute();
  const uint32_t bits = family < family_count ? families[family].timestampValidBits : 0;
  if (bits == 0 || props.limits.timestampPeriod <= 0.0f) {
    REXLOG_INFO("GPU profile: this GPU's queue can't time its work (no timestamps)");
    return false;
  }
  ns_per_tick_ = props.limits.timestampPeriod;
  valid_mask_ = bits >= 64 ? ~0ull : ((1ull << bits) - 1);
  // The SDK's function table has neither of these two: asked of the driver.
  write_timestamp_ = reinterpret_cast<PFN_vkCmdWriteTimestamp>(
      ifn.vkGetDeviceProcAddr(device->device(), "vkCmdWriteTimestamp"));
  get_results_ = reinterpret_cast<PFN_vkGetQueryPoolResults>(
      ifn.vkGetDeviceProcAddr(device->device(), "vkGetQueryPoolResults"));
  if (!write_timestamp_ || !get_results_) {
    REXLOG_WARN("GPU profile: the driver has no timestamp functions");
    return false;
  }
  const auto& dfn = device->functions();
  slots_.resize(slots);
  for (Slot& s : slots_) {
    VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount = kMaxStamps;
    if (dfn.vkCreateQueryPool(device->device(), &info, nullptr, &s.pool) != VK_SUCCESS) {
      REXLOG_WARN("GPU profile: couldn't make a query pool");
      Shutdown();
      return false;
    }
    s.sections.reserve(kMaxStamps);
  }
  ready_ = true;
  last_log_ns_ = NowNs();
  REXLOG_INFO("GPU profile: on ({} ns per tick, {} valid bits)", ns_per_tick_, bits);
  return true;
}

void GpuProfiler::Shutdown() {
  if (!device_) return;
  const auto& dfn = device_->functions();
  for (Slot& s : slots_) {
    if (s.pool) dfn.vkDestroyQueryPool(device_->device(), s.pool, nullptr);
    s.pool = VK_NULL_HANDLE;
  }
  slots_.clear();
  ready_ = false;
  current_ = nullptr;
}

void GpuProfiler::BeginFrame(VkCommandBuffer cmd, size_t slot, const char* first) {
  current_ = nullptr;
  if (!ready_ || slot >= slots_.size()) return;
  Slot& s = slots_[slot];
  device_->functions().vkCmdResetQueryPool(cmd, s.pool, 0, kMaxStamps);
  s.sections.clear();
  s.stamps = 0;
  s.ended = false;
  current_ = &s;
  Mark(cmd, first);
}

void GpuProfiler::Mark(VkCommandBuffer cmd, const char* section) {
  Slot* s = current_;
  if (!s || s->ended) return;
  if (!s->sections.empty() && s->sections.back() == section) return;  // same section goes on
  if (s->stamps + 1 >= kMaxStamps) return;  // keep one for EndFrame
  write_timestamp_(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s->pool, s->stamps++);
  s->sections.push_back(section);
}

void GpuProfiler::EndFrame(VkCommandBuffer cmd) {
  Slot* s = current_;
  if (!s || s->ended) return;
  write_timestamp_(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s->pool, s->stamps++);
  s->ended = true;
  current_ = nullptr;
}

void GpuProfiler::Collect(size_t slot) {
  if (!ready_ || slot >= slots_.size()) return;
  Slot& s = slots_[slot];
  // A frame that never reached EndFrame (nothing to present into) is skipped.
  if (!s.ended || s.stamps < 2) return;
  s.ended = false;  // read once
  const VkResult r =
      get_results_(device_->device(), s.pool, 0, s.stamps, s.stamps * sizeof(uint64_t), scratch_.data(),
                   sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
  if (r != VK_SUCCESS) return;  // not ready (shouldn't happen after the fence): skip, never wait
  std::lock_guard<std::mutex> lock(mutex_);
  double frame_ms = 0;
  for (uint32_t i = 0; i + 1 < s.stamps; ++i) {
    const uint64_t a = scratch_[i] & valid_mask_, b = scratch_[i + 1] & valid_mask_;
    const uint64_t ticks = (b - a) & valid_mask_;  // (a wrapped counter stays right)
    const double ms = double(ticks) * ns_per_tick_ * 1e-6;
    if (ms > 1000.0) return;  // nonsense (a GPU reset, a wrap mid-frame): drop the frame
    frame_ms += ms;
    window_.ms[s.sections[i]] += ms;
    session_.ms[s.sections[i]] += ms;
  }
  for (Sums* sums : {&window_, &session_}) {
    sums->total_ms += frame_ms;
    sums->worst_ms = std::max(sums->worst_ms, frame_ms);
    ++sums->frames;
  }
  const int every = REXCVAR_GET(debug_gpu_profile_log_s);
  const uint64_t now = NowNs();
  if (every > 0 && now - last_log_ns_ >= uint64_t(every) * 1000000000ull) {
    last_log_ns_ = now;
    REXLOG_INFO("{}", Format(window_, fmt::format("last {} s", every).c_str()));
    window_ = Sums{};
  }
}

std::string GpuProfiler::Format(const Sums& sums, const char* what) const {
  if (sums.frames == 0) return fmt::format("GPU profile ({}): no frames timed", what);
  const double n = double(sums.frames);
  std::vector<std::pair<double, std::string>> order;
  for (const auto& [name, ms] : sums.ms) order.push_back({ms, name});
  std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
  std::string out = fmt::format("GPU profile ({}, {} frames): {:.2f} ms per frame on the GPU (worst {:.1f})",
                                what, sums.frames, sums.total_ms / n, sums.worst_ms);
  for (const auto& [ms, name] : order) {
    if (ms / n < 0.005) continue;
    out += fmt::format("; {} {:.2f} ({:.0f}%)", name, ms / n, sums.total_ms > 0 ? 100.0 * ms / sums.total_ms : 0.0);
  }
  return out;
}

std::string GpuProfiler::Report() {
  if (!ready_) return "GPU profile: off (gpu_profile = false, or this GPU can't time)\n";
  std::lock_guard<std::mutex> lock(mutex_);
  return Format(session_, "since start / gpu reset") + "\n" + Format(window_, "since the last log line") + "\n";
}

void GpuProfiler::Totals(std::map<std::string, double>* sections, double* total_ms, uint64_t* frames) {
  std::lock_guard<std::mutex> lock(mutex_);
  *sections = session_.ms;
  *total_ms = session_.total_ms;
  *frames = session_.frames;
}

bool GpuProfiler::VideoMemory(double* used_mb, double* budget_mb, double* card_mb) const {
  if (!device_ || !device_->extensions().ext_EXT_memory_budget) return false;
  const auto& ifn = device_->vulkan_instance()->functions();
  if (!ifn.vkGetPhysicalDeviceMemoryProperties2) return false;
  VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
  VkPhysicalDeviceMemoryProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
  props.pNext = &budget;
  ifn.vkGetPhysicalDeviceMemoryProperties2(device_->physical_device(), &props);
  *used_mb = *budget_mb = *card_mb = 0;
  for (uint32_t i = 0; i < props.memoryProperties.memoryHeapCount; ++i) {
    if (!(props.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
    *used_mb += budget.heapUsage[i] / 1048576.0;
    *budget_mb += budget.heapBudget[i] / 1048576.0;
    *card_mb += props.memoryProperties.memoryHeaps[i].size / 1048576.0;
  }
  return *card_mb > 0;
}

void GpuProfiler::Reset() {
  std::lock_guard<std::mutex> lock(mutex_);
  session_ = Sums{};
  window_ = Sums{};
}

}  // namespace native
