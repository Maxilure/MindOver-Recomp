// =============================================================================
// native/gpu_frame_listing.cpp -- see gpu_frame_listing.h
// =============================================================================
#include "gpu_frame_listing.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/instance.h>

namespace native {
namespace {
std::atomic<GpuFrameListing*> g_active{nullptr};
}  // namespace

GpuFrameListing* ActiveGpuFrameListing() { return g_active.load(std::memory_order_acquire); }
void SetActiveGpuFrameListing(GpuFrameListing* listing) { g_active.store(listing, std::memory_order_release); }

bool GpuFrameListing::Initialize(const rex::ui::vulkan::VulkanDevice* device, size_t slots) {
  device_ = device;
  const auto& ifn = device->vulkan_instance()->functions();
  VkPhysicalDeviceProperties props{};
  ifn.vkGetPhysicalDeviceProperties(device->physical_device(), &props);
  if (props.limits.timestampPeriod <= 0.0f) return false;
  ns_per_tick_ = props.limits.timestampPeriod;
  auto get = [&](const char* name) { return ifn.vkGetDeviceProcAddr(device->device(), name); };
  write_timestamp_ = reinterpret_cast<PFN_vkCmdWriteTimestamp>(get("vkCmdWriteTimestamp"));
  get_results_ = reinterpret_cast<PFN_vkGetQueryPoolResults>(get("vkGetQueryPoolResults"));
  begin_query_ = reinterpret_cast<PFN_vkCmdBeginQuery>(get("vkCmdBeginQuery"));
  end_query_ = reinterpret_cast<PFN_vkCmdEndQuery>(get("vkCmdEndQuery"));
  if (!write_timestamp_ || !get_results_ || !begin_query_ || !end_query_) return false;
  slots_.resize(slots);  // (the pools are made at the first request)
  ready_ = true;
  return true;
}

void GpuFrameListing::Shutdown() {
  if (!device_) return;
  const auto& dfn = device_->functions();
  for (Slot& s : slots_) {
    if (s.times) dfn.vkDestroyQueryPool(device_->device(), s.times, nullptr);
    if (s.samples) dfn.vkDestroyQueryPool(device_->device(), s.samples, nullptr);
  }
  slots_.clear();
  ready_ = false;
}

std::string GpuFrameListing::Request(const std::string& path, int frames) {
  if (!ready_) return "gpu frame: this GPU can't time its work\n";
  std::lock_guard<std::mutex> lock(mutex_);
  if (wanted_.load() > 0) return "gpu frame: one is running already\n";
  path_ = path;
  text_.clear();
  us_.clear();
  cover_.clear();
  layer_samples_.clear();
  signature_ = 0;
  skipped_ = 0;
  wanted_.store(std::clamp(frames, 1, 2000));
  return fmt::format("gpu frame: watching {} frames, then {}\n", frames, path);
}

bool GpuFrameListing::RequestOne(Done done) {
  if (!ready_) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  if (wanted_.load() > 0) return false;
  path_.clear();
  text_.clear();
  us_.clear();
  cover_.clear();
  layer_samples_.clear();
  signature_ = 0;
  skipped_ = 0;
  done_ = done;
  wanted_.store(1);
  return true;
}

bool GpuFrameListing::Begin(VkCommandBuffer cmd, size_t slot, uint64_t signature, size_t commands) {
  active_ = false;
  current_ = nullptr;
  if (!ready_ || wanted_.load(std::memory_order_relaxed) <= 0 || slot >= slots_.size()) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  if (commands == 0 || commands + 1 >= kMaxCommands) return false;
  if (signature_ != 0 && signature_ != signature) {
    // Another list than the first watched frame's. Give up on a scene that
    // never repeats: start again from this frame after 300 misses.
    if (++skipped_ < 300) return false;
    skipped_ = 0;
    text_.clear();
    us_.clear();
    cover_.clear();
  }
  signature_ = signature;
  const auto& dfn = device_->functions();
  Slot& s = slots_[slot];
  if (!s.times) {
    VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    info.queryCount = kMaxCommands;
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    if (dfn.vkCreateQueryPool(device_->device(), &info, nullptr, &s.times) != VK_SUCCESS) return false;
    info.queryType = VK_QUERY_TYPE_OCCLUSION;
    if (dfn.vkCreateQueryPool(device_->device(), &info, nullptr, &s.samples) != VK_SUCCESS) return false;
  }
  dfn.vkCmdResetQueryPool(cmd, s.times, 0, kMaxCommands);
  dfn.vkCmdResetQueryPool(cmd, s.samples, 0, kMaxCommands);
  s.commands = uint32_t(commands);
  s.has_time.assign(commands + 1, 0);
  s.has_samples.assign(commands + 1, 0);
  s.watched = true;
  us_.resize(commands);
  cover_.resize(commands);
  layer_samples_.resize(commands, 1.0);
  current_ = &s;
  active_ = true;
  // Stamp 0 = the start; command ci's end is stamp ci + 1.
  write_timestamp_(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s.times, 0);
  s.has_time[0] = 1;
  return true;
}

void GpuFrameListing::BeginSamples(VkCommandBuffer cmd, uint32_t ci, double layer_samples) {
  if (!active_ || ci >= current_->commands) return;
  begin_query_(cmd, current_->samples, ci, VK_QUERY_CONTROL_PRECISE_BIT);
  layer_samples_[ci] = std::max(layer_samples, 1.0);
}
void GpuFrameListing::EndSamples(VkCommandBuffer cmd, uint32_t ci) {
  if (!active_ || ci >= current_->commands) return;
  end_query_(cmd, current_->samples, ci);
  current_->has_samples[ci] = 1;
}
void GpuFrameListing::After(VkCommandBuffer cmd, uint32_t ci) {
  if (!active_ || ci >= current_->commands || current_->has_time[ci + 1]) return;
  write_timestamp_(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, current_->times, ci + 1);
  current_->has_time[ci + 1] = 1;
}

void GpuFrameListing::Collect(size_t slot) {
  if (!ready_ || slot >= slots_.size() || !slots_[slot].watched) return;
  Slot& s = slots_[slot];
  s.watched = false;
  std::lock_guard<std::mutex> lock(mutex_);
  if (wanted_.load() <= 0 || us_.size() != s.commands) return;
  // Each command's time = its stamp minus the stamp before it IN TIME: the
  // plan may run commands in another order than the list's (frame_plan.h).
  std::vector<std::pair<uint64_t, uint32_t>> stamps;
  for (uint32_t i = 0; i <= s.commands; ++i) {
    if (!s.has_time[i]) continue;
    uint64_t t = 0;
    if (get_results_(device_->device(), s.times, i, 1, sizeof(t), &t, sizeof(t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return;
    stamps.emplace_back(t, i);
  }
  std::sort(stamps.begin(), stamps.end());
  for (size_t k = 0; k < stamps.size(); ++k) {
    if (stamps[k].second == 0) continue;
    const uint64_t last = k ? stamps[k - 1].first : stamps[k].first;
    us_[stamps[k].second - 1].push_back(float(double(stamps[k].first - last) * ns_per_tick_ * 1e-3));
  }
  for (uint32_t i = 0; i < s.commands; ++i) {
    if (!s.has_samples[i]) continue;
    uint64_t n = 0;
    if (get_results_(device_->device(), s.samples, i, 1, sizeof(n), &n, sizeof(n), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) continue;
    cover_[i].push_back(float(double(n) / layer_samples_[i]));
  }
  if (wanted_.fetch_sub(1) == 1) Finish();
}

void GpuFrameListing::Finish() {
  auto median = [](std::vector<float> v) {
    if (v.empty()) return 0.0f;
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
  };
  if (const Done done = done_.exchange(nullptr)) {
    std::vector<Cost> costs;
    for (size_t i = 0; i < us_.size() && i < text_.size(); ++i) {
      if (!us_[i].empty()) costs.push_back({text_[i], median(us_[i]), median(cover_[i])});
    }
    done(costs);
    return;
  }
  std::ofstream out(path_);
  size_t frames = 0;
  double total_min = 0, total_median = 0;
  for (const auto& v : us_) {
    frames = std::max(frames, v.size());
    if (v.empty()) continue;
    total_min += *std::min_element(v.begin(), v.end());
    total_median += median(v);
  }
  out << fmt::format("# {} frames, {} commands; GPU microseconds per command: median, minimum | cover = samples passed / one full layer\n",
                     frames, us_.size());
  out << fmt::format("# sums: median {:.0f} us, minimum {:.0f} us\n", total_median, total_min);
  for (size_t i = 0; i < us_.size(); ++i) {
    const std::vector<float>& v = us_[i];
    const std::string time = v.empty() ? "      -       -" : fmt::format("{:7.1f} {:7.1f}", median(v), *std::min_element(v.begin(), v.end()));
    const std::string cover = cover_[i].empty() ? "     -" : fmt::format("{:6.3f}", median(cover_[i]));
    out << fmt::format("{:4d} {} {} | {}\n", i, time, cover, i < text_.size() ? text_[i] : "?");
  }
  out.close();
  REXLOG_INFO("gpu frame: {} frames of {} commands written to {}", frames, us_.size(), path_);
}

}  // namespace native
