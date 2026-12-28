// =============================================================================
// native/render_targets.h -- the game's render targets and resolves, in Vulkan
// =============================================================================
//
// WHAT THE GAME DOES (docs/findings/10)
//   On the Xbox 360 every draw lands in EDRAM, through a D3D "surface" (a
//   colour or depth render target). To reuse a picture the game RESOLVES a
//   rectangle of a surface into a texture, which later draws sample. A hub
//   frame: the water reflection is drawn and resolved; the surface is cleared
//   and the scene drawn (resolving depth and colour mid-way for particles and
//   water); the scene is resolved into a texture; a second, full-size surface
//   gets that texture back plus the post-processing (depth of field) and the
//   HUD; EndFrame resolves it into the frontbuffer the TV shows.
//
// WHAT THIS CLASS DOES
//   * One Vulkan image per surface (keyed by the address of the game's D3D
//     surface object), created on first sight, re-created if its size or
//     format changes. Tiled surfaces are full size (the recorder sizes them
//     by the tiling rectangles), and rendering is single-sample for now.
//   * One Vulkan image per resolve destination (keyed by the texture's
//     PHYSICAL address in guest memory, guest::PhysicalAddress: the texture
//     resolved into and one sampling it may name the same memory
//     differently). Draws sampling such a texture get this image
//     (FindTexture) instead of guest memory, which on our side never receives
//     the resolved pixels (the emulated GPU keeps them in its own buffers).
//   * Resolves of the DEPTH/STENCIL surface (findings/12) make two images per
//     destination: the depth (R32 float) and the stencil (R8, value / 255).
//     The game resolves both into one 32-bit-per-pixel texture; its shadow
//     material reads the stencil byte, soft particles and water the depth.
//     Vulkan can't copy a depth/stencil image into a colour one directly,
//     so each aspect goes through a staging buffer.
//   * Render passes: BeginPass(targets) opens a pass on a surface pair,
//     loading what's there (EDRAM keeps its contents too). Resolve() ends it
//     and copies the rectangle. Every image's current layout is tracked, and
//     each transition is a pipeline barrier that also orders the reads and
//     writes around it.
//   * MSAA (docs/findings/16): a surface the game made multisampled (the
//     hub's main colour and depth surfaces: 2x) gets a multisampled image,
//     with a render pass per sample count (render_pass(samples)). Its colour
//     resolves AVERAGE the samples (vkCmdResolveImage), as D3D does by
//     default. Its depth resolves take ONE sample (the game asks for its
//     sample 0): a multisampled image can't be copied to a buffer, so a small
//     shader pass (shaders/depth_copy.*) reads that sample into the depth
//     and stencil copies. The Xbox's sample 0 is Vulkan's sample 1 for 2x
//     (the emulator's mapping: Vulkan's standard 2x pattern has the two
//     samples bottom-right, top-left; the Xbox counts top first).
//     A GPU that can't do a sample count (drawing, or sampling depth and
//     stencil from it) gets 1x surfaces instead (logged once).
//
// RENDER SCALE (the `render_resolution` setting, findings/45): every surface
// and every resolve destination is made `scale` times the game's size (1,
// 1.5, 2 or 3: 720p, 1080p, 1440p, 4K), and every rectangle the game names
// in its own pixels (resolves here; viewports and clears in the renderer)
// is scaled the same way. The game never knows: its draws land in clip
// space, its textures are sampled by 0..1 coordinates, and its pixel-sized
// shader constants (blur steps, 1/screen) stay in ITS pixels, so effects
// keep their look, just with more pixels. Edges are scaled one by one and
// rounded (Scaled), so neighbouring tiling strips still meet exactly.
// A new scale takes effect at the next frame's Prepare: images of the old
// size are re-created (cleared) like any surface that changed size.
//
// SHARED IMAGES (2026-12-23, frame_plan.h, docs/findings/73): a copy of a
// whole single-sample surface into a texture is only a second name for the
// same image: `surfaces_` and `textures_` hold references (ImageRef), and
// the texture's now points at the surface's image. The picture must not
// change under a name that still wants the old one, so whoever WRITES into
// an image with other names takes a fresh one first (Writable): empty when
// every pixel is about to be replaced (the usual case: a frame starts with a
// clear), else with the old contents copied in (the copy the game asked for,
// made later; never more work than before). Images nobody names any more
// wait in `spares_` to be used again. The finished picture is one more name
// (KeepPicture): the present pass samples the image the game drew it in.
//
// CLEARS WAIT (SetPendingClear): a clear of a whole surface is only noted on
// its image; the next render pass on it starts with it (load operation
// "clear", which a GPU does without touching the pixels), or a later clear
// replaces it. Whatever reads the image first makes it real (FlushClears).
//
// LIMITS (for now): colour surfaces are all RGBA8 (the hub's are A8R8G8B8);
// only render target 0 is drawn: the game only ever sets target 1 to
// nothing (its motion blur is switched off on the Xbox, docs/findings/21),
// so its clears of target 1 (clear flag 0x2) clear nothing and are ignored;
// 1x depth copies need the D32_SFLOAT_S8_UINT depth format (the stencil
// copy works with either).
// =============================================================================

