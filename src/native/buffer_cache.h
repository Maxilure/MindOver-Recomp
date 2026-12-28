// =============================================================================
// native/buffer_cache.h -- the game's vertex and index buffers, as Vulkan buffers
// =============================================================================
//
// WHAT THIS IS FOR
//   The 3D world is made of static meshes (xnPrimBuffer): the game fills a
//   D3D vertex buffer and a 16-bit index buffer once, at load time, and then
//   draws them every frame. The native renderer uploads each buffer to the
//   PC's GPU once and draws from that copy, so a frame's cost doesn't grow
//   with the size of the level.
//
// WHAT AN UPLOAD DOES
//   Guest memory is big-endian. Vertex data goes through the same "endian
//   mode" the Xbox GPU would apply (from the buffer's fetch constant; 8in32 =
//   swap the 4 bytes of every 32-bit word, which suits floats and D3DCOLOR
//   alike), indices through a 16-bit swap. The swapped copy lands in an
//   upload page and a GPU copy moves it into a device-local buffer. After
//   that the data is ordinary little-endian floats and shorts Vulkan reads
//   directly.
//
// WHEN IT RE-UPLOADS
//   A changed hash (XXH3) means a new upload into a new buffer (the old one
//   may still be in use by frames in flight, so it's freed later). Until
//   2026-11-09 every buffer used in a frame was hashed once per frame: ~2% of
//   the game's main thread on Wumpa Island (findings/57), more on slow CPUs.
//   Now the same WRITE WATCH as the texture cache (write_watch.h): a buffer's
//   pages are write-protected after its hash, and while nothing wrote there
//   the hash is skipped. A buffer caught changing is hashed every frame for a
//   while (cool-down: rewritten buffers would fault on every write), and every
//   watched buffer is hashed anyway once every 32 frames (safety net, logs
//   "changed unseen by the write watch").
//
// MEMORY
//   Buffers come from the SDK's Vulkan Memory Allocator (VMA), which packs
//   many small buffers into few large allocations (a level has hundreds of
//   meshes; Vulkan drivers limit the number of separate allocations).
// =============================================================================

#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <utility>
#include <unordered_map>
#include <vector>

#include <rex/ui/vulkan/api.h>
#include <rex/ui/vulkan/device.h>
#include <rex/ui/vulkan/mem_alloc.h>
#include <rex/ui/vulkan/upload_buffer_pool.h>

#include "frame.h"

#include "write_watch.h"

namespace native {

class BufferCache {
 public:
  explicit BufferCache(const rex::ui::vulkan::VulkanDevice* device);
  ~BufferCache();  // the GPU must be done with everything (caller awaits)

  BufferCache(const BufferCache&) = delete;
  BufferCache& operator=(const BufferCache&) = delete;

  // Start of recording a frame: frees buffers and upload space the GPU no
  // longer uses (`completed` = last finished submission) and starts a new
  // "checked this frame" round.
  void BeginFrame(uint64_t completed);

  // The Vulkan buffer holding `buffer`'s data (host byte order, starting at
  // offset 0), or VK_NULL_HANDLE if it can't be read (logged once). If it's
  // new or its data changed, records the upload into `cmd`, which must not be
  // inside a render pass. `submission` = the tracker index `cmd` will be
  // submitted as.
  VkBuffer Get(const GuestBuffer& buffer, VkCommandBuffer cmd, uint64_t submission);

  // After the frame's last Get, before drawing: makes this frame's uploads
  // visible to the vertex input stage (one barrier for all of them).
  void FinishUploads(VkCommandBuffer cmd);
  // Before submitting `cmd`: makes the upload data visible to the GPU.
  void FlushUploads();

  // The write watch on or off (off for the debug modes the texture cache
  // turns it off for: NativeRenderer::RecordScene).
  void UseWriteWatch(bool on) { use_write_watch_ = on; }

  // Frame's end on the game's thread, before the next frame is made
  // (write_watch.h THE CUT): true = something watched changed.
  bool Cut() { return watch_.Cut(); }
  // How many of the last frame's buffers had to be read from the game's memory
  // without a watch on it (changing ones, or memory that can't be watched).
  uint32_t last_unwatched() const { return last_unwatched_; }
  uint32_t TakeUnwatched() { return std::exchange(unwatched_, 0); }

  // Stats for the renderer's periodic log line.
  size_t buffer_count() const { return entries_.size(); }
  struct CheckStats {
    uint64_t unchanged = 0, hashed = 0, missed = 0;  // like TextureCache::CheckStats
  };
  CheckStats TakeCheckStats() {
    CheckStats s = stats_;
    stats_ = {};
    return s;
  }
  uint64_t bytes_uploaded() const { return bytes_uploaded_; }

 private:
  struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    uint64_t last_submission = 0;  // last frame that used it
  };
  struct Entry {
    Buffer buffer;
    uint64_t content_hash = 0;
    uint64_t checked_round = 0;  // BeginFrame round when the hash was last compared
    uint64_t used_tick = 0;      // verify_tick_ when last used (the cleanup's clock: real time)
    // Write watch: armed at the last hash with this ticket (write_watch.h).
    uint64_t ticket = 0;
    bool watched = false;
    uint32_t cooldown = 0;  // checks left before arming again (it was written)
  };

  void DestroyBuffer(Buffer& buffer);
  bool Upload(Entry& entry, const GuestBuffer& guest, const uint8_t* source, VkCommandBuffer cmd,
              uint64_t submission);

  const rex::ui::vulkan::VulkanDevice* device_;
  VmaAllocator allocator_ = VK_NULL_HANDLE;
  std::unique_ptr<rex::ui::vulkan::VulkanUploadBufferPool> upload_pool_;
  std::unordered_map<uint64_t, Entry> entries_;  // key: address, size, endian
  // Direct-mapped copy of recent lookups in front of entries_ (Get runs ~2x
  // per mesh draw; the map's find was ~0.9% of the game thread uncapped,
  // findings/57 s.16). Map nodes don't move, so the pointers stay good until
  // an erase, which empties this (BeginFrame's cleanup). Key ~0 = empty.
  struct Recent {
    uint64_t key = ~uint64_t(0);
    Entry* entry = nullptr;
  };
  std::array<Recent, 1024> recent_{};
  std::vector<Buffer> graveyard_;                // replaced buffers, freed when unused
  uint64_t round_ = 0;
  // The safety net's clock, as in texture_cache.h: at most one VERIFY TICK
  // per 1/60 s, so each watched buffer is re-hashed about every 0.5 s at any
  // frame rate (per frame it was ~11 hashes a frame at 300 fps on Wumpa
  // Island, ~2 at 60; findings/57 s.16). verify_this_round_ = this round got one.
  uint64_t verify_tick_ = 0;
  bool verify_this_round_ = false;
  std::chrono::steady_clock::time_point last_verify_tick_{};
  bool uploaded_this_frame_ = false;
  uint64_t bytes_uploaded_ = 0;
  WriteWatch watch_;
  bool use_write_watch_ = true;
  CheckStats stats_;
  uint32_t unwatched_ = 0, last_unwatched_ = 0;  // how many; the last one's guest address
  uint32_t missed_logged_ = 0;
};

}  // namespace native
