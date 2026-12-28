// =============================================================================
// native/gpu_profiler.h -- how long the GPU spends on each kind of draw
// =============================================================================
//
// WHY (2026-12-22): every speed-up so far was measured on the CPU (the game's
// main thread, our record thread). Players on small GPUs (issue #42: a
// GeForce 920M laptop) are now held back by the GPU itself: in their slow
// moments our frame end waits 12-15 ms for it, at 1080p and at 720p alike.
// The CPU timers can say THAT the GPU is late, never WHAT it is busy with
// (overlapping particle glows? shadows? the depth-of-field pass?). This
// answers that, on any player's PC, in the log they send us.
//
// HOW: Vulkan timestamp queries. Each frame's command buffer gets a time
// stamp whenever the KIND of work changes (a section: "particles", "the
// world", "resolves" ...). The GPU writes the time when everything before
// the stamp has finished (bottom of the pipe), so the gap between two
// stamps is charged to the section that started at the first. GPUs overlap
// neighbouring draws a little, so a section's share is an estimate; over
// thousands of frames it is a good one. A few dozen stamps per frame cost
// next to nothing.
//
// The results are read when the frame slot comes round again (the renderer
// already waits for that slot's fence), never waiting for the GPU here.
// Every debug_gpu_profile_log_s seconds (default 30) one log line lists the
// sections by time; console `gpu` prints the same at once (debug_console).
//
// THREADS: BeginFrame / Collect run on the game's main thread (PrepareFrame),
// Mark / EndFrame on the record thread for the same slot afterwards; the
// renderer's hand-over between the two threads orders them.
// =============================================================================
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <rex/ui/vulkan/device.h>

namespace native {

class GpuProfiler {
 public:
  // Up to this many stamps a frame; past it the last section keeps the rest.
  static constexpr uint32_t kMaxStamps = 256;

  // false = this GPU / queue can't time (the profiler then does nothing).
  bool Initialize(const rex::ui::vulkan::VulkanDevice* device, size_t slots);
  void Shutdown();

  // At the start of a slot's command buffer, OUTSIDE a render pass (resets
  // its queries) + the first stamp, section `first`.
  void BeginFrame(VkCommandBuffer cmd, size_t slot, const char* first);
  // A section starts here (no stamp if it's the section already running).
  // `section` must be a string that lives for the whole run (a literal).
  void Mark(VkCommandBuffer cmd, const char* section);
  // The frame's last stamp.
  void EndFrame(VkCommandBuffer cmd);
  // Once the slot's previous submission has completed: its times join the
  // sums (and the periodic log line).
  void Collect(size_t slot);

  // The sums since the start, for the performance report (it subtracts what
  // it saw last time): GPU ms per section, all of it, and over how many frames.
  void Totals(std::map<std::string, double>* sections, double* total_ms, uint64_t* frames);
  // Video memory: used by the game / what the system lets it use / on the
  // card, in MB. False = the driver can't say (VK_EXT_memory_budget).
  bool VideoMemory(double* used_mb, double* budget_mb, double* card_mb) const;

  // The current sums as text (console `gpu`), and a fresh start.
  std::string Report();
  void Reset();

 private:
  struct Slot {
    VkQueryPool pool = VK_NULL_HANDLE;
    std::vector<const char*> sections;  // sections[i] started at stamp i
    uint32_t stamps = 0;
    bool ended = false;  // EndFrame ran (a whole frame to read)
  };
  struct Sums {
    std::map<std::string, double> ms;  // per section
    double total_ms = 0;
    double worst_ms = 0;
    uint64_t frames = 0;
  };
  std::string Format(const Sums& sums, const char* what) const;

  const rex::ui::vulkan::VulkanDevice* device_ = nullptr;
  bool ready_ = false;
  double ns_per_tick_ = 1.0;
  uint64_t valid_mask_ = ~0ull;
  PFN_vkCmdWriteTimestamp write_timestamp_ = nullptr;
  PFN_vkGetQueryPoolResults get_results_ = nullptr;
  std::vector<Slot> slots_;
  Slot* current_ = nullptr;
  std::array<uint64_t, kMaxStamps> scratch_{};

  std::mutex mutex_;  // the sums (console reads them from its own thread)
  Sums window_;       // since the last log line
  Sums session_;      // since the start (or `gpu reset`)
  uint64_t last_log_ns_ = 0;
};

// The renderer's profiler (null before the native renderer exists): what
// console `gpu` asks.
GpuProfiler* ActiveGpuProfiler();
// The renderer's latest resolve list (console `gpu resolves`).
void SetResolveListForConsole(std::string list);
std::string ResolveListForConsole();
void SetActiveGpuProfiler(GpuProfiler* profiler);

}  // namespace native