#pragma once

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include <rex/ui/vulkan/api.h>
#include <rex/ui/vulkan/device.h>
#include <rex/ui/vulkan/mem_alloc.h>

#include "frame.h"
#include "frame_plan.h"
#include "../players/split_screen.h"

namespace native {

// The largest MSAA sample count the native renderer's surfaces can use on
// this GPU (1 until the renderer started; the Options screen's
// Anti-aliasing row offers what's up to it). Any thread.
int MaxSurfaceSamples();

// The picture height the `render_resolution` setting asks for (pixels:
// the setting itself, its old steps 0-3, or the window's for -1), and the
// render scale that makes (height / 720: 1 = the game's own 720p).
int RenderHeightSetting();
int RenderHeightSettingFor(int setting);  // the same for a given flag value
float RenderScaleSetting();
// A size in the game's pixels at `scale` (rounded to the nearest pixel).
inline int32_t ScaleSize(int32_t v, float scale) {
  return int32_t(float(v) * scale + 0.5f);
}

class RenderTargets : public PlanImages {
 public:
  // `colour_format` / `depth_format`: what surfaces are made of (the render
  // pass and every draw pipeline use these).
  RenderTargets(const rex::ui::vulkan::VulkanDevice* device, VkFormat colour_format,
                VkFormat depth_format);
  ~RenderTargets() override;  // the GPU must be done with everything (caller awaits)

  RenderTargets(const RenderTargets&) = delete;
  RenderTargets& operator=(const RenderTargets&) = delete;

  bool Initialize();
  // The render pass draws happen in (and pipelines are built for): one
  // colour + one depth/stencil attachment of `samples` samples, contents
  // loaded and stored. One per sample count (1, 2, 4).
  // What the surfaces the game draws at 2x have with the setting now.
  VkSampleCountFlagBits GameSamples() const { return SamplesFor(1); }
  VkRenderPass render_pass(VkSampleCountFlagBits samples) const {
    return render_passes_[SampleIndex(samples)];
  }
  // The sample count of the image standing for the game's surface `guest`
  // (after Prepare; 1 if there's none). A draw's pipeline must match its
  // colour surface's.
  VkSampleCountFlagBits SurfaceSamples(uint32_t guest) const;
  // A surface's image size in pixels (0 x 0 if it has none).
  VkExtent2D SurfaceExtent(uint32_t guest) const;

  // Start of a frame's recording: frees what the GPU finished with
  // (`completed` = last finished submission).
  void BeginFrame(uint64_t completed);

