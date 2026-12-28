// =============================================================================
// native/native_renderer.h -- our own Vulkan renderer (roadmap phase 4)
// =============================================================================
//
// WHERE THIS IS GOING (docs/04-native-renderer.md, docs/findings/08)
//   Today the game's picture comes from ReXGlue emulating the Xbox 360's GPU:
//   game -> Radical's renderer (PDDI) -> Microsoft's D3D -> GPU command
//   packets -> emulator -> Vulkan. The native renderer takes the calls at the
//   PDDI level instead (its Xbox backend, the xn* classes, is the only code
//   that talks to D3D) and draws them with Vulkan directly: no EDRAM
//   emulation, no 3-strip tiling, any resolution.
//
// MILESTONE 2 (2026-09-25): the plumbing
//   * Shares the SDK's Vulkan device (the presenter's), so our images can be
//     handed to the window without copies between devices.
//   * Hands its frame to the window with Presenter::RefreshGuestOutput, the
//     same door the emulated GPU uses. The presenter's image can be drawn
//     into but not copied into, so a tiny "present" pass samples our image
//     into it.
//   * F9 (keybind "bind_renderer", changeable in the F4 settings) switches
//     the window between the emulated picture and the native one. While the
//     native one is shown, Presenter::SetGuestOutputExternal(true) tells the
//     emulated GPU to stop refreshing the window (SDK patch 0004).
//
// MILESTONE 3: the game's 2D screens, drawn natively
//   * recorder.cpp watches the game's renderer calls ("shadow mode": the
//     emulated GPU still gets them too) and describes each frame as a list
//     of clears and draws (frame.h).
//   * After each xnDisplay::SwapBuffers (pddi::AddFrameEndListener) this
//     class draws that list into its own 1280x720 image: vertices from the
//     game, its textures through texture_cache.cpp, blending and alpha test
//     as the game's material set them, the "simple" material's shaders
//     rewritten in GLSL (shaders/simple.*).
//   * What isn't drawn yet (other materials, render-to-texture effects) is
//     listed once in the log by the recorder.
//
// MILESTONE 4 (this version, part 1 of 2): the 3D world (docs/findings/10)
//   * Static meshes: their vertex and index buffers go through
//     buffer_cache.cpp (uploaded once, re-checked by hash every frame) and
//     are drawn with the vertex layout their PDDI format flags describe.
//   * Render targets (render_targets.cpp): one image per D3D surface the
//     game draws into (32-bit float depth + 8-bit stencil for depth ones),
//     resolves as copies into images that stand for the resolved textures,
//     and the picture we show is what the game's EndFrame resolves into its
//     frontbuffer (our image of that texture, copied into our frame image).
//   * The game's depth test/write/compare, culling, colour write masks,
//     stencil (two-sided too), viewport per draw, and the simple material's
//     distance fog. The game's reversed depth is its viewport's flipped
//     depth range (guest.h), which Vulkan takes as is.
//   * Pipelines are cached per combination of material, topology, blending,
//     depth/stencil state, culling, colour mask and vertex layout
//     (PipelineKey).
//
// MILESTONE 4, PART 2: characters (docs/findings/11)
//   * Immediate geometry is drawn from the game's own vertex layout (raw
//     words, like meshes), and with indices (BeginIndexedPrims: the
//     characters, skinned by the game's CPU every frame).
//   * Two lit materials rewritten in GLSL: the character material
//     (shaders/character.*: normal map, 4 directional lights with
//     specular, rim light, Fx shadows) and the lit variant of the simple
//     material (shaders/lit.*: lights, point lights). Their many constants
//     don't fit in push constants: each such draw gets a native::LitParams
//     block in a per-frame uniform buffer (descriptor binding 5, now 9).
//
// MILESTONE 4, PART 3: shadows, the digging marker, reflections (findings/12, 13),
// particles and water (findings/14): the particle and water materials read
// the scene's depth / colour copies that the game resolves mid-frame, which
// the render targets stand in for. Water binds nine textures, so a draw's
// set now has 9 texture bindings and its block moved to binding 9.
//
// DUAL MODE (2026-09-27): our picture in a SECOND window
//   native_window.h opens a second window with its own presenter and hands
//   it over with SetWindowPresenter. While it's open our picture goes THERE,
//   and the main window stays on the emulated one: one game, both renderers
//   side by side, live. So the picture has one of three destinations:
//     native window open          -> the native window's presenter
//     else F9 set to native       -> the main window's presenter (presenter_)
//     else                        -> nowhere (nothing recorded or drawn)
//   F9 is ignored while the native window is open (each window already
//   shows one picture); closing the window restores what F9 had chosen.
//
// DEBUG FLAG
//   --debug_native_emulated_resolves (with --readback_resolve=full): sample
//   the emulated GPU's resolved textures instead of ours (findings/10 s. 5).
//
// FLAGS
//   --renderer=emulated        (default) start on the emulated picture
//   --renderer=native          start on the native picture
//   (--native_window: dual mode at start, native_window.h)
//
// THREADS
//   OnFrameEnd runs on the game's main thread; the F9 callback and
//   SetWindowPresenter on the UI thread; Vulkan submissions go to the
//   device's graphics queue 0, taken through VulkanDevice::AcquireQueue (the
//   queue is shared with the emulator and the presenters, and Vulkan queues
//   need external locking).
// =============================================================================

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <rex/cvar.h>
#include <rex/ui/vulkan/api.h>
#include <rex/ui/vulkan/presenter.h>
#include <rex/ui/vulkan/submission_tracker.h>
#include <rex/ui/vulkan/upload_buffer_pool.h>

