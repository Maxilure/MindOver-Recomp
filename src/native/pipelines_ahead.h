// =============================================================================
// native/pipelines_ahead.h -- the GPU programs ready before they are needed
// =============================================================================
//
// WHAT A PIPELINE IS. For every combination of shaders and drawing state
// (blending, depth, cull side, vertex layout...) the graphics driver compiles
// one program, a "pipeline". The renderer meets a combination when something
// is drawn with it for the first time and made it right there, on the game's
// main thread. A frame then waits for a compiler: with nothing in the driver's
// own cache (a first start, a new driver) 52 pipelines took 615 ms in the first
// seconds of Wumpa Island, the slowest 78 ms (findings/57 section 21).
//
// WHAT THIS DOES. A combination is fully described by a small key
// (NativeRenderer::PipelineKey, 32 bytes: our numbers, nothing of the game's).
//   - a list of known keys comes with the port (known_pipelines.inc);
//   - keys met on this PC and not in that list are added to
//     <cache>/native/pipelines.txt, for the next start;
//   - a thread of its own makes them all, beginning at launch, while the
//     intro movies and menus run.
// The game's thread asks Take() before making one itself. If the thread is
// just making that one, it waits for the rest of it instead of starting over.
//
// Flag: native_pipelines_ahead (default on). Log: "Pipelines ahead: ...".
// NEW LIST: play with the flag off or on, then tools/known_pipelines.py merges
// pipelines.txt files into known_pipelines.inc. When PipelineKey or an enum in
// it changes meaning, raise kKeyVersion in the .cpp: old lists are then dropped
// (a stale key costs time, never a wrong picture: it is just never asked for).
// =============================================================================
#pragma once

#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include <rex/ui/vulkan/api.h>

namespace native {

class PipelinesAhead {
 public:
  using Key = std::array<uint8_t, 32>;
  using Make = std::function<VkPipeline(const Key&)>;

  ~PipelinesAhead() { Stop(); }

  // Reads both lists and starts the thread. `make` runs on that thread.
  void Start(Make make, const std::filesystem::path& file);
  // Ends the thread; the pipelines nobody took (the caller destroys them).
  std::vector<VkPipeline> Stop();
  bool running() const { return thread_.joinable(); }

  // The keys on both lists, as stored (the caller fits them to the settings).
  std::vector<Key> Stored();
  // To be made, in this order; ones asked for before are left out.
  void Want(const std::vector<Key>& keys);

  // Game thread: the pipeline for `key` if it was (or is being) made. False:
  // the caller makes it.
  bool Take(const Key& key, VkPipeline& pipeline);
  // Game thread: a key in use, as stored: kept for the next start if new.
  void Remember(const Key& stored);

 private:
  void Run();
  void Save();  // mutex_ not held

  std::mutex mutex_;
  std::condition_variable changed_;
  std::thread thread_;
  Make make_;
  std::filesystem::path file_;
  bool quit_ = false, making_ = false, dirty_ = false;
  Key now_{};                                      // being made (making_)
  std::deque<Key> queue_;
  std::set<Key> seen_;                             // ever queued or taken by the game
  std::vector<std::pair<Key, VkPipeline>> ready_;  // made, not taken yet
  std::set<Key> shipped_;
  std::vector<Key> learned_;                       // this PC's own, in the order met
  std::set<Key> learned_set_;
  int made_ = 0;
  double made_ms_ = 0;
};

}  // namespace native