  // The render scale of the frame being recorded (RENDER SCALE above); set
  // before Prepare, constant for the whole frame.
  // WIDESCREEN (widescreen.h): `wide` = the picture's aspect / 16:9 (1 = the
  // game's shape); every width and x is scaled by scale x wide, every height
  // and y by scale alone.
  void SetScale(float scale, float wide = 1.0f) {
    scale_ = scale;
    scale_x_ = scale * wide;
  }
  float scale() const { return scale_; }
  float scale_x() const { return scale_x_; }

  // Before the frame's draws are prepared: an image for every surface and
  // every resolve destination of `frame` (new ones are cleared to black /
  // "far"). Records into `cmd`, outside any render pass.
  void Prepare(const Frame& frame, VkCommandBuffer cmd, uint64_t submission);

  // The image standing for `texture` if it's one the game resolves into.
  struct TextureView {
    VkImageView view = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    CopyRead copy;  // which copy it is (frame_plan.h): the image may be another
                    // one by the time the draw is recorded (ViewOf)
  };
  // (For a k_24_8 / k_24_8_FLOAT texture: the depth copy of a depth resolve.)
  TextureView FindTexture(const GuestTexture& texture) const;
  // The stencil copy of a depth resolve into `texture` (R8: stencil / 255).
  TextureView FindStencilCopy(const GuestTexture& texture) const;
  // The view of the copy `read` right now (RecordPasses, per draw).
  VkImageView ViewOf(const CopyRead& read) const;

  // --- Recording the frame's commands, in order ---
  // Opens a render pass on `targets` (nothing if it's already open). False
  // if the colour surface has no image (the draw or clear is then skipped).
  // `has_depth` tells whether the game has a depth surface bound; without
  // one, a scratch depth image fills the slot and draws must not test depth.
  // `overwrites`: the pass starts with a draw that replaces every pixel of
  // the colour surface (its old contents need not be loaded).
  bool BeginPass(const Targets& targets, VkCommandBuffer cmd, bool& has_depth, bool overwrites = false);
  void EndPass(VkCommandBuffer cmd);
  VkExtent2D pass_extent() const { return pass_extent_; }
  // Copies the resolve's rectangle into its destination's image (averaging
  // the samples of a multisampled colour surface).
  // Only `region` of it (0..1 of the picture; depth resolves: the depth half
  // of the copy; `stencil_region` = the stencil half; empty = not at all).
  // THE WATER'S MIRROR IMAGE (ResolveCommand::Mirror): KeepMirror after its
  // copy holds on to the texture's image (a later copy into that texture gets
  // another image: SHARED IMAGES); ReuseMirror gives it back to the texture.
  // False = there is none of the right size: copy as always.
  void KeepMirror(const ResolveCommand& resolve);
  bool ReuseMirror(const ResolveCommand& resolve, VkCommandBuffer cmd);
  void Resolve(const ResolveCommand& resolve, VkCommandBuffer cmd, const Region& region = Region::All(),
               const Region& stencil_region = Region::All());
  // debug_frame_plan_check: before a copy that was cut or left out, its
  // texture is filled with garbage (magenta; depth 0.5; stencil "in shadow"):
  // without it the parts left out still hold the last frame, which looks
  // almost right while the camera stands still.
  void PoisonCopies(bool on) { poison_ = on; }
  void PoisonCopy(const ResolveCommand& resolve, VkCommandBuffer cmd);
  // SHARED IMAGES: the texture `resolve` copies into becomes another name of
  // its source surface's image / the surface becomes another name of the
  // texture `key`'s image (CopyRead::key). False = can't (copy instead).
  bool ShareToTexture(const ResolveCommand& resolve, VkCommandBuffer cmd);
  bool ShareToSurface(uint32_t surface, uint32_t key, VkCommandBuffer cmd);
  // CLEARS WAIT: notes a clear of the whole of `clear`'s surfaces.
  bool SetPendingClear(const ClearCommand& clear, VkCommandBuffer cmd);

  // PlanImages (frame_plan.h).
  Size SurfaceSize(uint32_t guest) const override;
  CopyTarget TargetOfCopy(const ResolveCommand& r) const override;
  float PixelsPerGameX() const override { return scale_x_; }
  float PixelsPerGameY() const override { return scale_; }