#include "gpu_frame_listing.h"
#include "gpu_profiler.h"
#include "buffer_cache.h"
#include "frame.h"
#include "pipelines_ahead.h"
#include "render_targets.h"
#include "texture_cache.h"

REXCVAR_DECLARE(std::string, renderer);
REXCVAR_DECLARE(bool, debug_native_emulated_resolves);

namespace rex::ui {
class Presenter;
}
namespace rex::graphics {
class CommandProcessor;
}

namespace native {
// THE CINEMA FRAME (NativeRenderer::UpdateCutsceneSides): a 3D cutscene in a
// wide picture shown as the part between the game's bars, scaled up (the
// Skip prompt then lands below the subtitles). Any thread.
bool CinemaFrameShown();
// The MAIN window shows our picture and it is being recorded (F9 on native,
// no dual window): the port's own draws in the frame (recorder.h
// AddBeforeFrontbuffer) are what the player sees there. Any thread.
bool MainWindowShowsNative();
}  // namespace native

class NativeRenderer {
 public:
  // Returns null (and logs why) if the presenter isn't a Vulkan one or setup
  // fails; the game then simply keeps the emulated picture.
  // `gpu` (may be null): the emulated GPU, read for the game's gamma ramp.
  static std::unique_ptr<NativeRenderer> Create(rex::ui::Presenter* presenter,
                                                const rex::graphics::CommandProcessor* gpu);
  ~NativeRenderer();

  NativeRenderer(const NativeRenderer&) = delete;
  NativeRenderer& operator=(const NativeRenderer&) = delete;

  // Which picture the MAIN window shows (F9). Any thread. While the native
  // window is open the main window shows the emulated picture anyway; this
  // choice applies again once it closes.
  void SetShowNative(bool show);
  bool show_native() const { return show_native_.load(std::memory_order_relaxed); }

  // Dual mode (native_window.h): the second window's presenter, to draw our
  // picture into from now on (the main window goes back to the emulated
  // picture), or null when that window closes. UI thread. The presenter must
  // stay alive until this renderer is destroyed (the game's main thread may
  // be refreshing it while this is called).
  void SetWindowPresenter(rex::ui::Presenter* presenter);

  // --native_only: turns the emulated GPU's drawing off while its picture is
  // on no screen, on again when it is (SDK patch 0009). No-op without the flag.
  void UpdateEmulatedDrawing();

  // --emulated_draw_every: the emulated GPU draws every Nth frame while our
  // picture is drawn too (native_drawn), every frame otherwise or while a
  // photo is taken (SDK patch 0013). Called every frame.
  void UpdateEmulatedFrameRate(bool native_drawn);

