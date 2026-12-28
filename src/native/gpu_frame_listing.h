// =============================================================================
// native/gpu_frame_listing.h -- one frame, command by command: what each costs
// =============================================================================
//
// WHY (2026-12-23, findings/73): gpu_profiler.h sums the GPU's time per KIND of
// work ("resolves 23%"). To make a frame cheaper we also need to know WHICH
// copy, WHO reads it, how much of the screen a draw really fills, and in which
// order things happen. Console:
//
//   gpu frame <file> [frames]
//
// watches the next `frames` frames (default 60), then writes one line per
// command of the frame (draw, clear, copy) in the order the GPU gets them:
//
//   * its GPU time: the MEDIAN and the MINIMUM over the watched frames (the
//     minimum hardly moves when another program shares the GPU);
//   * for draws, how many samples passed the depth / stencil test (an
//     occlusion query), as a share of the picture's samples ("cover"): 1.00 =
//     as many as one full-screen layer;
//   * the renderer's own description (material, state, targets, for copies
//     also the draws that read them).
//
// Costs two queries per command, so it only runs when asked. Frames whose
// command list differs from the first watched one are skipped: stand still
// (console `cheat freeze on` helps).
//
// THREADS: Begin / the marks / End on the record thread, Collect on the game
// thread for the same slot after its fence (like GpuProfiler).
// =============================================================================
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include <rex/ui/vulkan/device.h>

namespace native {

class GpuFrameListing {
 public:
  static constexpr uint32_t kMaxCommands = 4000;

  bool Initialize(const rex::ui::vulkan::VulkanDevice* device, size_t slots);
  void Shutdown();

  // Console: watch `frames` frames, then write `path`. Any thread.
  std::string Request(const std::string& path, int frames);

  // The same for the performance report (debug/performance_report.h): ONE
  // frame, each command's label and time handed over instead of a file.
  // `done` runs on the game thread. False = can't now.
  struct Cost {
    std::string label;
    float us = 0, cover = 0;
  };
  using Done = void (*)(const std::vector<Cost>& costs);
  bool RequestOne(Done done);
  // Which text the watched frame's commands get: the full descriptions, or
  // the report's short labels (NativeRenderer::LabelCommands).
  bool wants_labels() const { return done_ != nullptr; }

  // Record thread, once per frame: true = this frame is watched, call the
  // marks. `signature` = what makes two frames "the same" (their commands'
  // kinds); `samples` = samples in one full-screen layer.
  bool Begin(VkCommandBuffer cmd, size_t slot, uint64_t signature, size_t commands);
  // The first watched frame's descriptions (one per command), asked for once.
  bool wants_text() const { return active_ && text_.empty(); }
  void SetText(std::vector<std::string> text) { text_ = std::move(text); }

  // Around one command. Samples: only inside a render pass, around the draw
  // call(s) of command `ci`; `layer_samples` = the target's whole sample count.
  void BeginSamples(VkCommandBuffer cmd, uint32_t ci, double layer_samples);
  void EndSamples(VkCommandBuffer cmd, uint32_t ci);
  void After(VkCommandBuffer cmd, uint32_t ci);  // its end time

  // Game thread, once the slot's submission completed.
  void Collect(size_t slot);

 private:
  struct Slot {
    VkQueryPool times = VK_NULL_HANDLE, samples = VK_NULL_HANDLE;
    bool watched = false;
    uint32_t commands = 0;
    std::vector<uint8_t> has_time, has_samples;
  };
  void Finish();  // writes the file

  const rex::ui::vulkan::VulkanDevice* device_ = nullptr;
  bool ready_ = false;
  double ns_per_tick_ = 1.0;
  PFN_vkCmdWriteTimestamp write_timestamp_ = nullptr;
  PFN_vkGetQueryPoolResults get_results_ = nullptr;
  PFN_vkCmdBeginQuery begin_query_ = nullptr;
  PFN_vkCmdEndQuery end_query_ = nullptr;
  std::vector<Slot> slots_;
  Slot* current_ = nullptr;

  std::mutex mutex_;
  std::atomic<int> wanted_{0};  // frames still to watch
  std::string path_;
  std::atomic<Done> done_{nullptr};  // RequestOne: who gets the result
  bool active_ = false;  // this frame (record thread)
  uint64_t signature_ = 0;
  std::vector<std::string> text_;
  std::vector<double> layer_samples_;
  std::vector<std::vector<float>> us_;   // per command: one time per frame
  std::vector<std::vector<float>> cover_;
  int skipped_ = 0;
};

// The renderer's listing (console `gpu frame`), null before it exists.
GpuFrameListing* ActiveGpuFrameListing();
void SetActiveGpuFrameListing(GpuFrameListing* listing);

}  // namespace native