  // THE FINISHED PICTURE: keeps the image standing for `resolved` (the
  // frontbuffer) if it's `width` x `height`; the frames after may go on
  // drawing, this one stays as it is. False = no such image (use
  // CopyToImage). PictureView: it, ready to be sampled (null = none kept).
  bool KeepPicture(const GuestTexture& resolved, uint32_t width, uint32_t height);
  void DropPicture() { Release(picture_); }
  VkImageView PictureView(VkCommandBuffer cmd);
  // debug_frame_plan_check: copies the kept picture into `buffer`.
  bool CopyPictureTo(VkBuffer buffer, VkCommandBuffer cmd);
  // End of the frame: copies the image standing for `resolved` (a texture
  // the frame resolved into: the frontbuffer) into `dest` (the picture we
  // show), which is then left in SHADER_READ_ONLY_OPTIMAL. False if there's
  // no such image. `dest_layout` is dest's current layout.
  // (Not the resolve's source surface: the game may clear that right after
  // the resolve, as the movies' EndFrame does; findings/11.)
  bool CopyToImage(const GuestTexture& resolved, VkImage dest, VkImageLayout dest_layout,
                   uint32_t width, uint32_t height, VkCommandBuffer cmd);

  // SPLIT SCREEN (frame.h ViewCommand, players/split_screen.cpp).
  // SaveView: copy the whole surface (the finished picture of view `view`)
  // into our own image for that view.
  // ComposeViews: the surface holds the LAST of `count` views; put all of
  // them on it where split_screen::ViewArea says, each as its shape says
  // (split_screen::ViewShape): a side-by-side half = the MIDDLE half of its
  // 16:9 picture's width (cropped, not squeezed), a band (top / bottom
  // halves, three players' wide view) = the middle half of its height, a
  // quarter = its whole picture at half size. Uncovered parts stay black
  // (a 4th quarter without a player, three players' centred view's sides:
  // the present pass may blur over those, native_renderer.cpp).
  void SaveView(uint32_t surface, int view, VkCommandBuffer cmd);
  void ComposeViews(uint32_t surface, int count, const split_screen::Layout& layout, VkCommandBuffer cmd);

  // COPY CENSUS (findings/57 s.20): per resolve, whether a draw sampled its
  // destination in the last kUnreadFrames frames (this one included: draws
  // are looked up before the frame's commands are recorded). Counts since
  // the last TakeCensus.
  static constexpr uint64_t kUnreadFrames = 300;

  // LOW-RES PARTICLES (particle_resolution): open a pass on the particle
  // layer (`width` x `height`, cleared to "nothing added, all shows"), and
  // close it for sampling (its view). See render_targets.cpp.
  bool BeginLayerPass(uint32_t width, uint32_t height, const VkRect2D& part, VkCommandBuffer cmd);
  VkImageView FinishLayer(VkCommandBuffer cmd);
  VkImageView LayerDepth(uint32_t depth_surface, uint32_t width, uint32_t height, int div, const VkRect2D& part,
                         VkCommandBuffer cmd);
  struct CopyCensus {
    uint64_t colour = 0, colour_unread = 0;    // picture resolves
    uint64_t depth = 0, depth_unread = 0;      // depth part of depth resolves
    uint64_t stencil_unread = 0;               // stencil part of depth resolves
  };
  CopyCensus TakeCensus() {
    const CopyCensus c = census_;
    census_ = {};
    return c;
  }