  // --emulated_only: F9 and F8 are locked on the emulated picture.
  bool emulated_only() const;

  // Our picture is drawn somewhere (main window on native, or the native
  // window open): an F10 photo can then have both pictures of one frame.
  bool native_drawn() const {
    return show_native() || window_presenter_.load(std::memory_order_relaxed);
  }

 private:
  // Shows which picture the main window has now (overlay_banner.h, ~1.5 s).
  void AnnouncePicture();

  using VulkanPresenter = rex::ui::vulkan::VulkanPresenter;
  using VulkanDevice = rex::ui::vulkan::VulkanDevice;

  // The game's screen size, in ITS pixels (everything it hands us is in
  // these). Our picture is this times the render scale (the
  // `render_resolution` setting, render_targets.h "RENDER SCALE").
  static constexpr uint32_t kWidth = 1280;
  static constexpr uint32_t kHeight = 720;
  static constexpr VkFormat kFrameFormat = VK_FORMAT_R8G8B8A8_UNORM;
  // The depth buffer's format: 32-bit float depth (the game's reversed depth
  // wants float precision near 0) with an 8-bit stencil. Every desktop GPU
  // has one of these two; the first supported one is used.
  static constexpr VkFormat kDepthFormats[] = {VK_FORMAT_D32_SFLOAT_S8_UINT,
                                               VK_FORMAT_D24_UNORM_S8_UINT};
  // Command buffers in flight before the CPU waits for the GPU.
  static constexpr size_t kFramesInFlight = 3;
  // Draws per frame we have descriptor sets for (menus use ~100).
  static constexpr uint32_t kMaxDrawsPerFrame = 4096;

  NativeRenderer(VulkanPresenter* presenter, const rex::graphics::CommandProcessor* gpu);
  bool Initialize();
  void DestroyVulkanObjects();

  static void FrameEndThunk(void* self) { static_cast<NativeRenderer*>(self)->OnFrameEnd(); }
  void OnFrameEnd();

  // RECORD THREAD (2026-11-13, findings/57 s.10): a frame is recorded in two
  // halves. PrepareFrame (game thread): the frame slot, the caches (they read
  // GUEST memory: textures, mesh buffers), uploads, descriptor sets,
  // pipelines = PrepareScene. Then the rest (RecordPasses: the render passes
  // and draws, the present pass, the submit) runs on the "Native Record"
  // thread inside the presenter's refresh, while the game goes on with its
  // next frame; it reads only our own copies (pass_frame_, prepared_). The
  // next OnFrameEnd waits for it first (FinishRecordedFrame). Switch
  // native_record_thread (false = both halves on the game thread, as before).
  // On the record thread as well when PrepareCanWait() (native_prepare_on_thread).
  void BeginSlot();
  bool PrepareCanWait();
  bool PrepareFrame();
  void PrepareScene(VkCommandBuffer cmd, uint64_t submission, VkDescriptorPool descriptor_pool);
  // The presenter's callback (record thread): passes + present + submit.
  bool RecordAndSubmit(VulkanPresenter::VulkanGuestOutputRefreshContext& context);
  // The game's commands in order, from pass_frame_ (inside render passes).
  void RecordPasses(VkCommandBuffer cmd);
  // Ends and submits the prepared commands without a present (the presenter
  // didn't call RecordAndSubmit: its uploads must still reach the GPU).
  void SubmitPrepared();
  // The refresh + RecordAndSubmit for `target` (either thread).
  void RefreshAndSubmit(VulkanPresenter* target);
  // Waits for the record thread's frame, then what follows it on the game
  // thread: native gaps it saw, the cost line, F10 photos (AfterPresent).
  void FinishRecordedFrame();
  void RecordThreadMain();
  // A framebuffer for one of the presenter's guest-output images (cached:
  // the presenter rotates between a few images, each with its own version).
  VkFramebuffer GetPresentFramebuffer(uint64_t image_version, VkImageView image_view);
  // Drops every cached present framebuffer (after the GPU is done with them):
  // when our picture moves to the other window's presenter. The cache only
  // holds as many as ONE presenter rotates through, and ages them by image
  // version, which two presenters number separately.
  void ForgetPresentFramebuffers();
  // Our frame image at `width` x `height` (made at start, re-made when the
  // render resolution changes: waits for the GPU first) + the present
  // pass's descriptor pointing at it.
  bool CreateFrameImage(uint32_t width, uint32_t height);
  void DestroyFrameImage();
  bool ResizeFrameImage(uint32_t width, uint32_t height);