 private:
  CopyCensus census_;
  uint64_t frame_number_ = 0;  // BeginFrame counts
  struct Image {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    bool depth = false;             // a depth/stencil image
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint64_t last_submission = 0;
    // Multisampled depth/stencil images only: views of each aspect alone,
    // and the descriptor set that binds them to the depth copy shader
    // (made once with the image: its views never change).
    VkImageView depth_view = VK_NULL_HANDLE, stencil_view = VK_NULL_HANDLE;
    VkDescriptorSet copy_set = VK_NULL_HANDLE;
    // The frame number (frame_number_) a draw last sampled this image
    // (FindTexture / FindStencilCopy): the copy census (CopyCensus).
    mutable uint64_t read_frame = 0;
    // CLEARS WAIT: a clear of the whole image not done yet, per aspect.
    bool clear_colour = false, clear_depth = false, clear_stencil = false;
    VkClearColorValue clear_colour_value{};
    VkClearDepthStencilValue clear_depth_value{};
    uint64_t spare_since = 0;  // frame number it became a spare
    bool pending() const { return clear_colour || clear_depth || clear_stencil; }
  };
  // SHARED IMAGES (above): the maps hold references.
  using ImageRef = std::shared_ptr<Image>;
  static Image* Get(const std::unordered_map<uint32_t, ImageRef>& map, uint32_t key) {
    auto it = map.find(key);
    return it != map.end() && it->second && it->second->image ? it->second.get() : nullptr;
  }
  // Lets go of a reference; an image nobody else names becomes a spare.
  void Release(ImageRef& ref);
  // An image like `like` nobody names: a spare, or a new one (contents
  // undefined). Null if it can't be made.
  ImageRef FreshImage(const Image& like);
  // The image of surface `guest`, for writing: its own alone. `keep` = with
  // its contents. Null if there's none.
  Image* Writable(uint32_t guest, bool keep, VkCommandBuffer cmd);
  // Makes noted clears real (before anything but a render pass uses it).
  void FlushClears(Image& image, VkCommandBuffer cmd);
  // render_passes_ / scratch_depth_ index of a sample count: 1 -> 0, 2 -> 1,
  // 4 -> 2 (the game's own MSAA numbering, xenos::MsaaSamples), 8 -> 3 (only
  // the anti-aliasing setting asks for it).
  static uint32_t SampleIndex(VkSampleCountFlagBits samples) {
    return samples == VK_SAMPLE_COUNT_8_BIT   ? 3
           : samples == VK_SAMPLE_COUNT_4_BIT ? 2
           : samples == VK_SAMPLE_COUNT_2_BIT ? 1
                                              : 0;
  }
  struct Framebuffer {
    VkImage colour, depth;  // what it was made for (images can be re-created)
    VkFramebuffer framebuffer;
    uint64_t last_submission;
  };