  // A colour-only pass (the present pass).
  VkRenderPass CreateRenderPass(VkFormat format, VkAttachmentLoadOp load_op,
                                VkPipelineStageFlags next_stages, VkAccessFlags next_access);
  // The present pass's pipeline: a fullscreen triangle, no vertex buffers.
  VkPipeline CreatePresentPipeline();

  // Everything about a draw that Vulkan bakes into a pipeline. Compared and
  // hashed as raw bytes, so it has no padding and unused fields stay zero.
  // (Stencil reference and masks are dynamic state, set per draw.)
  struct PipelineKey {
    uint8_t material, topology;
    uint8_t blend_enable, blend_op, blend_src, blend_dst;
    uint8_t depth_test, depth_write, depth_func, cull, colour_mask;
    uint8_t stride, normal_offset, colour_offset, uv_offset;
    uint8_t stencil_enable;
    uint8_t stencil_front[4];  // compare, fail, depth fail, pass
    uint8_t stencil_back[4];
    uint8_t binormal_offset, tangent_offset;
    uint8_t samples;    // the render target's MSAA sample count (VkSampleCountFlagBits)
    uint8_t alpha_to_coverage;  // see MakePipelineKey
    uint8_t soft_glow;  // specialized particle fragment shader (findings/14 s.6)
    uint8_t layer;      // drawn into the low-res particle layer (particle_resolution)
    uint16_t known;     // the simple material's flags compiled in (simple.frag kKnownFlags; 0 = not)
    bool operator==(const PipelineKey& o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }
  };
  static_assert(sizeof(PipelineKey) == 32);
  struct PipelineKeyHash {
    size_t operator()(const PipelineKey& k) const;
  };
  // `has_depth`: whether the game has a depth surface bound for this draw
  // (without one, D3D doesn't test depth, whatever the depth state says).
  // `samples`: its colour surface's sample count (a pipeline must match its
  // render pass's, render_targets.h).
  static PipelineKey MakePipelineKey(const native::DrawCommand& draw, bool has_depth,
                                     VkSampleCountFlagBits samples);
  // The pipeline for a draw (cached by PipelineKey).
  VkPipeline GetPipeline(const native::DrawCommand& draw, bool has_depth,
                         VkSampleCountFlagBits samples, bool soft_glow, bool layer = false,
                         bool plain = false);
  // A key alone says everything a pipeline is made of. Any thread.
  VkPipeline MakePipeline(const PipelineKey& key) const;
  // PIPELINES AHEAD (pipelines_ahead.h): made on a thread of their own before
  // a draw needs them. Keys are stored as with the game's own anti-aliasing
  // (2x) and smooth cut-outs, and fitted to the settings here: at the start
  // and whenever one of the two changes.
  void WantPipelinesAhead();
  native::PipelinesAhead pipelines_ahead_;
  int pipelines_ahead_for_ = -1;  // the settings the last WantPipelinesAhead() was for
  uint32_t pipelines_taken_ = 0;  // since the last cost line: were ready when first drawn
  // `plain`: the shaders as written, nothing compiled in or left out (what
  // debug_frame_plan_check compares against).
  uint32_t pipelines_made_ = 0;     // since the last cost line, and the time they took
  double pipelines_ms_ = 0, pipelines_worst_ms_ = 0;
  // Low-res particles: the pass that puts the layer on a scene surface of
  // `samples` (particle_layer.frag), made on first use.
  VkPipeline GetLayerCompositePipeline(VkSampleCountFlagBits samples);
  std::array<VkPipeline, 4> layer_composite_pipelines_{};
  // A sampler as the game's fetch constant describes it (cached by all its
  // fields: filters, mips, anisotropy, clamping).
  VkSampler GetSampler(const native::SamplerState& state);
  // 1x1 white texture, bound when a draw has no texture (the shader ignores
  // it, but Vulkan wants every binding filled). Cleared to white in the
  // first frame's command buffer.
  bool CreateWhiteTexture();
  // The display gamma ramp (see gamma_image_): uploads it into `cmd` if the
  // game changed it since the last frame.
  bool CreateGammaImage();
  void UpdateGammaRamp(VkCommandBuffer cmd, uint64_t submission);

  VulkanPresenter* presenter_;
  const rex::graphics::CommandProcessor* gpu_;
  const VulkanDevice* device_;
  std::unique_ptr<rex::ui::vulkan::VulkanSubmissionTracker> tracker_;

  std::atomic<bool> show_native_{false};
  // The native window's presenter while that window is open (dual mode).
  std::atomic<VulkanPresenter*> window_presenter_{nullptr};
  // The presenter the last frame went to (main thread): a change means the
  // present framebuffers belong to the other presenter.
  VulkanPresenter* last_target_ = nullptr;
  native::Frame frame_;  // the frame the game just finished (main thread)
  // The frame the record thread draws (swapped with frame_ once prepared):
  // the recorder refills frame_'s storage meanwhile, never this one.
  native::Frame pass_frame_;
  // Between PrepareScene and RecordPasses (both halves of one frame).
  struct SceneState {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    uint64_t submission = 0;
    VkBuffer vertex_buffer = VK_NULL_HANDLE, index_buffer = VK_NULL_HANDLE;
    VkDeviceSize vertex_base = 0, index_base = 0;
    VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;  // the slot's (draw sets)
    bool submitted = false;  // RecordAndSubmit (or SubmitPrepared) ran
    // The frame's immediate vertices and indices: space in the upload pool
    // reserved by PrepareScene (game thread), COPIED by SubmitCommands right
    // before the flush (normally the record thread). ~770 KB a frame on
    // Wumpa Island: the copy was ~3% of the game thread uncapped
    // (findings/57 s.15). The sources live in pass_frame_ (frame_ before the
    // swap: the vectors' storage moves with it) until the next frame's hand-over.
    struct PendingCopy {
      uint8_t* to;
      const void* from;
      size_t bytes;
    };
    std::vector<PendingCopy> copies;
  } scene_;
  // The record thread and its one job (a frame for `job_target_`).
  std::thread record_thread_;
  std::mutex record_mutex_;
  std::condition_variable record_cv_;
  bool record_job_ = false;      // a frame is handed over and not finished
  bool record_quit_ = false;
  VulkanPresenter* job_target_ = nullptr;
  bool prepare_here_ = true;     // this frame's PrepareFrame ran on the game thread
  uint64_t own_pictures_seen_ = 0;  // the newest GuestTexture::revision drawn so far
  uint32_t prepared_here_ = 0, prepared_there_ = 0;  // frames since the last cost line
  uint32_t kept_wrote_ = 0, kept_unwatched_ = 0;     // ... and why some stayed
  bool job_deferred_ = false;    // a frame went to the thread: finish it next time
  double job_main_ms_ = 0;       // the game thread's half of that frame
  double job_thread_ms_ = 0;     // the record thread's half (under record_mutex_)
  // FRESH INPUT (setting native_fresh_input, findings/73): waits, at the end of a frame, until the GPU
  // has caught up with the frame before it.
  void WaitForTheGpu();
  struct FrameSlot;
  void NoteAnswer(const FrameSlot& slot, double waited_ms);
  std::chrono::steady_clock::time_point next_started_{};  // the frame the game works on now: its start
  uint64_t completed_at_prepare_ = 0;  // the last submission done when this frame was prepared
  // Native gaps (scan.h) RecordPasses met: reported on the game thread.
  std::vector<std::string> pass_gaps_;
  // Our frame image: the finished picture (copied from the surface the game
  // resolves into its frontbuffer), sampled by the present pass.
  VkImage frame_image_ = VK_NULL_HANDLE;
  VkDeviceMemory frame_memory_ = VK_NULL_HANDLE;
  VkImageView frame_view_ = VK_NULL_HANDLE;
  VkImageLayout frame_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
  uint32_t frame_width_ = 0, frame_height_ = 0;  // its size
  // This frame's render scale and picture size (picked in OnFrameEnd, used
  // by everything RecordAndSubmit records).
  float frame_scale_ = 1.0f;
  // WIDESCREEN: a flat 2D quad covering the game's whole 16:9 screen (a fade)?
  bool CoversGameScreen(const native::Frame& frame, const native::DrawCommand& d) const;
  float frame_wide_ = 1.0f;  // WIDESCREEN: this frame's aspect / 16:9 (widescreen.h)
  // 3D CUTSCENE SIDES (UpdateCutsceneSides, movie_sides): the fade (game
  // thread) and the copies the present pass reads (record thread).
  void UpdateCutsceneSides();
  float sides_amount_ = 0.0f;
  int sides_style_ = 0;
  bool sides_logged_cinematic_ = false;
  std::chrono::steady_clock::time_point sides_last_{};
  float pass_sides_wide_ = 1.0f;
  int pass_sides_style_ = 0;
  float pass_sides_amount_ = 0.0f;
  float pass_sides_top_ = 0.0f, pass_sides_height_ = 1.0f;  // the cinema frame (UpdateCutsceneSides)
  float cinema_top_ = 0.0f, cinema_bottom_ = 1.0f;          // the bars' last measured inner edges
  uint32_t out_width_ = kWidth, out_height_ = kHeight;  // The game's surfaces and resolved textures (render_targets.h).
  VkFormat depth_format_ = VK_FORMAT_UNDEFINED;
  // The GPU can bilinear-filter R32_SFLOAT images (the depth copies).
  bool depth_copy_linear_ = false;
  float max_lod_bias_ = 2.0f;  // VkPhysicalDeviceLimits::maxSamplerLodBias
  std::unique_ptr<native::RenderTargets> render_targets_;