  // `format`: for colour images, overrides the colour surface format (the
  // depth and stencil copies). `samples` > 1: a multisampled surface.
  bool CreateImage(Image& image, uint32_t width, uint32_t height, bool depth,
                   VkFormat format = VK_FORMAT_UNDEFINED,
                   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT);
  // The sample count a surface of the game's MSAA mode (xenos::MsaaSamples:
  // 0 = 1x, 1 = 2x, 2 = 4x) gets: the same, or for a multisampled one what
  // the `anti_aliasing` setting picks (off / the game's / 4x / 8x), stepping
  // down to what this GPU can do. Surfaces the game draws at 1x (the post-
  // processing, menus) stay 1x: their pictures are already smooth.
  VkSampleCountFlagBits SamplesFor(uint8_t msaa) const;
  // The render pass and pipeline of the multisampled depth copy
  // (shaders/depth_copy.*); false if they can't be made (then no MSAA).
  bool CreateDepthCopyPipeline();
  void DestroyImage(Image& image);
  // Moves `image` to `layout`, ordering everything before (any stage) with
  // everything after in the stages that use `layout`.
  void Transition(Image& image, VkImageLayout layout, VkCommandBuffer cmd);
  // A cleared new image for a surface / a resolve destination / the scratch depth.
  Image* EnsureSurface(const Surface& surface, VkCommandBuffer cmd);
  Image* EnsureTexture(const GuestTexture& texture, VkCommandBuffer cmd);
  // The depth and stencil copies for a depth resolve into `texture`.
  bool EnsureDepthCopies(const GuestTexture& texture, VkCommandBuffer cmd);
  // An image kept in `map` under `key`, `width` x `height` of `format`,
  // (re)created and cleared as needed, left readable by shaders.
  Image* EnsureColourImage(std::unordered_map<uint32_t, ImageRef>& map, uint32_t key,
                           uint32_t width, uint32_t height, VkFormat format,
                           VkCommandBuffer cmd);
  void ResolveDepth(const ResolveCommand& resolve, VkCommandBuffer cmd, const Region& region,
                    const Region& stencil_region);
  // A resolve's rectangle, clamped to both images: source corner, where it
  // lands, size.
  struct ResolveRect {
    int32_t x0, y0, dx, dy, w, h;
  };
  // ResolveDepth by shader (shaders/depth_copy*): one sample of a
  // multisampled depth surface, or a 1x one's pixels.
  // `parts`: bit 0 = write the depth copy, bit 1 = the stencil copy.
  void ResolveDepthMultisampled(const ResolveCommand& resolve, const ResolveRect& rect,
                                Image& src, Image& depth_copy, Image& stencil_copy, int parts,
                                VkCommandBuffer cmd);
  // The staging buffer depth resolves go through, at least `size` bytes.
  bool EnsureStaging(VkDeviceSize size);
  Image* ScratchDepth(uint32_t width, uint32_t height, VkSampleCountFlagBits samples,
                      VkCommandBuffer cmd);
  bool IsScratch(const Image* image) const {
    return image == &scratch_depth_[0] || image == &scratch_depth_[1] ||
           image == &scratch_depth_[2] || image == &scratch_depth_[3];
  }
  void ClearNew(Image& image, VkCommandBuffer cmd);
  // A framebuffer of `pass` on the two images (a surface pair, or the
  // depth copy's two outputs), cached until either image is retired.
  VkFramebuffer GetFramebuffer(Image& first, Image& second, VkRenderPass pass);
  // The render pass for `samples` samples that starts by loading, clearing
  // or forgetting (kLoad, kClear, kForget) each aspect; made on first use.
  // They are all compatible with render_pass(samples): any pipeline fits.
  enum LoadOp : uint32_t { kLoad = 0, kClear = 1, kForget = 2 };
  VkRenderPass PassWith(VkSampleCountFlagBits samples, LoadOp colour, LoadOp depth, LoadOp stencil);
  bool CreateSurfacePass(VkSampleCountFlagBits samples, LoadOp colour, LoadOp depth, LoadOp stencil,
                         VkRenderPass& pass);

  // A size or position in the game's pixels -> in our images' pixels.
  int32_t ScaledX(int32_t v) const { return ScaleSize(v, scale_x_); }
  int32_t ScaledY(int32_t v) const { return ScaleSize(v, scale_); }