  // The materials share one layout: 9 textures (bindings 0-8, see
  // kTexturesPerDraw), a uniform buffer block (binding 9: the draw's
  // MaterialBlock: lit, shadow, particle and water materials) and 128 bytes
  // of push constants (SimpleParams / BinkParams, the others).
  VkDescriptorSetLayout draw_set_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout draw_layout_ = VK_NULL_HANDLE;
  std::unordered_map<PipelineKey, VkPipeline, PipelineKeyHash> pipelines_;
  std::unordered_map<uint64_t, VkSampler> samplers_;
  // A small direct-mapped copy in front of samplers_ (GetSampler runs per
  // texture bind, ~1,000 a frame; the hash map's find was ~0.8% of the game
  // thread uncapped, findings/57 s.16). Key ~0 = empty (real keys use 35 bits).
  struct SamplerSlot {
    uint64_t key = ~uint64_t(0);
    VkSampler sampler = VK_NULL_HANDLE;
  };
  std::array<SamplerSlot, 64> sampler_slots_{};
  std::unique_ptr<native::TextureCache> texture_cache_;
  std::unique_ptr<native::BufferCache> buffer_cache_;
  // A frame's immediate vertices and indices (and the gamma ramp's staging).
  std::unique_ptr<rex::ui::vulkan::VulkanUploadBufferPool> vertex_pool_;
  // A frame's MaterialBlocks (uniform buffer: lit and shadow draws).
  std::unique_ptr<rex::ui::vulkan::VulkanUploadBufferPool> uniform_pool_;
  VkImage white_image_ = VK_NULL_HANDLE;
  VkDeviceMemory white_memory_ = VK_NULL_HANDLE;
  VkImageView white_view_ = VK_NULL_HANDLE;
  bool white_ready_ = false;

  // Per draw of the current frame, prepared before the render pass (texture
  // uploads can't happen inside one). Reused between frames.
  static constexpr uint32_t kDrawTextures = 9;  // = kTexturesPerDraw (.cpp)
  struct PreparedDraw {
    VkPipeline pipeline = VK_NULL_HANDLE;  // null = skip this draw
    VkPipeline plain_pipeline = VK_NULL_HANDLE;  // debug_frame_plan_check's reference
    VkDescriptorSet set = VK_NULL_HANDLE;
    float texture_width = 1, texture_height = 1;
    // Meshes: their buffers (from the buffer cache). Immediate draws use the
    // frame's shared vertex buffer.
    bool has_depth = true;  // the game has a depth surface bound
    uint32_t samples = 1;   // its colour surface's sample count (`gpu frame`)
    VkBuffer vertex_buffer = VK_NULL_HANDLE;
    VkBuffer index_buffer = VK_NULL_HANDLE;
    // What its descriptor set holds: allocated and written by RecordPasses
    // (the record thread: vkUpdateDescriptorSets per draw was most of the
    // driver's time on the game thread).
    VkDescriptorImageInfo images[kDrawTextures];
    // The slots that read one of the frame's own copies: looked up again when
    // the draw is recorded (its image may be another one by then).
    std::array<native::CopyRead, kDrawTextures> reads{};
    VkDescriptorBufferInfo block_info{};
  };
  std::vector<PreparedDraw> prepared_;

  // The display gamma ramp: 256 entries per channel, applied by the present
  // pass like the emulated GPU applies it when the game swaps (the Xbox's
  // display hardware maps each 8-bit value through this table; the game sets
  // it, e.g. from its brightness calibration). Each entry is the GPU's
  // DC_LUT_30_COLOR register (10 bits blue | green << 10 | red << 20), which
  // is the bit layout of Vulkan's A2B10G10R10 with red and blue swapped:
  // uploaded as is, the image view swaps them back.
  VkImage gamma_image_ = VK_NULL_HANDLE;
  VkDeviceMemory gamma_memory_ = VK_NULL_HANDLE;
  VkImageView gamma_view_ = VK_NULL_HANDLE;
  std::array<uint32_t, 256> gamma_ramp_{};
  bool gamma_uploaded_ = false;

  // The present pass: our frame -> the presenter's guest-output image.
  VkRenderPass present_pass_ = VK_NULL_HANDLE;
  VkSampler present_sampler_ = VK_NULL_HANDLE;
  VkSampler point_sampler_ = VK_NULL_HANDLE;  // for the gamma ramp
  VkDescriptorSetLayout present_set_layout_ = VK_NULL_HANDLE;
  VkDescriptorPool present_descriptor_pool_ = VK_NULL_HANDLE;
  // One per frame slot: which image holds the finished picture changes from
  // frame to frame (RenderTargets::KeepPicture); `present_views_` = what each
  // set points at now.
  std::array<VkDescriptorSet, kFramesInFlight> present_sets_{};
  std::array<VkImageView, kFramesInFlight> present_views_{};
  VkPipelineLayout present_layout_ = VK_NULL_HANDLE;
  VkPipeline present_pipeline_ = VK_NULL_HANDLE;
  struct PresentFramebuffer {
    uint64_t image_version;
    VkImageView view;
    VkFramebuffer framebuffer;
    uint64_t last_submission;  // tracker index of its last use
    uint32_t width, height;    // the guest-output image's size it was made for
  };
  std::vector<PresentFramebuffer> present_framebuffers_;