  const rex::ui::vulkan::VulkanDevice* device_;
  VkFormat colour_format_, depth_format_;
  float scale_ = 1.0f;    // RENDER SCALE (heights, y)
  float scale_x_ = 1.0f;  // ... x widescreen (widths, x)
  VmaAllocator allocator_ = VK_NULL_HANDLE;
  VkRenderPass render_passes_[4] = {};  // by SampleIndex
  VkRenderPass passes_with_[4][27] = {};  // ... and the load operations (PassWith)
  PFN_vkCmdCopyImage cmd_copy_image_ = nullptr;
  PFN_vkCmdClearDepthStencilImage cmd_clear_depth_stencil_image_ = nullptr;
  PFN_vkCmdResolveImage cmd_resolve_image_ = nullptr;
  PFN_vkCmdBlitImage cmd_blit_image_ = nullptr;  // split screen's quarters
  PFN_vkFreeDescriptorSets free_descriptor_sets_ = nullptr;
  // Sample counts surfaces may use on this GPU (bit set = VkSampleCountFlagBits).
  VkSampleCountFlags msaa_supported_ = VK_SAMPLE_COUNT_1_BIT;
  // The multisampled depth copy (shaders/depth_copy.*): a pass writing the
  // depth (R32F) and stencil (R8) copies, its pipeline, and what binds the
  // source: a point sampler, one descriptor set per multisampled depth image.
  // By the parts it writes: [0] the depth copy alone, [1] the stencil copy
  // alone, [2] both (frame_plan.h: a copy's halves have different readers).
  VkRenderPass copy_passes_[3] = {};
  VkDescriptorSetLayout copy_set_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout copy_layout_ = VK_NULL_HANDLE;
  VkPipeline copy_pipelines_[3] = {};         // multisampled sources, by parts
  VkPipeline copy_pipelines_single_[3] = {};  // 1x sources (shaders/depth_copy_single.frag)
  VkSampler copy_sampler_ = VK_NULL_HANDLE;
  VkDescriptorPool copy_pool_ = VK_NULL_HANDLE;
  // SPLIT SCREEN, three players, blurred sides (shaders/split_sides.frag,
  // ComposeViews): a colour-only 1x pass on a surface, its pipeline, a linear
  // sampler, and one descriptor set per saved 3rd-view image (made when that
  // image is; never freed before shutdown: the image only changes with the
  // picture's size or anti-aliasing, the pool has room for 32).
  bool CreateSidesPipeline();
  void DrawBlurredSides(Image& out, Image& view, float row_top, float row_height, float view_left,
                        float view_right, VkCommandBuffer cmd);
  VkRenderPass sides_pass_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout sides_set_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout sides_layout_ = VK_NULL_HANDLE;
  VkPipeline sides_pipeline_ = VK_NULL_HANDLE;
  VkSampler sides_sampler_ = VK_NULL_HANDLE;
  VkDescriptorPool sides_pool_ = VK_NULL_HANDLE;
  VkDescriptorSet sides_set_ = VK_NULL_HANDLE;
  VkImageView sides_set_view_ = VK_NULL_HANDLE;  // the view image sides_set_ binds

  std::unordered_map<uint32_t, ImageRef> surfaces_;  // key: guest D3D surface object
  std::unordered_map<uint32_t, ImageRef> textures_;  // key: physical address of the texture
  std::unordered_map<uint32_t, ImageRef> depth_copies_;    // R32_SFLOAT, same keys (never shared)
  std::unordered_map<uint32_t, ImageRef> stencil_copies_;  // R8_UNORM, same keys (never shared)
  std::vector<ImageRef> spares_;  // images without a name, to use again
  ImageRef picture_;              // the finished picture (KeepPicture)
  ImageRef mirror_;               // the water's mirror image, for the next frame (ResolveCommand::Mirror)
  bool poison_ = false;           // PoisonCopies
  // Staging buffer for depth resolves (depth/stencil image -> buffer ->
  // colour image), and replaced ones waiting for the GPU.
  struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    uint64_t last_submission = 0;
  };
  Buffer staging_;
  std::vector<Buffer> buffer_graveyard_;
  Image scratch_depth_[4];  // by SampleIndex
  // Split screen: views 0-2 saved (SaveView); the last view's copy while
  // composing goes in the slot after the saved ones.
  Image views_[4];
  Image layer_;  // the low-res particle layer (BeginLayerPass)
  Image layer_depth_;  // its depth (LayerDepth)
  // Makes views_[i] match `like` (size, format, samples), new if not.
  Image* EnsureView(int i, const Image& like, VkCommandBuffer cmd);
  std::vector<Framebuffer> framebuffers_;
  // Replaced images and framebuffers, destroyed once the GPU is done.
  std::vector<Image> image_graveyard_;
  std::vector<Framebuffer> framebuffer_graveyard_;
  uint64_t completed_ = 0;
  uint64_t recording_submission_ = 0;  // the submission being recorded

  // The open render pass (none: colour_ == null).
  Image* pass_colour_ = nullptr;
  Image* pass_depth_ = nullptr;
  Targets pass_targets_;
  VkExtent2D pass_extent_{};
};

}  // namespace native