  // Per frame in flight: command buffer + the descriptor sets of its draws.
  struct FrameSlot {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
    uint64_t submission = 0;  // tracker index of its last submission (0 = never)
    // When the game started on this frame (it reads the controller then).
    std::chrono::steady_clock::time_point started{};
  };
  std::array<FrameSlot, kFramesInFlight> slots_;
  // GPU time per kind of draw, per slot's command buffer (gpu_profiler.h).
  // THE FRAME PLAN (frame_plan.h, setting native_frame_plan): what of the
  // game's command list has to be done at all, and where on the screen.
  native::FramePlan plan_;
  std::vector<native::FramePlan::Draw> plan_draws_;  // (Build's input, reused)
  // debug_frame_plan_check: every frame drawn a second time, exactly as the
  // game asks (plan level 0, its own surfaces), and the two finished pictures
  // compared pixel by pixel on the game thread once the GPU is done.
  std::unique_ptr<native::RenderTargets> check_targets_;
  bool recording_check_ = false;  // RecordPasses is drawing the second one
  struct PlanCheck {
    VkBuffer buffer[2] = {};
    VkDeviceMemory memory[2] = {};
    const uint8_t* mapping[2] = {};
    uint32_t width = 0, height = 0;
    bool filled = false;
    uint32_t commands = 0;
    uint64_t frame = 0;
  };
  static constexpr int kCheckWarmUp = 10;  // frames before the first comparison
  int check_warm_up_ = 0;
  void RecordPlanCheck(VkCommandBuffer cmd);
  std::array<PlanCheck, kFramesInFlight> plan_checks_;
  uint64_t checked_frames_ = 0, checked_wrong_ = 0, checked_rounding_ = 0;
  uint32_t checked_worst_ = 0;  // the largest difference in one colour (0-255)
  bool EnsurePlanCheck(PlanCheck& check, uint32_t width, uint32_t height);
  void DestroyPlanCheck(PlanCheck& check);
  void ComparePlanCheck(PlanCheck& check);
  // Low-res particles (particle_resolution): sprite draws sent into the
  // layer, and layers put on the scene.
  struct LayerStats {
    uint64_t draws = 0, composites = 0, small_runs = 0;
  } layer_stats_;
  native::GpuProfiler gpu_profiler_;
  // Console `gpu frame` (gpu_frame_listing.h): one line per command.
  native::GpuFrameListing gpu_listing_;
  std::vector<std::string> DescribeCommands() const;
  // The same commands as short labels for the performance report.
  std::vector<std::string> LabelCommands() const;
  size_t slot_index_ = 0;
  // Ends the slot's command buffer, flushes the uploads, submits.
  bool SubmitCommands(FrameSlot& slot, uint64_t submission);

  // Stats for the periodic log line.
  uint64_t frames_drawn_ = 0;

  // What our frames cost the game's MAIN THREAD. OnFrameEnd runs there, so
  // the game starts its next frame that much later. WHY (2026-09-27): the
  // fight against the Ratnicians on Wumpa Island ran at ~50 fps in dual mode
  // (elsewhere on the island: 59.4),
  // and a frame rate alone can't say whether we are the reason. Summed over
  // kCostFrames frames, then logged by LogCost (one line; with
  // --debug_log_fps, frame_rate.cpp's "main thread per frame" line puts it
  // next to the game's own time): all of OnFrameEnd (without F10 photos), and
  // inside it the waits for the GPU (a frame slot, a present framebuffer),
  // the texture cache and the buffer cache (hashing guest memory, uploads).
  struct Cost {
    double total_ms = 0, gpu_wait_ms = 0, textures_ms = 0, buffers_ms = 0, worst_ms = 0;
    double thread_ms = 0;  // the record thread's half (not on the game thread)
    double early_wait_ms = 0;  // WaitForTheGpu
    // From a frame's start to its picture done on the GPU, for the frames
    // whose end we were waiting for (else nobody notes the moment).
    double answer_ms = 0;
    uint32_t answers = 0;
    // Per-draw texture / mesh-buffer lookups, in time-stamp-counter ticks
    // (TickTimer in the .cpp: no clock call per lookup); LogCost adds them.
    uint64_t texture_ticks = 0, buffer_ticks = 0;
    uint32_t frames = 0;
  };
  static constexpr uint32_t kCostFrames = 300;  // ~5 s at 60 fps
  Cost cost_;
  // Adds one frame's OnFrameEnd time (and the record thread's); logs and
  // restarts every kCostFrames.
  void LogCost(double frame_ms, double thread_ms = 0);
  // Textures a draw needed but we couldn't have (unsupported format, memory
  // not readable...), each (material, binding, format) logged once: the
  // draw is skipped, or for optional ones drawn with white instead.
  std::unordered_set<uint32_t> reported_textures_;
};
